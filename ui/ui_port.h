// Functions each platform (firmware, browser emulator) implements for the UI.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Send one WLP request (JSON object text, no prefix) to the backend.
void ui_port_send(const char *json);
// A UI app produced a WLP event or its final result (JSON text). The firmware forwards these to the
// host and to a registry worker waiting on the app; the emulator ignores them.
void ui_port_app_event(const char *json);
void ui_port_app_result(const char *json);
// Hardware bits the UI can poke. No-ops in the emulator.
void ui_port_led(uint8_t r, uint8_t g, uint8_t b);
// Theremin (toy.theremin): the synth that the running test plays. hz = pitch, amp 0..1 (0 = silent),
// wave 0 sine, 1 triangle, 2 soft square, 3 saw. Called from the UI on every touch move; cheap.
void ui_port_synth(float hz, float amp, int wave);
void ui_port_power_off(void);
void ui_port_restart(void);
// Short platform label shown on the About screen, e.g. "Watcher" or "Browser emulator".
const char *ui_port_name(void);
// Source tag for results the UI measures itself (UI apps): "hw" on the device, "emu" in the emulator.
const char *ui_port_platform(void);
// Free heap in KB (0 if unknown).
uint32_t ui_port_free_internal_kb(void);
uint32_t ui_port_free_psram_kb(void);
// Camera FX: send a w x h RGB565 image (lv_color_t layout), centred on the screen, straight to the panel instead
// of through LVGL. Row y is sent only over image columns [span[y][0], span[y][1]) (may be empty). skip holds nskip
// screen rectangles {x0, y0, x1, y1} (ends exclusive) left to LVGL: the labels over the image. Called with the
// LVGL lock held. Returns false where there is no direct path (emulator, no panel, image smaller than the
// screen): the UI then has LVGL draw the image.
bool ui_port_direct_image(const void *img, int w, int h, const int16_t (*span)[2], const int (*skip)[4], int nskip);
// Touch inspector (toy.touch): the touch controller's raw reports, before the firmware's ghost filter and LVGL
// (both use only the first point). Copies the latest into *out; returns false where there are none (the
// emulator: the UI then shows LVGL's single pointer).
#define UI_TOUCH_MAX 5
typedef struct {
    int16_t x, y;       // screen pixels
    uint16_t strength;  // 0-255 on the SPD2010; 0 = a lift report
} ui_touch_pt_t;
typedef struct {
    uint32_t seq;         // reports so far; changes with each new one (empty polls don't count)
    uint32_t ms;          // lv_tick_get() when the latest came
    int n;                // points in it
    ui_touch_pt_t pt[UI_TOUCH_MAX];
    int max_points;       // the most points the driver passes on per report
    bool pressed;         // the ghost filter counts a press right now
    int min_strength;     // the filter counts a report only when its strength is over this
    uint32_t ghosts;      // weaker reports (strength 1..min_strength) the filter has ignored since boot
} ui_touch_info_t;
bool ui_port_touch_info(ui_touch_info_t *out);
// Home screen shown (true) or left (false): the firmware runs face + wake-word sensing on home while on USB power
// and reports through ui_sense_event. No-op in the emulator.
void ui_port_home_sense(bool on);
// The user picked a theme on the device (About > Theme): remember it (the firmware in NVS, the emulator in the
// browser) so the platform can pass it to ui_set_theme at the next start.
void ui_port_theme_saved(const char *key);
