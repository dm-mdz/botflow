/**
 ******************************************************************************
 * @file    af_mob_vid_rx.c
 * @brief   T_vid_rx POSIX UDP video receiver: HELLO/KEEPALIVE/BYE, AEAD decrypt,
 *          replay guard, XOR FEC recovery, 300ms REQ_IDR throttle, 1Hz metrics.
 ******************************************************************************
 */

#include "af_mob_internal.h"

#include <poll.h>
#include <string.h>

void af_mob__vid_send_ctl(af_mob_session_t *sess, uint8_t type, uint32_t loss_permille)
{
  uint8_t plain[AF_DP_VID_CTL_LEN];
  uint8_t wire[AF_MOB_VID_CTL_WIRE_LEN];
  uint8_t nonce[AF_DP_AEAD_NONCE_LEN];
  af_dp_vid_ctl_t ctl;
  uint64_t seq = 0u;
  int fd = -1;
  bool sealed = false;

  if (NULL == sess)
    return;
  ctl.type = type;
  ctl.loss_permille = (loss_permille > 1000u) ? 1000u : loss_permille;
  if (AF_DP_OK != af_dp_vid_ctl_encode(plain, &ctl))
    return;

  pthread_mutex_lock(&sess->vid_mtx);
  if (!sess->vid_ready || (sess->vid_tx_seq >= AF_DP_SEQ_MAX_SAFE))
  {
    pthread_mutex_unlock(&sess->vid_mtx);
    af_mob_wipe(plain, sizeof(plain));
    return;
  }
  seq = ++sess->vid_tx_seq;
  fd = sess->vid_fd;
  if (AF_DP_OK == af_dp_udp_outer_encode(wire, sess->sid_be8, seq))
  {
    af_dp_aead_nonce(nonce, AF_DP_DIR_VID_I2M, seq);
    if (AF_MOB_OK == af_mob_aead_encrypt(sess->keys.vid_auth, nonce, wire, AF_DP_UDP_OUTER_LEN,
                                         plain, sizeof(plain), wire + AF_DP_UDP_OUTER_LEN,
                                         wire + AF_DP_UDP_OUTER_LEN + sizeof(plain)))
    {
      af_mob__send_udp_locked(sess, fd, &sess->vid_peer, sess->vid_peer_len, wire, sizeof(wire));
      sealed = true;
    }
  }
  pthread_mutex_unlock(&sess->vid_mtx);
  if (sealed)
    af_mob__emit_relay_tx(sess, AF_MOB_RELAY_CH_VIDEO, 0u, wire, sizeof(wire));
  af_mob_wipe(plain, sizeof(plain));
  af_mob_wipe(nonce, sizeof(nonce));
}

static bool vid_check_bounds(const uint8_t *plain, size_t plain_len)
{
  af_dp_vid_chunk_hdr_t ch;
  if (AF_DP_OK != af_dp_vid_chunk_hdr_decode(&ch, plain, plain_len))
    return false;
  if ((ch.frame_len > AF_DP_VID_PAYLOAD_MAX) || (0u == ch.data_cnt) ||
      (ch.data_cnt > AF_DP_VID_MAX_DATA_CHUNKS) || (ch.fec_cnt > AF_DP_VID_FEC_MAX))
    return false;
  if ((AF_DP_VID_PKT_DATA == ch.pkt_kind) && (ch.chunk_idx >= ch.data_cnt))
    return false;
  if ((AF_DP_VID_PKT_FEC == ch.pkt_kind) && (ch.chunk_idx >= ch.fec_cnt))
    return false;
  return true;
}

static bool vid_update_stats_locked(af_mob_session_t *sess)
{
  uint64_t tot = (uint64_t)sess->vid_rx.total_frames_ok + (uint64_t)sess->vid_rx.total_frames_lost;
  uint32_t loss =
      (tot > 0u) ? (uint32_t)(((uint64_t)sess->vid_rx.total_frames_lost * 1000ull) / tot) : 0u;
  atomic_store(&sess->m_vid_fec_rec, (uint64_t)sess->vid_rx.total_fec_recovered);
  atomic_store(&sess->m_vid_frames_ok, (uint64_t)sess->vid_rx.total_frames_ok);
  atomic_store(&sess->m_vid_frames_lost, (uint64_t)sess->vid_rx.total_frames_lost);
  atomic_store(&sess->m_loss_permille, loss);
  if (sess->vid_rx.evicted_incomplete)
  {
    uint64_t now_ms = af_mob__now_ms();
    if ((0u == sess->last_idr_req_ms) || ((now_ms - sess->last_idr_req_ms) >= 300ull))
    {
      sess->last_idr_req_ms = now_ms;
      return true;
    }
  }
  return false;
}

static void vid_deliver_frame_callbacks(af_mob_session_t *sess, uint32_t out_seq,
                                        uint32_t out_flags, uint64_t out_cap_us,
                                        uint8_t *frame_copy, uint32_t out_len)
{
  bool size_changed = false;
  uint16_t new_w = 0u;
  uint16_t new_h = 0u;

  if (0u != (out_flags & AF_VFLAG_CONFIG))
  {
    af_dp_vid_config_t cfg;
    if (AF_DP_OK == af_dp_vid_config_decode(&cfg, frame_copy, out_len))
    {
      pthread_mutex_lock(&sess->state_mtx);
      if ((cfg.width > 0u) && (cfg.height > 0u) &&
          ((cfg.width != sess->width) || (cfg.height != sess->height)))
      {
        sess->width = cfg.width;
        sess->height = cfg.height;
        new_w = cfg.width;
        new_h = cfg.height;
        size_changed = true;
      }
      pthread_mutex_unlock(&sess->state_mtx);
      if (NULL != sess->cbs.on_video_config)
        sess->cbs.on_video_config(sess->cbs.user_data, &cfg, out_flags);
      if (size_changed && (NULL != sess->cbs.on_video_size_changed))
        sess->cbs.on_video_size_changed(sess->cbs.user_data, new_w, new_h);
    }
  }
  if (NULL != sess->cbs.on_video_frame)
    sess->cbs.on_video_frame(sess->cbs.user_data, out_seq, out_flags, out_cap_us, frame_copy,
                             out_len);
  af_mob__free(frame_copy);
}

int af_mob__vid_feed_wire(af_mob_session_t *sess, const uint8_t *wire, size_t len)
{
  uint8_t sid[8];
  uint8_t nonce[AF_DP_AEAD_NONCE_LEN];
  uint8_t plain[AF_DP_VID_PLAIN_MAX];
  uint64_t seq = 0u;
  size_t plain_len = 0u;
  int is_newest = 0;
  int rc = AF_MOB_OK;
  af_dp_replay_t tmp_replay;
  af_dp_vid_rx_slot_t *ready = NULL;
  bool peer_bye = false;
  bool trigger_idr = false;
  bool first_frame = false;
  uint32_t out_seq = 0u;
  uint32_t out_flags = 0u;
  uint64_t out_cap_us = 0u;
  uint32_t out_len = 0u;
  uint8_t *frame_copy = NULL;

  if ((NULL == sess) || (NULL == wire) || (len < AF_MOB_VID_CTL_WIRE_LEN) ||
      (len > AF_DP_VID_UDP_MTU))
    return AF_MOB_ERR_ARG;
  if (AF_DP_OK != af_dp_udp_outer_decode(sid, &seq, wire))
    return AF_MOB_ERR_FORMAT;
  if ((0u == seq) || (seq >= AF_DP_SEQ_MAX_SAFE))
    return AF_MOB_ERR_REPLAY;

  plain_len = len - AF_DP_UDP_OUTER_LEN - AF_DP_AEAD_TAG_LEN;
  if (plain_len > sizeof(plain))
    return AF_MOB_ERR_FORMAT;

  pthread_mutex_lock(&sess->vid_mtx);
  if (!sess->vid_ready || atomic_load(&sess->stopping_atomic) || (NULL == sess->vid_slot0) ||
      (NULL == sess->vid_slot1) || (NULL == sess->vid_rx.slots[0].data_buf) ||
      (NULL == sess->vid_rx.slots[1].data_buf))
  {
    pthread_mutex_unlock(&sess->vid_mtx);
    return AF_MOB_ERR_STATE;
  }
  if (!af_mob__const_eq(sid, sess->sid_be8, sizeof(sid)))
  {
    pthread_mutex_unlock(&sess->vid_mtx);
    return AF_MOB_ERR_ARG;
  }

  af_dp_aead_nonce(nonce, AF_DP_DIR_VID_M2I, seq);
  if (AF_MOB_OK != af_mob_aead_decrypt(sess->keys.vid_auth, nonce, wire, AF_DP_UDP_OUTER_LEN,
                                       wire + AF_DP_UDP_OUTER_LEN, plain_len,
                                       wire + AF_DP_UDP_OUTER_LEN + plain_len, plain))
  {
    atomic_fetch_add(&sess->m_aead_err, 1u);
    pthread_mutex_unlock(&sess->vid_mtx);
    af_mob_wipe(nonce, sizeof(nonce));
    return AF_MOB_ERR_AEAD;
  }
  af_mob_wipe(nonce, sizeof(nonce));

  tmp_replay = sess->vid_replay;
  if (AF_DP_OK != af_dp_replay_check(&tmp_replay, seq, &is_newest))
  {
    pthread_mutex_unlock(&sess->vid_mtx);
    af_mob_wipe(plain, plain_len);
    return AF_MOB_ERR_REPLAY;
  }
  sess->vid_replay = tmp_replay;
  atomic_fetch_add(&sess->m_vid_rx_pkts, 1u);

  if (AF_DP_VID_CTL_LEN == plain_len)
  {
    af_dp_vid_ctl_t ctl;
    if ((AF_DP_OK == af_dp_vid_ctl_decode(&ctl, plain, plain_len)) &&
        (AF_DP_VID_CTL_BYE == ctl.type))
      peer_bye = true;
    pthread_mutex_unlock(&sess->vid_mtx);
    af_mob_wipe(plain, plain_len);
    if (peer_bye)
    {
      atomic_store(&sess->worker_stop_req, true);
      af_mob__set_state(sess, AF_MOB_ST_CLOSED, 0, "peer_bye");
    }
    return AF_MOB_OK;
  }

  if ((len < AF_MOB_VID_MIN_DATA_WIRE) || !vid_check_bounds(plain, plain_len))
  {
    pthread_mutex_unlock(&sess->vid_mtx);
    af_mob_wipe(plain, plain_len);
    return AF_MOB_ERR_FORMAT;
  }

  rc = af_dp_vid_rx_push(&sess->vid_rx, plain, plain_len, &ready);
  af_mob_wipe(plain, plain_len);
  trigger_idr = vid_update_stats_locked(sess);

  if ((AF_DP_VID_RX_READY == rc) && (NULL != ready) && (ready->frame_len > 0u))
  {
    if (0u != (ready->flags & AF_VFLAG_CONFIG))
    {
      af_dp_vid_config_t tmp_cfg;
      if (AF_DP_OK != af_dp_vid_config_decode(&tmp_cfg, ready->data_buf, ready->frame_len))
      {
        pthread_mutex_unlock(&sess->vid_mtx);
        return AF_MOB_ERR_FORMAT;
      }
    }
    out_seq = ready->frame_seq;
    out_flags = ready->flags;
    out_cap_us = ready->capture_us;
    out_len = ready->frame_len;
    frame_copy = (uint8_t *)af_mob__calloc(1u, out_len);
    if (NULL != frame_copy)
      memcpy(frame_copy, ready->data_buf, out_len);
    atomic_fetch_add(&sess->m_fps_window_frames, 1u);
    if (!sess->first_frame_seen)
    {
      sess->first_frame_seen = true;
      first_frame = true;
    }
  }
  pthread_mutex_unlock(&sess->vid_mtx);

  if (trigger_idr)
    af_mob_req_idr(sess);
  if (NULL != frame_copy)
    vid_deliver_frame_callbacks(sess, out_seq, out_flags, out_cap_us, frame_copy, out_len);
  if (first_frame)
    af_mob__set_state(sess, AF_MOB_ST_STREAMING, 0, "first_frame");

  return (rc < 0) ? AF_MOB_ERR_FORMAT : AF_MOB_OK;
}

void *af_mob__vid_thread(void *arg)
{
  af_mob_session_t *sess = (af_mob_session_t *)arg;
  uint8_t rx_buf[AF_DP_VID_UDP_MTU + 64u];
  uint64_t last_ka_ms = 0u;

  af_mob__vid_send_ctl(sess, AF_DP_VID_CTL_HELLO, 0u);
  last_ka_ms = af_mob__now_ms();
  sess->last_metrics_ms = last_ka_ms;

  while (!atomic_load(&sess->worker_stop_req))
  {
    int fd = -1;
    uint64_t now_ms = 0u;

    pthread_mutex_lock(&sess->vid_mtx);
    fd = sess->vid_fd;
    pthread_mutex_unlock(&sess->vid_mtx);

    if (fd >= 0)
    {
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if ((poll(&pfd, 1, 20) > 0) && (0 != (pfd.revents & POLLIN)))
      {
        for (;;)
        {
          ssize_t n = recvfrom(fd, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
          if (n <= 0)
            break;
          (void)af_mob__vid_feed_wire(sess, rx_buf, (size_t)n);
        }
      }
    }
    else
    {
      (void)poll(NULL, 0, 20);
    }

    if (atomic_load(&sess->worker_stop_req))
      break;

    now_ms = af_mob__now_ms();
    if ((now_ms - last_ka_ms) >= 1000ull)
    {
      last_ka_ms = now_ms;
      af_mob__vid_send_ctl(sess, AF_DP_VID_CTL_KEEPALIVE, atomic_load(&sess->m_loss_permille));
    }
    if ((now_ms - sess->last_metrics_ms) >= 1000ull)
    {
      uint64_t dt_ms = now_ms - sess->last_metrics_ms;
      uint64_t frames = atomic_exchange(&sess->m_fps_window_frames, 0u);
      uint32_t fps = (dt_ms > 0u) ? (uint32_t)((frames * 1000ull) / dt_ms) : 0u;
      af_mob_metrics_st snap;
      sess->last_metrics_ms = now_ms;
      atomic_store(&sess->m_fps, fps);
      if (NULL != sess->cbs.on_metrics)
      {
        af_mob_get_metrics(sess, &snap);
        sess->cbs.on_metrics(sess->cbs.user_data, &snap);
      }
    }
  }
  return NULL;
}
