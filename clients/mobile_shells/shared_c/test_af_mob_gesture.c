/**
 * Pure-C11 unit tests for shared clients/mobile_shells/shared_c/af_mob_gesture.{h,c}.
 * Verifies all 3 modes (DIRECT_MOUSE, NATIVE_TOUCH, TRACKPAD), 0.30..0.90s hold-ring +
 * 0.55s right-click, 2-finger tap RClick, 2-finger H+V scroll + 60/120Hz inertia,
 * 2-finger pinch Cmd/Ctrl +/-, double-tap drag, and guaranteed AF_TOUCH_CANCEL on all slots.
 */

#include "af_mob_gesture.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct test_log
{
  int abs_cnt;
  float last_abs_nx;
  float last_abs_ny;

  int btn_cnt;
  uint8_t btn_ids[64];
  bool btn_downs[64];
  float btn_nx[64];
  float btn_ny[64];

  int rel_wheel_cnt;
  int32_t sum_dx;
  int32_t sum_dy;
  int32_t sum_wx;
  int32_t sum_wy;

  int touch_cnt;
  uint8_t touch_slots[64];
  uint8_t touch_phases[64];

  int chord_cnt;
  uint16_t last_chord[4];
  uint32_t last_chord_len;

  int ring_cnt;
  af_mob_hold_ring_phase_t last_ring_phase;
  float last_ring_progress;
  int ring_charging_cnt;
  int ring_armed_cnt;

  int haptic_cnt;
  af_mob_haptic_style_t last_haptic;
} test_log_t;

static void log_mouse_abs(void *user, float nx, float ny)
{
  test_log_t *l = (test_log_t *)user;
  l->abs_cnt++;
  l->last_abs_nx = nx;
  l->last_abs_ny = ny;
}

static void log_mouse_btn(void *user, uint8_t btn, bool down, float nx, float ny)
{
  test_log_t *l = (test_log_t *)user;
  if (l->btn_cnt < 64)
  {
    l->btn_ids[l->btn_cnt] = btn;
    l->btn_downs[l->btn_cnt] = down;
    l->btn_nx[l->btn_cnt] = nx;
    l->btn_ny[l->btn_cnt] = ny;
  }
  l->btn_cnt++;
}

static void log_mouse_rel_wheel(void *user, int32_t dx, int32_t dy, int32_t wx, int32_t wy)
{
  test_log_t *l = (test_log_t *)user;
  l->rel_wheel_cnt++;
  l->sum_dx += dx;
  l->sum_dy += dy;
  l->sum_wx += wx;
  l->sum_wy += wy;
}

static void log_touch(void *user, uint8_t contact_id, uint8_t phase, float nx, float ny)
{
  test_log_t *l = (test_log_t *)user;
  (void)nx;
  (void)ny;
  if (l->touch_cnt < 64)
  {
    l->touch_slots[l->touch_cnt] = contact_id;
    l->touch_phases[l->touch_cnt] = phase;
  }
  l->touch_cnt++;
}

static void log_key_chord(void *user, const uint16_t *hid_usages, uint32_t count)
{
  test_log_t *l = (test_log_t *)user;
  l->chord_cnt++;
  l->last_chord_len = (count > 4u) ? 4u : count;
  for (uint32_t i = 0u; i < l->last_chord_len; i++)
    l->last_chord[i] = hid_usages[i];
}

static void log_hold_ring(void *user, af_mob_hold_ring_phase_t phase, float x_pt, float y_pt,
                          float progress)
{
  test_log_t *l = (test_log_t *)user;
  (void)x_pt;
  (void)y_pt;
  l->ring_cnt++;
  l->last_ring_phase = phase;
  l->last_ring_progress = progress;
  if (AF_MOB_HOLD_RING_CHARGING == phase)
    l->ring_charging_cnt++;
  if (AF_MOB_HOLD_RING_ARMED == phase)
    l->ring_armed_cnt++;
}

static void log_haptic(void *user, af_mob_haptic_style_t style)
{
  test_log_t *l = (test_log_t *)user;
  l->haptic_cnt++;
  l->last_haptic = style;
}

static void setup_gesture(af_mob_gesture_t *g, test_log_t *l, af_mob_gesture_mode_t mode,
                          bool is_mac)
{
  memset(l, 0, sizeof(*l));
  af_mob_gesture_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.mode = mode;
  cfg.is_mac_host = is_mac;
  cfg.viewport_w_pt = 400.0f;
  cfg.viewport_h_pt = 800.0f;

  af_mob_gesture_callbacks_t cbs;
  memset(&cbs, 0, sizeof(cbs));
  cbs.user_data = l;
  cbs.on_mouse_abs = log_mouse_abs;
  cbs.on_mouse_btn = log_mouse_btn;
  cbs.on_mouse_rel_wheel = log_mouse_rel_wheel;
  cbs.on_touch = log_touch;
  cbs.on_key_chord = log_key_chord;
  cbs.on_hold_ring = log_hold_ring;
  cbs.on_haptic = log_haptic;

  af_mob_gesture_init(g, &cfg, &cbs);
}

static void test_direct_mouse_tap_and_drag(void)
{
  af_mob_gesture_t g;
  test_log_t l;
  setup_gesture(&g, &l, AF_MOB_GESTURE_DIRECT_MOUSE, true);

  /* 1) Quick tap -> Left click */
  af_mob_gesture_pointer_down(&g, 1, 100.0f, 200.0f, 0.25f, 0.50f, 1000.0);
  assert(af_mob_gesture_needs_tick(&g));
  af_mob_gesture_pointer_up(&g, 1, 101.0f, 201.0f, 0.252f, 0.502f, 1080.0);
  assert(l.btn_cnt == 2);
  assert(l.btn_ids[0] == AF_MOB_BTN_LEFT && l.btn_downs[0] == true);
  assert(l.btn_ids[1] == AF_MOB_BTN_LEFT && l.btn_downs[1] == false);
  assert(l.ring_cnt == 0);
  assert(af_mob_gesture_active_contact_count(&g) == 0u);

  /* 2) Single-finger drag (>= 6pt) -> Left button down + abs moves + up */
  memset(&l, 0, sizeof(l));
  af_mob_gesture_pointer_down(&g, 2, 100.0f, 200.0f, 0.25f, 0.50f, 2000.0);
  af_mob_gesture_pointer_move(&g, 2, 112.0f, 200.0f, 0.28f, 0.50f, 2016.0);
  af_mob_gesture_pointer_move(&g, 2, 130.0f, 210.0f, 0.32f, 0.52f, 2032.0);
  af_mob_gesture_pointer_up(&g, 2, 130.0f, 210.0f, 0.32f, 0.52f, 2060.0);
  assert(l.btn_cnt == 2);
  assert(l.btn_ids[0] == AF_MOB_BTN_LEFT && l.btn_downs[0] == true);
  assert(l.btn_ids[1] == AF_MOB_BTN_LEFT && l.btn_downs[1] == false);
  assert(l.abs_cnt == 2);
  assert(fabsf(l.last_abs_nx - 0.32f) < 1e-4f);
}

static void test_direct_mouse_hold_ring_and_right_click(void)
{
  af_mob_gesture_t g;
  test_log_t l;
  setup_gesture(&g, &l, AF_MOB_GESTURE_DIRECT_MOUSE, true);

  af_mob_gesture_pointer_down(&g, 1, 120.0f, 240.0f, 0.30f, 0.30f, 1000.0);
  /* 200ms: before 300ms hold-ring start -> no flicker */
  assert(af_mob_gesture_tick(&g, 1200.0));
  assert(l.ring_cnt == 0);
  /* 420ms: charging inside 0.30..0.90s */
  assert(af_mob_gesture_tick(&g, 1420.0));
  assert(l.ring_charging_cnt == 1);
  assert(l.last_ring_phase == AF_MOB_HOLD_RING_CHARGING);
  assert(l.last_ring_progress > 0.1f && l.last_ring_progress < 0.5f);
  /* 560ms: past 0.55s -> armed + light haptic */
  assert(af_mob_gesture_tick(&g, 1560.0));
  assert(l.ring_armed_cnt == 1);
  assert(l.last_ring_phase == AF_MOB_HOLD_RING_ARMED);
  assert(l.haptic_cnt == 1 && l.last_haptic == AF_MOB_HAPTIC_LIGHT);
  /* 900ms: progress reaches 1.0 */
  assert(af_mob_gesture_tick(&g, 1900.0));
  assert(fabsf(l.last_ring_progress - 1.0f) < 1e-3f);
  /* Release -> Right-Click + medium haptic + hidden ring */
  af_mob_gesture_pointer_up(&g, 1, 120.0f, 240.0f, 0.30f, 0.30f, 1920.0);
  assert(l.btn_cnt == 2);
  assert(l.btn_ids[0] == AF_MOB_BTN_RIGHT && l.btn_downs[0] == true);
  assert(l.btn_ids[1] == AF_MOB_BTN_RIGHT && l.btn_downs[1] == false);
  assert(l.last_ring_phase == AF_MOB_HOLD_RING_HIDDEN);
  assert(l.haptic_cnt == 2 && l.last_haptic == AF_MOB_HAPTIC_MEDIUM);
}

static void test_two_finger_tap_scroll_inertia_and_pinch(void)
{
  af_mob_gesture_t g;
  test_log_t l;
  setup_gesture(&g, &l, AF_MOB_GESTURE_DIRECT_MOUSE, true);

  /* 1) Two-finger tap <= 350ms -> Right-Click */
  af_mob_gesture_pointer_down(&g, 1, 100.0f, 200.0f, 0.25f, 0.25f, 100.0);
  af_mob_gesture_pointer_down(&g, 2, 160.0f, 200.0f, 0.40f, 0.25f, 120.0);
  af_mob_gesture_pointer_up(&g, 1, 100.0f, 200.0f, 0.25f, 0.25f, 250.0);
  af_mob_gesture_pointer_up(&g, 2, 160.0f, 200.0f, 0.40f, 0.25f, 260.0);
  assert(l.btn_cnt == 2);
  assert(l.btn_ids[0] == AF_MOB_BTN_RIGHT && l.btn_downs[0] == true);
  assert(l.btn_ids[1] == AF_MOB_BTN_RIGHT && l.btn_downs[1] == false);

  /* 2) Two-finger H+V scroll + 120Hz inertia + brake-without-click */
  memset(&l, 0, sizeof(l));
  af_mob_gesture_pointer_down(&g, 1, 100.0f, 200.0f, 0.25f, 0.25f, 1000.0);
  af_mob_gesture_pointer_down(&g, 2, 180.0f, 200.0f, 0.45f, 0.25f, 1004.0);
  for (int i = 1; i <= 5; i++)
  {
    float ox = (float)(i * 12);
    float oy = (float)(i * 18);
    af_mob_pointer_sample_t batch[2] = {
      {1, 100.0f + ox, 200.0f + oy, 0.25f, 0.25f},
      {2, 180.0f + ox, 200.0f + oy, 0.45f, 0.25f},
    };
    af_mob_gesture_move_batch(&g, batch, 2u, 1004.0 + (double)(i * 8));
  }
  assert(l.sum_wx > 0 && l.sum_wy > 0);
  int32_t pre_inertia_wy = l.sum_wy;
  af_mob_gesture_pointer_up(&g, 1, 160.0f, 290.0f, 0.25f, 0.25f, 1052.0);
  af_mob_gesture_pointer_up(&g, 2, 240.0f, 290.0f, 0.45f, 0.25f, 1056.0);
  assert(af_mob_gesture_needs_tick(&g));
  assert(af_mob_gesture_tick(&g, 1064.3));
  assert(af_mob_gesture_tick(&g, 1072.6));
  assert(l.sum_wy > pre_inertia_wy);

  /* Touch down while inertia active brakes inertia and must NOT emit accidental click */
  l.btn_cnt = 0;
  af_mob_gesture_pointer_down(&g, 3, 200.0f, 300.0f, 0.50f, 0.50f, 1080.0);
  af_mob_gesture_pointer_up(&g, 3, 200.0f, 300.0f, 0.50f, 0.50f, 1110.0);
  assert(l.btn_cnt == 0);

  /* 3) Two-finger pinch -> Mac Cmd+'=' and Win Ctrl+'-' */
  memset(&l, 0, sizeof(l));
  af_mob_gesture_pointer_down(&g, 1, 100.0f, 200.0f, 0.25f, 0.25f, 2000.0);
  af_mob_gesture_pointer_down(&g, 2, 160.0f, 200.0f, 0.40f, 0.25f, 2004.0);
  af_mob_pointer_sample_t pinch_out[2] = {
    {1, 60.0f, 200.0f, 0.15f, 0.25f},
    {2, 200.0f, 200.0f, 0.50f, 0.25f},
  };
  af_mob_gesture_move_batch(&g, pinch_out, 2u, 2020.0);
  assert(l.chord_cnt >= 1);
  assert(l.last_chord_len == 2u);
  assert(l.last_chord[0] == AF_MOB_HID_LGUI && l.last_chord[1] == AF_MOB_HID_EQUAL);
  af_mob_gesture_cancel_all(&g, 2040.0);

  /* Switch host_os to Windows -> Ctrl+'-' */
  af_mob_gesture_set_host_os(&g, false);
  memset(&l, 0, sizeof(l));
  af_mob_gesture_pointer_down(&g, 1, 50.0f, 200.0f, 0.12f, 0.25f, 3000.0);
  af_mob_gesture_pointer_down(&g, 2, 250.0f, 200.0f, 0.62f, 0.25f, 3004.0);
  af_mob_pointer_sample_t pinch_in[2] = {
    {1, 120.0f, 200.0f, 0.30f, 0.25f},
    {2, 180.0f, 200.0f, 0.45f, 0.25f},
  };
  af_mob_gesture_move_batch(&g, pinch_in, 2u, 3020.0);
  assert(l.chord_cnt >= 1);
  assert(l.last_chord[0] == AF_MOB_HID_LCTRL && l.last_chord[1] == AF_MOB_HID_MINUS);
  af_mob_gesture_cancel_all(&g, 3030.0);
}

static void test_native_touch_10_slots_and_cancel_all(void)
{
  af_mob_gesture_t g;
  test_log_t l;
  setup_gesture(&g, &l, AF_MOB_GESTURE_NATIVE_TOUCH, false);

  for (int i = 0; i < 10; i++)
  {
    af_mob_gesture_pointer_down(&g, 100 + i, (float)(i * 20), 100.0f, 0.1f * (float)i, 0.5f,
                                1000.0 + (double)i);
  }
  assert(af_mob_gesture_active_contact_count(&g) == 10u);
  /* 11th finger safely ignored without overflow */
  af_mob_gesture_pointer_down(&g, 999, 250.0f, 100.0f, 0.9f, 0.5f, 1020.0);
  assert(af_mob_gesture_active_contact_count(&g) == 10u);
  assert(l.touch_cnt == 10);

  /* Mode switch MUST cancel all 10 active slots -> 0 stuck slots! */
  l.touch_cnt = 0;
  af_mob_gesture_set_mode(&g, AF_MOB_GESTURE_DIRECT_MOUSE, 1050.0);
  assert(af_mob_gesture_active_contact_count(&g) == 0u);
  assert(l.touch_cnt == 10);
  for (int i = 0; i < 10; i++)
  {
    assert(l.touch_slots[i] == (uint8_t)i);
    assert(l.touch_phases[i] == AF_MOB_TOUCH_CANCEL);
  }
}

static void test_trackpad_relative_cursor_tap_and_double_tap_drag(void)
{
  af_mob_gesture_t g;
  test_log_t l;
  setup_gesture(&g, &l, AF_MOB_GESTURE_TRACKPAD, true);

  /* Relative move */
  af_mob_gesture_pointer_down(&g, 1, 100.0f, 100.0f, 0.25f, 0.25f, 100.0);
  af_mob_gesture_pointer_move(&g, 1, 120.0f, 110.0f, 0.30f, 0.27f, 116.0);
  af_mob_gesture_pointer_up(&g, 1, 120.0f, 110.0f, 0.30f, 0.27f, 132.0);
  assert(l.sum_dx > 0 && l.sum_dy > 0);
  assert(l.btn_cnt == 0);

  /* Tap click followed immediately by double-tap-drag */
  memset(&l, 0, sizeof(l));
  af_mob_gesture_pointer_down(&g, 2, 120.0f, 110.0f, 0.30f, 0.27f, 200.0);
  af_mob_gesture_pointer_up(&g, 2, 120.0f, 110.0f, 0.30f, 0.27f, 250.0);
  assert(l.btn_cnt == 2 && l.btn_ids[0] == AF_MOB_BTN_LEFT);

  af_mob_gesture_pointer_down(&g, 3, 122.0f, 112.0f, 0.30f, 0.27f, 350.0);
  af_mob_gesture_pointer_move(&g, 3, 145.0f, 130.0f, 0.35f, 0.30f, 370.0);
  af_mob_gesture_pointer_up(&g, 3, 145.0f, 130.0f, 0.35f, 0.30f, 400.0);
  /* 2 from initial tap + 2 (down + up) from double-tap-drag */
  assert(l.btn_cnt == 4);
  assert(l.btn_ids[2] == AF_MOB_BTN_LEFT && l.btn_downs[2] == true);
  assert(l.btn_ids[3] == AF_MOB_BTN_LEFT && l.btn_downs[3] == false);
  assert(l.sum_dx > 0 && l.sum_dy > 0);
}

int main(void)
{
  test_direct_mouse_tap_and_drag();
  test_direct_mouse_hold_ring_and_right_click();
  test_two_finger_tap_scroll_inertia_and_pinch();
  test_native_touch_10_slots_and_cancel_all();
  test_trackpad_relative_cursor_tap_and_double_tap_drag();
  printf("ALL af_mob_gesture C11 TESTS PASSED (5/5)\n");
  return 0;
}
