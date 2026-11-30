// Watcher Lab browser emulator: runs the same LVGL UI code as the firmware, compiled to WebAssembly.
// The page (web/index.html) draws the framebuffer into a round canvas and feeds touch + knob input.
#include <emscripten.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
#include "ui.h"

#define W 412
#define H 412

static uint32_t s_fb[W * H];          // RGBA8888 for the canvas
static int s_dirty;
static lv_color_t s_draw_buf[W * 60];  // like the device: partial buffers
static lv_disp_draw_buf_t s_dbuf;
static lv_disp_drv_t s_disp_drv;
static lv_indev_drv_t s_touch_drv;
static int s_tx, s_ty, s_tdown, s_tlatched;
static double s_last_ms;

static void flush_cb(lv_disp_drv_t *drv, const lv_area_t *a, lv_color_t *px)
{
    for (int y = a->y1; y <= a->y2; y++) {
        for (int x = a->x1; x <= a->x2; x++) {
            uint32_t v = lv_color_to32(*px++);  // 0xAARRGGBB
            uint32_t r = (v >> 16) & 0xff, g = (v >> 8) & 0xff, b = v & 0xff;
            s_fb[y * W + x] = 0xff000000u | (b << 16) | (g << 8) | r;
        }
    }
    s_dirty = 1;
    lv_disp_flush_ready(drv);
}

static void touch_read(lv_indev_drv_t *drv, lv_indev_data_t *d)
{
    d->point.x = s_tx;
    d->point.y = s_ty;
    // LVGL samples every 30 ms. A press that starts and ends between two samples (a quick tap)
    // is latched so LVGL still sees it once.
    d->state = (s_tdown || s_tlatched) ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    s_tlatched = 0;
}

EMSCRIPTEN_KEEPALIVE uint32_t *emu_framebuffer(void) { return s_fb; }
EMSCRIPTEN_KEEPALIVE int emu_take_dirty(void) { int d = s_dirty; s_dirty = 0; return d; }
EMSCRIPTEN_KEEPALIVE void emu_touch(int x, int y, int down) { s_tx = x; s_ty = y; s_tdown = down; if (down) s_tlatched = 1; }
EMSCRIPTEN_KEEPALIVE void emu_key(int key) { ui_key((ui_key_t)key); }
EMSCRIPTEN_KEEPALIVE void emu_on_line(const char *line) { ui_backend_receive(line); }

static void loop(void)
{
    double now = emscripten_get_now();
    lv_tick_inc((uint32_t)(now - s_last_ms));
    s_last_ms = now;
    lv_timer_handler();
}

int main(void)
{
    lv_init();
    lv_disp_draw_buf_init(&s_dbuf, s_draw_buf, NULL, W * 60);
    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = W;
    s_disp_drv.ver_res = H;
    s_disp_drv.flush_cb = flush_cb;
    s_disp_drv.draw_buf = &s_dbuf;
    lv_disp_t *disp = lv_disp_drv_register(&s_disp_drv);
    lv_indev_drv_init(&s_touch_drv);
    s_touch_drv.type = LV_INDEV_TYPE_POINTER;
    s_touch_drv.read_cb = touch_read;
    lv_indev_drv_register(&s_touch_drv);
    s_last_ms = emscripten_get_now();
    ui_init(disp);
    emscripten_set_main_loop(loop, 0, 0);
    return 0;
}

EMSCRIPTEN_KEEPALIVE void emu_backend_up(void) { ui_backend_connected(); }

// Camera frames: JavaScript decodes the JPEG and hands over RGB565 pixels (lv_color_t, 16-bit).
static lv_color_t *s_cam[2];
static int s_cam_i;
EMSCRIPTEN_KEEPALIVE lv_color_t *emu_cam_buffer(int w, int h)
{
    s_cam_i ^= 1;
    free(s_cam[s_cam_i]);
    s_cam[s_cam_i] = malloc((size_t)w * h * sizeof(lv_color_t));
    return s_cam[s_cam_i];
}
EMSCRIPTEN_KEEPALIVE void emu_cam_show(int w, int h) { ui_camera_frame(s_cam[s_cam_i], w, h); }
