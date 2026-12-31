/**
 ******************************************************************************
 * @file    af_mob_gesture.c
 * @brief   Shared Pure-C11 Mobile Afar Touch/Mouse/Trackpad Gesture Engine.
 *          Reuses third/afar-client/include/af_ipad_touch.h (af_two_finger_*,
 *          af_touch_vel_*, af_touch_inertia_*, af_touch_scroll_extract).
 ******************************************************************************
 */

#include "af_mob_gesture.h"

#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <string.h>

static float af_clamp01(float v)
{
  if (!isfinite(v))
    return 0.5f;
  if (v < 0.0f)
    return 0.0f;
  if (v > 1.0f)
    return 1.0f;
  return v;
}

static float af_sanitize(float v, float fallback)
{
  return isfinite(v) ? v : fallback;
}

static int32_t af_extract_int_delta(float *accum, float delta)
{
  float whole = 0.0f;
  if ((NULL == accum) || (!isfinite(*accum)) || (!isfinite(delta)))
    return 0;
  *accum += delta;
  whole = truncf(*accum);
  *accum -= whole;
  if (whole > (float)INT32_MAX)
    return INT32_MAX;
  if (whole < (float)INT32_MIN)
    return INT32_MIN;
  return (int32_t)whole;
}

static void emit_mouse_abs(const af_mob_gesture_t *g, float nx, float ny)
{
  if (NULL != g->cbs.on_mouse_abs)
  {
    g->cbs.on_mouse_abs(g->cbs.user_data, af_clamp01(nx), af_clamp01(ny));
  }
}

static void emit_mouse_btn(const af_mob_gesture_t *g, uint8_t btn, bool down, float nx, float ny)
{
  if (NULL != g->cbs.on_mouse_btn)
  {
    g->cbs.on_mouse_btn(g->cbs.user_data, btn, down, af_clamp01(nx), af_clamp01(ny));
  }
}

static void emit_mouse_rel_wheel(const af_mob_gesture_t *g, int32_t dx, int32_t dy, int32_t wx,
                                 int32_t wy)
{
  if ((NULL != g->cbs.on_mouse_rel_wheel) &&
      ((0 != dx) || (0 != dy) || (0 != wx) || (0 != wy)))
  {
    g->cbs.on_mouse_rel_wheel(g->cbs.user_data, dx, dy, wx, wy);
  }
}

static void emit_touch(const af_mob_gesture_t *g, uint8_t slot, uint8_t phase, float nx, float ny)
{
  if (NULL != g->cbs.on_touch)
  {
    g->cbs.on_touch(g->cbs.user_data, slot, phase, af_clamp01(nx), af_clamp01(ny));
  }
}

static void emit_key_chord(const af_mob_gesture_t *g, const uint16_t *usages, uint32_t count)
{
  if ((NULL != g->cbs.on_key_chord) && (NULL != usages) && (count > 0u))
  {
    g->cbs.on_key_chord(g->cbs.user_data, usages, count);
  }
}

static void emit_haptic(const af_mob_gesture_t *g, af_mob_haptic_style_t style)
{
  if (NULL != g->cbs.on_haptic)
  {
    g->cbs.on_haptic(g->cbs.user_data, style);
  }
}

static void set_hold_ring(af_mob_gesture_t *g, af_mob_hold_ring_phase_t phase, float x_pt,
                          float y_pt, float progress)
{
  if (AF_MOB_HOLD_RING_HIDDEN == phase)
  {
    if (!g->ring_visible)
      return;
    g->ring_visible = false;
    if (NULL != g->cbs.on_hold_ring)
    {
      g->cbs.on_hold_ring(g->cbs.user_data, AF_MOB_HOLD_RING_HIDDEN, x_pt, y_pt, 0.0f);
    }
    return;
  }
  g->ring_visible = true;
  if (NULL != g->cbs.on_hold_ring)
  {
    g->cbs.on_hold_ring(g->cbs.user_data, phase, x_pt, y_pt, af_clamp01(progress));
  }
}

static int find_slot(const af_mob_gesture_t *g, int32_t pointer_id)
{
  for (uint32_t i = 0u; i < AF_MOB_GESTURE_MAX_CONTACTS; i++)
  {
    if (g->contacts[i].active && (g->contacts[i].pointer_id == pointer_id))
      return (int)i;
  }
  return -1;
}

static int alloc_slot(af_mob_gesture_t *g, int32_t pointer_id)
{
  int existing = find_slot(g, pointer_id);
  if (existing >= 0)
    return existing;
  for (uint32_t i = 0u; i < AF_MOB_GESTURE_MAX_CONTACTS; i++)
  {
    if (!g->contacts[i].active)
    {
      g->contacts[i].active = true;
      g->contacts[i].pointer_id = pointer_id;
      g->active_count++;
      return (int)i;
    }
  }
  return -1;
}

static void free_slot(af_mob_gesture_t *g, int slot)
{
  if ((slot < 0) || ((uint32_t)slot >= AF_MOB_GESTURE_MAX_CONTACTS))
    return;
  if (g->contacts[slot].active)
  {
    memset(&g->contacts[slot], 0, sizeof(g->contacts[slot]));
    if (g->active_count > 0u)
      g->active_count--;
  }
}

static bool compute_two_finger_metrics(const af_mob_gesture_t *g, float *out_cx, float *out_cy,
                                       float *out_dist, float *out_nx, float *out_ny)
{
  const af_mob_contact_slot_t *pts[2] = {NULL, NULL};
  uint32_t found = 0u;
  for (uint32_t i = 0u; i < AF_MOB_GESTURE_MAX_CONTACTS; i++)
  {
    if (g->contacts[i].active)
    {
      pts[found++] = &g->contacts[i];
      if (2u == found)
        break;
    }
  }
  if (found < 2u)
    return false;
  if (NULL != out_cx)
    *out_cx = (pts[0]->x_pt + pts[1]->x_pt) * 0.5f;
  if (NULL != out_cy)
    *out_cy = (pts[0]->y_pt + pts[1]->y_pt) * 0.5f;
  if (NULL != out_dist)
    *out_dist = (float)hypot((double)(pts[1]->x_pt - pts[0]->x_pt),
                             (double)(pts[1]->y_pt - pts[0]->y_pt));
  if (NULL != out_nx)
    *out_nx = af_clamp01((pts[0]->nx + pts[1]->nx) * 0.5f);
  if (NULL != out_ny)
    *out_ny = af_clamp01((pts[0]->ny + pts[1]->ny) * 0.5f);
  return true;
}

static void emit_scroll_delta(af_mob_gesture_t *g, float dx_pt, float dy_pt)
{
  int32_t wx = af_touch_scroll_extract(&g->scroll_rem_x, dx_pt * AF_TOUCH_SCROLL_SCALE);
  int32_t wy = af_touch_scroll_extract(&g->scroll_rem_y, dy_pt * AF_TOUCH_SCROLL_SCALE);
  if ((0 != wx) || (0 != wy))
  {
    emit_mouse_rel_wheel(g, 0, 0, wx, wy);
  }
}

static void emit_pinch_zoom_steps(const af_mob_gesture_t *g, int32_t steps)
{
  if (0 == steps)
    return;
  uint16_t chord[2];
  chord[0] = g->cfg.is_mac_host ? (uint16_t)AF_MOB_HID_LGUI : (uint16_t)AF_MOB_HID_LCTRL;
  chord[1] = (steps > 0) ? (uint16_t)AF_MOB_HID_EQUAL : (uint16_t)AF_MOB_HID_MINUS;
  int32_t count = (steps > 0) ? steps : -steps;
  if (count > 4)
    count = 4;
  for (int32_t i = 0; i < count; i++)
  {
    emit_key_chord(g, chord, 2u);
  }
}

static void stop_inertia(af_mob_gesture_t *g)
{
  af_touch_inertia_stop(&g->inertia);
  af_touch_vel_reset(&g->vel);
}

static void trigger_two_finger_inertia(af_mob_gesture_t *g, double now_ms)
{
  float vx = 0.0f;
  float vy = 0.0f;
  double eval_ms = (g->tf.dLastMoveMs > 0.0) ? g->tf.dLastMoveMs : now_ms;
  if ((AF_TF_SCROLL != g->tf.eMode) || g->tf.bInertiaTriggered)
    return;
  g->tf.bInertiaTriggered = true;
  if (!af_touch_vel_compute(&g->vel, eval_ms, &vx, &vy))
  {
    af_touch_vel_reset(&g->vel);
    return;
  }
  af_touch_vel_reset(&g->vel);
  (void)af_touch_inertia_start(&g->inertia, vx, vy, now_ms);
}

static void interrupt_single_finger(af_mob_gesture_t *g, bool clear_tap_history)
{
  set_hold_ring(g, AF_MOB_HOLD_RING_HIDDEN, g->last_x_pt, g->last_y_pt, 0.0f);
  if (AF_MOB_SINGLE_LEFT_DRAG == g->single_state)
  {
    float rx = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_nx : g->last_nx;
    float ry = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_ny : g->last_ny;
    emit_mouse_btn(g, AF_MOB_BTN_LEFT, false, rx, ry);
  }
  g->single_state = AF_MOB_SINGLE_IDLE;
  g->braked_inertia = false;
  g->hold_armed_emitted = false;
  g->double_tap_drag_armed = false;
  if (clear_tap_history)
    g->has_last_tap = false;
}

static void step_two_finger_update(af_mob_gesture_t *g, double now_ms)
{
  float cx = 0.0f;
  float cy = 0.0f;
  float dist = 0.0f;
  float cnx = 0.5f;
  float cny = 0.5f;
  af_two_finger_step_t step;

  if (!compute_two_finger_metrics(g, &cx, &cy, &dist, &cnx, &cny))
    return;
  memset(&step, 0, sizeof(step));
  af_two_finger_update(&g->tf, cx, cy, dist, &step);

  if (AF_TF_PINCH == step.eMode)
  {
    if (step.bNewlyLocked || (0 != step.i32PinchSteps))
    {
      if (AF_MOB_GESTURE_DIRECT_MOUSE == g->cfg.mode)
        emit_mouse_abs(g, cnx, cny);
    }
    if (0 != step.i32PinchSteps)
      emit_pinch_zoom_steps(g, step.i32PinchSteps);
  }
  else if (AF_TF_SCROLL == step.eMode)
  {
    if (step.bNewlyLocked && (AF_MOB_GESTURE_DIRECT_MOUSE == g->cfg.mode))
    {
      emit_mouse_abs(g, cnx, cny);
    }
    if ((0.0f != step.fFrameDx) || (0.0f != step.fFrameDy))
    {
      g->tf.dLastMoveMs = now_ms;
      af_touch_vel_push(&g->vel, step.fFrameDx, step.fFrameDy, now_ms);
      emit_scroll_delta(g, step.fFrameDx, step.fFrameDy);
    }
  }
}

static void process_single_move(af_mob_gesture_t *g, float x_pt, float y_pt, float nx, float ny)
{
  float dx_pt = x_pt - g->last_x_pt;
  float dy_pt = y_pt - g->last_y_pt;
  double total_dist = hypot((double)(x_pt - g->start_x_pt), (double)(y_pt - g->start_y_pt));

  if (AF_MOB_GESTURE_DIRECT_MOUSE == g->cfg.mode)
  {
    if (AF_MOB_SINGLE_PENDING == g->single_state)
    {
      if (isfinite(total_dist) && (total_dist >= (double)AF_MOB_GESTURE_DRAG_SLOP_PT))
      {
        set_hold_ring(g, AF_MOB_HOLD_RING_HIDDEN, x_pt, y_pt, 0.0f);
        g->single_state = AF_MOB_SINGLE_LEFT_DRAG;
        g->braked_inertia = false;
        emit_mouse_btn(g, AF_MOB_BTN_LEFT, true, g->start_nx, g->start_ny);
        emit_mouse_abs(g, nx, ny);
      }
    }
    else if (AF_MOB_SINGLE_LEFT_DRAG == g->single_state)
    {
      emit_mouse_abs(g, nx, ny);
    }
    else if (AF_MOB_SINGLE_HOLD_ARMED == g->single_state)
    {
      /* Small tremor (<12pt) stays armed for clean stationary right-click on lift. */
      if (isfinite(total_dist) && (total_dist >= (double)AF_MOB_GESTURE_HOLD_MOVE_TOL_PT))
      {
        set_hold_ring(g, AF_MOB_HOLD_RING_HIDDEN, x_pt, y_pt, 0.0f);
        g->single_state = AF_MOB_SINGLE_LEFT_DRAG;
        emit_mouse_btn(g, AF_MOB_BTN_LEFT, true, g->start_nx, g->start_ny);
        emit_mouse_abs(g, nx, ny);
      }
    }
  }
  else if (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode)
  {
    float gain = (g->cfg.trackpad_gain > 0.0f) ? g->cfg.trackpad_gain
                                               : AF_MOB_GESTURE_TRACKPAD_GAIN_DEFAULT;
    if (AF_MOB_SINGLE_PENDING == g->single_state)
    {
      if (isfinite(total_dist) && (total_dist >= (double)AF_MOB_GESTURE_TRACKPAD_SLOP_PT))
      {
        set_hold_ring(g, AF_MOB_HOLD_RING_HIDDEN, x_pt, y_pt, 0.0f);
        g->braked_inertia = false;
        if (g->double_tap_drag_armed)
        {
          g->single_state = AF_MOB_SINGLE_LEFT_DRAG;
          emit_mouse_btn(g, AF_MOB_BTN_LEFT, true, g->cursor_nx, g->cursor_ny);
        }
        else
        {
          g->single_state = AF_MOB_SINGLE_TRACKPAD_MOVE;
        }
      }
    }
    if ((AF_MOB_SINGLE_TRACKPAD_MOVE == g->single_state) ||
        (AF_MOB_SINGLE_LEFT_DRAG == g->single_state))
    {
      int32_t rdx = af_extract_int_delta(&g->cursor_rem_x, dx_pt * gain);
      int32_t rdy = af_extract_int_delta(&g->cursor_rem_y, dy_pt * gain);
      float vw = (g->cfg.viewport_w_pt > 1.0f) ? g->cfg.viewport_w_pt : 1000.0f;
      float vh = (g->cfg.viewport_h_pt > 1.0f) ? g->cfg.viewport_h_pt : 1000.0f;
      g->cursor_nx = af_clamp01(g->cursor_nx + ((dx_pt * gain) / vw));
      g->cursor_ny = af_clamp01(g->cursor_ny + ((dy_pt * gain) / vh));
      emit_mouse_rel_wheel(g, rdx, rdy, 0, 0);
    }
  }

  g->last_x_pt = x_pt;
  g->last_y_pt = y_pt;
  g->last_nx = nx;
  g->last_ny = ny;
}

void af_mob_gesture_init(af_mob_gesture_t *g, const af_mob_gesture_config_t *cfg,
                         const af_mob_gesture_callbacks_t *cbs)
{
  if (NULL == g)
    return;
  memset(g, 0, sizeof(*g));
  if (NULL != cfg)
    g->cfg = *cfg;
  else
  {
    g->cfg.mode = AF_MOB_GESTURE_DIRECT_MOUSE;
    g->cfg.is_mac_host = true;
  }
  if (g->cfg.trackpad_gain <= 0.0f)
    g->cfg.trackpad_gain = AF_MOB_GESTURE_TRACKPAD_GAIN_DEFAULT;
  if (NULL != cbs)
    g->cbs = *cbs;
  g->cursor_nx = 0.5f;
  g->cursor_ny = 0.5f;
}

void af_mob_gesture_set_mode(af_mob_gesture_t *g, af_mob_gesture_mode_t mode, double now_ms)
{
  if (NULL == g)
    return;
  if (g->cfg.mode == mode)
    return;
  af_mob_gesture_cancel_all(g, now_ms);
  g->cfg.mode = mode;
}

void af_mob_gesture_set_host_os(af_mob_gesture_t *g, bool is_mac_host)
{
  if (NULL == g)
    return;
  g->cfg.is_mac_host = is_mac_host;
}

void af_mob_gesture_set_viewport_pt(af_mob_gesture_t *g, float width_pt, float height_pt)
{
  if (NULL == g)
    return;
  if (isfinite(width_pt) && (width_pt > 1.0f))
    g->cfg.viewport_w_pt = width_pt;
  if (isfinite(height_pt) && (height_pt > 1.0f))
    g->cfg.viewport_h_pt = height_pt;
}

void af_mob_gesture_pointer_down(af_mob_gesture_t *g, int32_t pointer_id, float x_pt, float y_pt,
                                 float nx, float ny, double now_ms)
{
  float sx = af_sanitize(x_pt, 0.0f);
  float sy = af_sanitize(y_pt, 0.0f);
  float snx = af_clamp01(nx);
  float sny = af_clamp01(ny);
  int slot = -1;

  if (NULL == g)
    return;

  slot = alloc_slot(g, pointer_id);
  if (slot < 0)
    return;
  g->contacts[slot].x_pt = sx;
  g->contacts[slot].y_pt = sy;
  g->contacts[slot].nx = snx;
  g->contacts[slot].ny = sny;

  if (AF_MOB_GESTURE_NATIVE_TOUCH == g->cfg.mode)
  {
    emit_touch(g, (uint8_t)slot, AF_MOB_TOUCH_DOWN, snx, sny);
    return;
  }

  /* Stop active scroll inertia on any touch down; mark braked if first finger. */
  bool braked = false;
  if (g->inertia.bActive)
  {
    braked = true;
    stop_inertia(g);
  }

  if ((1u == g->active_count) && !g->two_finger_active)
  {
    bool is_double_tap_follow = false;
    if (g->has_last_tap && ((now_ms - g->last_tap_ms) <= AF_MOB_GESTURE_DOUBLE_TAP_MS))
    {
      double d = hypot((double)(sx - g->last_tap_x_pt), (double)(sy - g->last_tap_y_pt));
      if (isfinite(d) && (d <= (double)AF_MOB_GESTURE_DOUBLE_TAP_SLOP_PT))
        is_double_tap_follow = true;
    }
    g->primary_pointer_id = pointer_id;
    g->single_state = AF_MOB_SINGLE_PENDING;
    g->braked_inertia = braked;
    g->hold_armed_emitted = false;
    g->double_tap_drag_armed = is_double_tap_follow && !braked;
    g->start_x_pt = sx;
    g->start_y_pt = sy;
    g->start_nx = snx;
    g->start_ny = sny;
    g->last_x_pt = sx;
    g->last_y_pt = sy;
    g->last_nx = snx;
    g->last_ny = sny;
    g->single_down_ms = now_ms;
    g->scroll_rem_x = 0.0f;
    g->scroll_rem_y = 0.0f;
    g->cursor_rem_x = 0.0f;
    g->cursor_rem_y = 0.0f;
    af_touch_vel_reset(&g->vel);
    return;
  }

  if (g->active_count >= 2u)
  {
    float cx = 0.0f;
    float cy = 0.0f;
    float dist = 0.0f;
    float cnx = 0.5f;
    float cny = 0.5f;
    interrupt_single_finger(g, true);
    if (!compute_two_finger_metrics(g, &cx, &cy, &dist, &cnx, &cny))
      return;
    if (!g->two_finger_active)
    {
      g->two_finger_active = true;
      g->two_finger_start_ms = now_ms;
      g->two_finger_start_nx = cnx;
      g->two_finger_start_ny = cny;
      g->scroll_rem_x = 0.0f;
      g->scroll_rem_y = 0.0f;
      af_touch_vel_reset(&g->vel);
      af_two_finger_begin(&g->tf, cx, cy, dist);
    }
    else
    {
      g->tf.bInertiaTriggered = false;
      af_two_finger_reanchor(&g->tf, cx, cy, dist);
    }
  }
}

void af_mob_gesture_pointer_move(af_mob_gesture_t *g, int32_t pointer_id, float x_pt, float y_pt,
                                 float nx, float ny, double now_ms)
{
  af_mob_pointer_sample_t sample;
  sample.pointer_id = pointer_id;
  sample.x_pt = x_pt;
  sample.y_pt = y_pt;
  sample.nx = nx;
  sample.ny = ny;
  af_mob_gesture_move_batch(g, &sample, 1u, now_ms);
}

void af_mob_gesture_move_batch(af_mob_gesture_t *g, const af_mob_pointer_sample_t *samples,
                               uint32_t count, double now_ms)
{
  bool any_updated = false;
  if ((NULL == g) || (NULL == samples) || (0u == count))
    return;

  for (uint32_t i = 0u; i < count; i++)
  {
    int slot = find_slot(g, samples[i].pointer_id);
    if (slot < 0)
      continue;
    float sx = af_sanitize(samples[i].x_pt, g->contacts[slot].x_pt);
    float sy = af_sanitize(samples[i].y_pt, g->contacts[slot].y_pt);
    float snx = af_clamp01(samples[i].nx);
    float sny = af_clamp01(samples[i].ny);
    g->contacts[slot].x_pt = sx;
    g->contacts[slot].y_pt = sy;
    g->contacts[slot].nx = snx;
    g->contacts[slot].ny = sny;
    any_updated = true;

    if (AF_MOB_GESTURE_NATIVE_TOUCH == g->cfg.mode)
    {
      emit_touch(g, (uint8_t)slot, AF_MOB_TOUCH_MOVE, snx, sny);
    }
  }

  if (!any_updated || (AF_MOB_GESTURE_NATIVE_TOUCH == g->cfg.mode))
    return;

  if (g->two_finger_active && (g->active_count >= 2u))
  {
    step_two_finger_update(g, now_ms);
    return;
  }

  if ((AF_MOB_SINGLE_IDLE != g->single_state) && (1u == g->active_count))
  {
    int pslot = find_slot(g, g->primary_pointer_id);
    if (pslot >= 0)
    {
      process_single_move(g, g->contacts[pslot].x_pt, g->contacts[pslot].y_pt,
                          g->contacts[pslot].nx, g->contacts[pslot].ny);
    }
  }
}

static void handle_pointer_release(af_mob_gesture_t *g, int32_t pointer_id, float x_pt, float y_pt,
                                   float nx, float ny, double now_ms, bool cancelled)
{
  int slot = -1;
  float sx = 0.0f;
  float sy = 0.0f;
  float snx = 0.0f;
  float sny = 0.0f;

  if (NULL == g)
    return;

  slot = find_slot(g, pointer_id);
  if (slot < 0)
    return;
  sx = af_sanitize(x_pt, g->contacts[slot].x_pt);
  sy = af_sanitize(y_pt, g->contacts[slot].y_pt);
  snx = isfinite(nx) ? af_clamp01(nx) : g->contacts[slot].nx;
  sny = isfinite(ny) ? af_clamp01(ny) : g->contacts[slot].ny;
  free_slot(g, slot);

  if (AF_MOB_GESTURE_NATIVE_TOUCH == g->cfg.mode)
  {
    emit_touch(g, (uint8_t)slot, cancelled ? AF_MOB_TOUCH_CANCEL : AF_MOB_TOUCH_UP, snx, sny);
    return;
  }

  if (g->two_finger_active)
  {
    if (0u == g->active_count)
    {
      double elapsed = now_ms - g->two_finger_start_ms;
      if (!cancelled && (AF_TF_UNDECIDED == g->tf.eMode) &&
          (elapsed >= 0.0) && (elapsed <= AF_MOB_GESTURE_TWO_FINGER_TAP_MS))
      {
        float rx = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_nx : g->two_finger_start_nx;
        float ry = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_ny : g->two_finger_start_ny;
        emit_mouse_btn(g, AF_MOB_BTN_RIGHT, true, rx, ry);
        emit_mouse_btn(g, AF_MOB_BTN_RIGHT, false, rx, ry);
        emit_haptic(g, AF_MOB_HAPTIC_LIGHT);
      }
      else if (!cancelled && (AF_TF_SCROLL == g->tf.eMode))
      {
        trigger_two_finger_inertia(g, now_ms);
      }
      else if (cancelled)
      {
        af_touch_vel_reset(&g->vel);
      }
      g->two_finger_active = false;
      memset(&g->tf, 0, sizeof(g->tf));
      if (!g->inertia.bActive)
      {
        g->scroll_rem_x = 0.0f;
        g->scroll_rem_y = 0.0f;
      }
    }
    else if (1u == g->active_count)
    {
      if (!cancelled)
        trigger_two_finger_inertia(g, now_ms);
      else
        af_touch_vel_reset(&g->vel);
    }
    else
    {
      float cx = 0.0f;
      float cy = 0.0f;
      float dist = 0.0f;
      if (compute_two_finger_metrics(g, &cx, &cy, &dist, NULL, NULL))
        af_two_finger_reanchor(&g->tf, cx, cy, dist);
    }
    return;
  }

  if ((AF_MOB_SINGLE_IDLE != g->single_state) && (0u == g->active_count))
  {
    af_mob_single_state_t prev = g->single_state;
    bool was_braked = g->braked_inertia;
    set_hold_ring(g, AF_MOB_HOLD_RING_HIDDEN, sx, sy, 0.0f);
    g->single_state = AF_MOB_SINGLE_IDLE;
    g->braked_inertia = false;
    g->hold_armed_emitted = false;
    g->double_tap_drag_armed = false;

    if (AF_MOB_SINGLE_PENDING == prev)
    {
      double elapsed = now_ms - g->single_down_ms;
      bool allow_click = !cancelled && !was_braked;
      if ((AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) && (elapsed > AF_MOB_GESTURE_TRACKPAD_TAP_MS))
        allow_click = false;
      if (allow_click)
      {
        float cx = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_nx : g->start_nx;
        float cy = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_ny : g->start_ny;
        emit_mouse_btn(g, AF_MOB_BTN_LEFT, true, cx, cy);
        emit_mouse_btn(g, AF_MOB_BTN_LEFT, false, cx, cy);
        g->has_last_tap = true;
        g->last_tap_ms = now_ms;
        g->last_tap_x_pt = sx;
        g->last_tap_y_pt = sy;
      }
    }
    else if (AF_MOB_SINGLE_HOLD_ARMED == prev)
    {
      g->has_last_tap = false;
      if (!cancelled)
      {
        float cx = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_nx : g->start_nx;
        float cy = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_ny : g->start_ny;
        emit_mouse_btn(g, AF_MOB_BTN_RIGHT, true, cx, cy);
        emit_mouse_btn(g, AF_MOB_BTN_RIGHT, false, cx, cy);
        emit_haptic(g, AF_MOB_HAPTIC_MEDIUM);
      }
    }
    else if (AF_MOB_SINGLE_LEFT_DRAG == prev)
    {
      g->has_last_tap = false;
      float rx = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_nx : snx;
      float ry = (AF_MOB_GESTURE_TRACKPAD == g->cfg.mode) ? g->cursor_ny : sny;
      emit_mouse_btn(g, AF_MOB_BTN_LEFT, false, rx, ry);
    }
    else if (AF_MOB_SINGLE_TRACKPAD_MOVE == prev)
    {
      g->has_last_tap = false;
    }
  }
}

void af_mob_gesture_pointer_up(af_mob_gesture_t *g, int32_t pointer_id, float x_pt, float y_pt,
                               float nx, float ny, double now_ms)
{
  handle_pointer_release(g, pointer_id, x_pt, y_pt, nx, ny, now_ms, false);
}

void af_mob_gesture_pointer_cancel(af_mob_gesture_t *g, int32_t pointer_id, double now_ms)
{
  handle_pointer_release(g, pointer_id, NAN, NAN, NAN, NAN, now_ms, true);
}

void af_mob_gesture_cancel_all(af_mob_gesture_t *g, double now_ms)
{
  (void)now_ms;
  if (NULL == g)
    return;

  if (AF_MOB_GESTURE_NATIVE_TOUCH == g->cfg.mode)
  {
    for (uint32_t i = 0u; i < AF_MOB_GESTURE_MAX_CONTACTS; i++)
    {
      if (g->contacts[i].active)
      {
        emit_touch(g, (uint8_t)i, AF_MOB_TOUCH_CANCEL, g->contacts[i].nx, g->contacts[i].ny);
        memset(&g->contacts[i], 0, sizeof(g->contacts[i]));
      }
    }
    g->active_count = 0u;
    return;
  }

  interrupt_single_finger(g, true);
  stop_inertia(g);
  g->two_finger_active = false;
  memset(&g->tf, 0, sizeof(g->tf));
  memset(g->contacts, 0, sizeof(g->contacts));
  g->active_count = 0u;
  g->scroll_rem_x = 0.0f;
  g->scroll_rem_y = 0.0f;
  g->cursor_rem_x = 0.0f;
  g->cursor_rem_y = 0.0f;
}

bool af_mob_gesture_tick(af_mob_gesture_t *g, double now_ms)
{
  if ((NULL == g) || (!isfinite(now_ms)))
    return false;

  if (g->inertia.bActive)
  {
    float dx = 0.0f;
    float dy = 0.0f;
    bool still_active = af_touch_inertia_step(&g->inertia, now_ms, &dx, &dy);
    if ((0.0f != dx) || (0.0f != dy))
      emit_scroll_delta(g, dx, dy);
    if (!still_active)
      stop_inertia(g);
  }

  if ((AF_MOB_GESTURE_NATIVE_TOUCH != g->cfg.mode) && !g->two_finger_active &&
      (1u == g->active_count) &&
      ((AF_MOB_SINGLE_PENDING == g->single_state) || (AF_MOB_SINGLE_HOLD_ARMED == g->single_state)))
  {
    double elapsed = now_ms - g->single_down_ms;
    if (elapsed >= AF_MOB_GESTURE_HOLD_ARM_MS)
    {
      if (AF_MOB_SINGLE_PENDING == g->single_state)
      {
        g->single_state = AF_MOB_SINGLE_HOLD_ARMED;
        g->braked_inertia = false;
      }
      float ring_prog = (float)((elapsed - AF_MOB_GESTURE_HOLD_RING_START_MS) /
                                (AF_MOB_GESTURE_HOLD_RING_END_MS - AF_MOB_GESTURE_HOLD_RING_START_MS));
      if (ring_prog > 1.0f)
        ring_prog = 1.0f;
      if (ring_prog < 0.0f)
        ring_prog = 0.0f;
      if (!g->hold_armed_emitted)
      {
        g->hold_armed_emitted = true;
        set_hold_ring(g, AF_MOB_HOLD_RING_ARMED, g->last_x_pt, g->last_y_pt, ring_prog);
        emit_haptic(g, AF_MOB_HAPTIC_LIGHT);
      }
      else if (elapsed <= AF_MOB_GESTURE_HOLD_RING_END_MS)
      {
        set_hold_ring(g, AF_MOB_HOLD_RING_ARMED, g->last_x_pt, g->last_y_pt, ring_prog);
      }
    }
    else if (elapsed >= AF_MOB_GESTURE_HOLD_RING_START_MS)
    {
      float ring_prog = (float)((elapsed - AF_MOB_GESTURE_HOLD_RING_START_MS) /
                                (AF_MOB_GESTURE_HOLD_RING_END_MS - AF_MOB_GESTURE_HOLD_RING_START_MS));
      set_hold_ring(g, AF_MOB_HOLD_RING_CHARGING, g->last_x_pt, g->last_y_pt, ring_prog);
    }
  }

  return af_mob_gesture_needs_tick(g);
}

bool af_mob_gesture_needs_tick(const af_mob_gesture_t *g)
{
  if (NULL == g)
    return false;
  if (g->inertia.bActive)
    return true;
  if ((AF_MOB_GESTURE_NATIVE_TOUCH != g->cfg.mode) && !g->two_finger_active &&
      (1u == g->active_count) &&
      ((AF_MOB_SINGLE_PENDING == g->single_state) || (AF_MOB_SINGLE_HOLD_ARMED == g->single_state)))
    return true;
  return false;
}

uint32_t af_mob_gesture_active_contact_count(const af_mob_gesture_t *g)
{
  return (NULL != g) ? g->active_count : 0u;
}
