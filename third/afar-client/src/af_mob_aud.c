/**
 ******************************************************************************
 * @file    af_mob_aud.c
 * @brief   T_aud AEAD audio RX/TX + jitter reorder (Opus callback + PLC).
 ******************************************************************************
 */

#include "af_mob_internal.h"

#include <poll.h>
#include <string.h>

#define AF_MOB_AUD_MIN_WIRE (AF_DP_UDP_OUTER_LEN + AF_DP_AUD_CTL_LEN + AF_DP_AEAD_TAG_LEN)

static int aud_send_enc_locked(af_mob_session_t *sess, const uint8_t *plain, size_t plain_len,
                               uint8_t out_wire[AF_DP_UDP_MTU_MAX], size_t *out_wire_len)
{
  uint8_t nonce[AF_DP_AEAD_NONCE_LEN];
  size_t wire_len = AF_DP_UDP_OUTER_LEN + plain_len + AF_DP_AEAD_TAG_LEN;
  uint64_t seq = 0u;

  *out_wire_len = 0u;
  if (!sess->aud_ready || (wire_len > AF_DP_UDP_MTU_MAX) ||
      (sess->aud_tx_seq >= AF_DP_SEQ_MAX_SAFE))
    return AF_MOB_ERR_STATE;
  seq = ++sess->aud_tx_seq;
  if (AF_DP_OK != af_dp_udp_outer_encode(out_wire, sess->sid_be8, seq))
    return AF_MOB_ERR_FORMAT;
  af_dp_aead_nonce(nonce, AF_DP_DIR_AUD_I2M, seq);
  if (AF_MOB_OK != af_mob_aead_encrypt(sess->keys.aud_i2m, nonce, out_wire, AF_DP_UDP_OUTER_LEN,
                                       plain, plain_len, out_wire + AF_DP_UDP_OUTER_LEN,
                                       out_wire + AF_DP_UDP_OUTER_LEN + plain_len))
  {
    af_mob_wipe(nonce, sizeof(nonce));
    return AF_MOB_ERR_AEAD;
  }
  af_mob_wipe(nonce, sizeof(nonce));
  af_mob__send_udp_locked(sess, sess->aud_fd, &sess->aud_peer, sess->aud_peer_len, out_wire,
                          wire_len);
  *out_wire_len = wire_len;
  return AF_MOB_OK;
}

void af_mob__aud_send_ctl(af_mob_session_t *sess, uint8_t op)
{
  uint8_t plain[AF_DP_AUD_CTL_LEN];
  uint8_t wire[AF_DP_UDP_MTU_MAX];
  size_t wire_len = 0u;
  af_dp_aud_ctl_t ctl;

  if (NULL == sess)
    return;
  memset(&ctl, 0, sizeof(ctl));
  ctl.op = op;
  ctl.state_flags = (uint8_t)((atomic_load(&sess->audio_down) ? AF_AUD_STATE_DOWN_ON : 0u) |
                              (atomic_load(&sess->audio_up) ? AF_AUD_STATE_UP_ON : 0u));
  ctl.status_code = (uint8_t)AF_AUD_STATUS_OK;

  pthread_mutex_lock(&sess->aud_mtx);
  if (sess->aud_ready)
  {
    ctl.ctl_seq = ++sess->aud_ctl_seq;
    if (AF_DP_OK == af_dp_aud_ctl_encode(plain, &ctl))
      (void)aud_send_enc_locked(sess, plain, sizeof(plain), wire, &wire_len);
  }
  pthread_mutex_unlock(&sess->aud_mtx);
  if (wire_len > 0u)
    af_mob__emit_relay_tx(sess, AF_MOB_RELAY_CH_AUDIO, 0u, wire, wire_len);
  af_mob_wipe(plain, sizeof(plain));
}

void af_mob_set_audio(af_mob_session_t *sess, bool down, bool up)
{
  if (NULL == sess)
    return;
  atomic_store(&sess->audio_down, down);
  atomic_store(&sess->audio_up, up);
  af_mob__aud_send_ctl(sess, AF_AUD_CTL_SET_STATE);
}

int af_mob_push_mic_opus(af_mob_session_t *sess, const uint8_t *opus, uint32_t len,
                         uint16_t samples)
{
  uint32_t idx = 0u;
  if ((NULL == sess) || (NULL == opus) || (0u == len) || (len > AF_DP_AUD_PAYLOAD_MAX) ||
      (samples < AF_DP_AUD_MIN_SAMPLES) || (samples > AF_DP_AUD_MAX_SAMPLES))
    return AF_MOB_ERR_ARG;
  if (!atomic_load(&sess->audio_up))
    return AF_MOB_OK;

  pthread_mutex_lock(&sess->aud_mtx);
  if (sess->mic_count >= AF_MOB_MIC_Q_CAP)
  {
    sess->mic_head = (sess->mic_head + 1u) % AF_MOB_MIC_Q_CAP;
    sess->mic_count--;
  }
  idx = (sess->mic_head + sess->mic_count) % AF_MOB_MIC_Q_CAP;
  memcpy(sess->mic_q[idx].opus, opus, len);
  sess->mic_q[idx].len = (uint16_t)len;
  sess->mic_q[idx].samples = samples;
  sess->mic_count++;
  pthread_mutex_unlock(&sess->aud_mtx);
  return AF_MOB_OK;
}

static uint32_t aud_seq_next(uint32_t s)
{
  return (0u == (s + 1u)) ? 1u : (s + 1u);
}

static bool aud_pop_one_locked(af_mob_session_t *sess, af_dp_aud_data_hdr_t *out_hdr,
                               uint8_t out_opus[AF_DP_AUD_PAYLOAD_MAX], uint32_t *out_len,
                               bool *out_plc)
{
  uint32_t seq = sess->aud_next_seq;
  af_mob_aud_jit_slot_st *slot = &sess->aud_jit[seq & AF_MOB_AUD_JIT_MASK];

  sess->aud_next_seq = aud_seq_next(seq);
  if (slot->used && (slot->hdr.seq == seq))
  {
    slot->used = false;
    *out_hdr = slot->hdr;
    *out_len = (uint32_t)slot->opus_len;
    if (slot->opus_len > 0u)
      memcpy(out_opus, slot->opus, slot->opus_len);
    *out_plc = false;
    return true;
  }
  memset(out_hdr, 0, sizeof(*out_hdr));
  out_hdr->seq = seq;
  out_hdr->channels = 2u;
  out_hdr->sample_count = 960u;
  *out_len = 0u;
  *out_plc = true;
  return true;
}

int af_mob__aud_feed_wire(af_mob_session_t *sess, const uint8_t *wire, size_t len)
{
  uint8_t sid[8];
  uint8_t nonce[AF_DP_AEAD_NONCE_LEN];
  uint8_t plain[AF_DP_UDP_MTU_MAX];
  uint64_t seq = 0u;
  size_t plain_len = 0u;
  int is_newest = 0;
  af_dp_replay_t tmp_replay;
  uint8_t pkt_type = 0u;
  af_dp_aud_data_hdr_t emit_hdrs[AF_MOB_AUD_JIT_SLOTS];
  uint8_t emit_opus[AF_MOB_AUD_JIT_SLOTS][AF_DP_AUD_PAYLOAD_MAX];
  uint32_t emit_lens[AF_MOB_AUD_JIT_SLOTS];
  bool emit_plcs[AF_MOB_AUD_JIT_SLOTS];
  uint32_t emit_cnt = 0u;
  uint32_t i = 0u;

  if ((NULL == sess) || (NULL == wire) || (len < AF_MOB_AUD_MIN_WIRE) || (len > AF_DP_UDP_MTU_MAX))
    return AF_MOB_ERR_ARG;
  if (AF_DP_OK != af_dp_udp_outer_decode(sid, &seq, wire))
    return AF_MOB_ERR_FORMAT;
  if ((0u == seq) || (seq >= AF_DP_SEQ_MAX_SAFE))
    return AF_MOB_ERR_REPLAY;

  plain_len = len - AF_DP_UDP_OUTER_LEN - AF_DP_AEAD_TAG_LEN;
  if (plain_len > sizeof(plain))
    return AF_MOB_ERR_FORMAT;

  pthread_mutex_lock(&sess->aud_mtx);
  if (!sess->aud_ready || atomic_load(&sess->stopping_atomic))
  {
    pthread_mutex_unlock(&sess->aud_mtx);
    return AF_MOB_ERR_STATE;
  }
  if (!af_mob__const_eq(sid, sess->sid_be8, sizeof(sid)))
  {
    pthread_mutex_unlock(&sess->aud_mtx);
    return AF_MOB_ERR_ARG;
  }

  af_dp_aead_nonce(nonce, AF_DP_DIR_AUD_M2I, seq);
  if (AF_MOB_OK != af_mob_aead_decrypt(sess->keys.aud_m2i, nonce, wire, AF_DP_UDP_OUTER_LEN,
                                       wire + AF_DP_UDP_OUTER_LEN, plain_len,
                                       wire + AF_DP_UDP_OUTER_LEN + plain_len, plain))
  {
    atomic_fetch_add(&sess->m_aead_err, 1u);
    pthread_mutex_unlock(&sess->aud_mtx);
    af_mob_wipe(nonce, sizeof(nonce));
    return AF_MOB_ERR_AEAD;
  }
  af_mob_wipe(nonce, sizeof(nonce));

  tmp_replay = sess->aud_replay;
  if (AF_DP_OK != af_dp_replay_check(&tmp_replay, seq, &is_newest))
  {
    pthread_mutex_unlock(&sess->aud_mtx);
    af_mob_wipe(plain, plain_len);
    return AF_MOB_ERR_REPLAY;
  }
  sess->aud_replay = tmp_replay;

  pkt_type = af_dp_aud_peek_type(plain, plain_len);
  if (AF_AUD_PKT_DATA == pkt_type)
  {
    af_dp_aud_data_hdr_t hdr;
    const uint8_t *opus = NULL;
    size_t opus_len = 0u;
    if (AF_DP_OK == af_dp_aud_data_decode(&hdr, plain, plain_len, &opus, &opus_len))
    {
      if ((!sess->aud_seq_init) || (0u != (hdr.flags & AF_AUD_FLAG_DISCONTINUITY)) ||
          ((int32_t)(hdr.seq - sess->aud_next_seq) >= 32))
      {
        memset(sess->aud_jit, 0, sizeof(sess->aud_jit));
        sess->aud_next_seq = hdr.seq;
        sess->aud_newest_seq = hdr.seq;
        sess->aud_seq_init = true;
      }
      if ((int32_t)(hdr.seq - sess->aud_next_seq) >= 0)
      {
        while (((int32_t)(hdr.seq - sess->aud_next_seq) >= (int32_t)AF_MOB_AUD_JIT_SLOTS) &&
               (emit_cnt < AF_MOB_AUD_JIT_SLOTS))
        {
          (void)aud_pop_one_locked(sess, &emit_hdrs[emit_cnt], emit_opus[emit_cnt],
                                   &emit_lens[emit_cnt], &emit_plcs[emit_cnt]);
          emit_cnt++;
        }
        {
          af_mob_aud_jit_slot_st *slot = &sess->aud_jit[hdr.seq & AF_MOB_AUD_JIT_MASK];
          slot->used = true;
          slot->hdr = hdr;
          slot->opus_len = (uint16_t)opus_len;
          if ((opus_len > 0u) && (NULL != opus))
            memcpy(slot->opus, opus, opus_len);
        }
        if ((int32_t)(hdr.seq - sess->aud_newest_seq) > 0)
          sess->aud_newest_seq = hdr.seq;
        while (sess->aud_seq_init && (emit_cnt < AF_MOB_AUD_JIT_SLOTS))
        {
          int32_t span = (int32_t)(sess->aud_newest_seq - sess->aud_next_seq) + 1;
          uint32_t idx = sess->aud_next_seq & AF_MOB_AUD_JIT_MASK;
          bool ready =
              sess->aud_jit[idx].used && (sess->aud_jit[idx].hdr.seq == sess->aud_next_seq);
          if ((span < (int32_t)AF_MOB_AUD_JIT_TARGET) ||
              (!ready && (span < (int32_t)AF_MOB_AUD_JIT_MAX)))
            break;
          (void)aud_pop_one_locked(sess, &emit_hdrs[emit_cnt], emit_opus[emit_cnt],
                                   &emit_lens[emit_cnt], &emit_plcs[emit_cnt]);
          emit_cnt++;
        }
      }
    }
  }
  pthread_mutex_unlock(&sess->aud_mtx);
  af_mob_wipe(plain, plain_len);

  if (atomic_load(&sess->audio_down) && (NULL != sess->cbs.on_audio_opus))
  {
    for (i = 0u; i < emit_cnt; i++)
      sess->cbs.on_audio_opus(sess->cbs.user_data, &emit_hdrs[i],
                              (emit_lens[i] > 0u) ? emit_opus[i] : NULL, emit_lens[i],
                              emit_plcs[i]);
  }
  return AF_MOB_OK;
}

void *af_mob__aud_thread(void *arg)
{
  af_mob_session_t *sess = (af_mob_session_t *)arg;
  uint8_t rx_buf[AF_DP_UDP_MTU_MAX + 64u];
  uint64_t last_ka_ms = 0u;

  af_mob__aud_send_ctl(sess, AF_AUD_CTL_HELLO);
  last_ka_ms = af_mob__now_ms();

  while (!atomic_load(&sess->worker_stop_req))
  {
    int fd = -1;
    uint64_t now_ms = 0u;

    pthread_mutex_lock(&sess->aud_mtx);
    fd = sess->aud_fd;
    pthread_mutex_unlock(&sess->aud_mtx);

    if (fd >= 0)
    {
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if ((poll(&pfd, 1, 15) > 0) && (0 != (pfd.revents & POLLIN)))
      {
        for (;;)
        {
          ssize_t n = recvfrom(fd, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
          if (n <= 0)
            break;
          (void)af_mob__aud_feed_wire(sess, rx_buf, (size_t)n);
        }
      }
    }
    else
    {
      (void)poll(NULL, 0, 15);
    }

    if (atomic_load(&sess->worker_stop_req))
      break;

    /* Drain uplink mic Opus frames */
    for (;;)
    {
      af_mob_mic_item_st item;
      uint8_t plain[AF_DP_UDP_MTU_MAX];
      uint8_t wire[AF_DP_UDP_MTU_MAX];
      size_t plain_len = sizeof(plain);
      size_t wire_len = 0u;
      af_dp_aud_data_hdr_t hdr;
      bool has_item = false;

      pthread_mutex_lock(&sess->aud_mtx);
      if (sess->aud_ready && (sess->mic_count > 0u))
      {
        item = sess->mic_q[sess->mic_head];
        sess->mic_head = (sess->mic_head + 1u) % AF_MOB_MIC_Q_CAP;
        sess->mic_count--;
        has_item = true;

        memset(&hdr, 0, sizeof(hdr));
        hdr.flags = (uint8_t)AF_AUD_FLAG_MONO;
        hdr.channels = 1u;
        hdr.sample_count = item.samples;
        hdr.seq = ++sess->aud_mic_seq;
        hdr.capture_us = af_mob__now_us();

        if (AF_DP_OK == af_dp_aud_data_encode(&hdr, item.opus, item.len, plain, &plain_len))
        {
          (void)aud_send_enc_locked(sess, plain, plain_len, wire, &wire_len);
          af_mob_wipe(plain, plain_len);
        }
      }
      pthread_mutex_unlock(&sess->aud_mtx);

      if (!has_item)
        break;
      if (wire_len > 0u)
        af_mob__emit_relay_tx(sess, AF_MOB_RELAY_CH_AUDIO, 0u, wire, wire_len);
    }

    now_ms = af_mob__now_ms();
    if ((now_ms - last_ka_ms) >= 1000ull)
    {
      last_ka_ms = now_ms;
      af_mob__aud_send_ctl(sess, AF_AUD_CTL_KEEPALIVE);
    }
  }
  return NULL;
}
