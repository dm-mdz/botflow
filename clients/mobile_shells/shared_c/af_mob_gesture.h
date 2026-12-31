/**
 ******************************************************************************
 * @file    af_mob_gesture.h
 * @brief   Shared Pure-C11 Mobile Afar Touch/Mouse/Trackpad Gesture Engine.
 *          Reuses third/afar-client/include/af_ipad_touch.h (read-only) with
 *          zero OS dependencies and zero heap allocations.
 *          Linked identically by Android JNI (libafar_android_jni.so) and
 *          HarmonyOS NAPI (libh264_ohos_napi.so).
 ******************************************************************************
 */

#ifndef AF_MOB_GESTURE_H
#define AF_MOB_GESTURE_H

#include "af_ipad_touch.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define AF_MOB_GESTURE_MAX_CONTACTS     10u
#define AF_MOB_GESTURE_DRAG_SLOP_PT     6.0f
#define AF_MOB_GESTURE_TRACKPAD_SLOP_PT 3.0f
#define AF_MOB_GESTURE_HOLD_RING_START_MS 300.0
#define AF_MOB_GESTURE_HOLD_ARM_MS      550.0
#define AF_MOB_GESTURE_HOLD_RING_END_MS 900.0
#define AF_MOB_GESTURE_HOLD_MOVE_TOL_PT 12.0f
#define AF_MOB_GESTURE_TWO_FINGER_TAP_MS 350.0
#define AF_MOB_GESTURE_DOUBLE_TAP_MS    300.0
#define AF_MOB_GESTURE_DOUBLE_TAP_SLOP_PT 24.0f
#define AF_MOB_GESTURE_TRACKPAD_TAP_MS  280.0
#define AF_MOB_GESTURE_TRACKPAD_GAIN_DEFAULT 1.6f

/* Touch phase values aligned with af_direct_proto.h AF_TOUCH_* */
#define AF_MOB_TOUCH_DOWN   0u
#define AF_MOB_TOUCH_MOVE   1u
#define AF_MOB_TOUCH_UP     2u
#define AF_MOB_TOUCH_CANCEL 3u

/* Mouse button indices aligned with af_direct_proto.h */
#define AF_MOB_BTN_LEFT   0u
#define AF_MOB_BTN_RIGHT  1u
#define AF_MOB_BTN_MIDDLE 2u

/* USB HID Usage Page 0x07 codes for pinch zoom chords */
#define AF_MOB_HID_MINUS    0x2Du
#define AF_MOB_HID_EQUAL    0x2Eu
#define AF_MOB_HID_LCTRL    0xE0u
#define AF_MOB_HID_LGUI     0xE3u

typedef enum af_mob_gesture_mode
{
  AF_MOB_GESTURE_DIRECT_MOUSE = 0, /* Mac default: client-side mouse/drag/hold-RClick/2F-scroll */
  AF_MOB_GESTURE_NATIVE_TOUCH = 1, /* Win default: 1..10 contacts w/ guaranteed AF_TOUCH_CANCEL */
  AF_MOB_GESTURE_TRACKPAD = 2      /* Relative cursor delta + tap click + 2F RClick/scroll */
} af_mob_gesture_mode_t;

typedef enum af_mob_hold_ring_phase
{
  AF_MOB_HOLD_RING_HIDDEN = 0,
  AF_MOB_HOLD_RING_CHARGING = 1,
  AF_MOB_HOLD_RING_ARMED = 2
} af_mob_hold_ring_phase_t;

typedef enum af_mob_haptic_style
{
  AF_MOB_HAPTIC_LIGHT = 0,
  AF_MOB_HAPTIC_MEDIUM = 1,
  AF_MOB_HAPTIC_SELECTION = 2
} af_mob_haptic_style_t;

typedef struct af_mob_pointer_sample
{
  int32_t pointer_id;
  float x_pt;
  float y_pt;
  float nx;
  float ny;
} af_mob_pointer_sample_t;

typedef struct af_mob_gesture_config
{
  af_mob_gesture_mode_t mode;
  bool is_mac_host;     /* true -> Cmd +/- on pinch; false -> Ctrl +/- */
  float trackpad_gain;  /* <= 0 uses AF_MOB_GESTURE_TRACKPAD_GAIN_DEFAULT */
  float viewport_w_pt;  /* optional logical viewport width for trackpad cursor norm */
  float viewport_h_pt;  /* optional logical viewport height for trackpad cursor norm */
} af_mob_gesture_config_t;

typedef struct af_mob_gesture_callbacks
{
  void *user_data;
  void (*on_mouse_abs)(void *user, float nx, float ny);
  void (*on_mouse_btn)(void *user, uint8_t btn, bool down, float nx, float ny);
  void (*on_mouse_rel_wheel)(void *user, int32_t dx, int32_t dy, int32_t wx, int32_t wy);
  void (*on_touch)(void *user, uint8_t contact_id, uint8_t phase, float nx, float ny);
  void (*on_key_chord)(void *user, const uint16_t *hid_usages, uint32_t count);
  void (*on_hold_ring)(void *user, af_mob_hold_ring_phase_t phase, float x_pt, float y_pt,
                       float progress);
  void (*on_haptic)(void *user, af_mob_haptic_style_t style);
} af_mob_gesture_callbacks_t;

typedef struct af_mob_contact_slot
{
  bool active;
  int32_t pointer_id;
  float x_pt;
  float y_pt;
  float nx;
  float ny;
} af_mob_contact_slot_t;

typedef enum af_mob_single_state
{
  AF_MOB_SINGLE_IDLE = 0,
  AF_MOB_SINGLE_PENDING = 1,
  AF_MOB_SINGLE_HOLD_ARMED = 2,
  AF_MOB_SINGLE_LEFT_DRAG = 3,
  AF_MOB_SINGLE_TRACKPAD_MOVE = 4
} af_mob_single_state_t;

typedef struct af_mob_gesture
{
  af_mob_gesture_config_t cfg;
  af_mob_gesture_callbacks_t cbs;

  af_mob_contact_slot_t contacts[AF_MOB_GESTURE_MAX_CONTACTS];
  uint32_t active_count;

  /* Single-finger state (DIRECT_MOUSE & TRACKPAD) */
  af_mob_single_state_t single_state;
  int32_t primary_pointer_id;
  bool braked_inertia;
  bool ring_visible;
  bool hold_armed_emitted;
  bool double_tap_drag_armed;
  float start_x_pt;
  float start_y_pt;
  float start_nx;
  float start_ny;
  float last_x_pt;
  float last_y_pt;
  float last_nx;
  float last_ny;
  double single_down_ms;

  /* Last quick-tap history for double-tap-drag */
  bool has_last_tap;
  double last_tap_ms;
  float last_tap_x_pt;
  float last_tap_y_pt;

  /* Virtual trackpad cursor & sub-pixel accumulators */
  float cursor_nx;
  float cursor_ny;
  float cursor_rem_x;
  float cursor_rem_y;

  /* Two-finger state (reuses third/afar-client/include/af_ipad_touch.h) */
  bool two_finger_active;
  double two_finger_start_ms;
  float two_finger_start_nx;
  float two_finger_start_ny;
  af_two_finger_state_t tf;
  af_touch_vel_t vel;
  af_touch_inertia_t inertia;
  float scroll_rem_x;
  float scroll_rem_y;
} af_mob_gesture_t;

void af_mob_gesture_init(af_mob_gesture_t *g, const af_mob_gesture_config_t *cfg,
                         const af_mob_gesture_callbacks_t *cbs);

void af_mob_gesture_set_mode(af_mob_gesture_t *g, af_mob_gesture_mode_t mode, double now_ms);
void af_mob_gesture_set_host_os(af_mob_gesture_t *g, bool is_mac_host);
void af_mob_gesture_set_viewport_pt(af_mob_gesture_t *g, float width_pt, float height_pt);

void af_mob_gesture_pointer_down(af_mob_gesture_t *g, int32_t pointer_id, float x_pt, float y_pt,
                                 float nx, float ny, double now_ms);
void af_mob_gesture_pointer_move(af_mob_gesture_t *g, int32_t pointer_id, float x_pt, float y_pt,
                                 float nx, float ny, double now_ms);
void af_mob_gesture_move_batch(af_mob_gesture_t *g, const af_mob_pointer_sample_t *samples,
                               uint32_t count, double now_ms);
void af_mob_gesture_pointer_up(af_mob_gesture_t *g, int32_t pointer_id, float x_pt, float y_pt,
                               float nx, float ny, double now_ms);
void af_mob_gesture_pointer_cancel(af_mob_gesture_t *g, int32_t pointer_id, double now_ms);
void af_mob_gesture_cancel_all(af_mob_gesture_t *g, double now_ms);

/* Call at 60/120Hz while af_mob_gesture_needs_tick(g) is true; returns true if still active. */
bool af_mob_gesture_tick(af_mob_gesture_t *g, double now_ms);
bool af_mob_gesture_needs_tick(const af_mob_gesture_t *g);
uint32_t af_mob_gesture_active_contact_count(const af_mob_gesture_t *g);

#ifdef __cplusplus
}
#endif

#endif /* AF_MOB_GESTURE_H */
