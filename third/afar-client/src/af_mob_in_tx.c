/**
 ******************************************************************************
 * @file    af_mob_in_tx.c
 * @brief   T_in_tx 120Hz (8ms) coalescing input sender, 25ms TXQ retransmit,
 *          1s RTT ping/pong, UTF-8 text/clipboard chunking, touch 0..9 clamp.
 ******************************************************************************
 */

#include "af_mob_internal.h"

#include <math.h>
#include <poll.h>
#include <string.h>

#define AF_MOB_IN_MIN_WIRE (AF_DP_UDP_OUTER_LEN + AF_DP_IN_HDR_LEN + AF_DP_AEAD_TAG_LEN)

static float clamp_norm(float v)
{
  if (!isfinite(v) || (v < 0.0f))
    return 0.0f;
  if (v > 1.0f)
    return 1.0f;
  return v;
}

static float clamp_tilt(float v)
{
  if (!isfinite(v))
    return 0.0f;
  if (v < -1.0f)
    return -1.0f;
  if (v > 1.0f)
    return 1.0f;
  return v;
}

static uint8_t clamp_touch_id(uint8_t contact_id)
{
  if (contact_id >= (uint8_t)AF_DP_TOUCH_MAX_CONTACTS)
    return (uint8_t)(AF_DP_TOUCH_MAX_CONTACTS - 1u);
  return contact_id;
}

static uint32_t utf8_chunk_len(const char *s, uint32_t rem, uint32_t max_chunk)
{
  uint32_t end = max_chunk;
  if ((NULL == s) || (0u == rem) || (0u == max_chunk))
    return 0u;
  if (rem <= max_chunk)
    return rem;
  while ((end > 0u) && (0x80u == (((uint8_t)s[end]) & 0xC0u)))
    end--;
  return (end > 0u) ? end : max_chunk;
}

static int seal_send_in_locked(af_mob_session_t *sess, const af_dp_in_pkt_t *pkt,
                               uint8_t out_wire[AF_DP_UDP_MTU_MAX], size_t *out_wire_len)
{
  uint8_t plain[AF_DP_IN_PLAIN_MAX];
  uint8_t nonce[AF_DP_AEAD_NONCE_LEN];
  size_t plain_len = 0u;
  uint64_t seq = 0u;
  int rc = AF_MOB_ERR_SYS;

  *out_wire_len = 0u;
  if (!sess->in_ready || (sess->in_tx_seq >= AF_DP_SEQ_MAX_SAFE))
    return AF_MOB_ERR_STATE;
  if (AF_DP_OK != af_dp_in_encode(pkt, plain, sizeof(plain), &plain_len))
    return AF_MOB_ERR_ARG;

  seq = ++sess->in_tx_seq;
  if (AF_DP_OK == af_dp_udp_outer_encode(out_wire, sess->sid_be8, seq))
  {
    af_dp_aead_nonce(nonce, AF_DP_DIR_I2M, seq);
    if (AF_MOB_OK == af_mob_aead_encrypt(sess->keys.in_i2m, nonce, out_wire, AF_DP_UDP_OUTER_LEN,
                                         plain, plain_len, out_wire + AF_DP_UDP_OUTER_LEN,
                                         out_wire + AF_DP_UDP_OUTER_LEN + plain_len))
    {
      size_t wire_len = AF_DP_UDP_OUTER_LEN + plain_len + AF_DP_AEAD_TAG_LEN;
      af_mob__send_udp_locked(sess, sess->in_fd, &sess->in_peer, sess->in_peer_len, out_wire,
                              wire_len);
      *out_wire_len = wire_len;
      atomic_fetch_add(&sess->m_in_tx_pkts, 1u);
      rc = AF_MOB_OK;
    }
  }
  af_mob_wipe(plain, sizeof(plain));
  af_mob_wipe(nonce, sizeof(nonce));
  return rc;
}

void af_mob__in_send_release_all_burst(af_mob_session_t *sess)
{
  af_dp_in_pkt_t pkt;
  uint8_t wires[3][AF_DP_UDP_MTU_MAX];
  size_t wlens[3] = {0u, 0u, 0u};
  int i = 0;

  if (NULL == sess)
    return;
  memset(&pkt, 0, sizeof(pkt));
  pkt.hdr.ver = (uint8_t)AF_DP_IN_VER;
  pkt.hdr.flags = (uint8_t)AF_IN_FLAG_RELEASE_ALL;

  pthread_mutex_lock(&sess->in_mtx);
  if (sess->in_ready)
  {
    pkt.hdr.cum_dx = sess->cum_dx;
    pkt.hdr.cum_dy = sess->cum_dy;
    pkt.hdr.cum_wx = sess->cum_wx;
    pkt.hdr.cum_wy = sess->cum_wy;
    pkt.hdr.client_us = af_mob__now_us();
    for (i = 0; i < 3; i++)
      (void)seal_send_in_locked(sess, &pkt, wires[i], &wlens[i]);
  }
  pthread_mutex_unlock(&sess->in_mtx);

  for (i = 0; i < 3; i++)
  {
    if (wlens[i] > 0u)
      af_mob__emit_relay_tx(sess, AF_MOB_RELAY_CH_INPUT, pkt.hdr.flags, wires[i], wlens[i]);
  }
}

int af_mob__in_feed_wire(af_mob_session_t *sess, const uint8_t *wire, size_t len)
{
  uint8_t sid[8];
  uint8_t nonce[AF_DP_AEAD_NONCE_LEN];
  uint8_t plain[AF_DP_IN_PLAIN_MAX];
  uint64_t seq = 0u;
  size_t plain_len = 0u;
  int is_newest = 0;
  af_dp_replay_t tmp_replay;
  af_dp_in_pkt_t pkt;
  bool sec_changed = false;
  bool sec_active = false;
  uint8_t i = 0u;

  if ((NULL == sess) || (NULL == wire) || (len < AF_MOB_IN_MIN_WIRE) || (len > AF_DP_UDP_MTU_MAX))
    return AF_MOB_ERR_ARG;
  if (AF_DP_OK != af_dp_udp_outer_decode(sid, &seq, wire))
    return AF_MOB_ERR_FORMAT;
  if ((0u == seq) || (seq >= AF_DP_SEQ_MAX_SAFE))
    return AF_MOB_ERR_REPLAY;

  plain_len = len - AF_DP_UDP_OUTER_LEN - AF_DP_AEAD_TAG_LEN;
  if (plain_len > sizeof(plain))
    return AF_MOB_ERR_FORMAT;

  pthread_mutex_lock(&sess->in_mtx);
  if (!sess->in_ready || atomic_load(&sess->stopping_atomic))
  {
    pthread_mutex_unlock(&sess->in_mtx);
    return AF_MOB_ERR_STATE;
  }
  if (!af_mob__const_eq(sid, sess->sid_be8, sizeof(sid)))
  {
    pthread_mutex_unlock(&sess->in_mtx);
    return AF_MOB_ERR_ARG;
  }

  af_dp_aead_nonce(nonce, AF_DP_DIR_M2I, seq);
  if (AF_MOB_OK != af_mob_aead_decrypt(sess->keys.ctl_m2i, nonce, wire, AF_DP_UDP_OUTER_LEN,
                                       wire + AF_DP_UDP_OUTER_LEN, plain_len,
                                       wire + AF_DP_UDP_OUTER_LEN + plain_len, plain))
  {
    atomic_fetch_add(&sess->m_aead_err, 1u);
    pthread_mutex_unlock(&sess->in_mtx);
    af_mob_wipe(nonce, sizeof(nonce));
    return AF_MOB_ERR_AEAD;
  }
  af_mob_wipe(nonce, sizeof(nonce));

  tmp_replay = sess->in_replay;
  if (AF_DP_OK != af_dp_replay_check(&tmp_replay, seq, &is_newest))
  {
    pthread_mutex_unlock(&sess->in_mtx);
    af_mob_wipe(plain, plain_len);
    return AF_MOB_ERR_REPLAY;
  }
  sess->in_replay = tmp_replay;

  if (AF_DP_OK == af_dp_in_decode(&pkt, plain, plain_len))
  {
    af_dp_txq_ack(&sess->in_txq, pkt.hdr.ack_ev_seq);
    if ((0u != (pkt.hdr.flags & AF_IN_FLAG_PING_PONG)) && (pkt.hdr.client_us > 0ull))
    {
      uint64_t now_us = af_mob__now_us();
      if (now_us >= pkt.hdr.client_us)
        atomic_store(&sess->m_rtt_ms, (uint32_t)((now_us - pkt.hdr.client_us) / 1000ull));
    }
    for (i = 0u; i < pkt.hdr.ev_cnt; i++)
    {
      if ((AF_EV_SEC_INPUT == pkt.evs[i].kind) &&
          af_dp_rx_dedup_accept(&sess->in_rx_dedup, pkt.evs[i].ev_seq))
      {
        bool act = (0u != pkt.evs[i].u.sec_input.active);
        if (act != sess->sec_input_active)
        {
          sess->sec_input_active = act;
          sec_changed = true;
          sec_active = act;
        }
      }
    }
  }
  pthread_mutex_unlock(&sess->in_mtx);
  af_mob_wipe(plain, plain_len);

  if (sec_changed && (NULL != sess->cbs.on_sec_input))
    sess->cbs.on_sec_input(sess->cbs.user_data, sec_active);
  return AF_MOB_OK;
}

static bool is_view_only(const af_mob_session_t *sess)
{
  return (AF_MOB_IN_VIEW_ONLY == (af_mob_input_mode_et)atomic_load(&sess->input_mode));
}

int af_mob_push_mouse_abs(af_mob_session_t *sess, float nx, float ny)
{
  if ((NULL == sess) || !isfinite(nx) || !isfinite(ny))
    return AF_MOB_ERR_ARG;
  if (is_view_only(sess))
    return AF_MOB_OK;
  pthread_mutex_lock(&sess->in_mtx);
  sess->abs_nx = clamp_norm(nx);
  sess->abs_ny = clamp_norm(ny);
  sess->abs_dirty = true;
  pthread_mutex_unlock(&sess->in_mtx);
  return AF_MOB_OK;
}

int af_mob_push_mouse_btn(af_mob_session_t *sess, uint8_t btn, bool down, float nx, float ny)
{
  af_dp_ev_t ev;
  int rc = AF_DP_OK;

  if ((NULL == sess) || (btn > 2u) || !isfinite(nx) || !isfinite(ny))
    return AF_MOB_ERR_ARG;
  if (is_view_only(sess))
    return AF_MOB_OK;
  memset(&ev, 0, sizeof(ev));
  ev.kind = (uint8_t)AF_EV_MOUSE_BTN;
  ev.u.btn.btn = btn;
  ev.u.btn.down = down ? 1u : 0u;
  ev.u.btn.has_abs = 1u;
  ev.u.btn.nx = clamp_norm(nx);
  ev.u.btn.ny = clamp_norm(ny);

  pthread_mutex_lock(&sess->in_mtx);
  rc = af_dp_txq_push(&sess->in_txq, &ev, NULL);
  pthread_mutex_unlock(&sess->in_mtx);
  return (AF_DP_OK == rc) ? AF_MOB_OK : AF_MOB_ERR_OVERFLOW;
}

int af_mob_push_mouse_rel_wheel(af_mob_session_t *sess, int32_t dx, int32_t dy, int32_t wx,
                                int32_t wy)
{
  if (NULL == sess)
    return AF_MOB_ERR_ARG;
  if (is_view_only(sess))
    return AF_MOB_OK;
  pthread_mutex_lock(&sess->in_mtx);
  sess->cum_dx += (uint32_t)dx;
  sess->cum_dy += (uint32_t)dy;
  sess->cum_wx += (uint32_t)wx;
  sess->cum_wy += (uint32_t)wy;
  sess->delta_dirty = true;
  pthread_mutex_unlock(&sess->in_mtx);
  return AF_MOB_OK;
}

int af_mob_push_key(af_mob_session_t *sess, uint16_t hid_usage, bool down)
{
  af_dp_ev_t ev;
  int rc = AF_DP_OK;

  if ((NULL == sess) || (0u == hid_usage))
    return AF_MOB_ERR_ARG;
  if (is_view_only(sess))
    return AF_MOB_OK;
  memset(&ev, 0, sizeof(ev));
  ev.kind = (uint8_t)AF_EV_KEY;
  ev.u.key.hid_usage = hid_usage;
  ev.u.key.down = down ? 1u : 0u;

  pthread_mutex_lock(&sess->in_mtx);
  rc = af_dp_txq_push(&sess->in_txq, &ev, NULL);
  pthread_mutex_unlock(&sess->in_mtx);
  return (AF_DP_OK == rc) ? AF_MOB_OK : AF_MOB_ERR_OVERFLOW;
}

int af_mob_push_touch(af_mob_session_t *sess, uint8_t contact_id, uint8_t phase, float nx, float ny)
{
  af_dp_ev_t ev;
  int rc = AF_DP_OK;

  if ((NULL == sess) || !isfinite(nx) || !isfinite(ny) || (phase > (uint8_t)AF_TOUCH_CANCEL))
    return AF_MOB_ERR_ARG;
  if (is_view_only(sess))
    return AF_MOB_OK;
  memset(&ev, 0, sizeof(ev));
  ev.kind = (uint8_t)AF_EV_TOUCH;
  ev.u.touch.contact_id = clamp_touch_id(contact_id);
  ev.u.touch.phase = phase;
  ev.u.touch.nx = clamp_norm(nx);
  ev.u.touch.ny = clamp_norm(ny);

  pthread_mutex_lock(&sess->in_mtx);
  rc = af_dp_txq_push(&sess->in_txq, &ev, NULL);
  pthread_mutex_unlock(&sess->in_mtx);
  return (AF_DP_OK == rc) ? AF_MOB_OK : AF_MOB_ERR_OVERFLOW;
}

int af_mob_push_pencil(af_mob_session_t *sess, uint8_t phase, float nx, float ny, float pressure,
                       float tilt_x, float tilt_y)
{
  af_dp_ev_t ev;
  int rc = AF_DP_OK;

  if ((NULL == sess) || !isfinite(nx) || !isfinite(ny) || !isfinite(pressure) ||
      !isfinite(tilt_x) || !isfinite(tilt_y) || (phase > (uint8_t)AF_PENCIL_CANCEL))
    return AF_MOB_ERR_ARG;
  if (is_view_only(sess))
    return AF_MOB_OK;
  memset(&ev, 0, sizeof(ev));
  ev.kind = (uint8_t)AF_EV_PENCIL;
  ev.u.pencil.phase = phase;
  ev.u.pencil.nx = clamp_norm(nx);
  ev.u.pencil.ny = clamp_norm(ny);
  ev.u.pencil.pressure = clamp_norm(pressure);
  ev.u.pencil.tilt_x = clamp_tilt(tilt_x);
  ev.u.pencil.tilt_y = clamp_tilt(tilt_y);

  pthread_mutex_lock(&sess->in_mtx);
  rc = af_dp_txq_push(&sess->in_txq, &ev, NULL);
  pthread_mutex_unlock(&sess->in_mtx);
  return (AF_DP_OK == rc) ? AF_MOB_OK : AF_MOB_ERR_OVERFLOW;
}

static int push_utf8_chunks(af_mob_session_t *sess, const char *utf8, uint32_t len)
{
  uint32_t off = 0u;
  if ((NULL == sess) || (NULL == utf8) || (0u == len))
    return AF_MOB_ERR_ARG;
  if (NULL != memchr(utf8, '\0', (size_t)len))
    return AF_MOB_ERR_ARG;
  if (is_view_only(sess))
    return AF_MOB_OK;

  pthread_mutex_lock(&sess->in_mtx);
  while (off < len)
  {
    af_dp_ev_t ev;
    uint32_t chunk = utf8_chunk_len(utf8 + off, len - off, AF_DP_TEXT_MAX_BYTES);
    if (0u == chunk)
      break;
    memset(&ev, 0, sizeof(ev));
    ev.kind = (uint8_t)AF_EV_TEXT_COMMIT;
    ev.u.text.utf8_len = (uint16_t)chunk;
    memcpy(ev.u.text.utf8, utf8 + off, chunk);
    if (AF_DP_OK != af_dp_txq_push(&sess->in_txq, &ev, NULL))
    {
      pthread_mutex_unlock(&sess->in_mtx);
      return AF_MOB_ERR_OVERFLOW;
    }
    off += chunk;
  }
  pthread_mutex_unlock(&sess->in_mtx);
  return AF_MOB_OK;
}

int af_mob_push_text(af_mob_session_t *sess, const char *utf8, uint32_t len)
{
  return push_utf8_chunks(sess, utf8, len);
}

int af_mob_push_clipboard(af_mob_session_t *sess, const char *utf8, uint32_t len)
{
  return push_utf8_chunks(sess, utf8, len);
}

void af_mob_req_idr(af_mob_session_t *sess)
{
  if (NULL != sess)
    atomic_store(&sess->req_idr_pending, true);
}

void af_mob_release_all(af_mob_session_t *sess)
{
  if (NULL != sess)
    atomic_store(&sess->release_all_pending, true);
}

void af_mob_set_input_mode(af_mob_session_t *sess, af_mob_input_mode_et mode)
{
  if (NULL == sess)
    return;
  atomic_store(&sess->input_mode, (int)mode);
  if (AF_MOB_IN_VIEW_ONLY == mode)
    atomic_store(&sess->release_all_pending, true);
}

void *af_mob__in_thread(void *arg)
{
  af_mob_session_t *sess = (af_mob_session_t *)arg;
  uint8_t rx_buf[AF_DP_UDP_MTU_MAX + 64u];

  while (!atomic_load(&sess->worker_stop_req))
  {
    int fd = -1;
    uint64_t now_ms = 0u;
    af_dp_in_pkt_t pkt;
    uint8_t tx_wire[AF_DP_UDP_MTU_MAX];
    size_t tx_wire_len = 0u;
    uint8_t tx_flags = 0u;
    bool need_send = false;

    pthread_mutex_lock(&sess->in_mtx);
    fd = sess->in_fd;
    pthread_mutex_unlock(&sess->in_mtx);

    if (fd >= 0)
    {
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if ((poll(&pfd, 1, 8) > 0) && (0 != (pfd.revents & POLLIN)))
      {
        for (;;)
        {
          ssize_t n = recvfrom(fd, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
          if (n <= 0)
            break;
          (void)af_mob__in_feed_wire(sess, rx_buf, (size_t)n);
        }
      }
    }
    else
    {
      (void)poll(NULL, 0, 8);
    }

    if (atomic_load(&sess->worker_stop_req))
      break;

    now_ms = af_mob__now_ms();
    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.ver = (uint8_t)AF_DP_IN_VER;

    pthread_mutex_lock(&sess->in_mtx);
    if (atomic_exchange(&sess->req_idr_pending, false))
    {
      pkt.hdr.flags |= (uint8_t)AF_IN_FLAG_REQ_IDR;
      need_send = true;
    }
    if (atomic_exchange(&sess->release_all_pending, false))
    {
      pkt.hdr.flags |= (uint8_t)AF_IN_FLAG_RELEASE_ALL;
      need_send = true;
    }
    if ((0u == sess->last_ping_ms) || ((now_ms - sess->last_ping_ms) >= 1000ull))
    {
      sess->last_ping_ms = now_ms;
      pkt.hdr.flags |= (uint8_t)AF_IN_FLAG_PING_PONG;
      need_send = true;
    }
    if (sess->delta_dirty)
    {
      sess->delta_dirty = false;
      need_send = true;
    }
    if (sess->abs_dirty)
    {
      af_dp_ev_t ev;
      memset(&ev, 0, sizeof(ev));
      ev.kind = (uint8_t)AF_EV_MOUSE_ABS;
      ev.u.abs.nx = sess->abs_nx;
      ev.u.abs.ny = sess->abs_ny;
      (void)af_dp_txq_push(&sess->in_txq, &ev, NULL);
      pkt.hdr.flags |= (uint8_t)AF_IN_FLAG_HAS_ABS;
      sess->abs_dirty = false;
      need_send = true;
    }
    if (af_dp_txq_pack(&sess->in_txq, now_ms, 25u, &pkt) > 0u)
      need_send = true;

    if (need_send)
    {
      pkt.hdr.cum_dx = sess->cum_dx;
      pkt.hdr.cum_dy = sess->cum_dy;
      pkt.hdr.cum_wx = sess->cum_wx;
      pkt.hdr.cum_wy = sess->cum_wy;
      pkt.hdr.client_us = af_mob__now_us();
      tx_flags = pkt.hdr.flags;
      (void)seal_send_in_locked(sess, &pkt, tx_wire, &tx_wire_len);
      sess->last_in_tx_ms = now_ms;
    }
    pthread_mutex_unlock(&sess->in_mtx);

    if (tx_wire_len > 0u)
      af_mob__emit_relay_tx(sess, AF_MOB_RELAY_CH_INPUT, tx_flags, tx_wire, tx_wire_len);
  }
  return NULL;
}
