/**
 ******************************************************************************
 * @file    af_mob_client.h
 * @brief   BotFlow Shared Pure-C11 Mobile Afar Client ABI (Apache-2.0).
 *          Zero DM/libuv/libssh2/mbedTLS deps; single SSOT for iOS, Android,
 *          HarmonyOS, and host CTest (AFV6 ChaCha20-Poly1305 + XOR FEC + 120Hz Input).
 ******************************************************************************
 */
#ifndef AF_MOB_CLIENT_H
#define AF_MOB_CLIENT_H

#include "af_direct_proto.h"
#include "af_ipad_layout.h"
#include "af_ipad_touch.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ---- Return Codes ---- */
#define AF_MOB_OK 0
#define AF_MOB_ERR_ARG (-1)
#define AF_MOB_ERR_STATE (-2)
#define AF_MOB_ERR_NOMEM (-3)
#define AF_MOB_ERR_SYS (-4)
#define AF_MOB_ERR_AEAD (-5)
#define AF_MOB_ERR_OVERFLOW (-6)
#define AF_MOB_ERR_FORMAT (-7)
#define AF_MOB_ERR_REPLAY (-8)

/* ---- Hybrid Channel-4 Relay Channel IDs ---- */
#define AF_MOB_RELAY_CH_VIDEO 1u
#define AF_MOB_RELAY_CH_INPUT 2u
#define AF_MOB_RELAY_CH_AUDIO 3u

typedef struct af_mob_session af_mob_session_t;

typedef enum af_mob_state
{
  AF_MOB_ST_IDLE = 0,
  AF_MOB_ST_CONNECTING = 1,
  AF_MOB_ST_STREAMING = 2,
  AF_MOB_ST_RECONNECTING = 3,
  AF_MOB_ST_CLOSED = 4
} af_mob_state_et;

typedef enum af_mob_input_mode
{
  AF_MOB_IN_SHARED_YIELD = 0,
  AF_MOB_IN_HUMAN_EXCLUSIVE = 1,
  AF_MOB_IN_VIEW_ONLY = 2
} af_mob_input_mode_et;

typedef struct af_mob_ticket
{
  char session_hex[17];   /* 16-char hex from RPC 6436 */
  uint8_t master_key[32]; /* Raw 32B master key; caller must wipe after start (internal copy wiped
                             after HKDF) */
  const char *host_addrs[8]; /* Candidate IPv4/IPv6 addrs from 6436 */
  uint32_t host_addr_cnt;
  uint16_t video_port;
  uint16_t input_port;
  uint16_t audio_port;
  uint16_t init_width;
  uint16_t init_height;
  uint16_t init_fps;
  bool chroma444;
  bool audio_down;
  bool audio_up;
  bool hybrid_relay; /* true -> also emit/accept Channel-4 datagrams */
  af_mob_input_mode_et input_mode;
} af_mob_ticket_st;

typedef struct af_mob_metrics
{
  uint32_t fps;
  uint32_t rtt_ms;
  uint32_t loss_permille;
  uint64_t vid_rx_pkts;
  uint64_t vid_fec_recovered;
  uint64_t vid_frames_ok;
  uint64_t vid_frames_lost;
  uint64_t aead_errors;
  uint64_t in_tx_pkts;
} af_mob_metrics_st;

typedef struct af_mob_alloc_stats
{
  uint64_t alloc_count;
  uint64_t free_count;
  uint64_t live_bytes;
  uint64_t peak_bytes;
} af_mob_alloc_stats_st;

typedef struct af_mob_session_keys
{
  uint8_t vid_auth[32];
  uint8_t in_i2m[32];
  uint8_t ctl_m2i[32];
  uint8_t aud_m2i[32];
  uint8_t aud_i2m[32];
} af_mob_session_keys_st;

typedef struct af_mob_callbacks
{
  void *user_data;
  void (*on_video_config)(void *user, const af_dp_vid_config_t *cfg, uint32_t flags);
  void (*on_video_size_changed)(void *user, uint16_t width, uint16_t height);
  void (*on_video_frame)(void *user, uint32_t frame_seq, uint32_t flags, uint64_t capture_us,
                         const uint8_t *hvcc_data, uint32_t hvcc_len);
  void (*on_audio_opus)(void *user, const af_dp_aud_data_hdr_t *hdr, const uint8_t *opus_data,
                        uint32_t opus_len, bool is_plc);
  void (*on_state)(void *user, af_mob_state_et state, int32_t err_code, const char *reason);
  void (*on_metrics)(void *user, const af_mob_metrics_st *metrics);
  void (*on_sec_input)(void *user, bool active);
  void (*on_relay_tx)(void *user, uint8_t ch, uint8_t flags, const uint8_t *datagram, uint16_t len);
} af_mob_callbacks_st;

/* ---- Lifecycle (thread-safe) ---- */
af_mob_session_t *af_mob_session_create(const af_mob_callbacks_st *cbs);
int af_mob_session_start(af_mob_session_t *sess, const af_mob_ticket_st *ticket);
void af_mob_session_stop(af_mob_session_t *sess, const char *reason);
void af_mob_session_destroy(af_mob_session_t *sess);
int af_mob_session_suspend(af_mob_session_t *sess);
int af_mob_session_resume(af_mob_session_t *sess);

/* ---- Input & Control (non-blocking; safe from UI thread) ---- */
int af_mob_push_mouse_abs(af_mob_session_t *sess, float nx, float ny);
int af_mob_push_mouse_btn(af_mob_session_t *sess, uint8_t btn, bool down, float nx, float ny);
int af_mob_push_mouse_rel_wheel(af_mob_session_t *sess, int32_t dx, int32_t dy, int32_t wx,
                                int32_t wy);
int af_mob_push_key(af_mob_session_t *sess, uint16_t hid_usage, bool down);
int af_mob_push_touch(af_mob_session_t *sess, uint8_t contact_id, uint8_t phase, float nx,
                      float ny);
int af_mob_push_pencil(af_mob_session_t *sess, uint8_t phase, float nx, float ny, float pressure,
                       float tilt_x, float tilt_y);
int af_mob_push_text(af_mob_session_t *sess, const char *utf8, uint32_t len);
int af_mob_push_clipboard(af_mob_session_t *sess, const char *utf8, uint32_t len);
void af_mob_req_idr(af_mob_session_t *sess);
void af_mob_release_all(af_mob_session_t *sess);
void af_mob_set_input_mode(af_mob_session_t *sess, af_mob_input_mode_et mode);
void af_mob_set_audio(af_mob_session_t *sess, bool down, bool up);
int af_mob_push_mic_opus(af_mob_session_t *sess, const uint8_t *opus, uint32_t len,
                         uint16_t samples);

/* ---- Hybrid Channel-4 Relay Downlink Injection ---- */
int af_mob_feed_relay_datagram(af_mob_session_t *sess, uint8_t ch, const uint8_t *datagram,
                               uint32_t len);

/* ---- Utilities & Telemetry ---- */
int af_mob_hvcc_to_annexb(const uint8_t *hvcc, uint32_t hvcc_len, uint8_t *out, uint32_t out_cap,
                          uint32_t *out_len);
void af_mob_get_metrics(const af_mob_session_t *sess, af_mob_metrics_st *out);
void af_mob_get_alloc_stats(af_mob_alloc_stats_st *out);
void af_mob_reset_alloc_stats(void);

/* ---- Pure-C11 Crypto Primitives (RFC 8439 IETF + FIPS 180-4 + RFC 5869) ---- */
void af_mob_wipe(void *ptr, size_t len);
void af_mob_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void af_mob_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *msg, size_t msg_len,
                        uint8_t out[32]);
int af_mob_hkdf_sha256(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt, size_t salt_len,
                       const uint8_t *info, size_t info_len, uint8_t *okm, size_t okm_len);
int af_mob_derive_session_keys(const uint8_t master_key[32], const uint8_t sid_be8[8],
                               af_mob_session_keys_st *out_keys);
int af_mob_aead_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                        size_t aad_len, const uint8_t *pt, size_t pt_len, uint8_t *ct,
                        uint8_t tag[16]);
int af_mob_aead_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                        size_t aad_len, const uint8_t *ct, size_t ct_len, const uint8_t tag[16],
                        uint8_t *pt);

#ifdef __cplusplus
}
#endif

#endif /* AF_MOB_CLIENT_H */
