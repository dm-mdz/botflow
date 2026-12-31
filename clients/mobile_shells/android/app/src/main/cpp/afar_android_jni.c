/**
 * @file    afar_android_jni.c
 * @brief   Thin Android NDK JNI bridge over third/afar-client (libafar_mobile_core.a).
 *          Zero hand-rolled crypto/UDP/FEC; zero JNI local-ref leaks; immediate master_key wipe;
 *          TLS pthread_key attach-once; pthread_rwlock + callback refcount shutdown barrier.
 */

#include "af_mob_client.h"
#include "af_mob_gesture.h"

#include <android/log.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define AF_JNI_TAG "AfarAndroidJni"
#define AF_JNI_MAX_HOSTS 8u
#define AF_JNI_MAX_DIM 16384
#define AF_JNI_MAX_FPS 240

static JavaVM *g_jvm = NULL;
static pthread_key_t g_jni_env_key;
static pthread_once_t g_jni_key_once = PTHREAD_ONCE_INIT;

typedef struct jni_session_ctx
{
  pthread_rwlock_t rwlock;
  pthread_mutex_t cb_mu;
  pthread_cond_t cb_cv;
  int cb_inflight;
  bool cb_closing;
  af_mob_session_t *sess;
  jobject listener;
  jmethodID mid_video_config;
  jmethodID mid_video_size_changed;
  jmethodID mid_video_frame;
  jmethodID mid_audio_opus;
  jmethodID mid_state;
  jmethodID mid_metrics;
  jmethodID mid_sec_input;
  jmethodID mid_relay_tx;
  atomic_bool destroyed;
} jni_session_ctx_t;

static void jni_thread_detach_dtor(void *val)
{
  (void)val;
  if (NULL != g_jvm)
  {
    (*g_jvm)->DetachCurrentThread(g_jvm);
  }
}

static void jni_key_init_once(void)
{
  (void)pthread_key_create(&g_jni_env_key, jni_thread_detach_dtor);
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
  (void)reserved;
  g_jvm = vm;
  (void)pthread_once(&g_jni_key_once, jni_key_init_once);
  return JNI_VERSION_1_6;
}

static JNIEnv *jni_get_or_attach_env(void)
{
  JNIEnv *env = NULL;
  jint rc = 0;

  if (NULL == g_jvm)
    return NULL;
  (void)pthread_once(&g_jni_key_once, jni_key_init_once);

  env = (JNIEnv *)pthread_getspecific(g_jni_env_key);
  if (NULL != env)
    return env;

  rc = (*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6);
  if (JNI_OK == rc)
  {
    /* Already attached JVM/ART thread: return directly without registering detach dtor. */
    return env;
  }
  if (JNI_EDETACHED == rc)
  {
    if (JNI_OK == (*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL))
    {
      (void)pthread_setspecific(g_jni_env_key, env);
      return env;
    }
  }
  return NULL;
}

static void jni_clear_exception(JNIEnv *env, const char *where)
{
  if ((*env)->ExceptionCheck(env))
  {
    __android_log_print(ANDROID_LOG_WARN, AF_JNI_TAG, "Cleared Java exception in %s", where);
    (*env)->ExceptionClear(env);
  }
}

static jni_session_ctx_t *ctx_from_handle(jlong handle)
{
  if (0 == handle)
    return NULL;
  return (jni_session_ctx_t *)(uintptr_t)handle;
}

static jni_session_ctx_t *ctx_jni_rdlock(jlong handle)
{
  jni_session_ctx_t *ctx = ctx_from_handle(handle);
  if (NULL == ctx)
    return NULL;
  pthread_rwlock_rdlock(&ctx->rwlock);
  if (atomic_load(&ctx->destroyed) || (NULL == ctx->sess))
  {
    pthread_rwlock_unlock(&ctx->rwlock);
    return NULL;
  }
  return ctx;
}

static void ctx_jni_unlock(jni_session_ctx_t *ctx)
{
  if (NULL != ctx)
  {
    pthread_rwlock_unlock(&ctx->rwlock);
  }
}

static bool ctx_cb_enter(jni_session_ctx_t *ctx)
{
  if ((NULL == ctx) || atomic_load(&ctx->destroyed))
    return false;
  pthread_mutex_lock(&ctx->cb_mu);
  if (ctx->cb_closing || atomic_load(&ctx->destroyed))
  {
    pthread_mutex_unlock(&ctx->cb_mu);
    return false;
  }
  ctx->cb_inflight++;
  pthread_mutex_unlock(&ctx->cb_mu);
  return true;
}

static void ctx_cb_leave(jni_session_ctx_t *ctx)
{
  pthread_mutex_lock(&ctx->cb_mu);
  ctx->cb_inflight--;
  if (ctx->cb_inflight <= 0)
  {
    pthread_cond_broadcast(&ctx->cb_cv);
  }
  pthread_mutex_unlock(&ctx->cb_mu);
}

static uint32_t append_annexb_nal(uint8_t *dst, uint32_t pos, const uint8_t *nal, uint16_t len)
{
  if ((NULL == nal) || (0u == len))
    return pos;
  dst[pos++] = 0x00u;
  dst[pos++] = 0x00u;
  dst[pos++] = 0x00u;
  dst[pos++] = 0x01u;
  memcpy(dst + pos, nal, (size_t)len);
  return pos + (uint32_t)len;
}

/* ---- C11 -> Kotlin Callbacks ---- */

static void cb_on_video_config(void *user, const af_dp_vid_config_t *cfg, uint32_t flags)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;
  uint32_t total = 0u;
  uint8_t *annexb = NULL;
  uint32_t pos = 0u;
  jbyteArray jcfg = NULL;

  if ((NULL == cfg) || !ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL == env)
  {
    ctx_cb_leave(ctx);
    return;
  }

  if ((NULL != cfg->vps) && (cfg->vps_len > 0u))
    total += 4u + (uint32_t)cfg->vps_len;
  if ((NULL != cfg->sps) && (cfg->sps_len > 0u))
    total += 4u + (uint32_t)cfg->sps_len;
  if ((NULL != cfg->pps) && (cfg->pps_len > 0u))
    total += 4u + (uint32_t)cfg->pps_len;

  if (total > 0u)
  {
    annexb = (uint8_t *)malloc((size_t)total);
    if (NULL != annexb)
    {
      pos = append_annexb_nal(annexb, pos, cfg->vps, cfg->vps_len);
      pos = append_annexb_nal(annexb, pos, cfg->sps, cfg->sps_len);
      pos = append_annexb_nal(annexb, pos, cfg->pps, cfg->pps_len);
      jcfg = (*env)->NewByteArray(env, (jsize)pos);
      if (NULL != jcfg)
      {
        (*env)->SetByteArrayRegion(env, jcfg, 0, (jsize)pos, (const jbyte *)annexb);
      }
      free(annexb);
    }
  }
  if (NULL == jcfg)
  {
    jcfg = (*env)->NewByteArray(env, 0);
  }
  if (NULL != jcfg)
  {
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_video_config, (jint)cfg->width,
                           (jint)cfg->height, (jint)flags, jcfg);
    jni_clear_exception(env, "onNativeVideoConfig");
    (*env)->DeleteLocalRef(env, jcfg);
  }
  ctx_cb_leave(ctx);
}

static void cb_on_video_size_changed(void *user, uint16_t width, uint16_t height)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;

  if (!ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL != env)
  {
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_video_size_changed, (jint)width,
                           (jint)height);
    jni_clear_exception(env, "onNativeVideoSizeChanged");
  }
  ctx_cb_leave(ctx);
}

static void cb_on_video_frame(void *user, uint32_t frame_seq, uint32_t flags, uint64_t capture_us,
                              const uint8_t *hvcc_data, uint32_t hvcc_len)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;
  jbyteArray jframe = NULL;

  /* P1-4: Skip AF_VFLAG_CONFIG TLV frames (already delivered via cb_on_video_config). */
  if ((flags & AF_VFLAG_CONFIG) != 0u)
    return;
  if ((NULL == hvcc_data) || (0u == hvcc_len) || !ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL == env)
  {
    ctx_cb_leave(ctx);
    return;
  }
  jframe = (*env)->NewByteArray(env, (jsize)hvcc_len);
  if (NULL != jframe)
  {
    (*env)->SetByteArrayRegion(env, jframe, 0, (jsize)hvcc_len, (const jbyte *)hvcc_data);
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_video_frame, (jint)frame_seq, (jint)flags,
                           (jlong)capture_us, jframe);
    jni_clear_exception(env, "onNativeVideoFrame");
    (*env)->DeleteLocalRef(env, jframe);
  }
  ctx_cb_leave(ctx);
}

static void cb_on_audio_opus(void *user, const af_dp_aud_data_hdr_t *hdr, const uint8_t *opus_data,
                             uint32_t opus_len, bool is_plc)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;
  jbyteArray jopus = NULL;

  if ((NULL == hdr) || !ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL == env)
  {
    ctx_cb_leave(ctx);
    return;
  }
  jopus = (*env)->NewByteArray(env, (jsize)opus_len);
  if (NULL != jopus)
  {
    if ((NULL != opus_data) && (opus_len > 0u))
    {
      (*env)->SetByteArrayRegion(env, jopus, 0, (jsize)opus_len, (const jbyte *)opus_data);
    }
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_audio_opus, (jint)hdr->seq,
                           (jint)hdr->sample_count, (jint)hdr->channels, (jint)hdr->flags,
                           (jlong)hdr->capture_us, jopus, (jboolean)(is_plc ? JNI_TRUE : JNI_FALSE));
    jni_clear_exception(env, "onNativeAudioOpus");
    (*env)->DeleteLocalRef(env, jopus);
  }
  ctx_cb_leave(ctx);
}

static void cb_on_state(void *user, af_mob_state_et state, int32_t err_code, const char *reason)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;
  jstring jreason = NULL;

  if (!ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL == env)
  {
    ctx_cb_leave(ctx);
    return;
  }
  jreason = (*env)->NewStringUTF(env, (NULL != reason) ? reason : "");
  if (NULL != jreason)
  {
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_state, (jint)state, (jint)err_code,
                           jreason);
    jni_clear_exception(env, "onNativeState");
    (*env)->DeleteLocalRef(env, jreason);
  }
  ctx_cb_leave(ctx);
}

static void cb_on_metrics(void *user, const af_mob_metrics_st *m)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;

  if ((NULL == m) || !ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL != env)
  {
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_metrics, (jint)m->fps, (jint)m->rtt_ms,
                           (jint)m->loss_permille, (jlong)m->vid_rx_pkts,
                           (jlong)m->vid_fec_recovered, (jlong)m->vid_frames_ok,
                           (jlong)m->vid_frames_lost, (jlong)m->aead_errors, (jlong)m->in_tx_pkts);
    jni_clear_exception(env, "onNativeMetrics");
  }
  ctx_cb_leave(ctx);
}

static void cb_on_sec_input(void *user, bool active)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;

  if (!ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL != env)
  {
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_sec_input,
                           (jboolean)(active ? JNI_TRUE : JNI_FALSE));
    jni_clear_exception(env, "onNativeSecInput");
  }
  ctx_cb_leave(ctx);
}

static void cb_on_relay_tx(void *user, uint8_t ch, uint8_t flags, const uint8_t *datagram,
                           uint16_t len)
{
  jni_session_ctx_t *ctx = (jni_session_ctx_t *)user;
  JNIEnv *env = NULL;
  jbyteArray jdg = NULL;

  if ((NULL == datagram) || (0u == len) || !ctx_cb_enter(ctx))
    return;
  env = jni_get_or_attach_env();
  if (NULL == env)
  {
    ctx_cb_leave(ctx);
    return;
  }
  jdg = (*env)->NewByteArray(env, (jsize)len);
  if (NULL != jdg)
  {
    (*env)->SetByteArrayRegion(env, jdg, 0, (jsize)len, (const jbyte *)datagram);
    (*env)->CallVoidMethod(env, ctx->listener, ctx->mid_relay_tx, (jint)ch, (jint)flags, jdg);
    jni_clear_exception(env, "onNativeRelayTx");
    (*env)->DeleteLocalRef(env, jdg);
  }
  ctx_cb_leave(ctx);
}

/* ---- JNI Entrypoints ---- */

#define AF_JNI_FN(name) Java_io_botflow_mobile_shell_bridges_AfarMobileNativeClient_##name

static void ctx_destroy_sync_primitives(jni_session_ctx_t *ctx)
{
  pthread_rwlock_destroy(&ctx->rwlock);
  pthread_cond_destroy(&ctx->cb_cv);
  pthread_mutex_destroy(&ctx->cb_mu);
}

JNIEXPORT jlong JNICALL AF_JNI_FN(nativeCreate)(JNIEnv *env, jobject thiz, jobject listener)
{
  jni_session_ctx_t *ctx = NULL;
  jclass cls = NULL;
  af_mob_callbacks_st cbs;

  (void)thiz;
  if (NULL == listener)
    return 0;

  ctx = (jni_session_ctx_t *)calloc(1u, sizeof(*ctx));
  if (NULL == ctx)
    return 0;
  if (0 != pthread_rwlock_init(&ctx->rwlock, NULL))
  {
    free(ctx);
    return 0;
  }
  if (0 != pthread_mutex_init(&ctx->cb_mu, NULL))
  {
    pthread_rwlock_destroy(&ctx->rwlock);
    free(ctx);
    return 0;
  }
  if (0 != pthread_cond_init(&ctx->cb_cv, NULL))
  {
    pthread_mutex_destroy(&ctx->cb_mu);
    pthread_rwlock_destroy(&ctx->rwlock);
    free(ctx);
    return 0;
  }
  ctx->cb_inflight = 0;
  ctx->cb_closing = false;
  atomic_init(&ctx->destroyed, false);

  cls = (*env)->GetObjectClass(env, listener);
  if (NULL == cls)
  {
    ctx_destroy_sync_primitives(ctx);
    free(ctx);
    return 0;
  }

  ctx->mid_video_config = (*env)->GetMethodID(env, cls, "onNativeVideoConfig", "(III[B)V");
  ctx->mid_video_size_changed = (*env)->GetMethodID(env, cls, "onNativeVideoSizeChanged", "(II)V");
  ctx->mid_video_frame = (*env)->GetMethodID(env, cls, "onNativeVideoFrame", "(IIJ[B)V");
  ctx->mid_audio_opus = (*env)->GetMethodID(env, cls, "onNativeAudioOpus", "(IIIIJ[BZ)V");
  ctx->mid_state = (*env)->GetMethodID(env, cls, "onNativeState", "(IILjava/lang/String;)V");
  ctx->mid_metrics = (*env)->GetMethodID(env, cls, "onNativeMetrics", "(IIIJJJJJJ)V");
  ctx->mid_sec_input = (*env)->GetMethodID(env, cls, "onNativeSecInput", "(Z)V");
  ctx->mid_relay_tx = (*env)->GetMethodID(env, cls, "onNativeRelayTx", "(II[B)V");
  (*env)->DeleteLocalRef(env, cls);

  if ((NULL == ctx->mid_video_config) || (NULL == ctx->mid_video_size_changed) ||
      (NULL == ctx->mid_video_frame) || (NULL == ctx->mid_audio_opus) ||
      (NULL == ctx->mid_state) || (NULL == ctx->mid_metrics) || (NULL == ctx->mid_sec_input) ||
      (NULL == ctx->mid_relay_tx))
  {
    jni_clear_exception(env, "nativeCreate.GetMethodID");
    ctx_destroy_sync_primitives(ctx);
    free(ctx);
    return 0;
  }

  ctx->listener = (*env)->NewGlobalRef(env, listener);
  if (NULL == ctx->listener)
  {
    ctx_destroy_sync_primitives(ctx);
    free(ctx);
    return 0;
  }

  memset(&cbs, 0, sizeof(cbs));
  cbs.user_data = ctx;
  cbs.on_video_config = cb_on_video_config;
  cbs.on_video_size_changed = cb_on_video_size_changed;
  cbs.on_video_frame = cb_on_video_frame;
  cbs.on_audio_opus = cb_on_audio_opus;
  cbs.on_state = cb_on_state;
  cbs.on_metrics = cb_on_metrics;
  cbs.on_sec_input = cb_on_sec_input;
  cbs.on_relay_tx = cb_on_relay_tx;

  ctx->sess = af_mob_session_create(&cbs);
  if (NULL == ctx->sess)
  {
    (*env)->DeleteGlobalRef(env, ctx->listener);
    ctx_destroy_sync_primitives(ctx);
    free(ctx);
    return 0;
  }
  return (jlong)(uintptr_t)ctx;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativeStart)(JNIEnv *env, jobject thiz, jlong handle,
                                              jstring sessionHex, jbyteArray masterKey,
                                              jobjectArray hostAddrs, jint videoPort,
                                              jint inputPort, jint audioPort, jint initWidth,
                                              jint initHeight, jint initFps, jboolean chroma444,
                                              jboolean audioDown, jboolean audioUp,
                                              jboolean hybridRelay, jint inputMode)
{
  jni_session_ctx_t *ctx = NULL;
  af_mob_ticket_st ticket;
  const char *sid_utf = NULL;
  jbyte *key_bytes = NULL;
  jsize key_len = 0;
  jstring host_jstrs[AF_JNI_MAX_HOSTS];
  const char *host_utfs[AF_JNI_MAX_HOSTS];
  uint32_t host_cnt = 0u;
  uint32_t i = 0u;
  int rc = AF_MOB_ERR_ARG;

  (void)thiz;
  memset(&ticket, 0, sizeof(ticket));
  memset(host_jstrs, 0, sizeof(host_jstrs));
  memset(host_utfs, 0, sizeof(host_utfs));

  if ((NULL == sessionHex) || (NULL == masterKey))
    return AF_MOB_ERR_ARG;
  if ((videoPort < 1) || (videoPort > 65535) || (inputPort < 1) || (inputPort > 65535) ||
      (audioPort < 0) || (audioPort > 65535))
    return AF_MOB_ERR_ARG;
  if ((initWidth < 1) || (initWidth > AF_JNI_MAX_DIM) || (initHeight < 1) ||
      (initHeight > AF_JNI_MAX_DIM) || (initFps < 1) || (initFps > AF_JNI_MAX_FPS))
    return AF_MOB_ERR_ARG;
  if ((inputMode < (jint)AF_MOB_IN_SHARED_YIELD) || (inputMode > (jint)AF_MOB_IN_VIEW_ONLY))
    return AF_MOB_ERR_ARG;

  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;

  key_len = (*env)->GetArrayLength(env, masterKey);
  if (32 != key_len)
  {
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_ARG;
  }

  sid_utf = (*env)->GetStringUTFChars(env, sessionHex, NULL);
  if (NULL == sid_utf)
  {
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_ARG;
  }
  if (16u != strlen(sid_utf))
  {
    (*env)->ReleaseStringUTFChars(env, sessionHex, sid_utf);
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_ARG;
  }
  memcpy(ticket.session_hex, sid_utf, 16u);
  ticket.session_hex[16] = '\0';
  (*env)->ReleaseStringUTFChars(env, sessionHex, sid_utf);

  key_bytes = (*env)->GetByteArrayElements(env, masterKey, NULL);
  if (NULL == key_bytes)
  {
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_NOMEM;
  }
  memcpy(ticket.master_key, key_bytes, 32u);
  af_mob_wipe(key_bytes, 32u);
  (*env)->ReleaseByteArrayElements(env, masterKey, key_bytes, 0);

  if (NULL != hostAddrs)
  {
    jsize n = (*env)->GetArrayLength(env, hostAddrs);
    for (jsize idx = 0; (idx < n) && (host_cnt < AF_JNI_MAX_HOSTS); idx++)
    {
      jstring jh = (jstring)(*env)->GetObjectArrayElement(env, hostAddrs, idx);
      if (NULL == jh)
        continue;
      const char *utf = (*env)->GetStringUTFChars(env, jh, NULL);
      if ((NULL != utf) && ('\0' != utf[0]))
      {
        host_jstrs[host_cnt] = jh;
        host_utfs[host_cnt] = utf;
        ticket.host_addrs[host_cnt] = utf;
        host_cnt++;
      }
      else
      {
        if (NULL != utf)
          (*env)->ReleaseStringUTFChars(env, jh, utf);
        (*env)->DeleteLocalRef(env, jh);
      }
    }
  }

  ticket.host_addr_cnt = host_cnt;
  ticket.video_port = (uint16_t)videoPort;
  ticket.input_port = (uint16_t)inputPort;
  ticket.audio_port = (uint16_t)audioPort;
  ticket.init_width = (uint16_t)initWidth;
  ticket.init_height = (uint16_t)initHeight;
  ticket.init_fps = (uint16_t)initFps;
  ticket.chroma444 = (JNI_TRUE == chroma444);
  ticket.audio_down = (JNI_TRUE == audioDown);
  ticket.audio_up = (JNI_TRUE == audioUp);
  ticket.hybrid_relay = (JNI_TRUE == hybridRelay);
  ticket.input_mode = (af_mob_input_mode_et)inputMode;

  rc = af_mob_session_start(ctx->sess, &ticket);
  af_mob_wipe(ticket.master_key, sizeof(ticket.master_key));

  for (i = 0u; i < host_cnt; i++)
  {
    (*env)->ReleaseStringUTFChars(env, host_jstrs[i], host_utfs[i]);
    (*env)->DeleteLocalRef(env, host_jstrs[i]);
  }
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT void JNICALL AF_JNI_FN(nativeStop)(JNIEnv *env, jobject thiz, jlong handle,
                                             jstring reason)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  const char *r_utf = NULL;
  (void)thiz;
  if (NULL == ctx)
    return;
  if (NULL != reason)
    r_utf = (*env)->GetStringUTFChars(env, reason, NULL);
  af_mob_session_stop(ctx->sess, (NULL != r_utf) ? r_utf : "stop");
  if ((NULL != reason) && (NULL != r_utf))
    (*env)->ReleaseStringUTFChars(env, reason, r_utf);
  ctx_jni_unlock(ctx);
}

JNIEXPORT void JNICALL AF_JNI_FN(nativeDestroy)(JNIEnv *env, jobject thiz, jlong handle)
{
  jni_session_ctx_t *ctx = ctx_from_handle(handle);
  af_mob_session_t *sess = NULL;
  (void)thiz;
  if (NULL == ctx)
    return;

  /* Reject new JNI calls and new C11 callbacks immediately. */
  atomic_store(&ctx->destroyed, true);
  pthread_mutex_lock(&ctx->cb_mu);
  ctx->cb_closing = true;
  pthread_mutex_unlock(&ctx->cb_mu);

  /* Wait for all in-flight JNI calls via rwlock write barrier, then detach session pointer. */
  pthread_rwlock_wrlock(&ctx->rwlock);
  sess = ctx->sess;
  ctx->sess = NULL;
  pthread_rwlock_unlock(&ctx->rwlock);

  /* Stop C11 worker threads with rwlock/cb_mu unlocked to avoid lock-order inversion. */
  if (NULL != sess)
  {
    af_mob_session_stop(sess, "destroy");
  }

  /* Drain any callback still inside JNI CallVoidMethod before DeleteGlobalRef & free. */
  pthread_mutex_lock(&ctx->cb_mu);
  while (ctx->cb_inflight > 0)
  {
    pthread_cond_wait(&ctx->cb_cv, &ctx->cb_mu);
  }
  pthread_mutex_unlock(&ctx->cb_mu);

  if (NULL != sess)
  {
    af_mob_session_destroy(sess);
  }
  if (NULL != ctx->listener)
  {
    (*env)->DeleteGlobalRef(env, ctx->listener);
    ctx->listener = NULL;
  }
  ctx_destroy_sync_primitives(ctx);
  free(ctx);
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativeSuspend)(JNIEnv *env, jobject thiz, jlong handle)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_session_suspend(ctx->sess);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativeResume)(JNIEnv *env, jobject thiz, jlong handle)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_session_resume(ctx->sess);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jbyteArray JNICALL AF_JNI_FN(nativeHvccToAnnexB)(JNIEnv *env, jobject thiz,
                                                           jbyteArray hvcc)
{
  jsize in_len = 0;
  jbyte *in_ptr = NULL;
  uint32_t out_cap = 0u;
  uint32_t out_len = 0u;
  uint8_t *out_buf = NULL;
  int rc = AF_MOB_ERR_ARG;
  jbyteArray res = NULL;

  (void)thiz;
  if (NULL == hvcc)
    return NULL;
  in_len = (*env)->GetArrayLength(env, hvcc);
  if (in_len <= 0)
    return NULL;

  in_ptr = (*env)->GetByteArrayElements(env, hvcc, NULL);
  if (NULL == in_ptr)
    return NULL;

  out_cap = (uint32_t)in_len + 64u;
  out_buf = (uint8_t *)malloc((size_t)out_cap);
  if (NULL != out_buf)
  {
    rc = af_mob_hvcc_to_annexb((const uint8_t *)in_ptr, (uint32_t)in_len, out_buf, out_cap,
                               &out_len);
    if (AF_MOB_ERR_OVERFLOW == rc)
    {
      free(out_buf);
      out_cap = ((uint32_t)in_len * 2u) + 256u;
      out_buf = (uint8_t *)malloc((size_t)out_cap);
      if (NULL != out_buf)
      {
        rc = af_mob_hvcc_to_annexb((const uint8_t *)in_ptr, (uint32_t)in_len, out_buf, out_cap,
                                   &out_len);
      }
    }
  }
  (*env)->ReleaseByteArrayElements(env, hvcc, in_ptr, JNI_ABORT);

  if ((AF_MOB_OK == rc) && (NULL != out_buf) && (out_len > 0u))
  {
    res = (*env)->NewByteArray(env, (jsize)out_len);
    if (NULL != res)
    {
      (*env)->SetByteArrayRegion(env, res, 0, (jsize)out_len, (const jbyte *)out_buf);
    }
  }
  free(out_buf);
  return res;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushMouseAbs)(JNIEnv *env, jobject thiz, jlong handle,
                                                     jfloat nx, jfloat ny)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_push_mouse_abs(ctx->sess, nx, ny);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushMouseBtn)(JNIEnv *env, jobject thiz, jlong handle,
                                                     jint btn, jboolean down, jfloat nx, jfloat ny)
{
  jni_session_ctx_t *ctx = NULL;
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if ((btn < 0) || (btn > 255))
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_push_mouse_btn(ctx->sess, (uint8_t)btn, (JNI_TRUE == down), nx, ny);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushMouseRelWheel)(JNIEnv *env, jobject thiz, jlong handle,
                                                          jint dx, jint dy, jint wx, jint wy)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_push_mouse_rel_wheel(ctx->sess, dx, dy, wx, wy);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushKey)(JNIEnv *env, jobject thiz, jlong handle,
                                                jint hidUsage, jboolean down)
{
  jni_session_ctx_t *ctx = NULL;
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if ((hidUsage < 1) || (hidUsage > 65535))
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_push_key(ctx->sess, (uint16_t)hidUsage, (JNI_TRUE == down));
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushTouch)(JNIEnv *env, jobject thiz, jlong handle,
                                                  jint contactId, jint phase, jfloat nx, jfloat ny)
{
  jni_session_ctx_t *ctx = NULL;
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if ((contactId < 0) || ((uint32_t)contactId >= AF_DP_TOUCH_MAX_CONTACTS))
    return AF_MOB_ERR_ARG;
  if ((phase < (jint)AF_TOUCH_DOWN) || (phase > (jint)AF_TOUCH_CANCEL))
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_push_touch(ctx->sess, (uint8_t)contactId, (uint8_t)phase, nx, ny);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushPencil)(JNIEnv *env, jobject thiz, jlong handle,
                                                   jint phase, jfloat nx, jfloat ny,
                                                   jfloat pressure, jfloat tiltX, jfloat tiltY)
{
  jni_session_ctx_t *ctx = NULL;
  int rc = AF_MOB_ERR_STATE;
  (void)env;
  (void)thiz;
  if ((phase < (jint)AF_PENCIL_HOVER) || (phase > (jint)AF_PENCIL_CANCEL))
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  rc = af_mob_push_pencil(ctx->sess, (uint8_t)phase, nx, ny, pressure, tiltX, tiltY);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushText)(JNIEnv *env, jobject thiz, jlong handle,
                                                 jstring utf8)
{
  jni_session_ctx_t *ctx = NULL;
  const char *s = NULL;
  int rc = AF_MOB_ERR_ARG;
  (void)thiz;
  if (NULL == utf8)
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  s = (*env)->GetStringUTFChars(env, utf8, NULL);
  if (NULL == s)
  {
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_NOMEM;
  }
  rc = af_mob_push_text(ctx->sess, s, (uint32_t)strlen(s));
  (*env)->ReleaseStringUTFChars(env, utf8, s);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushClipboard)(JNIEnv *env, jobject thiz, jlong handle,
                                                      jstring utf8)
{
  jni_session_ctx_t *ctx = NULL;
  const char *s = NULL;
  int rc = AF_MOB_ERR_ARG;
  (void)thiz;
  if (NULL == utf8)
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  s = (*env)->GetStringUTFChars(env, utf8, NULL);
  if (NULL == s)
  {
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_NOMEM;
  }
  rc = af_mob_push_clipboard(ctx->sess, s, (uint32_t)strlen(s));
  (*env)->ReleaseStringUTFChars(env, utf8, s);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT void JNICALL AF_JNI_FN(nativeReqIdr)(JNIEnv *env, jobject thiz, jlong handle)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  (void)env;
  (void)thiz;
  if (NULL != ctx)
  {
    af_mob_req_idr(ctx->sess);
    ctx_jni_unlock(ctx);
  }
}

JNIEXPORT void JNICALL AF_JNI_FN(nativeReleaseAll)(JNIEnv *env, jobject thiz, jlong handle)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  (void)env;
  (void)thiz;
  if (NULL != ctx)
  {
    af_mob_release_all(ctx->sess);
    ctx_jni_unlock(ctx);
  }
}

JNIEXPORT void JNICALL AF_JNI_FN(nativeSetInputMode)(JNIEnv *env, jobject thiz, jlong handle,
                                                     jint mode)
{
  jni_session_ctx_t *ctx = NULL;
  (void)env;
  (void)thiz;
  if ((mode < (jint)AF_MOB_IN_SHARED_YIELD) || (mode > (jint)AF_MOB_IN_VIEW_ONLY))
    return;
  ctx = ctx_jni_rdlock(handle);
  if (NULL != ctx)
  {
    af_mob_set_input_mode(ctx->sess, (af_mob_input_mode_et)mode);
    ctx_jni_unlock(ctx);
  }
}

JNIEXPORT void JNICALL AF_JNI_FN(nativeSetAudio)(JNIEnv *env, jobject thiz, jlong handle,
                                                 jboolean down, jboolean up)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  (void)env;
  (void)thiz;
  if (NULL != ctx)
  {
    af_mob_set_audio(ctx->sess, (JNI_TRUE == down), (JNI_TRUE == up));
    ctx_jni_unlock(ctx);
  }
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativeFeedRelayDatagram)(JNIEnv *env, jobject thiz, jlong handle,
                                                          jint ch, jbyteArray datagram)
{
  jni_session_ctx_t *ctx = NULL;
  jsize len = 0;
  jbyte *ptr = NULL;
  int rc = AF_MOB_ERR_ARG;
  (void)thiz;
  if ((NULL == datagram) || (ch < (jint)AF_MOB_RELAY_CH_VIDEO) ||
      (ch > (jint)AF_MOB_RELAY_CH_AUDIO))
    return AF_MOB_ERR_ARG;
  len = (*env)->GetArrayLength(env, datagram);
  if ((len <= 0) || (len > 65535))
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  ptr = (*env)->GetByteArrayElements(env, datagram, NULL);
  if (NULL == ptr)
  {
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_NOMEM;
  }
  rc = af_mob_feed_relay_datagram(ctx->sess, (uint8_t)ch, (const uint8_t *)ptr, (uint16_t)len);
  (*env)->ReleaseByteArrayElements(env, datagram, ptr, JNI_ABORT);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

JNIEXPORT jlongArray JNICALL AF_JNI_FN(nativeGetMetrics)(JNIEnv *env, jobject thiz, jlong handle)
{
  jni_session_ctx_t *ctx = ctx_jni_rdlock(handle);
  af_mob_metrics_st m;
  jlong vals[9];
  jlongArray arr = NULL;

  (void)thiz;
  if (NULL == ctx)
    return NULL;
  memset(&m, 0, sizeof(m));
  af_mob_get_metrics(ctx->sess, &m);
  ctx_jni_unlock(ctx);

  vals[0] = (jlong)m.fps;
  vals[1] = (jlong)m.rtt_ms;
  vals[2] = (jlong)m.loss_permille;
  vals[3] = (jlong)m.vid_rx_pkts;
  vals[4] = (jlong)m.vid_fec_recovered;
  vals[5] = (jlong)m.vid_frames_ok;
  vals[6] = (jlong)m.vid_frames_lost;
  vals[7] = (jlong)m.aead_errors;
  vals[8] = (jlong)m.in_tx_pkts;
  arr = (*env)->NewLongArray(env, 9);
  if (NULL != arr)
  {
    (*env)->SetLongArrayRegion(env, arr, 0, 9, vals);
  }
  return arr;
}

JNIEXPORT jint JNICALL AF_JNI_FN(nativePushMicOpus)(JNIEnv *env, jobject thiz, jlong handle,
                                                    jbyteArray opus, jint samples)
{
  jni_session_ctx_t *ctx = NULL;
  jsize len = 0;
  jbyte *ptr = NULL;
  int rc = AF_MOB_ERR_ARG;

  (void)thiz;
  if ((NULL == opus) || (samples <= 0) || (samples > 65535))
    return AF_MOB_ERR_ARG;
  len = (*env)->GetArrayLength(env, opus);
  if ((len <= 0) || (len > 4096))
    return AF_MOB_ERR_ARG;
  ctx = ctx_jni_rdlock(handle);
  if (NULL == ctx)
    return AF_MOB_ERR_STATE;
  ptr = (*env)->GetByteArrayElements(env, opus, NULL);
  if (NULL == ptr)
  {
    ctx_jni_unlock(ctx);
    return AF_MOB_ERR_NOMEM;
  }
  rc = af_mob_push_mic_opus(ctx->sess, (const uint8_t *)ptr, (uint32_t)len, (uint16_t)samples);
  (*env)->ReleaseByteArrayElements(env, opus, ptr, JNI_ABORT);
  ctx_jni_unlock(ctx);
  return (jint)rc;
}

/* ---- Shared C11 Gesture Engine JNI Bridge (AfarNativeGestureEngine) ---- */

#define AF_GEST_FN(name) Java_io_botflow_mobile_shell_bridges_AfarNativeGestureEngine_##name

typedef struct jni_gesture_ctx
{
  pthread_mutex_t mu;
  JNIEnv *active_env;
  jobject listener;
  jmethodID mid_mouse_abs;
  jmethodID mid_mouse_btn;
  jmethodID mid_mouse_rel_wheel;
  jmethodID mid_touch;
  jmethodID mid_key_chord;
  jmethodID mid_hold_ring;
  jmethodID mid_haptic;
  af_mob_gesture_t engine;
} jni_gesture_ctx_t;

static void gcb_mouse_abs(void *user, float nx, float ny)
{
  jni_gesture_ctx_t *ctx = (jni_gesture_ctx_t *)user;
  if ((NULL == ctx) || (NULL == ctx->active_env))
    return;
  (*ctx->active_env)->CallVoidMethod(ctx->active_env, ctx->listener, ctx->mid_mouse_abs,
                                     (jfloat)nx, (jfloat)ny);
  jni_clear_exception(ctx->active_env, "onGestureMouseAbs");
}

static void gcb_mouse_btn(void *user, uint8_t btn, bool down, float nx, float ny)
{
  jni_gesture_ctx_t *ctx = (jni_gesture_ctx_t *)user;
  if ((NULL == ctx) || (NULL == ctx->active_env))
    return;
  (*ctx->active_env)->CallVoidMethod(ctx->active_env, ctx->listener, ctx->mid_mouse_btn,
                                     (jint)btn, (jboolean)(down ? JNI_TRUE : JNI_FALSE),
                                     (jfloat)nx, (jfloat)ny);
  jni_clear_exception(ctx->active_env, "onGestureMouseBtn");
}

static void gcb_mouse_rel_wheel(void *user, int32_t dx, int32_t dy, int32_t wx, int32_t wy)
{
  jni_gesture_ctx_t *ctx = (jni_gesture_ctx_t *)user;
  if ((NULL == ctx) || (NULL == ctx->active_env))
    return;
  (*ctx->active_env)->CallVoidMethod(ctx->active_env, ctx->listener, ctx->mid_mouse_rel_wheel,
                                     (jint)dx, (jint)dy, (jint)wx, (jint)wy);
  jni_clear_exception(ctx->active_env, "onGestureMouseRelWheel");
}

static void gcb_touch(void *user, uint8_t contact_id, uint8_t phase, float nx, float ny)
{
  jni_gesture_ctx_t *ctx = (jni_gesture_ctx_t *)user;
  if ((NULL == ctx) || (NULL == ctx->active_env))
    return;
  (*ctx->active_env)->CallVoidMethod(ctx->active_env, ctx->listener, ctx->mid_touch,
                                     (jint)contact_id, (jint)phase, (jfloat)nx, (jfloat)ny);
  jni_clear_exception(ctx->active_env, "onGestureTouch");
}

static void gcb_key_chord(void *user, const uint16_t *hid_usages, uint32_t count)
{
  jni_gesture_ctx_t *ctx = (jni_gesture_ctx_t *)user;
  jint tmp[8];
  jintArray arr = NULL;
  uint32_t n = (count > 8u) ? 8u : count;
  if ((NULL == ctx) || (NULL == ctx->active_env) || (NULL == hid_usages) || (0u == n))
    return;
  for (uint32_t i = 0u; i < n; i++)
    tmp[i] = (jint)hid_usages[i];
  arr = (*ctx->active_env)->NewIntArray(ctx->active_env, (jsize)n);
  if (NULL != arr)
  {
    (*ctx->active_env)->SetIntArrayRegion(ctx->active_env, arr, 0, (jsize)n, tmp);
    (*ctx->active_env)->CallVoidMethod(ctx->active_env, ctx->listener, ctx->mid_key_chord, arr);
    jni_clear_exception(ctx->active_env, "onGestureKeyChord");
    (*ctx->active_env)->DeleteLocalRef(ctx->active_env, arr);
  }
}

static void gcb_hold_ring(void *user, af_mob_hold_ring_phase_t phase, float x_pt, float y_pt,
                          float progress)
{
  jni_gesture_ctx_t *ctx = (jni_gesture_ctx_t *)user;
  if ((NULL == ctx) || (NULL == ctx->active_env))
    return;
  (*ctx->active_env)->CallVoidMethod(ctx->active_env, ctx->listener, ctx->mid_hold_ring,
                                     (jint)phase, (jfloat)x_pt, (jfloat)y_pt, (jfloat)progress);
  jni_clear_exception(ctx->active_env, "onGestureHoldRing");
}

static void gcb_haptic(void *user, af_mob_haptic_style_t style)
{
  jni_gesture_ctx_t *ctx = (jni_gesture_ctx_t *)user;
  if ((NULL == ctx) || (NULL == ctx->active_env))
    return;
  (*ctx->active_env)->CallVoidMethod(ctx->active_env, ctx->listener, ctx->mid_haptic, (jint)style);
  jni_clear_exception(ctx->active_env, "onGestureHaptic");
}

static jni_gesture_ctx_t *gctx_from_handle(jlong handle)
{
  return (0 != handle) ? (jni_gesture_ctx_t *)(uintptr_t)handle : NULL;
}

JNIEXPORT jlong JNICALL AF_GEST_FN(nativeGestureCreate)(JNIEnv *env, jobject thiz,
                                                        jobject listener, jint mode,
                                                        jboolean isMacHost, jfloat vwPt,
                                                        jfloat vhPt)
{
  jni_gesture_ctx_t *ctx = NULL;
  jclass cls = NULL;
  af_mob_gesture_config_t cfg;
  af_mob_gesture_callbacks_t cbs;

  (void)thiz;
  if (NULL == listener)
    return 0;
  ctx = (jni_gesture_ctx_t *)calloc(1u, sizeof(*ctx));
  if (NULL == ctx)
    return 0;
  if (0 != pthread_mutex_init(&ctx->mu, NULL))
  {
    free(ctx);
    return 0;
  }
  cls = (*env)->GetObjectClass(env, listener);
  if (NULL == cls)
  {
    pthread_mutex_destroy(&ctx->mu);
    free(ctx);
    return 0;
  }
  ctx->mid_mouse_abs = (*env)->GetMethodID(env, cls, "onGestureMouseAbs", "(FF)V");
  ctx->mid_mouse_btn = (*env)->GetMethodID(env, cls, "onGestureMouseBtn", "(IZFF)V");
  ctx->mid_mouse_rel_wheel = (*env)->GetMethodID(env, cls, "onGestureMouseRelWheel", "(IIII)V");
  ctx->mid_touch = (*env)->GetMethodID(env, cls, "onGestureTouch", "(IIFF)V");
  ctx->mid_key_chord = (*env)->GetMethodID(env, cls, "onGestureKeyChord", "([I)V");
  ctx->mid_hold_ring = (*env)->GetMethodID(env, cls, "onGestureHoldRing", "(IFFF)V");
  ctx->mid_haptic = (*env)->GetMethodID(env, cls, "onGestureHaptic", "(I)V");
  (*env)->DeleteLocalRef(env, cls);

  if ((NULL == ctx->mid_mouse_abs) || (NULL == ctx->mid_mouse_btn) ||
      (NULL == ctx->mid_mouse_rel_wheel) || (NULL == ctx->mid_touch) ||
      (NULL == ctx->mid_key_chord) || (NULL == ctx->mid_hold_ring) || (NULL == ctx->mid_haptic))
  {
    jni_clear_exception(env, "nativeGestureCreate.GetMethodID");
    pthread_mutex_destroy(&ctx->mu);
    free(ctx);
    return 0;
  }
  ctx->listener = (*env)->NewGlobalRef(env, listener);
  if (NULL == ctx->listener)
  {
    pthread_mutex_destroy(&ctx->mu);
    free(ctx);
    return 0;
  }

  memset(&cfg, 0, sizeof(cfg));
  cfg.mode = (mode >= (jint)AF_MOB_GESTURE_DIRECT_MOUSE && mode <= (jint)AF_MOB_GESTURE_TRACKPAD)
                 ? (af_mob_gesture_mode_t)mode
                 : AF_MOB_GESTURE_DIRECT_MOUSE;
  cfg.is_mac_host = (JNI_TRUE == isMacHost);
  cfg.viewport_w_pt = vwPt;
  cfg.viewport_h_pt = vhPt;

  memset(&cbs, 0, sizeof(cbs));
  cbs.user_data = ctx;
  cbs.on_mouse_abs = gcb_mouse_abs;
  cbs.on_mouse_btn = gcb_mouse_btn;
  cbs.on_mouse_rel_wheel = gcb_mouse_rel_wheel;
  cbs.on_touch = gcb_touch;
  cbs.on_key_chord = gcb_key_chord;
  cbs.on_hold_ring = gcb_hold_ring;
  cbs.on_haptic = gcb_haptic;

  af_mob_gesture_init(&ctx->engine, &cfg, &cbs);
  return (jlong)(uintptr_t)ctx;
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGestureDestroy)(JNIEnv *env, jobject thiz, jlong handle)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  (void)thiz;
  if (NULL == ctx)
    return;
  pthread_mutex_lock(&ctx->mu);
  ctx->active_env = env;
  af_mob_gesture_cancel_all(&ctx->engine, 0.0);
  ctx->active_env = NULL;
  if (NULL != ctx->listener)
  {
    (*env)->DeleteGlobalRef(env, ctx->listener);
    ctx->listener = NULL;
  }
  pthread_mutex_unlock(&ctx->mu);
  pthread_mutex_destroy(&ctx->mu);
  free(ctx);
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGestureSetMode)(JNIEnv *env, jobject thiz, jlong handle,
                                                        jint mode, jdouble nowMs)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  (void)thiz;
  if (NULL == ctx)
    return;
  if ((mode < (jint)AF_MOB_GESTURE_DIRECT_MOUSE) || (mode > (jint)AF_MOB_GESTURE_TRACKPAD))
    return;
  pthread_mutex_lock(&ctx->mu);
  ctx->active_env = env;
  af_mob_gesture_set_mode(&ctx->engine, (af_mob_gesture_mode_t)mode, nowMs);
  ctx->active_env = NULL;
  pthread_mutex_unlock(&ctx->mu);
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGestureSetHostOs)(JNIEnv *env, jobject thiz, jlong handle,
                                                          jboolean isMacHost)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  (void)env;
  (void)thiz;
  if (NULL == ctx)
    return;
  pthread_mutex_lock(&ctx->mu);
  af_mob_gesture_set_host_os(&ctx->engine, JNI_TRUE == isMacHost);
  pthread_mutex_unlock(&ctx->mu);
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGestureSetViewportPt)(JNIEnv *env, jobject thiz,
                                                              jlong handle, jfloat widthPt,
                                                              jfloat heightPt)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  (void)env;
  (void)thiz;
  if (NULL == ctx)
    return;
  pthread_mutex_lock(&ctx->mu);
  af_mob_gesture_set_viewport_pt(&ctx->engine, widthPt, heightPt);
  pthread_mutex_unlock(&ctx->mu);
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGesturePointerDown)(JNIEnv *env, jobject thiz,
                                                            jlong handle, jint pointerId,
                                                            jfloat xPt, jfloat yPt, jfloat nx,
                                                            jfloat ny, jdouble nowMs)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  (void)thiz;
  if (NULL == ctx)
    return;
  pthread_mutex_lock(&ctx->mu);
  ctx->active_env = env;
  af_mob_gesture_pointer_down(&ctx->engine, pointerId, xPt, yPt, nx, ny, nowMs);
  ctx->active_env = NULL;
  pthread_mutex_unlock(&ctx->mu);
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGestureMoveBatch)(JNIEnv *env, jobject thiz, jlong handle,
                                                          jintArray pointerIds, jfloatArray coords,
                                                          jint count, jdouble nowMs)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  af_mob_pointer_sample_t samples[AF_MOB_GESTURE_MAX_CONTACTS];
  jint pids[AF_MOB_GESTURE_MAX_CONTACTS];
  jfloat flts[AF_MOB_GESTURE_MAX_CONTACTS * 4u];
  uint32_t n = 0u;

  (void)thiz;
  if ((NULL == ctx) || (NULL == pointerIds) || (NULL == coords) || (count <= 0))
    return;
  n = ((uint32_t)count > AF_MOB_GESTURE_MAX_CONTACTS) ? AF_MOB_GESTURE_MAX_CONTACTS
                                                      : (uint32_t)count;
  if (((jsize)n > (*env)->GetArrayLength(env, pointerIds)) ||
      ((jsize)(n * 4u) > (*env)->GetArrayLength(env, coords)))
    return;
  (*env)->GetIntArrayRegion(env, pointerIds, 0, (jsize)n, pids);
  (*env)->GetFloatArrayRegion(env, coords, 0, (jsize)(n * 4u), flts);
  for (uint32_t i = 0u; i < n; i++)
  {
    samples[i].pointer_id = pids[i];
    samples[i].x_pt = flts[i * 4u + 0u];
    samples[i].y_pt = flts[i * 4u + 1u];
    samples[i].nx = flts[i * 4u + 2u];
    samples[i].ny = flts[i * 4u + 3u];
  }
  pthread_mutex_lock(&ctx->mu);
  ctx->active_env = env;
  af_mob_gesture_move_batch(&ctx->engine, samples, n, nowMs);
  ctx->active_env = NULL;
  pthread_mutex_unlock(&ctx->mu);
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGesturePointerUp)(JNIEnv *env, jobject thiz, jlong handle,
                                                          jint pointerId, jfloat xPt, jfloat yPt,
                                                          jfloat nx, jfloat ny, jdouble nowMs)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  (void)thiz;
  if (NULL == ctx)
    return;
  pthread_mutex_lock(&ctx->mu);
  ctx->active_env = env;
  af_mob_gesture_pointer_up(&ctx->engine, pointerId, xPt, yPt, nx, ny, nowMs);
  ctx->active_env = NULL;
  pthread_mutex_unlock(&ctx->mu);
}

JNIEXPORT void JNICALL AF_GEST_FN(nativeGestureCancelAll)(JNIEnv *env, jobject thiz, jlong handle,
                                                          jdouble nowMs)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  (void)thiz;
  if (NULL == ctx)
    return;
  pthread_mutex_lock(&ctx->mu);
  ctx->active_env = env;
  af_mob_gesture_cancel_all(&ctx->engine, nowMs);
  ctx->active_env = NULL;
  pthread_mutex_unlock(&ctx->mu);
}

JNIEXPORT jboolean JNICALL AF_GEST_FN(nativeGestureTick)(JNIEnv *env, jobject thiz, jlong handle,
                                                         jdouble nowMs)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  bool active = false;
  (void)thiz;
  if (NULL == ctx)
    return JNI_FALSE;
  pthread_mutex_lock(&ctx->mu);
  ctx->active_env = env;
  active = af_mob_gesture_tick(&ctx->engine, nowMs);
  ctx->active_env = NULL;
  pthread_mutex_unlock(&ctx->mu);
  return active ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL AF_GEST_FN(nativeGestureNeedsTick)(JNIEnv *env, jobject thiz,
                                                              jlong handle)
{
  jni_gesture_ctx_t *ctx = gctx_from_handle(handle);
  bool needs = false;
  (void)env;
  (void)thiz;
  if (NULL == ctx)
    return JNI_FALSE;
  pthread_mutex_lock(&ctx->mu);
  needs = af_mob_gesture_needs_tick(&ctx->engine);
  pthread_mutex_unlock(&ctx->mu);
  return needs ? JNI_TRUE : JNI_FALSE;
}
