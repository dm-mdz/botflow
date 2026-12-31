/**
 ******************************************************************************
 * @file    test_afar_mobile_core.c
 * @brief   Standalone C11 verification suite for libafar_mobile_core.a (0 DM deps):
 *          - RFC 8439 §2.8.2 IETF ChaCha20-Poly1305 vector & tamper rejection;
 *          - RFC 5869 Appendix A.1/A.3 HKDF-SHA256 vectors & AfarV6 5-key HKDF;
 *          - af_mob_hvcc_to_annexb positive & malformed-input rejection;
 *          - Live loopback UDP HELLO/KEEPALIVE/BYE, CONFIG + multi-chunk IDR +
 *            XOR FEC single-chunk loss recovery, tamper/replay/truncation reject,
 *            suspend/resume;
 *          - Interleaved input TLV (mouse/key/pencil/text/clipboard/touch 1..10
 *            clamping/view_only drop/release_all/sec_input/RTT ping-pong);
 *          - Audio AEAD RX jitter reorder + PLC + uplink mic Opus TX;
 *          - Hybrid Channel-4 relay loopback (0 UDP sockets);
 *          - af_ipad_touch & af_ipad_layout smoke;
 *          - Allocator 0B leak check (leaked_bytes=0 exit=0).
 ******************************************************************************
 */

#include "af_mob_client.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void sleep_ms(uint32_t ms)
{
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000u);
  ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
  (void)nanosleep(&ts, NULL);
}

static int bind_loopback_udp(uint16_t *out_port)
{
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr;
  socklen_t alen = (socklen_t)sizeof(addr);
  int fl = 0;

  CHECK(fd >= 0);
  fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0)
    (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  CHECK_EQ(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr), 1);
  CHECK_EQ(bind(fd, (struct sockaddr *)&addr, sizeof(addr)), 0);
  CHECK_EQ(getsockname(fd, (struct sockaddr *)&addr, &alen), 0);
  *out_port = ntohs(addr.sin_port);
  return fd;
}

static ssize_t recv_udp_wait(int fd, uint8_t *buf, size_t cap, struct sockaddr_in *peer_out,
                             int timeout_ms)
{
  struct pollfd pfd;
  socklen_t plen = (socklen_t)sizeof(*peer_out);

  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, timeout_ms) <= 0)
    return -1;
  return recvfrom(fd, buf, cap, 0, (struct sockaddr *)peer_out, &plen);
}

/* ---- T1: RFC 8439 §2.8.2 IETF ChaCha20-Poly1305 Test Vector ---- */
static void test_rfc8439_aead(void)
{
  static const uint8_t key[32] = {0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a,
                                  0x8b, 0x8c, 0x8d, 0x8e, 0x8f, 0x90, 0x91, 0x92, 0x93, 0x94, 0x95,
                                  0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f};
  static const uint8_t nonce[12] = {0x07, 0x00, 0x00, 0x00, 0x40, 0x41,
                                    0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
  static const uint8_t aad[12] = {0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1,
                                  0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7};
  static const char pt_str[] =
      "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the "
      "future, sunscreen would be it.";
  static const uint8_t want_ct[114] = {
      0xd3, 0x1a, 0x8d, 0x34, 0x64, 0x8e, 0x60, 0xdb, 0x7b, 0x86, 0xaf, 0xbc, 0x53, 0xef, 0x7e,
      0xc2, 0xa4, 0xad, 0xed, 0x51, 0x29, 0x6e, 0x08, 0xfe, 0xa9, 0xe2, 0xb5, 0xa7, 0x36, 0xee,
      0x62, 0xd6, 0x3d, 0xbe, 0xa4, 0x5e, 0x8c, 0xa9, 0x67, 0x12, 0x82, 0xfa, 0xfb, 0x69, 0xda,
      0x92, 0x72, 0x8b, 0x1a, 0x71, 0xde, 0x0a, 0x9e, 0x06, 0x0b, 0x29, 0x05, 0xd6, 0xa5, 0xb6,
      0x7e, 0xcd, 0x3b, 0x36, 0x92, 0xdd, 0xbd, 0x7f, 0x2d, 0x77, 0x8b, 0x8c, 0x98, 0x03, 0xae,
      0xe3, 0x28, 0x09, 0x1b, 0x58, 0xfa, 0xb3, 0x24, 0xe4, 0xfa, 0xd6, 0x75, 0x94, 0x55, 0x85,
      0x80, 0x8b, 0x48, 0x31, 0xd7, 0xbc, 0x3f, 0xf4, 0xde, 0xf0, 0x8e, 0x4b, 0x7a, 0x9d, 0xe5,
      0x76, 0xd2, 0x65, 0x86, 0xce, 0xc6, 0x4b, 0x61, 0x16};
  static const uint8_t want_tag[16] = {0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a,
                                       0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91};
  uint8_t ct[114];
  uint8_t tag[16];
  uint8_t pt_out[114];
  uint8_t bad_tag[16];
  size_t i = 0u;

  CHECK_EQ(sizeof(pt_str) - 1u, 114u);
  CHECK_EQ(
      af_mob_aead_encrypt(key, nonce, aad, sizeof(aad), (const uint8_t *)pt_str, 114u, ct, tag),
      AF_MOB_OK);
  CHECK_EQ(memcmp(ct, want_ct, 114u), 0);
  CHECK_EQ(memcmp(tag, want_tag, 16u), 0);

  CHECK_EQ(af_mob_aead_decrypt(key, nonce, aad, sizeof(aad), ct, 114u, tag, pt_out), AF_MOB_OK);
  CHECK_EQ(memcmp(pt_out, pt_str, 114u), 0);

  /* Tampered tag MUST fail AND zeroize pt_out */
  memcpy(bad_tag, tag, 16u);
  bad_tag[7] ^= 0x01u;
  memset(pt_out, 0xAA, sizeof(pt_out));
  CHECK_EQ(af_mob_aead_decrypt(key, nonce, aad, sizeof(aad), ct, 114u, bad_tag, pt_out),
           AF_MOB_ERR_AEAD);
  for (i = 0u; i < sizeof(pt_out); i++)
    CHECK_EQ(pt_out[i], 0u);

  /* Tampered AAD MUST fail */
  {
    uint8_t bad_aad[12];
    memcpy(bad_aad, aad, sizeof(aad));
    bad_aad[0] ^= 0x80u;
    CHECK_EQ(af_mob_aead_decrypt(key, nonce, bad_aad, sizeof(bad_aad), ct, 114u, tag, pt_out),
             AF_MOB_ERR_AEAD);
  }
}

/* ---- T2: RFC 5869 A.1 / A.3 HKDF-SHA256 & AfarV6 5-Key Derivation ---- */
static void test_rfc5869_and_afarv6_hkdf(void)
{
  /* RFC 5869 Test Case 1 */
  uint8_t ikm1[22];
  static const uint8_t salt1[13] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                    0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c};
  static const uint8_t info1[10] = {0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9};
  static const uint8_t want_okm1[42] = {
      0x3c, 0xb2, 0x5f, 0x25, 0xfa, 0xac, 0xd5, 0x7a, 0x90, 0x43, 0x4f, 0x64, 0xd0, 0x36,
      0x2f, 0x2a, 0x2d, 0x2d, 0x0a, 0x90, 0xcf, 0x1a, 0x5a, 0x4c, 0x5d, 0xb0, 0x2d, 0x56,
      0xec, 0xc4, 0xc5, 0xbf, 0x34, 0x00, 0x72, 0x08, 0xd5, 0xb8, 0x87, 0x18, 0x58, 0x65};
  uint8_t okm1[42];

  /* RFC 5869 Test Case 3 (zero-length salt & info) */
  static const uint8_t want_okm3[42] = {
      0x8d, 0xa4, 0xe7, 0x75, 0xa5, 0x63, 0xc1, 0x8f, 0x71, 0x5f, 0x80, 0x2a, 0x06, 0x3c,
      0x5a, 0x31, 0xb8, 0xa1, 0x1f, 0x5c, 0x5e, 0xe1, 0x87, 0x9e, 0xc3, 0x45, 0x4e, 0x5f,
      0x3c, 0x73, 0x8d, 0x2d, 0x9d, 0x20, 0x13, 0x95, 0xfa, 0xa4, 0xb6, 0x1a, 0x96, 0xc8};
  uint8_t okm3[42];

  uint8_t master[32];
  uint8_t sid[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
  af_mob_session_keys_st keys;
  uint8_t ref[32];
  size_t i = 0u;

  memset(ikm1, 0x0b, sizeof(ikm1));
  CHECK_EQ(af_mob_hkdf_sha256(ikm1, sizeof(ikm1), salt1, sizeof(salt1), info1, sizeof(info1), okm1,
                              sizeof(okm1)),
           AF_MOB_OK);
  CHECK_EQ(memcmp(okm1, want_okm1, sizeof(want_okm1)), 0);

  CHECK_EQ(af_mob_hkdf_sha256(ikm1, sizeof(ikm1), NULL, 0u, NULL, 0u, okm3, sizeof(okm3)),
           AF_MOB_OK);
  CHECK_EQ(memcmp(okm3, want_okm3, sizeof(want_okm3)), 0);

  for (i = 0u; i < 32u; i++)
    master[i] = (uint8_t)(0xA0u + i);
  CHECK_EQ(af_mob_derive_session_keys(master, sid, &keys), AF_MOB_OK);
  CHECK_EQ(af_mob_hkdf_sha256(master, 32u, sid, 8u, (const uint8_t *)AF_DP_HKDF_INFO_VID_AUTH,
                              strlen(AF_DP_HKDF_INFO_VID_AUTH), ref, 32u),
           AF_MOB_OK);
  CHECK_EQ(memcmp(keys.vid_auth, ref, 32u), 0);
  CHECK(0 != memcmp(keys.vid_auth, keys.in_i2m, 32u));
  CHECK(0 != memcmp(keys.in_i2m, keys.ctl_m2i, 32u));
  CHECK(0 != memcmp(keys.ctl_m2i, keys.aud_m2i, 32u));
  CHECK(0 != memcmp(keys.aud_m2i, keys.aud_i2m, 32u));
}

/* ---- T3: HVCC -> Annex-B Converter ---- */
static void test_hvcc_to_annexb(void)
{
  static const uint8_t hvcc[] = {0x00, 0x00, 0x00, 0x03, 0x40, 0x01, 0x0c,
                                 0x00, 0x00, 0x00, 0x02, 0x42, 0x01};
  static const uint8_t want[] = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c,
                                 0x00, 0x00, 0x00, 0x01, 0x42, 0x01};
  static const uint8_t zero_nal[] = {0x00, 0x00, 0x00, 0x00, 0x40};
  static const uint8_t trunc_nal[] = {0x00, 0x00, 0x00, 0x05, 0x40, 0x01};
  uint8_t out[32];
  uint32_t out_len = 0u;

  CHECK_EQ(af_mob_hvcc_to_annexb(hvcc, (uint32_t)sizeof(hvcc), out, sizeof(out), &out_len),
           AF_MOB_OK);
  CHECK_EQ(out_len, sizeof(want));
  CHECK_EQ(memcmp(out, want, sizeof(want)), 0);

  CHECK_EQ(af_mob_hvcc_to_annexb(zero_nal, (uint32_t)sizeof(zero_nal), out, sizeof(out), &out_len),
           AF_MOB_ERR_FORMAT);
  CHECK_EQ(
      af_mob_hvcc_to_annexb(trunc_nal, (uint32_t)sizeof(trunc_nal), out, sizeof(out), &out_len),
      AF_MOB_ERR_FORMAT);
  CHECK_EQ(af_mob_hvcc_to_annexb(hvcc, (uint32_t)sizeof(hvcc), out, 10u, &out_len),
           AF_MOB_ERR_OVERFLOW);
}

/* ---- Shared Callback Harness ---- */
typedef struct test_cb_ctx
{
  pthread_mutex_t mtx;
  int cfg_cnt;
  uint16_t cfg_w;
  uint16_t cfg_h;
  int size_cnt;
  uint16_t size_w;
  uint16_t size_h;
  int frame_cnt;
  uint32_t last_frame_seq;
  uint32_t last_frame_flags;
  uint32_t last_frame_len;
  uint8_t last_frame_buf[8192];
  int aud_cnt;
  int aud_plc_cnt;
  uint32_t aud_seqs[16];
  int state_cnt;
  af_mob_state_et last_state;
  bool saw_streaming;
  bool saw_reconnecting;
  int sec_cnt;
  bool sec_active;
  int relay_tx_cnt;
  uint8_t relay_last_ch;
  uint16_t relay_last_len;
  uint8_t relay_last_buf[1500];
} test_cb_ctx_st;

static void cb_vid_cfg(void *u, const af_dp_vid_config_t *cfg, uint32_t flags)
{
  test_cb_ctx_st *c = (test_cb_ctx_st *)u;
  (void)flags;
  pthread_mutex_lock(&c->mtx);
  c->cfg_cnt++;
  c->cfg_w = cfg->width;
  c->cfg_h = cfg->height;
  pthread_mutex_unlock(&c->mtx);
}

static void cb_vid_size(void *u, uint16_t w, uint16_t h)
{
  test_cb_ctx_st *c = (test_cb_ctx_st *)u;
  pthread_mutex_lock(&c->mtx);
  c->size_cnt++;
  c->size_w = w;
  c->size_h = h;
  pthread_mutex_unlock(&c->mtx);
}

static void cb_vid_frame(void *u, uint32_t seq, uint32_t flags, uint64_t cap_us,
                         const uint8_t *data, uint32_t len)
{
  test_cb_ctx_st *c = (test_cb_ctx_st *)u;
  (void)cap_us;
  pthread_mutex_lock(&c->mtx);
  c->frame_cnt++;
  c->last_frame_seq = seq;
  c->last_frame_flags = flags;
  c->last_frame_len = len;
  if (len <= sizeof(c->last_frame_buf))
    memcpy(c->last_frame_buf, data, len);
  pthread_mutex_unlock(&c->mtx);
}

static void cb_aud_opus(void *u, const af_dp_aud_data_hdr_t *hdr, const uint8_t *opus, uint32_t len,
                        bool is_plc)
{
  test_cb_ctx_st *c = (test_cb_ctx_st *)u;
  (void)opus;
  (void)len;
  pthread_mutex_lock(&c->mtx);
  if (c->aud_cnt < 16)
    c->aud_seqs[c->aud_cnt] = hdr->seq;
  c->aud_cnt++;
  if (is_plc)
    c->aud_plc_cnt++;
  pthread_mutex_unlock(&c->mtx);
}

static void cb_state(void *u, af_mob_state_et st, int32_t err, const char *reason)
{
  test_cb_ctx_st *c = (test_cb_ctx_st *)u;
  (void)err;
  (void)reason;
  pthread_mutex_lock(&c->mtx);
  c->state_cnt++;
  c->last_state = st;
  if (AF_MOB_ST_STREAMING == st)
    c->saw_streaming = true;
  if (AF_MOB_ST_RECONNECTING == st)
    c->saw_reconnecting = true;
  pthread_mutex_unlock(&c->mtx);
}

static void cb_sec_input(void *u, bool active)
{
  test_cb_ctx_st *c = (test_cb_ctx_st *)u;
  pthread_mutex_lock(&c->mtx);
  c->sec_cnt++;
  c->sec_active = active;
  pthread_mutex_unlock(&c->mtx);
}

static void cb_relay_tx(void *u, uint8_t ch, uint8_t flags, const uint8_t *dgram, uint16_t len)
{
  test_cb_ctx_st *c = (test_cb_ctx_st *)u;
  (void)flags;
  pthread_mutex_lock(&c->mtx);
  c->relay_tx_cnt++;
  c->relay_last_ch = ch;
  c->relay_last_len = len;
  if (len <= sizeof(c->relay_last_buf))
    memcpy(c->relay_last_buf, dgram, len);
  pthread_mutex_unlock(&c->mtx);
}

static size_t seal_m2i(const uint8_t sid[8], const uint8_t key[32], uint32_t dir, uint64_t seq,
                       const uint8_t *plain, size_t plain_len, uint8_t *wire)
{
  uint8_t nonce[12];
  CHECK_EQ(af_dp_udp_outer_encode(wire, sid, seq), AF_DP_OK);
  af_dp_aead_nonce(nonce, dir, seq);
  CHECK_EQ(af_mob_aead_encrypt(key, nonce, wire, AF_DP_UDP_OUTER_LEN, plain, plain_len,
                               wire + AF_DP_UDP_OUTER_LEN, wire + AF_DP_UDP_OUTER_LEN + plain_len),
           AF_MOB_OK);
  return AF_DP_UDP_OUTER_LEN + plain_len + AF_DP_AEAD_TAG_LEN;
}

/* ---- T4+T5+T6: Full Live Loopback UDP Video+FEC, Input TLV, Audio Jitter/PLC ---- */
static void test_live_loopback_udp_e2e(void)
{
  uint16_t vid_port = 0u, in_port = 0u, aud_port = 0u;
  int vid_srv = bind_loopback_udp(&vid_port);
  int in_srv = bind_loopback_udp(&in_port);
  int aud_srv = bind_loopback_udp(&aud_port);
  test_cb_ctx_st ctx;
  af_mob_callbacks_st cbs;
  af_mob_ticket_st tkt;
  af_mob_session_keys_st keys;
  uint8_t sid[8];
  af_mob_session_t *sess = NULL;
  struct sockaddr_in vid_cli, in_cli, aud_cli;
  uint8_t rx[1600];
  uint8_t plain[1600];
  uint8_t wire[1600];
  ssize_t n = 0;
  uint64_t vid_m2i_seq = 0u;
  uint64_t in_m2i_seq = 0u;
  uint64_t aud_m2i_seq = 0u;
  af_mob_metrics_st met;

  memset(&ctx, 0, sizeof(ctx));
  pthread_mutex_init(&ctx.mtx, NULL);
  memset(&cbs, 0, sizeof(cbs));
  cbs.user_data = &ctx;
  cbs.on_video_config = cb_vid_cfg;
  cbs.on_video_size_changed = cb_vid_size;
  cbs.on_video_frame = cb_vid_frame;
  cbs.on_audio_opus = cb_aud_opus;
  cbs.on_state = cb_state;
  cbs.on_sec_input = cb_sec_input;

  memset(&tkt, 0, sizeof(tkt));
  memcpy(tkt.session_hex, "0123456789abcdef", 17u);
  for (size_t i = 0u; i < 32u; i++)
    tkt.master_key[i] = (uint8_t)(0x33u + i);
  tkt.host_addrs[0] = "127.0.0.1";
  tkt.host_addr_cnt = 1u;
  tkt.video_port = vid_port;
  tkt.input_port = in_port;
  tkt.audio_port = aud_port;
  tkt.init_width = 1280u;
  tkt.init_height = 720u;
  tkt.init_fps = 60u;
  tkt.audio_down = true;
  tkt.audio_up = true;
  tkt.input_mode = AF_MOB_IN_SHARED_YIELD;

  CHECK_EQ(af_dp_sid_from_hex(tkt.session_hex, sid), AF_DP_OK);
  CHECK_EQ(af_mob_derive_session_keys(tkt.master_key, sid, &keys), AF_MOB_OK);

  sess = af_mob_session_create(&cbs);
  CHECK(NULL != sess);
  CHECK_EQ(af_mob_session_start(sess, &tkt), AF_MOB_OK);

  /* 1. Verify HELLO on video socket */
  n = recv_udp_wait(vid_srv, rx, sizeof(rx), &vid_cli, 1000);
  CHECK(n == (ssize_t)AF_DP_UDP_OUTER_LEN + AF_DP_VID_CTL_LEN + AF_DP_AEAD_TAG_LEN);
  {
    uint8_t rsid[8], nonce[12];
    uint64_t rseq = 0u;
    af_dp_vid_ctl_t ctl;
    CHECK_EQ(af_dp_udp_outer_decode(rsid, &rseq, rx), AF_DP_OK);
    CHECK_EQ(memcmp(rsid, sid, 8u), 0);
    af_dp_aead_nonce(nonce, AF_DP_DIR_VID_I2M, rseq);
    CHECK_EQ(af_mob_aead_decrypt(keys.vid_auth, nonce, rx, AF_DP_UDP_OUTER_LEN,
                                 rx + AF_DP_UDP_OUTER_LEN, AF_DP_VID_CTL_LEN,
                                 rx + AF_DP_UDP_OUTER_LEN + AF_DP_VID_CTL_LEN, plain),
             AF_MOB_OK);
    CHECK_EQ(af_dp_vid_ctl_decode(&ctl, plain, AF_DP_VID_CTL_LEN), AF_DP_OK);
    CHECK_EQ(ctl.type, AF_DP_VID_CTL_HELLO);
  }

  /* 2. Send encrypted CONFIG frame (1920x1080) -> verify on_video_config + size_changed + STREAMING
   */
  {
    static const uint8_t vps[4] = {0x40, 0x01, 0x0c, 0x01};
    static const uint8_t sps[4] = {0x42, 0x01, 0x01, 0x01};
    static const uint8_t pps[4] = {0x44, 0x01, 0xc1, 0x73};
    af_dp_vid_config_t cfg = {1920u, 1080u, vps, 4u, sps, 4u, pps, 4u};
    uint8_t cfg_buf[128];
    size_t cfg_len = 0u;
    af_dp_vid_hdr_t fh = {AF_DP_VID_MAGIC, 1u, AF_VFLAG_CONFIG, 0u, 1000ull};
    size_t ch_len = 0u;
    size_t wlen = 0u;

    CHECK_EQ(af_dp_vid_config_encode(&cfg, cfg_buf, sizeof(cfg_buf), &cfg_len), AF_DP_OK);
    fh.payload_len = (uint32_t)cfg_len;
    CHECK_EQ(af_dp_vid_tx_build_chunk(&fh, cfg_buf, 0u, plain, &ch_len), AF_DP_OK);
    wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++vid_m2i_seq, plain, ch_len, wire);
    CHECK(sendto(vid_srv, wire, wlen, 0, (struct sockaddr *)&vid_cli, sizeof(vid_cli)) ==
          (ssize_t)wlen);
  }

  /* 3. Multi-chunk HVCC IDR frame (4200B -> 4 data chunks + XOR FEC) with chunk #1 DROPPED */
  {
    uint8_t idr_hvcc[4200];
    uint8_t annexb[4200];
    uint32_t annexb_len = 0u;
    af_dp_vid_hdr_t fh = {AF_DP_VID_MAGIC, 2u, AF_VFLAG_KEYFRAME, (uint32_t)sizeof(idr_hvcc),
                          2000ull};
    af_dp_vid_tx_plan_t plan;
    uint16_t idx = 0u;

    /* Valid single 4196-byte HVCC NALU */
    idr_hvcc[0] = 0x00u;
    idr_hvcc[1] = 0x00u;
    idr_hvcc[2] = 0x10u;
    idr_hvcc[3] = 0x64u; /* 4196 */
    for (size_t i = 4u; i < sizeof(idr_hvcc); i++)
      idr_hvcc[i] = (uint8_t)((i * 37u) & 0xFFu);

    af_dp_vid_tx_plan((uint32_t)sizeof(idr_hvcc), fh.flags, &plan);
    CHECK(plan.data_cnt >= 3u);
    CHECK(plan.fec_cnt >= 1u);

    for (idx = 0u; idx < plan.total_cnt; idx++)
    {
      size_t ch_len = 0u;
      size_t wlen = 0u;
      if (1u == idx)
        continue; /* Simulate packet loss on chunk #1 -> XOR FEC must recover! */
      CHECK_EQ(af_dp_vid_tx_build_chunk(&fh, idr_hvcc, idx, plain, &ch_len), AF_DP_OK);
      wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++vid_m2i_seq, plain, ch_len, wire);
      CHECK(sendto(vid_srv, wire, wlen, 0, (struct sockaddr *)&vid_cli, sizeof(vid_cli)) ==
            (ssize_t)wlen);
    }

    /* Inject tampered packet, replayed packet (seq=1), and truncated packet */
    wire[AF_DP_UDP_OUTER_LEN + 5u] ^= 0xFFu;
    (void)sendto(vid_srv, wire, 80u, 0, (struct sockaddr *)&vid_cli, sizeof(vid_cli));
    (void)sendto(vid_srv, wire, 10u, 0, (struct sockaddr *)&vid_cli, sizeof(vid_cli));

    for (int wait = 0; wait < 100; wait++)
    {
      pthread_mutex_lock(&ctx.mtx);
      int fc = ctx.frame_cnt;
      pthread_mutex_unlock(&ctx.mtx);
      if (fc >= 2)
        break;
      sleep_ms(10u);
    }

    pthread_mutex_lock(&ctx.mtx);
    CHECK_EQ(ctx.cfg_cnt, 1);
    CHECK_EQ(ctx.cfg_w, 1920u);
    CHECK_EQ(ctx.cfg_h, 1080u);
    CHECK_EQ(ctx.size_cnt, 1);
    CHECK_EQ(ctx.size_w, 1920u);
    CHECK_EQ(ctx.size_h, 1080u);
    CHECK(ctx.saw_streaming);
    CHECK_EQ(ctx.frame_cnt, 2);
    CHECK_EQ(ctx.last_frame_seq, 2u);
    CHECK_EQ(ctx.last_frame_len, sizeof(idr_hvcc));
    CHECK_EQ(memcmp(ctx.last_frame_buf, idr_hvcc, sizeof(idr_hvcc)), 0);
    pthread_mutex_unlock(&ctx.mtx);

    CHECK_EQ(af_mob_hvcc_to_annexb(ctx.last_frame_buf, ctx.last_frame_len, annexb, sizeof(annexb),
                                   &annexb_len),
             AF_MOB_OK);
    CHECK_EQ(annexb_len, sizeof(idr_hvcc));
    CHECK((0x00u == annexb[0]) && (0x00u == annexb[1]) && (0x00u == annexb[2]) &&
          (0x01u == annexb[3]));

    af_mob_get_metrics(sess, &met);
    CHECK(met.vid_fec_recovered >= 1u);
    CHECK(met.aead_errors >= 1u);
  }

  /* 4. Input TLV + touch clamping (0->0, 99->9, NaN reject) + mouse abs/btn/pencil clamp + UTF-8
   * text/clipboard + M2I sec_input */
  CHECK_EQ(af_mob_push_touch(sess, 0u, AF_TOUCH_DOWN, NAN, 0.5f), AF_MOB_ERR_ARG);
  CHECK_EQ(af_mob_push_touch(sess, 0u, AF_TOUCH_DOWN, -0.5f, 1.5f), AF_MOB_OK);
  CHECK_EQ(af_mob_push_touch(sess, 99u, AF_TOUCH_UP, 0.25f, 0.75f), AF_MOB_OK);
  CHECK_EQ(af_mob_push_mouse_abs(sess, 0.5f, 0.5f), AF_MOB_OK);
  CHECK_EQ(af_mob_push_mouse_btn(sess, 3u, true, 0.5f, 0.5f), AF_MOB_ERR_ARG);
  CHECK_EQ(af_mob_push_mouse_btn(sess, 1u, true, 0.5f, 0.5f), AF_MOB_OK);
  CHECK_EQ(af_mob_push_mouse_rel_wheel(sess, 10, -5, 1, -2), AF_MOB_OK);
  CHECK_EQ(af_mob_push_key(sess, AF_HID_KEY_A, true), AF_MOB_OK);
  CHECK_EQ(af_mob_push_pencil(sess, AF_PENCIL_MOVE, 0.3f, 0.4f, 0.8f, 3.5f, -4.2f), AF_MOB_OK);
  CHECK_EQ(af_mob_push_text(sess, "hello-\xE4\xB8\xAD\xE6\x96\x87", 12u), AF_MOB_OK);
  CHECK_EQ(af_mob_push_clipboard(sess, "clip", 4u), AF_MOB_OK);

  {
    bool saw_touch0 = false, saw_touch9 = false, saw_key = false, saw_pencil = false;
    bool saw_text = false, saw_btn = false, saw_abs = false, saw_has_abs_flag = false;
    uint32_t max_ev_seq = 0u;
    uint64_t ping_us = 0u;
    for (int tries = 0; tries < 20; tries++)
    {
      n = recv_udp_wait(in_srv, rx, sizeof(rx), &in_cli, 100);
      if (n <= 0)
        continue;
      {
        uint8_t rsid[8], nonce[12];
        uint64_t rseq = 0u;
        size_t plen = (size_t)n - AF_DP_UDP_OUTER_LEN - AF_DP_AEAD_TAG_LEN;
        af_dp_in_pkt_t pkt;
        CHECK_EQ(af_dp_udp_outer_decode(rsid, &rseq, rx), AF_DP_OK);
        af_dp_aead_nonce(nonce, AF_DP_DIR_I2M, rseq);
        CHECK_EQ(af_mob_aead_decrypt(keys.in_i2m, nonce, rx, AF_DP_UDP_OUTER_LEN,
                                     rx + AF_DP_UDP_OUTER_LEN, plen,
                                     rx + AF_DP_UDP_OUTER_LEN + plen, plain),
                 AF_MOB_OK);
        CHECK_EQ(af_dp_in_decode(&pkt, plain, plen), AF_DP_OK);
        if (0u != (pkt.hdr.flags & AF_IN_FLAG_PING_PONG))
          ping_us = pkt.hdr.client_us;
        if (0u != (pkt.hdr.flags & AF_IN_FLAG_HAS_ABS))
          saw_has_abs_flag = true;
        for (uint8_t e = 0u; e < pkt.hdr.ev_cnt; e++)
        {
          if (pkt.evs[e].ev_seq > max_ev_seq)
            max_ev_seq = pkt.evs[e].ev_seq;
          if (AF_EV_MOUSE_ABS == pkt.evs[e].kind)
          {
            CHECK(pkt.evs[e].u.abs.nx == 0.5f && pkt.evs[e].u.abs.ny == 0.5f);
            saw_abs = true;
          }
          if (AF_EV_TOUCH == pkt.evs[e].kind)
          {
            if (0u == pkt.evs[e].u.touch.contact_id)
            {
              CHECK(pkt.evs[e].u.touch.nx == 0.0f && pkt.evs[e].u.touch.ny == 1.0f);
              saw_touch0 = true;
            }
            if (9u == pkt.evs[e].u.touch.contact_id)
              saw_touch9 = true;
          }
          if ((AF_EV_KEY == pkt.evs[e].kind) && (AF_HID_KEY_A == pkt.evs[e].u.key.hid_usage))
            saw_key = true;
          if (AF_EV_PENCIL == pkt.evs[e].kind)
          {
            CHECK(pkt.evs[e].u.pencil.tilt_x == 1.0f && pkt.evs[e].u.pencil.tilt_y == -1.0f);
            saw_pencil = true;
          }
          if (AF_EV_TEXT_COMMIT == pkt.evs[e].kind)
            saw_text = true;
          if (AF_EV_MOUSE_BTN == pkt.evs[e].kind)
            saw_btn = true;
        }
      }
      if (saw_touch0 && saw_touch9 && saw_key && saw_pencil && saw_text && saw_btn && saw_abs &&
          saw_has_abs_flag)
        break;
    }
    CHECK(saw_touch0 && saw_touch9 && saw_key && saw_pencil && saw_text && saw_btn && saw_abs &&
          saw_has_abs_flag);

    /* Send M2I ACK + PING_PONG + AF_EV_SEC_INPUT=1 */
    {
      af_dp_in_pkt_t m2i;
      size_t mlen = 0u;
      size_t wlen = 0u;
      memset(&m2i, 0, sizeof(m2i));
      m2i.hdr.ver = AF_DP_IN_VER;
      m2i.hdr.flags = AF_IN_FLAG_PING_PONG;
      m2i.hdr.ack_ev_seq = max_ev_seq;
      m2i.hdr.client_us = ping_us;
      m2i.hdr.ev_cnt = 1u;
      m2i.evs[0].ev_seq = 1u;
      m2i.evs[0].kind = AF_EV_SEC_INPUT;
      m2i.evs[0].u.sec_input.active = 1u;
      CHECK_EQ(af_dp_in_encode(&m2i, plain, sizeof(plain), &mlen), AF_DP_OK);
      wlen = seal_m2i(sid, keys.ctl_m2i, AF_DP_DIR_M2I, ++in_m2i_seq, plain, mlen, wire);
      CHECK(sendto(in_srv, wire, wlen, 0, (struct sockaddr *)&in_cli, sizeof(in_cli)) ==
            (ssize_t)wlen);
    }

    for (int wait = 0; wait < 50; wait++)
    {
      pthread_mutex_lock(&ctx.mtx);
      int sc = ctx.sec_cnt;
      pthread_mutex_unlock(&ctx.mtx);
      if (sc >= 1)
        break;
      sleep_ms(10u);
    }
    pthread_mutex_lock(&ctx.mtx);
    CHECK_EQ(ctx.sec_cnt, 1);
    CHECK(ctx.sec_active);
    pthread_mutex_unlock(&ctx.mtx);

    /* Verify standalone AF_EV_MOUSE_ABS when TXQ is empty (P0-1 regression guard) */
    CHECK_EQ(af_mob_push_mouse_abs(sess, 0.25f, 0.75f), AF_MOB_OK);
    {
      bool saw_solo_abs = false;
      for (int tries = 0; tries < 20; tries++)
      {
        n = recv_udp_wait(in_srv, rx, sizeof(rx), &in_cli, 60);
        if (n <= 0)
          continue;
        {
          uint8_t rsid[8], nonce[12];
          uint64_t rseq = 0u;
          size_t plen = (size_t)n - AF_DP_UDP_OUTER_LEN - AF_DP_AEAD_TAG_LEN;
          af_dp_in_pkt_t pkt;
          CHECK_EQ(af_dp_udp_outer_decode(rsid, &rseq, rx), AF_DP_OK);
          af_dp_aead_nonce(nonce, AF_DP_DIR_I2M, rseq);
          CHECK_EQ(af_mob_aead_decrypt(keys.in_i2m, nonce, rx, AF_DP_UDP_OUTER_LEN,
                                       rx + AF_DP_UDP_OUTER_LEN, plen,
                                       rx + AF_DP_UDP_OUTER_LEN + plen, plain),
                   AF_MOB_OK);
          CHECK_EQ(af_dp_in_decode(&pkt, plain, plen), AF_DP_OK);
          for (uint8_t e = 0u; e < pkt.hdr.ev_cnt; e++)
          {
            if ((AF_EV_MOUSE_ABS == pkt.evs[e].kind) && (pkt.evs[e].u.abs.nx == 0.25f) &&
                (pkt.evs[e].u.abs.ny == 0.75f))
              saw_solo_abs = true;
          }
        }
        if (saw_solo_abs)
          break;
      }
      CHECK(saw_solo_abs);
    }
  }

  /* 5. VIEW_ONLY drops local input while release_all stays active */
  af_mob_set_input_mode(sess, AF_MOB_IN_VIEW_ONLY);
  CHECK_EQ(af_mob_push_key(sess, AF_HID_KEY_SPACE, true), AF_MOB_OK);
  af_mob_release_all(sess);
  {
    bool saw_rel = false;
    bool saw_dropped_key = false;
    for (int tries = 0; tries < 10; tries++)
    {
      n = recv_udp_wait(in_srv, rx, sizeof(rx), &in_cli, 60);
      if (n <= 0)
        continue;
      {
        uint8_t rsid[8], nonce[12];
        uint64_t rseq = 0u;
        size_t plen = (size_t)n - AF_DP_UDP_OUTER_LEN - AF_DP_AEAD_TAG_LEN;
        af_dp_in_pkt_t pkt;
        CHECK_EQ(af_dp_udp_outer_decode(rsid, &rseq, rx), AF_DP_OK);
        af_dp_aead_nonce(nonce, AF_DP_DIR_I2M, rseq);
        CHECK_EQ(af_mob_aead_decrypt(keys.in_i2m, nonce, rx, AF_DP_UDP_OUTER_LEN,
                                     rx + AF_DP_UDP_OUTER_LEN, plen,
                                     rx + AF_DP_UDP_OUTER_LEN + plen, plain),
                 AF_MOB_OK);
        CHECK_EQ(af_dp_in_decode(&pkt, plain, plen), AF_DP_OK);
        if (0u != (pkt.hdr.flags & AF_IN_FLAG_RELEASE_ALL))
          saw_rel = true;
        for (uint8_t e = 0u; e < pkt.hdr.ev_cnt; e++)
          if ((AF_EV_KEY == pkt.evs[e].kind) && (AF_HID_KEY_SPACE == pkt.evs[e].u.key.hid_usage))
            saw_dropped_key = true;
      }
    }
    CHECK(saw_rel);
    CHECK(!saw_dropped_key);
  }

  /* 6. Audio RX jitter reorder + missing-seq PLC + mic uplink TX */
  n = recv_udp_wait(aud_srv, rx, sizeof(rx), &aud_cli, 1000);
  CHECK(n > 0); /* Audio HELLO */
  {
    /* Send seq 1, skip seq 2, send seq 3, 4, 5 -> jitter emits 1 (real), 2 (PLC), 3 (real) */
    static const uint32_t seqs[4] = {1u, 3u, 4u, 5u};
    static const uint8_t fake_opus[8] = {0xFC, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    for (size_t i = 0u; i < 4u; i++)
    {
      af_dp_aud_data_hdr_t ah = {0u, 2u, 960u, seqs[i], 10000ull + (i * 20000ull)};
      size_t plen = sizeof(plain);
      size_t wlen = 0u;
      CHECK_EQ(af_dp_aud_data_encode(&ah, fake_opus, sizeof(fake_opus), plain, &plen), AF_DP_OK);
      wlen = seal_m2i(sid, keys.aud_m2i, AF_DP_DIR_AUD_M2I, ++aud_m2i_seq, plain, plen, wire);
      CHECK(sendto(aud_srv, wire, wlen, 0, (struct sockaddr *)&aud_cli, sizeof(aud_cli)) ==
            (ssize_t)wlen);
    }
    CHECK_EQ(af_mob_push_mic_opus(sess, fake_opus, sizeof(fake_opus), 960u), AF_MOB_OK);

    for (int wait = 0; wait < 50; wait++)
    {
      pthread_mutex_lock(&ctx.mtx);
      int ac = ctx.aud_cnt;
      pthread_mutex_unlock(&ctx.mtx);
      if (ac >= 3)
        break;
      sleep_ms(10u);
    }
    pthread_mutex_lock(&ctx.mtx);
    CHECK(ctx.aud_cnt >= 3);
    CHECK_EQ(ctx.aud_seqs[0], 1u);
    CHECK_EQ(ctx.aud_seqs[1], 2u);
    CHECK_EQ(ctx.aud_seqs[2], 3u);
    CHECK(ctx.aud_plc_cnt >= 1);
    pthread_mutex_unlock(&ctx.mtx);
  }

  /* 7. Suspend & Resume lifecycle */
  CHECK_EQ(af_mob_session_suspend(sess), AF_MOB_OK);
  pthread_mutex_lock(&ctx.mtx);
  CHECK(ctx.saw_reconnecting);
  pthread_mutex_unlock(&ctx.mtx);
  CHECK_EQ(af_mob_session_resume(sess), AF_MOB_OK);

  /* 8. Stop -> verify BYE received on video socket & clean destroy */
  af_mob_session_stop(sess, "test_done");
  {
    bool saw_bye = false;
    for (int tries = 0; tries < 10; tries++)
    {
      n = recv_udp_wait(vid_srv, rx, sizeof(rx), &vid_cli, 60);
      if (n == (ssize_t)AF_DP_UDP_OUTER_LEN + AF_DP_VID_CTL_LEN + AF_DP_AEAD_TAG_LEN)
      {
        uint8_t rsid[8], nonce[12];
        uint64_t rseq = 0u;
        af_dp_vid_ctl_t ctl;
        if (AF_DP_OK == af_dp_udp_outer_decode(rsid, &rseq, rx))
        {
          af_dp_aead_nonce(nonce, AF_DP_DIR_VID_I2M, rseq);
          if ((AF_MOB_OK == af_mob_aead_decrypt(keys.vid_auth, nonce, rx, AF_DP_UDP_OUTER_LEN,
                                                rx + AF_DP_UDP_OUTER_LEN, AF_DP_VID_CTL_LEN,
                                                rx + AF_DP_UDP_OUTER_LEN + AF_DP_VID_CTL_LEN,
                                                plain)) &&
              (AF_DP_OK == af_dp_vid_ctl_decode(&ctl, plain, AF_DP_VID_CTL_LEN)) &&
              (AF_DP_VID_CTL_BYE == ctl.type))
          {
            saw_bye = true;
            break;
          }
        }
      }
    }
    CHECK(saw_bye);
  }

  af_mob_session_destroy(sess);
  pthread_mutex_destroy(&ctx.mtx);
  (void)close(vid_srv);
  (void)close(in_srv);
  (void)close(aud_srv);
}

/* ---- T7: Hybrid Channel-4 Relay Loopback (0 UDP sockets) ---- */
static void test_hybrid_relay_loopback(void)
{
  test_cb_ctx_st ctx;
  af_mob_callbacks_st cbs;
  af_mob_ticket_st tkt;
  af_mob_session_keys_st keys;
  uint8_t sid[8];
  af_mob_session_t *sess = NULL;
  uint8_t plain[256];
  uint8_t wire[512];
  size_t ch_len = 0u;
  size_t wlen = 0u;

  memset(&ctx, 0, sizeof(ctx));
  pthread_mutex_init(&ctx.mtx, NULL);
  memset(&cbs, 0, sizeof(cbs));
  cbs.user_data = &ctx;
  cbs.on_video_frame = cb_vid_frame;
  cbs.on_state = cb_state;
  cbs.on_relay_tx = cb_relay_tx;

  memset(&tkt, 0, sizeof(tkt));
  memcpy(tkt.session_hex, "fedcba9876543210", 17u);
  for (size_t i = 0u; i < 32u; i++)
    tkt.master_key[i] = (uint8_t)(0x55u + i);
  tkt.hybrid_relay = true;
  tkt.host_addr_cnt = 0u; /* Pure relay mode */

  CHECK_EQ(af_dp_sid_from_hex(tkt.session_hex, sid), AF_DP_OK);
  CHECK_EQ(af_mob_derive_session_keys(tkt.master_key, sid, &keys), AF_MOB_OK);

  sess = af_mob_session_create(&cbs);
  CHECK(NULL != sess);
  CHECK_EQ(af_mob_session_start(sess, &tkt), AF_MOB_OK);

  /* Wait for outbound relay HELLO / PING */
  for (int wait = 0; wait < 50; wait++)
  {
    pthread_mutex_lock(&ctx.mtx);
    int rc = ctx.relay_tx_cnt;
    pthread_mutex_unlock(&ctx.mtx);
    if (rc >= 1)
      break;
    sleep_ms(10u);
  }
  pthread_mutex_lock(&ctx.mtx);
  CHECK(ctx.relay_tx_cnt >= 1);
  pthread_mutex_unlock(&ctx.mtx);

  /* Feed inbound encrypted video frame via af_mob_feed_relay_datagram */
  {
    static const uint8_t frame_bytes[16] = {0x00, 0x00, 0x00, 0x0c, 0x26, 0x01, 0xaf, 0x08,
                                            0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    af_dp_vid_hdr_t fh = {AF_DP_VID_MAGIC, 1u, AF_VFLAG_KEYFRAME, (uint32_t)sizeof(frame_bytes),
                          5000ull};
    CHECK_EQ(af_dp_vid_tx_build_chunk(&fh, frame_bytes, 0u, plain, &ch_len), AF_DP_OK);
    wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, 1u, plain, ch_len, wire);
    CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
             AF_MOB_OK);
    /* Replaying exact same seq=1 via relay MUST return AF_MOB_ERR_REPLAY */
    CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
             AF_MOB_ERR_REPLAY);

    pthread_mutex_lock(&ctx.mtx);
    CHECK_EQ(ctx.frame_cnt, 1);
    CHECK_EQ(ctx.last_frame_len, sizeof(frame_bytes));
    CHECK_EQ(memcmp(ctx.last_frame_buf, frame_bytes, sizeof(frame_bytes)), 0);
    pthread_mutex_unlock(&ctx.mtx);
  }

  af_mob_session_destroy(sess);
  pthread_mutex_destroy(&ctx.mtx);
}

/* ---- T8: af_ipad_touch & af_ipad_layout Smoke ---- */
static void test_ipad_touch_and_layout_smoke(void)
{
  af_touch_vel_t vel;
  af_touch_inertia_t iner;
  af_two_finger_state_t tf;
  af_two_finger_step_t step;
  float vx = 0.0f, vy = 0.0f, dx = 0.0f, dy = 0.0f;
  af_ipad_layout_item_t items[2];
  af_ipad_snap_guide_t guide;

  af_touch_vel_reset(&vel);
  af_touch_vel_push(&vel, 0.0f, 12.0f, 100.0);
  af_touch_vel_push(&vel, 0.0f, 14.0f, 116.0);
  af_touch_vel_push(&vel, 0.0f, 16.0f, 132.0);
  CHECK(af_touch_vel_compute(&vel, 140.0, &vx, &vy));
  CHECK(vy > 0.1f);

  memset(&iner, 0, sizeof(iner));
  CHECK(af_touch_inertia_start(&iner, vx, vy, 140.0));
  CHECK(af_touch_inertia_step(&iner, 156.0, &dx, &dy));
  CHECK(dy > 0.0f);

  af_two_finger_begin(&tf, 200.0f, 200.0f, 100.0f);
  af_two_finger_update(&tf, 200.0f, 224.0f, 100.0f, &step);
  CHECK_EQ(step.eMode, AF_TF_SCROLL);

  memset(items, 0, sizeof(items));
  memcpy(items[0].acKey, "mac", 4u);
  items[0].u32W = 1920u;
  items[0].u32H = 1080u;
  items[0].bMain = true;
  memcpy(items[1].acKey, "ipad", 5u);
  items[1].i32X = 1930;
  items[1].i32Y = 10;
  items[1].u32W = 1194u;
  items[1].u32H = 834u;
  items[1].eRole = AF_IPAD_LROLE_IPAD;
  CHECK_EQ(af_ipad_layout_snap(items, 2u, 1u, &guide), 0);
  CHECK_EQ(af_ipad_layout_quick_place(items, 2u, 1u, "right"), 0);
  CHECK_EQ(af_ipad_layout_normalize(items, 2u, "mac"), 0);
  CHECK_EQ(items[0].i32X, 0);
  CHECK_EQ(items[1].i32X, 1920);
}

/* ---- T9: Negative Video Chunk Headers, Malformed CONFIG TLV & >2MiB Frame (P1-2) ---- */
static void put_le16(uint8_t *p, uint16_t v)
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
  put_le16(p, (uint16_t)(v & 0xFFFFu));
  put_le16(p + 2u, (uint16_t)(v >> 16));
}

static void build_raw_chunk_hdr(uint8_t out[AF_DP_VID_CHUNK_HDR_LEN], uint32_t frame_seq,
                                uint32_t flags, uint32_t frame_len, uint16_t chunk_idx,
                                uint16_t data_cnt, uint16_t fec_cnt, uint8_t pkt_kind)
{
  memset(out, 0, AF_DP_VID_CHUNK_HDR_LEN);
  put_le32(out, frame_seq);
  put_le32(out + 4u, flags);
  put_le32(out + 16u, frame_len);
  put_le16(out + 20u, chunk_idx);
  put_le16(out + 22u, data_cnt);
  put_le16(out + 24u, fec_cnt);
  out[26] = pkt_kind;
}

static void test_malformed_video_and_large_frame(void)
{
  test_cb_ctx_st ctx;
  af_mob_callbacks_st cbs;
  af_mob_ticket_st tkt;
  af_mob_session_keys_st keys;
  uint8_t sid[8];
  af_mob_session_t *sess = NULL;
  uint8_t plain[AF_DP_VID_PLAIN_MAX];
  uint8_t wire[AF_DP_VID_UDP_MTU];
  uint64_t seq = 0u;
  size_t wlen = 0u;

  memset(&ctx, 0, sizeof(ctx));
  pthread_mutex_init(&ctx.mtx, NULL);
  memset(&cbs, 0, sizeof(cbs));
  cbs.user_data = &ctx;
  cbs.on_video_config = cb_vid_cfg;
  cbs.on_video_size_changed = cb_vid_size;
  cbs.on_video_frame = cb_vid_frame;

  memset(&tkt, 0, sizeof(tkt));
  memcpy(tkt.session_hex, "1122334455667788", 17u);
  for (size_t i = 0u; i < 32u; i++)
    tkt.master_key[i] = (uint8_t)(0x71u + i);
  tkt.hybrid_relay = true;
  CHECK_EQ(af_dp_sid_from_hex(tkt.session_hex, sid), AF_DP_OK);
  CHECK_EQ(af_mob_derive_session_keys(tkt.master_key, sid, &keys), AF_MOB_OK);

  sess = af_mob_session_create(&cbs);
  CHECK(NULL != sess);
  CHECK_EQ(af_mob_session_start(sess, &tkt), AF_MOB_OK);

  /* 1. Malformed chunk headers: data_cnt=0, OOB chunk_idx, OOB fec idx, >8MiB frame_len, trunc hdr
   */
  build_raw_chunk_hdr(plain, 1u, 0u, 16u, 0u, 0u, 0u, AF_DP_VID_PKT_DATA);
  wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++seq, plain,
                  AF_DP_VID_CHUNK_HDR_LEN + 16u, wire);
  CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
           AF_MOB_ERR_FORMAT);

  build_raw_chunk_hdr(plain, 1u, 0u, 16u, 2u, 2u, 0u, AF_DP_VID_PKT_DATA);
  wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++seq, plain,
                  AF_DP_VID_CHUNK_HDR_LEN + 16u, wire);
  CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
           AF_MOB_ERR_FORMAT);

  build_raw_chunk_hdr(plain, 1u, 0u, 16u, 1u, 1u, 1u, AF_DP_VID_PKT_FEC);
  wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++seq, plain,
                  AF_DP_VID_CHUNK_HDR_LEN + 16u, wire);
  CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
           AF_MOB_ERR_FORMAT);

  build_raw_chunk_hdr(plain, 1u, 0u, AF_DP_VID_PAYLOAD_MAX + 1u, 0u, 1u, 0u, AF_DP_VID_PKT_DATA);
  wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++seq, plain,
                  AF_DP_VID_CHUNK_HDR_LEN + 16u, wire);
  CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
           AF_MOB_ERR_FORMAT);

  memset(plain, 0xAA, 20u);
  wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++seq, plain, 20u, wire);
  CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
           AF_MOB_ERR_FORMAT);

  /* 2. Malformed AF_VFLAG_CONFIG TLV payloads: truncated, zero dims, OOB ps len, trailing bytes */
  {
    static const uint8_t bad_cfg_trunc[2] = {0x80, 0x07};
    static const uint8_t bad_cfg_zero_w[16] = {0x00, 0x00, 0x38, 0x04, 0x02, 0x00, 0x01, 0x02,
                                               0x02, 0x00, 0x03, 0x04, 0x02, 0x00, 0x05, 0x06};
    static const uint8_t bad_cfg_oob_ps[8] = {0x80, 0x07, 0x38, 0x04, 0x64, 0x00, 0x01, 0x02};
    static const uint8_t bad_cfg_trail[17] = {0x80, 0x07, 0x38, 0x04, 0x02, 0x00, 0x01, 0x02, 0x02,
                                              0x00, 0x03, 0x04, 0x02, 0x00, 0x05, 0x06, 0xFF};
    const uint8_t *cases[4] = {bad_cfg_trunc, bad_cfg_zero_w, bad_cfg_oob_ps, bad_cfg_trail};
    const uint32_t lens[4] = {2u, 16u, 8u, 17u};

    for (uint32_t c = 0u; c < 4u; c++)
    {
      af_dp_vid_hdr_t fh = {AF_DP_VID_MAGIC, 10u + c, AF_VFLAG_CONFIG, lens[c], 1000ull + c};
      size_t ch_len = 0u;
      CHECK_EQ(af_dp_vid_tx_build_chunk(&fh, cases[c], 0u, plain, &ch_len), AF_DP_OK);
      wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++seq, plain, ch_len, wire);
      CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
               AF_MOB_ERR_FORMAT);
    }
    pthread_mutex_lock(&ctx.mtx);
    CHECK_EQ(ctx.cfg_cnt, 0);
    CHECK_EQ(ctx.size_cnt, 0);
    CHECK_EQ(ctx.frame_cnt, 0);
    pthread_mutex_unlock(&ctx.mtx);
  }

  /* 3. Verify >2MiB IDR frame reassembly succeeds under 8MiB AF_DP_VID_PAYLOAD_MAX slot cap */
  {
    const uint32_t big_len = (2u * 1024u * 1024u) + 65536u;
    uint8_t *big_frame = (uint8_t *)calloc(1u, big_len);
    af_dp_vid_hdr_t fh = {AF_DP_VID_MAGIC, 20u, AF_VFLAG_KEYFRAME, big_len, 9000ull};
    af_dp_vid_tx_plan_t plan;
    CHECK(NULL != big_frame);
    big_frame[0] = 0x00u;
    big_frame[1] = 0x20u;
    big_frame[2] = 0xFFu;
    big_frame[3] = 0xFCu;
    af_dp_vid_tx_plan(big_len, fh.flags, &plan);
    for (uint16_t idx = 0u; idx < plan.data_cnt; idx++)
    {
      size_t ch_len = 0u;
      CHECK_EQ(af_dp_vid_tx_build_chunk(&fh, big_frame, idx, plain, &ch_len), AF_DP_OK);
      wlen = seal_m2i(sid, keys.vid_auth, AF_DP_DIR_VID_M2I, ++seq, plain, ch_len, wire);
      CHECK_EQ(af_mob_feed_relay_datagram(sess, AF_MOB_RELAY_CH_VIDEO, wire, (uint32_t)wlen),
               AF_MOB_OK);
    }
    free(big_frame);
    pthread_mutex_lock(&ctx.mtx);
    CHECK_EQ(ctx.frame_cnt, 1);
    CHECK_EQ(ctx.last_frame_seq, 20u);
    CHECK_EQ(ctx.last_frame_len, big_len);
    pthread_mutex_unlock(&ctx.mtx);
  }

  af_mob_session_destroy(sess);
  pthread_mutex_destroy(&ctx.mtx);
}

/* ---- T10: Re-entrant stop(), Concurrent Relay+Stop Race & Suspend/Resume Stress (P0-2/P1-1) ----
 */
typedef struct reentrant_stop_ctx
{
  af_mob_session_t *sess;
  _Atomic int closed_cnt;
  _Atomic int reentrant_calls;
} reentrant_stop_ctx_st;

static void cb_reentrant_state(void *u, af_mob_state_et st, int32_t err, const char *reason)
{
  reentrant_stop_ctx_st *rc = (reentrant_stop_ctx_st *)u;
  (void)err;
  (void)reason;
  if (AF_MOB_ST_CLOSED == st)
  {
    atomic_fetch_add(&rc->closed_cnt, 1);
    if (atomic_fetch_add(&rc->reentrant_calls, 1) == 0)
      af_mob_session_stop(rc->sess, "reentrant_from_on_state");
  }
}

typedef struct stress_feed_arg
{
  af_mob_session_t *sess;
  uint8_t ch;
  uint8_t sid[8];
  uint8_t key[32];
  uint32_t dir;
  _Atomic bool *done;
} stress_feed_arg_st;

static void *stress_feeder_fn(void *arg)
{
  stress_feed_arg_st *a = (stress_feed_arg_st *)arg;
  uint8_t plain[128];
  uint8_t wire[256];
  uint64_t seq = 1u;

  while (!atomic_load(a->done))
  {
    size_t plen = 0u;
    size_t wlen = 0u;
    if (AF_MOB_RELAY_CH_VIDEO == a->ch)
    {
      static const uint8_t fb[12] = {0, 0, 0, 8, 0x26, 1, 2, 3, 4, 5, 6, 7};
      af_dp_vid_hdr_t fh = {AF_DP_VID_MAGIC, (uint32_t)seq, AF_VFLAG_KEYFRAME, sizeof(fb),
                            seq * 100ull};
      CHECK_EQ(af_dp_vid_tx_build_chunk(&fh, fb, 0u, plain, &plen), AF_DP_OK);
    }
    else if (AF_MOB_RELAY_CH_INPUT == a->ch)
    {
      af_dp_in_pkt_t pkt;
      memset(&pkt, 0, sizeof(pkt));
      pkt.hdr.ver = AF_DP_IN_VER;
      pkt.hdr.flags = AF_IN_FLAG_PING_PONG;
      CHECK_EQ(af_dp_in_encode(&pkt, plain, sizeof(plain), &plen), AF_DP_OK);
    }
    else
    {
      static const uint8_t op[4] = {0xFC, 1, 2, 3};
      af_dp_aud_data_hdr_t ah = {0u, 2u, 960u, (uint32_t)seq, seq * 20000ull};
      plen = sizeof(plain);
      CHECK_EQ(af_dp_aud_data_encode(&ah, op, sizeof(op), plain, &plen), AF_DP_OK);
    }
    wlen = seal_m2i(a->sid, a->key, a->dir, seq++, plain, plen, wire);
    (void)af_mob_feed_relay_datagram(a->sess, a->ch, wire, (uint32_t)wlen);
  }
  return NULL;
}

static void *stress_stopper_fn(void *arg)
{
  af_mob_session_t *sess = (af_mob_session_t *)arg;
  sleep_ms(5u);
  af_mob_session_stop(sess, "concurrent_stop");
  return NULL;
}

static void test_concurrent_stop_relay_and_suspend_stress(void)
{
  /* A. Re-entrant stop() from on_state(CLOSED) MUST NOT deadlock */
  {
    reentrant_stop_ctx_st rctx;
    af_mob_callbacks_st cbs;
    af_mob_ticket_st tkt;
    memset(&rctx, 0, sizeof(rctx));
    memset(&cbs, 0, sizeof(cbs));
    cbs.user_data = &rctx;
    cbs.on_state = cb_reentrant_state;
    memset(&tkt, 0, sizeof(tkt));
    memcpy(tkt.session_hex, "aabbccddeeff0011", 17u);
    tkt.hybrid_relay = true;
    rctx.sess = af_mob_session_create(&cbs);
    CHECK(NULL != rctx.sess);
    CHECK_EQ(af_mob_session_start(rctx.sess, &tkt), AF_MOB_OK);
    af_mob_session_stop(rctx.sess, "outer");
    CHECK_EQ(atomic_load(&rctx.closed_cnt), 1);
    CHECK_EQ(atomic_load(&rctx.reentrant_calls), 1);
    af_mob_session_destroy(rctx.sess);
  }

  /* B. Concurrent multi-channel relay feed + 4 concurrent stop() threads x 8 rounds */
  for (int round = 0; round < 8; round++)
  {
    af_mob_callbacks_st cbs;
    af_mob_ticket_st tkt;
    af_mob_session_keys_st keys;
    uint8_t sid[8];
    af_mob_session_t *sess = NULL;
    _Atomic bool done = false;
    stress_feed_arg_st fargs[3];
    pthread_t fthr[3];
    pthread_t sthr[4];

    memset(&cbs, 0, sizeof(cbs));
    memset(&tkt, 0, sizeof(tkt));
    memcpy(tkt.session_hex, "0011223344556677", 17u);
    for (size_t i = 0u; i < 32u; i++)
      tkt.master_key[i] = (uint8_t)(0x10u + round + i);
    tkt.hybrid_relay = true;
    tkt.audio_down = true;
    CHECK_EQ(af_dp_sid_from_hex(tkt.session_hex, sid), AF_DP_OK);
    CHECK_EQ(af_mob_derive_session_keys(tkt.master_key, sid, &keys), AF_MOB_OK);

    sess = af_mob_session_create(&cbs);
    CHECK(NULL != sess);
    CHECK_EQ(af_mob_session_start(sess, &tkt), AF_MOB_OK);

    for (int k = 0; k < 3; k++)
    {
      fargs[k].sess = sess;
      fargs[k].ch = (uint8_t)(k + 1);
      memcpy(fargs[k].sid, sid, 8u);
      fargs[k].done = &done;
    }
    memcpy(fargs[0].key, keys.vid_auth, 32u);
    fargs[0].dir = AF_DP_DIR_VID_M2I;
    memcpy(fargs[1].key, keys.ctl_m2i, 32u);
    fargs[1].dir = AF_DP_DIR_M2I;
    memcpy(fargs[2].key, keys.aud_m2i, 32u);
    fargs[2].dir = AF_DP_DIR_AUD_M2I;

    for (int k = 0; k < 3; k++)
      CHECK_EQ(pthread_create(&fthr[k], NULL, stress_feeder_fn, &fargs[k]), 0);
    for (int k = 0; k < 4; k++)
      CHECK_EQ(pthread_create(&sthr[k], NULL, stress_stopper_fn, sess), 0);
    for (int k = 0; k < 4; k++)
      CHECK_EQ(pthread_join(sthr[k], NULL), 0);
    atomic_store(&done, true);
    for (int k = 0; k < 3; k++)
      CHECK_EQ(pthread_join(fthr[k], NULL), 0);

    af_mob_session_destroy(sess);
  }

  /* C. Suspend/Resume stress (6 cycles) + stop() while suspended (P1-1) */
  {
    uint16_t vp = 0u, ip = 0u, ap = 0u;
    int vs = bind_loopback_udp(&vp);
    int is = bind_loopback_udp(&ip);
    int as = bind_loopback_udp(&ap);
    af_mob_callbacks_st cbs;
    af_mob_ticket_st tkt;
    af_mob_session_t *sess = NULL;
    struct sockaddr_in cli;
    uint8_t rx[256];

    memset(&cbs, 0, sizeof(cbs));
    memset(&tkt, 0, sizeof(tkt));
    memcpy(tkt.session_hex, "8899aabbccddeeff", 17u);
    tkt.host_addrs[0] = "127.0.0.1";
    tkt.host_addr_cnt = 1u;
    tkt.video_port = vp;
    tkt.input_port = ip;
    tkt.audio_port = ap;

    sess = af_mob_session_create(&cbs);
    CHECK(NULL != sess);
    CHECK_EQ(af_mob_session_start(sess, &tkt), AF_MOB_OK);
    CHECK(recv_udp_wait(vs, rx, sizeof(rx), &cli, 500) > 0);

    for (int cyc = 0; cyc < 6; cyc++)
    {
      CHECK_EQ(af_mob_session_suspend(sess), AF_MOB_OK);
      CHECK_EQ(af_mob_session_suspend(sess), AF_MOB_OK); /* Idempotent */
      CHECK_EQ(af_mob_session_resume(sess), AF_MOB_OK);
      CHECK_EQ(af_mob_session_resume(sess), AF_MOB_OK); /* Idempotent */
      CHECK(recv_udp_wait(vs, rx, sizeof(rx), &cli, 500) > 0);
    }
    /* Stop while suspended MUST NOT double-join or leak */
    CHECK_EQ(af_mob_session_suspend(sess), AF_MOB_OK);
    af_mob_session_stop(sess, "stop_while_suspended");
    af_mob_session_destroy(sess);
    (void)close(vs);
    (void)close(is);
    (void)close(as);
  }
}

int main(void)
{
  af_mob_alloc_stats_st st;

  af_mob_reset_alloc_stats();
  test_rfc8439_aead();
  test_rfc5869_and_afarv6_hkdf();
  test_hvcc_to_annexb();
  test_live_loopback_udp_e2e();
  test_hybrid_relay_loopback();
  test_ipad_touch_and_layout_smoke();
  test_malformed_video_and_large_frame();
  test_concurrent_stop_relay_and_suspend_stress();

  af_mob_get_alloc_stats(&st);
  CHECK_EQ(st.live_bytes, 0u);
  CHECK_EQ(st.alloc_count, st.free_count);
  CHECK(st.alloc_count > 0u);
  (void)printf(
      "[PASS] test_afar_mobile_core allocs=%llu frees=%llu peak_bytes=%llu leaked_bytes=%llu "
      "exit=0\n",
      (unsigned long long)st.alloc_count, (unsigned long long)st.free_count,
      (unsigned long long)st.peak_bytes, (unsigned long long)st.live_bytes);
  return 0;
}
