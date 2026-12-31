/**
 ******************************************************************************
 * @file    af_mob_session.c
 * @brief   Session lifecycle, tracked allocator, POSIX UDP utilities,
 *          suspend/resume, HVCC->Annex-B converter, and relay dispatch.
 ******************************************************************************
 */

#include "af_mob_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define AF_MOB_VID_SLOT_CAP AF_DP_VID_PAYLOAD_MAX

/* ---- Tracked Allocator (0B Leak Verification) ---- */

typedef struct af_mob_alloc_hdr
{
  size_t size;
  size_t magic;
} af_mob_alloc_hdr_st;

#define AF_MOB_ALLOC_MAGIC ((size_t)0x41464D4Fu)

static _Atomic uint64_t g_alloc_cnt = 0u;
static _Atomic uint64_t g_free_cnt = 0u;
static _Atomic uint64_t g_live_bytes = 0u;
static _Atomic uint64_t g_peak_bytes = 0u;

void *af_mob__calloc(size_t nmemb, size_t size)
{
  size_t total = 0u;
  af_mob_alloc_hdr_st *hdr = NULL;
  uint64_t cur = 0u;
  uint64_t peak = 0u;

  if ((0u == nmemb) || (0u == size))
    return NULL;
  if (nmemb > ((SIZE_MAX - sizeof(*hdr)) / size))
    return NULL;
  total = nmemb * size;
  hdr = (af_mob_alloc_hdr_st *)calloc(1u, sizeof(*hdr) + total);
  if (NULL == hdr)
    return NULL;
  hdr->size = total;
  hdr->magic = AF_MOB_ALLOC_MAGIC;
  atomic_fetch_add(&g_alloc_cnt, 1u);
  cur = atomic_fetch_add(&g_live_bytes, (uint64_t)total) + (uint64_t)total;
  peak = atomic_load(&g_peak_bytes);
  while ((cur > peak) && !atomic_compare_exchange_weak(&g_peak_bytes, &peak, cur))
  {
  }
  return (void *)(hdr + 1);
}

void af_mob__free(void *ptr)
{
  af_mob_alloc_hdr_st *hdr = NULL;
  if (NULL == ptr)
    return;
  hdr = ((af_mob_alloc_hdr_st *)ptr) - 1;
  if (AF_MOB_ALLOC_MAGIC == hdr->magic)
  {
    uint64_t sz = (uint64_t)hdr->size;
    hdr->magic = 0u;
    atomic_fetch_add(&g_free_cnt, 1u);
    atomic_fetch_sub(&g_live_bytes, sz);
    free(hdr);
  }
}

void af_mob_get_alloc_stats(af_mob_alloc_stats_st *out)
{
  if (NULL == out)
    return;
  out->alloc_count = atomic_load(&g_alloc_cnt);
  out->free_count = atomic_load(&g_free_cnt);
  out->live_bytes = atomic_load(&g_live_bytes);
  out->peak_bytes = atomic_load(&g_peak_bytes);
}

void af_mob_reset_alloc_stats(void)
{
  atomic_store(&g_alloc_cnt, 0u);
  atomic_store(&g_free_cnt, 0u);
  atomic_store(&g_live_bytes, 0u);
  atomic_store(&g_peak_bytes, 0u);
}

/* ---- Time & Socket Helpers ---- */

uint64_t af_mob__now_us(void)
{
  struct timespec ts;
  if (0 != clock_gettime(CLOCK_MONOTONIC, &ts))
    return 0u;
  return ((uint64_t)ts.tv_sec * 1000000ull) + ((uint64_t)ts.tv_nsec / 1000ull);
}

uint64_t af_mob__now_ms(void)
{
  return af_mob__now_us() / 1000ull;
}

bool af_mob__const_eq(const uint8_t *a, const uint8_t *b, size_t len)
{
  uint8_t diff = 0u;
  size_t i = 0u;
  if ((NULL == a) || (NULL == b))
    return false;
  for (i = 0u; i < len; i++)
    diff |= (uint8_t)(a[i] ^ b[i]);
  return (0u == diff);
}

bool af_mob__resolve_addr(const char *host, uint16_t port, struct sockaddr_storage *out,
                          socklen_t *out_len)
{
  char clean[64];
  size_t len = 0u;
  struct sockaddr_in *s4 = NULL;
  struct sockaddr_in6 *s6 = NULL;

  if ((NULL == host) || ('\0' == host[0]) || (0u == port) || (NULL == out) || (NULL == out_len))
    return false;

  len = strlen(host);
  if ((len >= 2u) && ('[' == host[0]) && (']' == host[len - 1u]))
  {
    host++;
    len -= 2u;
  }
  if ((0u == len) || (len >= sizeof(clean)))
    return false;
  memcpy(clean, host, len);
  clean[len] = '\0';

  memset(out, 0, sizeof(*out));
  s4 = (struct sockaddr_in *)out;
  if (1 == inet_pton(AF_INET, clean, &s4->sin_addr))
  {
    s4->sin_family = AF_INET;
    s4->sin_port = htons(port);
    *out_len = (socklen_t)sizeof(*s4);
    return true;
  }
  s6 = (struct sockaddr_in6 *)out;
  if (1 == inet_pton(AF_INET6, clean, &s6->sin6_addr))
  {
    s6->sin6_family = AF_INET6;
    s6->sin6_port = htons(port);
    *out_len = (socklen_t)sizeof(*s6);
    return true;
  }
  return false;
}

int af_mob__open_udp_sock(int family, int rcvbuf_primary, int rcvbuf_fallback)
{
  int fd = socket(family, SOCK_DGRAM, 0);
  int flags = 0;

  if (fd < 0)
    return -1;
  flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#ifdef FD_CLOEXEC
  {
    int fdf = fcntl(fd, F_GETFD, 0);
    if (fdf >= 0)
      (void)fcntl(fd, F_SETFD, fdf | FD_CLOEXEC);
  }
#endif
  if (rcvbuf_primary > 0)
  {
    int sz = rcvbuf_primary;
    if ((0 != setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, (socklen_t)sizeof(sz))) &&
        (rcvbuf_fallback > 0))
    {
      sz = rcvbuf_fallback;
      (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, (socklen_t)sizeof(sz));
    }
  }
  return fd;
}

void af_mob__close_fd(int *pfd)
{
  if ((NULL != pfd) && (*pfd >= 0))
  {
    (void)close(*pfd);
    *pfd = -1;
  }
}

void af_mob__send_udp_locked(const af_mob_session_t *sess, int fd,
                             const struct sockaddr_storage *peer, socklen_t peer_len,
                             const uint8_t *wire, size_t len)
{
  if ((NULL == sess) || (NULL == wire) || (0u == len))
    return;
  if ((fd >= 0) && (NULL != peer) && (peer_len > 0u) && sess->has_peer_addr)
    (void)sendto(fd, wire, len, 0, (const struct sockaddr *)peer, peer_len);
}

void af_mob__emit_relay_tx(const af_mob_session_t *sess, uint8_t relay_ch, uint8_t relay_flags,
                           const uint8_t *wire, size_t len)
{
  if ((NULL == sess) || (NULL == wire) || (0u == len))
    return;
  if (sess->hybrid_relay && (NULL != sess->cbs.on_relay_tx) && (len <= UINT16_MAX))
    sess->cbs.on_relay_tx(sess->cbs.user_data, relay_ch, relay_flags, wire, (uint16_t)len);
}

void af_mob__set_state(af_mob_session_t *sess, af_mob_state_et next, int32_t err_code,
                       const char *reason)
{
  bool changed = false;
  if (NULL == sess)
    return;
  pthread_mutex_lock(&sess->state_mtx);
  if ((AF_MOB_ST_STREAMING == next) && (!sess->started || sess->stopping || sess->suspended))
  {
    pthread_mutex_unlock(&sess->state_mtx);
    return;
  }
  if (sess->state != next)
  {
    sess->state = next;
    changed = true;
  }
  pthread_mutex_unlock(&sess->state_mtx);
  if (changed && (NULL != sess->cbs.on_state))
    sess->cbs.on_state(sess->cbs.user_data, next, err_code, (NULL != reason) ? reason : "");
}

/* ---- HVCC (4-byte BE length-prefixed) -> Annex-B (00 00 00 01) ---- */

int af_mob_hvcc_to_annexb(const uint8_t *hvcc, uint32_t hvcc_len, uint8_t *out, uint32_t out_cap,
                          uint32_t *out_len)
{
  uint32_t off = 0u;
  uint32_t written = 0u;

  if ((NULL == hvcc) || (NULL == out) || (NULL == out_len) || (hvcc_len < 5u))
    return AF_MOB_ERR_ARG;

  *out_len = 0u;
  while (off < hvcc_len)
  {
    uint32_t nal_len = 0u;
    if ((hvcc_len - off) < 4u)
      return AF_MOB_ERR_FORMAT;
    nal_len = ((uint32_t)hvcc[off] << 24) | ((uint32_t)hvcc[off + 1u] << 16) |
              ((uint32_t)hvcc[off + 2u] << 8) | (uint32_t)hvcc[off + 3u];
    off += 4u;
    if ((0u == nal_len) || (nal_len > (hvcc_len - off)))
      return AF_MOB_ERR_FORMAT;
    if ((nal_len > (out_cap - written)) || ((out_cap - written - nal_len) < 4u))
      return AF_MOB_ERR_OVERFLOW;

    out[written++] = 0x00u;
    out[written++] = 0x00u;
    out[written++] = 0x00u;
    out[written++] = 0x01u;
    memcpy(out + written, hvcc + off, nal_len);
    written += nal_len;
    off += nal_len;
  }
  *out_len = written;
  return AF_MOB_OK;
}

/* ---- Session Lifecycle ---- */

af_mob_session_t *af_mob_session_create(const af_mob_callbacks_st *cbs)
{
  af_mob_session_t *sess = (af_mob_session_t *)af_mob__calloc(1u, sizeof(*sess));
  if (NULL == sess)
    return NULL;
  if (NULL != cbs)
    sess->cbs = *cbs;
  sess->vid_fd = -1;
  sess->in_fd = -1;
  sess->aud_fd = -1;
  sess->state = AF_MOB_ST_IDLE;
  pthread_mutex_init(&sess->lifecycle_mtx, NULL);
  pthread_mutex_init(&sess->state_mtx, NULL);
  pthread_mutex_init(&sess->vid_mtx, NULL);
  pthread_mutex_init(&sess->in_mtx, NULL);
  pthread_mutex_init(&sess->aud_mtx, NULL);
  return sess;
}

static bool pick_host_addr(const af_mob_ticket_st *ticket, char out_host[64])
{
  uint32_t i = 0u;
  uint32_t cnt = (ticket->host_addr_cnt > 8u) ? 8u : ticket->host_addr_cnt;
  struct sockaddr_storage ss;
  socklen_t sl = 0u;

  /* Prefer IPv4 first for deterministic LAN routing */
  for (i = 0u; i < cnt; i++)
  {
    if ((NULL != ticket->host_addrs[i]) &&
        af_mob__resolve_addr(ticket->host_addrs[i], 1u, &ss, &sl) && (AF_INET == ss.ss_family))
    {
      size_t n = strlen(ticket->host_addrs[i]);
      if (n < 64u)
      {
        memcpy(out_host, ticket->host_addrs[i], n + 1u);
        return true;
      }
    }
  }
  for (i = 0u; i < cnt; i++)
  {
    if ((NULL != ticket->host_addrs[i]) &&
        af_mob__resolve_addr(ticket->host_addrs[i], 1u, &ss, &sl))
    {
      size_t n = strlen(ticket->host_addrs[i]);
      if (n < 64u)
      {
        memcpy(out_host, ticket->host_addrs[i], n + 1u);
        return true;
      }
    }
  }
  return false;
}

static void bind_session_sockets(af_mob_session_t *sess)
{
  if (!sess->has_peer_addr)
    return;
  if ((sess->vid_port > 0u) &&
      af_mob__resolve_addr(sess->peer_host, sess->vid_port, &sess->vid_peer, &sess->vid_peer_len))
    sess->vid_fd =
        af_mob__open_udp_sock(sess->vid_peer.ss_family, 4 * 1024 * 1024, 2 * 1024 * 1024);
  if ((sess->in_port > 0u) &&
      af_mob__resolve_addr(sess->peer_host, sess->in_port, &sess->in_peer, &sess->in_peer_len))
    sess->in_fd = af_mob__open_udp_sock(sess->in_peer.ss_family, 256 * 1024, 64 * 1024);
  if ((sess->aud_port > 0u) &&
      af_mob__resolve_addr(sess->peer_host, sess->aud_port, &sess->aud_peer, &sess->aud_peer_len))
    sess->aud_fd = af_mob__open_udp_sock(sess->aud_peer.ss_family, 256 * 1024, 64 * 1024);
}

static bool is_caller_worker_thread(af_mob_session_t *sess)
{
  pthread_t self = pthread_self();
  bool match = false;
  pthread_mutex_lock(&sess->state_mtx);
  match = (sess->vid_thr_ok && (0 != pthread_equal(self, sess->vid_thr))) ||
          (sess->in_thr_ok && (0 != pthread_equal(self, sess->in_thr))) ||
          (sess->aud_thr_ok && (0 != pthread_equal(self, sess->aud_thr)));
  pthread_mutex_unlock(&sess->state_mtx);
  return match;
}

static int spawn_workers_locked(af_mob_session_t *sess)
{
  bool v_ok = false;
  bool i_ok = false;
  bool a_ok = false;

  atomic_store(&sess->worker_stop_req, false);
  pthread_mutex_lock(&sess->state_mtx);
  if (!sess->vid_thr_ok && (0 == pthread_create(&sess->vid_thr, NULL, af_mob__vid_thread, sess)))
    sess->vid_thr_ok = true;
  if (!sess->in_thr_ok && (0 == pthread_create(&sess->in_thr, NULL, af_mob__in_thread, sess)))
    sess->in_thr_ok = true;
  if (!sess->aud_thr_ok && (0 == pthread_create(&sess->aud_thr, NULL, af_mob__aud_thread, sess)))
    sess->aud_thr_ok = true;
  v_ok = sess->vid_thr_ok;
  i_ok = sess->in_thr_ok;
  a_ok = sess->aud_thr_ok;
  pthread_mutex_unlock(&sess->state_mtx);

  return (v_ok && i_ok && a_ok) ? AF_MOB_OK : AF_MOB_ERR_SYS;
}

static void join_workers_locked(af_mob_session_t *sess)
{
  pthread_t vt;
  pthread_t it;
  pthread_t at;
  bool jv = false;
  bool ji = false;
  bool ja = false;

  atomic_store(&sess->worker_stop_req, true);
  pthread_mutex_lock(&sess->state_mtx);
  jv = sess->vid_thr_ok;
  vt = sess->vid_thr;
  ji = sess->in_thr_ok;
  it = sess->in_thr;
  ja = sess->aud_thr_ok;
  at = sess->aud_thr;
  pthread_mutex_unlock(&sess->state_mtx);

  if (jv)
    (void)pthread_join(vt, NULL);
  if (ji)
    (void)pthread_join(it, NULL);
  if (ja)
    (void)pthread_join(at, NULL);

  pthread_mutex_lock(&sess->state_mtx);
  if (jv)
    sess->vid_thr_ok = false;
  if (ji)
    sess->in_thr_ok = false;
  if (ja)
    sess->aud_thr_ok = false;
  pthread_mutex_unlock(&sess->state_mtx);
}

static void init_channel_states_locked(af_mob_session_t *sess, const af_mob_ticket_st *ticket)
{
  af_dp_replay_init(&sess->vid_replay);
  af_dp_vid_rx_init(&sess->vid_rx, sess->vid_slot0, sess->vid_slot1, AF_MOB_VID_SLOT_CAP);
  sess->vid_tx_seq = 0u;
  sess->last_idr_req_ms = 0u;
  sess->first_frame_seen = false;
  sess->vid_ready = true;

  af_dp_replay_init(&sess->in_replay);
  af_dp_rx_dedup_init(&sess->in_rx_dedup);
  af_dp_txq_init(&sess->in_txq);
  sess->in_tx_seq = 0u;
  sess->cum_dx = 0u;
  sess->cum_dy = 0u;
  sess->cum_wx = 0u;
  sess->cum_wy = 0u;
  sess->abs_dirty = false;
  sess->delta_dirty = false;
  sess->sec_input_active = false;
  sess->last_ping_ms = 0u;
  sess->last_in_tx_ms = 0u;
  sess->in_ready = true;

  af_dp_replay_init(&sess->aud_replay);
  memset(sess->aud_jit, 0, sizeof(sess->aud_jit));
  sess->aud_seq_init = false;
  sess->aud_tx_seq = 0u;
  sess->aud_ctl_seq = 0u;
  sess->aud_mic_seq = 0u;
  sess->mic_head = 0u;
  sess->mic_count = 0u;
  sess->aud_ready = true;

  atomic_store(&sess->worker_stop_req, false);
  atomic_store(&sess->stopping_atomic, false);
  atomic_store(&sess->input_mode, (int)ticket->input_mode);
  atomic_store(&sess->audio_down, ticket->audio_down);
  atomic_store(&sess->audio_up, ticket->audio_up);
  atomic_store(&sess->req_idr_pending, false);
  atomic_store(&sess->release_all_pending, false);
  atomic_store(&sess->m_fps, 0u);
  atomic_store(&sess->m_rtt_ms, 0u);
  atomic_store(&sess->m_loss_permille, 0u);
  atomic_store(&sess->m_vid_rx_pkts, 0u);
  atomic_store(&sess->m_vid_fec_rec, 0u);
  atomic_store(&sess->m_vid_frames_ok, 0u);
  atomic_store(&sess->m_vid_frames_lost, 0u);
  atomic_store(&sess->m_aead_err, 0u);
  atomic_store(&sess->m_in_tx_pkts, 0u);
  atomic_store(&sess->m_fps_window_frames, 0u);
  sess->last_metrics_ms = af_mob__now_ms();
}

int af_mob_session_start(af_mob_session_t *sess, const af_mob_ticket_st *ticket)
{
  uint8_t master_copy[32];
  int rc = AF_MOB_OK;
  bool emit_conn = false;

  if ((NULL == sess) || (NULL == ticket))
    return AF_MOB_ERR_ARG;

  pthread_mutex_lock(&sess->lifecycle_mtx);
  pthread_mutex_lock(&sess->state_mtx);
  if (sess->started || sess->stopping)
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_ERR_STATE;
  }

  if (AF_DP_OK != af_dp_sid_from_hex(ticket->session_hex, sess->sid_be8))
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_ERR_ARG;
  }

  memcpy(master_copy, ticket->master_key, sizeof(master_copy));
  rc = af_mob_derive_session_keys(master_copy, sess->sid_be8, &sess->keys);
  af_mob_wipe(master_copy, sizeof(master_copy));
  if (AF_MOB_OK != rc)
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return rc;
  }

  sess->hybrid_relay = ticket->hybrid_relay;
  sess->width = ticket->init_width;
  sess->height = ticket->init_height;
  sess->vid_port = ticket->video_port;
  sess->in_port = ticket->input_port;
  sess->aud_port = ticket->audio_port;
  sess->has_peer_addr = pick_host_addr(ticket, sess->peer_host);
  if (!sess->has_peer_addr && !sess->hybrid_relay)
  {
    af_mob_wipe(&sess->keys, sizeof(sess->keys));
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_ERR_ARG;
  }

  sess->vid_slot0 = (uint8_t *)af_mob__calloc(1u, AF_MOB_VID_SLOT_CAP);
  sess->vid_slot1 = (uint8_t *)af_mob__calloc(1u, AF_MOB_VID_SLOT_CAP);
  if ((NULL == sess->vid_slot0) || (NULL == sess->vid_slot1))
  {
    af_mob__free(sess->vid_slot0);
    af_mob__free(sess->vid_slot1);
    sess->vid_slot0 = NULL;
    sess->vid_slot1 = NULL;
    af_mob_wipe(&sess->keys, sizeof(sess->keys));
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_ERR_NOMEM;
  }

  pthread_mutex_lock(&sess->vid_mtx);
  pthread_mutex_lock(&sess->in_mtx);
  pthread_mutex_lock(&sess->aud_mtx);
  init_channel_states_locked(sess, ticket);
  bind_session_sockets(sess);
  sess->suspended = false;
  sess->started = true;
  sess->stopping = false;
  if (AF_MOB_ST_CONNECTING != sess->state)
  {
    sess->state = AF_MOB_ST_CONNECTING;
    emit_conn = true;
  }
  pthread_mutex_unlock(&sess->aud_mtx);
  pthread_mutex_unlock(&sess->in_mtx);
  pthread_mutex_unlock(&sess->vid_mtx);
  pthread_mutex_unlock(&sess->state_mtx);

  rc = spawn_workers_locked(sess);
  pthread_mutex_unlock(&sess->lifecycle_mtx);

  if (AF_MOB_OK != rc)
  {
    af_mob_session_stop(sess, "thread_create_failed");
    return AF_MOB_ERR_SYS;
  }
  if (emit_conn && (NULL != sess->cbs.on_state))
    sess->cbs.on_state(sess->cbs.user_data, AF_MOB_ST_CONNECTING, 0, "start");
  return AF_MOB_OK;
}

void af_mob_session_stop(af_mob_session_t *sess, const char *reason)
{
  bool emit_closed = false;

  if (NULL == sess)
    return;
  if (is_caller_worker_thread(sess))
  {
    atomic_store(&sess->worker_stop_req, true);
    return;
  }

  pthread_mutex_lock(&sess->lifecycle_mtx);
  pthread_mutex_lock(&sess->state_mtx);
  if (!sess->started || sess->stopping)
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return;
  }
  sess->stopping = true;
  atomic_store(&sess->stopping_atomic, true);
  pthread_mutex_unlock(&sess->state_mtx);

  af_mob__in_send_release_all_burst(sess);
  af_mob__vid_send_ctl(sess, AF_DP_VID_CTL_BYE, atomic_load(&sess->m_loss_permille));
  af_mob__vid_send_ctl(sess, AF_DP_VID_CTL_BYE, atomic_load(&sess->m_loss_permille));
  af_mob__aud_send_ctl(sess, AF_AUD_CTL_BYE);

  join_workers_locked(sess);

  pthread_mutex_lock(&sess->state_mtx);
  pthread_mutex_lock(&sess->vid_mtx);
  pthread_mutex_lock(&sess->in_mtx);
  pthread_mutex_lock(&sess->aud_mtx);

  sess->vid_ready = false;
  sess->in_ready = false;
  sess->aud_ready = false;
  af_mob__close_fd(&sess->vid_fd);
  af_mob__close_fd(&sess->in_fd);
  af_mob__close_fd(&sess->aud_fd);

  af_dp_vid_rx_reset(&sess->vid_rx);
  sess->vid_rx.slots[0].data_buf = NULL;
  sess->vid_rx.slots[0].data_cap = 0u;
  sess->vid_rx.slots[1].data_buf = NULL;
  sess->vid_rx.slots[1].data_cap = 0u;
  af_mob__free(sess->vid_slot0);
  af_mob__free(sess->vid_slot1);
  sess->vid_slot0 = NULL;
  sess->vid_slot1 = NULL;

  af_mob_wipe(&sess->keys, sizeof(sess->keys));
  af_mob_wipe(sess->sid_be8, sizeof(sess->sid_be8));
  sess->started = false;
  sess->suspended = false;
  sess->stopping = false;
  if (AF_MOB_ST_CLOSED != sess->state)
  {
    sess->state = AF_MOB_ST_CLOSED;
    emit_closed = true;
  }

  pthread_mutex_unlock(&sess->aud_mtx);
  pthread_mutex_unlock(&sess->in_mtx);
  pthread_mutex_unlock(&sess->vid_mtx);
  pthread_mutex_unlock(&sess->state_mtx);
  pthread_mutex_unlock(&sess->lifecycle_mtx);

  if (emit_closed && (NULL != sess->cbs.on_state))
    sess->cbs.on_state(sess->cbs.user_data, AF_MOB_ST_CLOSED, 0,
                       (NULL != reason) ? reason : "stop");
}

void af_mob_session_destroy(af_mob_session_t *sess)
{
  if (NULL == sess)
    return;
  af_mob_session_stop(sess, "destroy");
  pthread_mutex_destroy(&sess->aud_mtx);
  pthread_mutex_destroy(&sess->in_mtx);
  pthread_mutex_destroy(&sess->vid_mtx);
  pthread_mutex_destroy(&sess->state_mtx);
  pthread_mutex_destroy(&sess->lifecycle_mtx);
  af_mob_wipe(sess, sizeof(*sess));
  af_mob__free(sess);
}

int af_mob_session_suspend(af_mob_session_t *sess)
{
  bool emit_reconn = false;

  if (NULL == sess)
    return AF_MOB_ERR_ARG;
  if (is_caller_worker_thread(sess))
    return AF_MOB_ERR_STATE;

  pthread_mutex_lock(&sess->lifecycle_mtx);
  pthread_mutex_lock(&sess->state_mtx);
  if (!sess->started || sess->stopping)
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_ERR_STATE;
  }
  if (sess->suspended)
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_OK;
  }
  sess->suspended = true;
  pthread_mutex_unlock(&sess->state_mtx);

  af_mob__in_send_release_all_burst(sess);
  join_workers_locked(sess);

  pthread_mutex_lock(&sess->state_mtx);
  pthread_mutex_lock(&sess->vid_mtx);
  pthread_mutex_lock(&sess->in_mtx);
  pthread_mutex_lock(&sess->aud_mtx);
  af_mob__close_fd(&sess->vid_fd);
  af_mob__close_fd(&sess->in_fd);
  af_mob__close_fd(&sess->aud_fd);
  if (AF_MOB_ST_RECONNECTING != sess->state)
  {
    sess->state = AF_MOB_ST_RECONNECTING;
    emit_reconn = true;
  }
  pthread_mutex_unlock(&sess->aud_mtx);
  pthread_mutex_unlock(&sess->in_mtx);
  pthread_mutex_unlock(&sess->vid_mtx);
  pthread_mutex_unlock(&sess->state_mtx);
  pthread_mutex_unlock(&sess->lifecycle_mtx);

  if (emit_reconn && (NULL != sess->cbs.on_state))
    sess->cbs.on_state(sess->cbs.user_data, AF_MOB_ST_RECONNECTING, 0, "suspend");
  return AF_MOB_OK;
}

int af_mob_session_resume(af_mob_session_t *sess)
{
  int rc = AF_MOB_OK;
  bool emit_conn = false;

  if (NULL == sess)
    return AF_MOB_ERR_ARG;
  if (is_caller_worker_thread(sess))
    return AF_MOB_ERR_STATE;

  pthread_mutex_lock(&sess->lifecycle_mtx);
  pthread_mutex_lock(&sess->state_mtx);
  if (!sess->started || sess->stopping)
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_ERR_STATE;
  }
  if (!sess->suspended)
  {
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_OK;
  }
  pthread_mutex_lock(&sess->vid_mtx);
  pthread_mutex_lock(&sess->in_mtx);
  pthread_mutex_lock(&sess->aud_mtx);
  bind_session_sockets(sess);
  af_dp_vid_rx_reset(&sess->vid_rx);
  sess->last_metrics_ms = af_mob__now_ms();
  sess->suspended = false;
  if (AF_MOB_ST_CONNECTING != sess->state)
  {
    sess->state = AF_MOB_ST_CONNECTING;
    emit_conn = true;
  }
  pthread_mutex_unlock(&sess->aud_mtx);
  pthread_mutex_unlock(&sess->in_mtx);
  pthread_mutex_unlock(&sess->vid_mtx);
  pthread_mutex_unlock(&sess->state_mtx);

  rc = spawn_workers_locked(sess);
  if (AF_MOB_OK != rc)
  {
    join_workers_locked(sess);
    pthread_mutex_lock(&sess->state_mtx);
    pthread_mutex_lock(&sess->vid_mtx);
    pthread_mutex_lock(&sess->in_mtx);
    pthread_mutex_lock(&sess->aud_mtx);
    af_mob__close_fd(&sess->vid_fd);
    af_mob__close_fd(&sess->in_fd);
    af_mob__close_fd(&sess->aud_fd);
    sess->suspended = true;
    pthread_mutex_unlock(&sess->aud_mtx);
    pthread_mutex_unlock(&sess->in_mtx);
    pthread_mutex_unlock(&sess->vid_mtx);
    pthread_mutex_unlock(&sess->state_mtx);
    pthread_mutex_unlock(&sess->lifecycle_mtx);
    return AF_MOB_ERR_SYS;
  }
  pthread_mutex_unlock(&sess->lifecycle_mtx);

  if (emit_conn && (NULL != sess->cbs.on_state))
    sess->cbs.on_state(sess->cbs.user_data, AF_MOB_ST_CONNECTING, 0, "resume");
  af_mob_req_idr(sess);
  return AF_MOB_OK;
}

int af_mob_feed_relay_datagram(af_mob_session_t *sess, uint8_t ch, const uint8_t *datagram,
                               uint32_t len)
{
  if ((NULL == sess) || (NULL == datagram) || (0u == len))
    return AF_MOB_ERR_ARG;
  if (AF_MOB_RELAY_CH_VIDEO == ch)
    return af_mob__vid_feed_wire(sess, datagram, (size_t)len);
  if (AF_MOB_RELAY_CH_INPUT == ch)
    return af_mob__in_feed_wire(sess, datagram, (size_t)len);
  if (AF_MOB_RELAY_CH_AUDIO == ch)
    return af_mob__aud_feed_wire(sess, datagram, (size_t)len);
  return AF_MOB_ERR_ARG;
}

void af_mob_get_metrics(const af_mob_session_t *sess, af_mob_metrics_st *out)
{
  if ((NULL == sess) || (NULL == out))
    return;
  out->fps = atomic_load(&sess->m_fps);
  out->rtt_ms = atomic_load(&sess->m_rtt_ms);
  out->loss_permille = atomic_load(&sess->m_loss_permille);
  out->vid_rx_pkts = atomic_load(&sess->m_vid_rx_pkts);
  out->vid_fec_recovered = atomic_load(&sess->m_vid_fec_rec);
  out->vid_frames_ok = atomic_load(&sess->m_vid_frames_ok);
  out->vid_frames_lost = atomic_load(&sess->m_vid_frames_lost);
  out->aead_errors = atomic_load(&sess->m_aead_err);
  out->in_tx_pkts = atomic_load(&sess->m_in_tx_pkts);
}
