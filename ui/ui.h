// Watcher Lab on-device UI (LVGL 8.4). Portable: the same code runs on the Watcher and in the
// browser emulator. It talks to tests only through WLP messages (protocol/PROTOCOL.md), so it shows
// whatever runs, whether started from the knob, the touchscreen, or a host.
//
// Screens: home (round carousel of groups) -> group page -> live test or UI app.
//   Opening a group runs its automatic tests (checks, benchmarks) one after another; each is a card
//   that fills in with its result. Live tests (streams, demos, apps, tests with a choice) are cards
//   you open; they start at once, and their description is shown with the result.
// Input model (every action reachable by knob+button alone, and by touch alone):
//   knob turn   -> UI_KEY_NEXT / UI_KEY_PREV (move between cards, scroll results, switch a test's choice)
//   click       -> UI_KEY_OK      (open, run again, stop)
//   long press  -> UI_KEY_BACK
//   button down/up -> UI_KEY_DOWN / UI_KEY_UP (raw; knob test app only)
//   touch       -> LVGL pointer: tap items, tap the centre to open, swipe right or tap ‹ for back.
//                  After a screen change, a finger still down is ignored until it lifts.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

typedef enum {
    UI_KEY_NEXT = 1,
    UI_KEY_PREV = 2,
    UI_KEY_OK = 3,
    UI_KEY_BACK = 4,
    // Raw knob-button state, sent in addition to OK/BACK. Only the knob test app uses them: it shows the
    // press live and exits on a 4 s hold.
    UI_KEY_DOWN = 5,
    UI_KEY_UP = 6,
} ui_key_t;

// All functions must be called from the LVGL context (with the LVGL lock held on the device).
void ui_init(lv_disp_t *disp);
void ui_key(ui_key_t key);
void ui_backend_connected(void);           // backend (re)connected: UI re-reads hello + list
void ui_backend_receive(const char *json);  // one WLP message from the backend (no "WLP1 " prefix)
// A decoded camera frame in the platform's native lv_color_t format. The buffer must stay valid
// until the next call (platforms double-buffer).
void ui_camera_frame(const lv_color_t *px, int w, int h);

// UI apps: interactive tests implemented inside the UI (knob.input, touch.trace, lcd.showcase, toy.particles, toy.touch).
bool ui_is_app(const char *test_id);
// Open an app on request of the platform (e.g. a host ran knob.input on the device).
void ui_app_open_remote(const char *test_id);
void ui_app_stop(void);
// Home sensing (firmware lab_sense.c; the emulator can fake it): STATE value bit 0 = watching (faces), bit 1 =
// listening (wake word), 0 = off. FACE value = faces in view (0 = none), name = the recognised person or NULL.
// WAKE name = the wake word. Shown only on the home screen.
typedef enum { UI_SENSE_STATE, UI_SENSE_FACE, UI_SENSE_WAKE } ui_sense_t;
// UI_SENSE_FACE: value is the number of faces in view, plus this flag once they have been checked for about a
// second and none is enrolled (home greets "Hi, Stranger"); name is the enrolled person recognised, or NULL.
#define UI_FACE_STRANGER 0x100
void ui_sense_event(ui_sense_t kind, int value, const char *name);

// Visual themes (ui_themes.h): each is a palette plus a home face (ui_home.c, ui/faces/*.c). 0 is the original
// look and the default. ui_set_theme rebuilds the current screen (a test or app screen goes home); it may be
// called before ui_init to start in a theme. ui_theme_find returns the index of a theme key, or -1. On the
// device the About screen cycles themes and reports the choice through ui_port_theme_saved.
int ui_theme_count(void);
const char *ui_theme_key(int i);
const char *ui_theme_name(int i);
const char *ui_theme_blurb(int i);
int ui_theme_get(void);
int ui_theme_find(const char *key);
void ui_set_theme(int i);
