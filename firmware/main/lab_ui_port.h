#pragma once
#include <stdbool.h>
// Start the on-device UI (after lab_hw_base_init). Hardware build only.
void lab_ui_port_init(void);
// Show a decoded RGB565 (LVGL byte order) camera frame; the caller keeps the buffer valid until the next call.
void lab_ui_port_camera_frame(const void *rgb565, int w, int h);

// Route knob/button keys (ui.h UI_KEY_*, including raw UI_KEY_DOWN/UP) to a demo first. Return true from the
// hook to consume the key. Runs in the LVGL task. Pass NULL to remove.
void lab_ui_port_set_key_hook(bool (*hook)(int key, void *arg), void *arg);

// Home sensing (lab_sense.c) -> UI: kind is ui.h's ui_sense_t. Safe from any task; dropped if the queue is full.
void lab_ui_port_sense(int kind, int value, const char *name);
