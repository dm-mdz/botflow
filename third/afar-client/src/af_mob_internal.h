/**
 ******************************************************************************
 * @file    af_mob_internal.h
 * @brief   Internal shared state & helpers for libafar_mobile_core (Apache-2.0).
 ******************************************************************************
 */
#ifndef AF_MOB_INTERNAL_H
#define AF_MOB_INTERNAL_H

#include "af_mob_client.h"

#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/socket.h>

#define AF_MOB_VID_CTL_WIRE_LEN (AF_DP_UDP_OUTER_LEN + AF_DP_VID_CTL_LEN + AF_DP_AEAD_TAG_LEN)
#define AF_MOB_VID_MIN_DATA_WIRE                                                                   \
  (AF_DP_UDP_OUTER_LEN + AF_DP_VID_CHUNK_HDR_LEN + AF_DP_AEAD_TAG_LEN)
#define AF_MOB_AUD_JIT_SLOTS 16u
#define AF_MOB_AUD_JIT_MASK (AF_MOB_AUD_JIT_SLOTS - 1u)
#define AF_MOB_AUD_JIT_TARGET 2u
#define AF_MOB_AUD_JIT_MAX 4u
#define AF_MOB_MIC_Q_CAP 16u

typedef struct af_mob_aud_jit_slot
{
  bool used;
  af_dp_aud_data_hdr_t hdr;
  uint8_t opus[AF_DP_AUD_PAYLOAD_MAX];
  uint16_t opus_len;
} af_mob_aud_jit_slot_st;

typedef struct af_mob_mic_item
{
  uint8_t opus[AF_DP_AUD_PAYLOAD_MAX];
  uint16_t len;
  uint16_t samples;
} af_mob_mic_item_st;

struct af_mob_session
{
  af_mob_callbacks_st cbs;

  /* Lock order: lifecycle_mtx -> state_mtx -> vid_mtx -> in_mtx -> aud_mtx.
   * Never invoke user callbacks while holding any mutex. */
  pthread_mutex_t lifecycle_mtx;
  pthread_mutex_t state_mtx;
  af_mob_state_et state;
  bool started;
  bool stopping;
  bool suspended;
  bool hybrid_relay;
  uint16_t width;
  uint16_t height;
  uint16_t vid_port;
  uint16_t in_port;
  uint16_t aud_port;
  uint8_t sid_be8[8];
  af_mob_session_keys_st keys;

  /* Peer socket addresses */
  struct sockaddr_storage vid_peer;
  socklen_t vid_peer_len;
  struct sockaddr_storage in_peer;
  socklen_t in_peer_len;
  struct sockaddr_storage aud_peer;
  socklen_t aud_peer_len;
  bool has_peer_addr;
  char peer_host[64];

  /* Sockets (-1 if not bound) */
  int vid_fd;
  int in_fd;
  int aud_fd;

  /* Shutdown / wake coordination */
  _Atomic bool worker_stop_req;
  _Atomic bool stopping_atomic;
  _Atomic int input_mode;
  _Atomic bool audio_down;
  _Atomic bool audio_up;
  _Atomic bool req_idr_pending;
  _Atomic bool release_all_pending;

  /* Threads */
  pthread_t vid_thr;
  bool vid_thr_ok;
  pthread_t in_thr;
  bool in_thr_ok;
  pthread_t aud_thr;
  bool aud_thr_ok;

  /* Video RX state (guarded by vid_mtx for relay feed safety) */
  pthread_mutex_t vid_mtx;
  bool vid_ready;
  uint64_t vid_tx_seq;
  af_dp_replay_t vid_replay;
  af_dp_vid_rx_t vid_rx;
  uint8_t *vid_slot0;
  uint8_t *vid_slot1;
  uint64_t last_idr_req_ms;
  bool first_frame_seen;

  /* Input TX/RX state (guarded by in_mtx) */
  pthread_mutex_t in_mtx;
  bool in_ready;
  uint64_t in_tx_seq;
  af_dp_replay_t in_replay;
  af_dp_rx_dedup_t in_rx_dedup;
  af_dp_txq_t in_txq;
  uint32_t cum_dx;
  uint32_t cum_dy;
  uint32_t cum_wx;
  uint32_t cum_wy;
  bool abs_dirty;
  float abs_nx;
  float abs_ny;
  bool delta_dirty;
  bool sec_input_active;
  uint64_t last_ping_ms;
  uint64_t last_in_tx_ms;

  /* Audio state (guarded by aud_mtx) */
  pthread_mutex_t aud_mtx;
  bool aud_ready;
  uint64_t aud_tx_seq;
  uint32_t aud_ctl_seq;
  uint32_t aud_mic_seq;
  af_dp_replay_t aud_replay;
  af_mob_aud_jit_slot_st aud_jit[AF_MOB_AUD_JIT_SLOTS];
  bool aud_seq_init;
  uint32_t aud_next_seq;
  uint32_t aud_newest_seq;
  af_mob_mic_item_st mic_q[AF_MOB_MIC_Q_CAP];
  uint32_t mic_head;
  uint32_t mic_count;

  /* Telemetry atomics */
  _Atomic uint32_t m_fps;
  _Atomic uint32_t m_rtt_ms;
  _Atomic uint32_t m_loss_permille;
  _Atomic uint64_t m_vid_rx_pkts;
  _Atomic uint64_t m_vid_fec_rec;
  _Atomic uint64_t m_vid_frames_ok;
  _Atomic uint64_t m_vid_frames_lost;
  _Atomic uint64_t m_aead_err;
  _Atomic uint64_t m_in_tx_pkts;
  _Atomic uint64_t m_fps_window_frames;
  uint64_t last_metrics_ms;
};

/* Tracked allocator (0B leak verification) */
void *af_mob__calloc(size_t nmemb, size_t size);
void af_mob__free(void *ptr);

/* Time & socket utilities (af_mob_session.c) */
uint64_t af_mob__now_ms(void);
uint64_t af_mob__now_us(void);
bool af_mob__const_eq(const uint8_t *a, const uint8_t *b, size_t len);
bool af_mob__resolve_addr(const char *host, uint16_t port, struct sockaddr_storage *out,
                          socklen_t *out_len);
int af_mob__open_udp_sock(int family, int rcvbuf_primary, int rcvbuf_fallback);
void af_mob__close_fd(int *pfd);
void af_mob__send_udp_locked(const af_mob_session_t *sess, int fd,
                             const struct sockaddr_storage *peer, socklen_t peer_len,
                             const uint8_t *wire, size_t len);
void af_mob__emit_relay_tx(const af_mob_session_t *sess, uint8_t relay_ch, uint8_t relay_flags,
                           const uint8_t *wire, size_t len);
void af_mob__set_state(af_mob_session_t *sess, af_mob_state_et next, int32_t err_code,
                       const char *reason);

/* Channel engines */
void af_mob__vid_send_ctl(af_mob_session_t *sess, uint8_t type, uint32_t loss_permille);
int af_mob__vid_feed_wire(af_mob_session_t *sess, const uint8_t *wire, size_t len);
void *af_mob__vid_thread(void *arg);

int af_mob__in_feed_wire(af_mob_session_t *sess, const uint8_t *wire, size_t len);
void af_mob__in_send_release_all_burst(af_mob_session_t *sess);
void *af_mob__in_thread(void *arg);

void af_mob__aud_send_ctl(af_mob_session_t *sess, uint8_t op);
int af_mob__aud_feed_wire(af_mob_session_t *sess, const uint8_t *wire, size_t len);
void *af_mob__aud_thread(void *arg);

#endif /* AF_MOB_INTERNAL_H */
