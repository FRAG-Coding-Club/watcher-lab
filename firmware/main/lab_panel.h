// Drawing straight to the LCD panel, bypassing LVGL (toy.plasma, toy.doom).
//
//   lab_panel_lock();                       // takes the LVGL lock: LVGL can't flush while we draw
//   lab_panel_draw(x0, y0, x1, y1, buf, done_cb, arg);   // queue a region; done_cb(arg) runs in the ISR when sent
//   ...
//   lab_panel_unlock();                     // waits until every queued region is sent, then releases LVGL
//
// Rules:
// - The buffer must be DMA-capable internal RAM (MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) and stay untouched until
//   its done_cb has run. Buffers are big-endian RGB565 (byte-swapped, like LV_COLOR_16_SWAP).
// - Release the lock regularly (e.g. once per frame): the UI drains knob/button input and backend messages
//   in the LVGL task, so holding the lock for seconds freezes input. Lower your task's priority below the
//   LVGL task (4) so it can take the lock in between.
// - LVGL keeps working: the shared completion callback hands LVGL's own flushes back to it, which is why
//   transfers must never interleave (hence the lock).
// - After a demo, lv_obj_invalidate(lv_scr_act()) so LVGL repaints what was drawn over.
#pragma once
#include <stdbool.h>

bool lab_panel_init(void);  // idempotent; false if there is no panel (QEMU)
void lab_panel_lock(void);
void lab_panel_draw(int x0, int y0, int x1, int y1, const void *buf, void (*done)(void *arg), void *arg);
void lab_panel_unlock(void);
