// Firmware side of the on-device UI (watcher-lab/ui): message plumbing, knob/button input,
// hardware hooks, and the registry shim for UI apps (knob.input, touch.trace, lcd.showcase, toy.particles, toy.touch).
//
// Threading: the UI runs only in the LVGL task. Everything else talks to it through one queue
// that an lv_timer drains, so nothing here ever takes the LVGL lock from another task.
#include "lab_ui_port.h"

#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_lcd_touch.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "iot_button.h"
#include "iot_knob.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lab_hw.h"
#include "lab_panel.h"
#include "lab_proto.h"
#include "lab_registry.h"
#include "lab_sense.h"
#include "sensecap-watcher.h"
#include "ui.h"
#include "ui_port.h"

static const char *TAG = "lab_ui";

typedef enum { M_JSON, M_KEY, M_APP_OPEN, M_APP_STOP, M_SENSE } msg_kind_t;
typedef struct {
    msg_kind_t kind;
    int key;     // M_KEY: the key; M_SENSE: ui_sense_t
    int value;   // M_SENSE
    char *text;  // malloc'd (JSON, app test id, or M_SENSE name)
} msg_t;

static QueueHandle_t s_q;
static bool s_ready;
// A demo that wants the knob and button for itself (toy.doom): it sees every key first, in the LVGL task.
static bool (*s_key_hook)(int key, void *arg);
static void *s_key_hook_arg;

void lab_ui_port_set_key_hook(bool (*hook)(int key, void *arg), void *arg)
{
    s_key_hook_arg = arg;
    s_key_hook = hook;
}

// A registry worker waiting for a UI app it asked the UI to run (host-started knob/touch/showcase).
static SemaphoreHandle_t s_app_done;
static char *volatile s_app_result;
static volatile bool s_app_waiting;

static bool post(msg_kind_t kind, int key, const char *text, TickType_t wait)
{
    if (!s_q) return false;
    msg_t m = {.kind = kind, .key = key, .text = text ? strdup(text) : NULL};
    if (xQueueSend(s_q, &m, wait) != pdTRUE) {
        free(m.text);  // queue full: drop (only stream events are sent without waiting)
        return false;
    }
    return true;
}

// lab_proto tap: every outgoing WLP message (except blobs) also goes to the UI.
static void tap(const char *json)
{
    bool important = strstr(json, "\"t\":\"res\"") || strstr(json, "\"t\":\"result\"");
    post(M_JSON, 0, json, important ? pdMS_TO_TICKS(200) : 0);
}

static void drain(lv_timer_t *t)
{
    (void)t;
    msg_t m;
    int budget = 24;  // keep the UI responsive under a burst
    while (budget-- && xQueueReceive(s_q, &m, 0) == pdTRUE) {
        switch (m.kind) {
        case M_JSON: ui_backend_receive(m.text); break;
        case M_KEY:
            if (!(s_key_hook && s_key_hook(m.key, s_key_hook_arg))) ui_key((ui_key_t)m.key);
            break;
        case M_APP_OPEN: ui_app_open_remote(m.text); break;
        case M_APP_STOP: ui_app_stop(); break;
        case M_SENSE: ui_sense_event((ui_sense_t)m.key, m.value, m.text); break;
        }
        free(m.text);
    }
}

void lab_ui_port_sense(int kind, int value, const char *name)
{
    if (!s_q) return;
    msg_t m = {.kind = M_SENSE, .key = kind, .value = value, .text = name ? strdup(name) : NULL};
    if (xQueueSend(s_q, &m, 0) != pdTRUE) free(m.text);
}

void ui_port_home_sense(bool on) { lab_sense_set_wanted(on); }

// ---------------------------------------------------------------- knob + button

static void knob_left(void *arg, void *data) { post(M_KEY, UI_KEY_PREV, NULL, 0); }
static void knob_right(void *arg, void *data) { post(M_KEY, UI_KEY_NEXT, NULL, 0); }
static void btn_click(void *arg, void *data) { post(M_KEY, UI_KEY_OK, NULL, pdMS_TO_TICKS(50)); }
static void btn_long(void *arg, void *data) { post(M_KEY, UI_KEY_BACK, NULL, pdMS_TO_TICKS(50)); }
// Raw press state for the knob test app's live indicator.
static void btn_down(void *arg, void *data) { post(M_KEY, UI_KEY_DOWN, NULL, pdMS_TO_TICKS(50)); }
static void btn_up(void *arg, void *data) { post(M_KEY, UI_KEY_UP, NULL, pdMS_TO_TICKS(50)); }

static void input_init(void)
{
    // Read the knob directly (pattern from Seeed's knob_rgb/speech_recognize examples) instead of
    // through LVGL's encoder, so the UI decides what turns and presses mean on every screen.
    // CONFIG_LVGL_INPUT_DEVICE_USE_KNOB=n keeps the BSP from claiming the same pins.
    const knob_config_t kcfg = {.default_direction = 0, .gpio_encoder_a = BSP_KNOB_A, .gpio_encoder_b = BSP_KNOB_B};
    knob_handle_t knob = iot_knob_create(&kcfg);
    if (knob) {
        iot_knob_register_cb(knob, KNOB_LEFT, knob_left, NULL);
        iot_knob_register_cb(knob, KNOB_RIGHT, knob_right, NULL);
    } else {
        ESP_LOGE(TAG, "knob init failed");
    }
    const button_config_t bcfg = {
        .type = BUTTON_TYPE_CUSTOM,
        .long_press_time = 800,
        .short_press_time = 200,
        .custom_button_config = {
            .active_level = 0,
            .button_custom_init = bsp_knob_btn_init,
            .button_custom_get_key_value = bsp_knob_btn_get_key_value,
            .button_custom_deinit = bsp_knob_btn_deinit,
        },
    };
    button_handle_t btn = iot_button_create(&bcfg);
    if (btn) {
        iot_button_register_cb(btn, BUTTON_SINGLE_CLICK, btn_click, NULL);
        iot_button_register_cb(btn, BUTTON_LONG_PRESS_START, btn_long, NULL);
        iot_button_register_cb(btn, BUTTON_PRESS_DOWN, btn_down, NULL);
        iot_button_register_cb(btn, BUTTON_PRESS_UP, btn_up, NULL);
    } else {
        ESP_LOGE(TAG, "button init failed");
    }
}

// ---------------------------------------------------------------- touch: ghost reports and empty polls

// We read the SPD2010 ourselves instead of through Seeed's esp_lvgl_port callback, for two problems:
// 1. Ghost touches. With no finger on the glass, the controller sends single reports of strength 2 (on a 0-255
//    scale), mostly near the rim at the corners of its grid, in bursts, followed by a strength-0 "lift" report
//    (logged 2026-11-20 with the camera mirror running and on the menus). Seeed's callback ignores strength
//    (CONFIG_LVGL_INPUT_DEVICE_SENSITIVITY=-1), so every ghost became a tap: the mirror changed effect on its
//    own, and the toybox list opened theremin or plasma while scrolling. A report counts as a touch only when
//    its strength is over TOUCH_MIN_STRENGTH; weaker ones are ignored (counted as ghosts) and strength 0 is a
//    lift. Until 2026-11-21 a press instead needed 2 reports in a row at about the same spot (4 if all were
//    ghost-weak); the strength limit alone replaced that, so a press starts on its first strong report.
// 2. Empty polls. The controller is polled (no interrupt line). A poll between two of its reports comes back
//    empty, and LVGL reads "empty" as "finger lifted", so one long press became a burst of taps (tapping
//    "System" opened it and left again, 2026-11-19). A press ends only when no report over the strength limit
//    has come for TOUCH_HOLD_MS.
#define TOUCH_HOLD_MS 70
#define TOUCH_MIN_STRENGTH 20  // ghosts measured 2; a finger peaked at 115 in the touch inspector
static lv_point_t s_touch_pt;
static uint32_t s_touch_ms;
static bool s_touch_down;
static uint32_t s_touch_start, s_touch_gaps, s_touch_wmax, s_ghosts, s_ghosts_total;
static bool s_touch_in_gap;

// Touch inspector (toy.touch): the latest raw report, every point, before the filter below (which, like LVGL,
// uses only the first). Written and read only in the LVGL task, so no lock.
#define TOUCH_RAW_MAX (CONFIG_ESP_LCD_TOUCH_MAX_POINTS < UI_TOUCH_MAX ? CONFIG_ESP_LCD_TOUCH_MAX_POINTS : UI_TOUCH_MAX)
static ui_touch_info_t s_tinfo;
static bool s_tinfo_ok;  // the filter is installed, so reports are being recorded

bool ui_port_touch_info(ui_touch_info_t *out)
{
    *out = s_tinfo;
    return s_tinfo_ok;
}

static void touch_filter(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    uint32_t now = lv_tick_get();
    // esp_lvgl_port's touch context starts with the esp_lcd_touch handle (lvgl_port_touch_ctx_t).
    esp_lcd_touch_handle_t tp = *(esp_lcd_touch_handle_t *)drv->user_data;
    esp_lcd_touch_point_data_t rp[TOUCH_RAW_MAX] = {0};
    uint8_t cnt = 0;
    if (esp_lcd_touch_read_data(tp) != ESP_OK || esp_lcd_touch_get_data(tp, rp, &cnt, TOUCH_RAW_MAX) != ESP_OK) cnt = 0;
    if (cnt) {  // an empty poll (between the controller's reports) leaves the last report in place
        s_tinfo.seq++;
        s_tinfo.ms = now;
        s_tinfo.n = cnt;
        for (int i = 0; i < cnt; i++) s_tinfo.pt[i] = (ui_touch_pt_t){rp[i].x, rp[i].y, rp[i].strength};
    }
    const esp_lcd_touch_point_data_t r = rp[0];
    if (cnt && r.strength > 0 && r.strength <= TOUCH_MIN_STRENGTH) {  // too weak: a ghost, treated as no report
        s_ghosts++;
        s_ghosts_total++;
    }
    const bool got = cnt && r.strength > TOUCH_MIN_STRENGTH;
    const lv_point_t pt = {.x = r.x, .y = r.y};

    if (!s_touch_down) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = s_touch_pt;
        if (!got) return;
        s_touch_down = true;
        s_touch_start = now;
        s_touch_gaps = 0;
        s_touch_wmax = 0;
    }
    if (got) {
        s_touch_pt = pt;
        s_touch_ms = now;
        s_touch_in_gap = false;
        if (r.strength > s_touch_wmax) s_touch_wmax = r.strength;
        data->state = LV_INDEV_STATE_PRESSED;
    } else if (now - s_touch_ms < TOUCH_HOLD_MS) {
        if (!s_touch_in_gap) s_touch_gaps++;  // first empty poll of a gap
        s_touch_in_gap = true;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        s_touch_down = false;
        data->state = LV_INDEV_STATE_RELEASED;
        // Each "gap" would have been a separate tap without the hold; "ghosts" are weak reports ignored since the last press.
        ESP_LOGI(TAG, "touch: %lu ms press, peak strength %lu, %lu gaps bridged, %lu ghost reports ignored",
                 (unsigned long)(s_touch_ms - s_touch_start), (unsigned long)s_touch_wmax,
                 (unsigned long)(s_touch_gaps ? s_touch_gaps - 1 : 0), (unsigned long)s_ghosts);
        s_ghosts = 0;
    }
    data->point = s_touch_pt;
}

static void touch_read_held(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    touch_filter(drv, data);
    s_tinfo.pressed = s_touch_down;
    s_tinfo.ghosts = s_ghosts_total;
}

static void touch_filter_install(void)
{
    for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i)) {
        if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER && i->driver->read_cb != touch_read_held) {
            i->driver->read_cb = touch_read_held;
            s_tinfo.max_points = TOUCH_RAW_MAX;
            s_tinfo.min_strength = TOUCH_MIN_STRENGTH;
            s_tinfo_ok = true;
            return;
        }
    }
    ESP_LOGW(TAG, "no touch input device to filter");
}

// ---------------------------------------------------------------- theme (About > Theme), kept in the lab's NVS

#define THEME_NS "ui"
#define THEME_KEY "theme"

static bool theme_nvs_ready(void)
{
    // The partition labelled "nvs" is the lab's own (partitions.csv), never nvsfactory. face_db.c initialises it
    // too; a second init is a no-op. Unlike face_db, never erase here: that would also wipe the enrolled faces.
    return nvs_flash_init() == ESP_OK;
}

void ui_port_theme_saved(const char *key)
{
    nvs_handle_t h;
    if (!theme_nvs_ready() || nvs_open(THEME_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_str(h, THEME_KEY, key) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void theme_restore(void)
{
    nvs_handle_t h;
    char key[24];
    size_t n = sizeof(key);
    if (!theme_nvs_ready() || nvs_open(THEME_NS, NVS_READONLY, &h) != ESP_OK) return;  // nothing saved yet
    if (nvs_get_str(h, THEME_KEY, key, &n) == ESP_OK) {
        const int i = ui_theme_find(key);
        if (i >= 0) ui_set_theme(i);  // before ui_init: just picks the theme it starts in
        ESP_LOGI(TAG, "theme %s%s", key, i < 0 ? " (unknown, using the default)" : "");
    }
    nvs_close(h);
}

// ---------------------------------------------------------------- init

void lab_ui_port_init(void)
{
    s_q = xQueueCreate(64, sizeof(msg_t));
    s_app_done = xSemaphoreCreateBinary();
    lab_proto_set_tap(tap);
    input_init();
    if (!lvgl_port_lock(0)) return;
    touch_filter_install();
    theme_restore();
    ui_init(lab_hw_disp());
    lv_timer_create(drain, 15, NULL);
    ui_backend_connected();
    lvgl_port_unlock();
    s_ready = true;
}

// Camera test: hand a decoded frame to the UI. Caller keeps the buffer valid until the next call.
void lab_ui_port_camera_frame(const void *rgb565, int w, int h)
{
    if (!s_ready || !lvgl_port_lock(100)) return;
    ui_camera_frame((const lv_color_t *)rgb565, w, h);
    lvgl_port_unlock();
}

// ---------------------------------------------------------------- ui_port.h

// Camera FX direct path (ui_port.h). Bands of up to DIMG_ROWS screen rows, each only as wide as the disc in those
// rows (x rounded out to 4 px for the SPD2010) and split around the label rectangles. LVGL's two draw buffers
// (internal DMA RAM) carry the bands: we hold the LVGL lock and lab_panel_lock waits out LVGL's last flush, so
// LVGL isn't using them. Measured 2026-11-20: LVGL redrawing the frame itself cost the effect task ~35 ms a
// frame on the heavy effects.
#define DIMG_ROWS 16
static SemaphoreHandle_t s_dimg_free;  // LVGL draw buffers not on the bus (released in send order)

static void IRAM_ATTR dimg_done(void *arg)
{
    (void)arg;
    xSemaphoreGiveFromISR(s_dimg_free, NULL);
}

bool ui_port_direct_image(const void *img, int w, int h, const int16_t (*span)[2], const int (*skip)[4], int nskip)
{
    const int S = DRV_LCD_H_RES;
    if (w < S || h < S || !lab_panel_init()) return false;
    lv_disp_t *disp = lab_hw_disp();
    lv_disp_draw_buf_t *db = disp ? lv_disp_get_draw_buf(disp) : NULL;
    if (!db || !db->buf1 || !db->buf2 || db->size < (uint32_t)S * DIMG_ROWS) return false;
    if (!s_dimg_free && !(s_dimg_free = xSemaphoreCreateCounting(2, 2))) return false;
    uint16_t *bufs[2] = {db->buf1, db->buf2};
    const uint16_t *src = img;
    const int ox = (w - S) / 2, oy = (h - S) / 2;
    int b = 0;
    lab_panel_lock();
    for (int y = 0, yb; y < S; y = yb) {
        yb = y + DIMG_ROWS < S ? y + DIMG_ROWS : S;
        for (int k = 0; k < nskip; k++) {  // no label edge inside a band
            if (skip[k][1] > y && skip[k][1] < yb) yb = skip[k][1];
            if (skip[k][3] > y && skip[k][3] < yb) yb = skip[k][3];
        }
        int bx0 = S, bx1 = 0;
        for (int r = y; r < yb; r++) {
            const int x0 = span[r + oy][0] - ox, x1 = span[r + oy][1] - ox;
            if (x0 >= x1) continue;
            if (x0 < bx0) bx0 = x0;
            if (x1 > bx1) bx1 = x1;
        }
        bx0 = bx0 < 0 ? 0 : bx0 & ~3;
        bx1 = (bx1 + 3) & ~3;
        if (bx1 > S) bx1 = S;
        if (bx0 >= bx1) continue;
        int seg[4][2] = {{bx0, bx1}}, nseg = 1;  // the band minus the labels that cover its rows
        for (int k = 0; k < nskip; k++) {
            if (!(skip[k][1] <= y && y < skip[k][3])) continue;
            const int rx0 = skip[k][0] & ~3, rx1 = (skip[k][2] + 3) & ~3;
            int out[4][2], n = 0;
            for (int i = 0; i < nseg; i++) {
                if (rx1 <= seg[i][0] || rx0 >= seg[i][1]) {
                    out[n][0] = seg[i][0], out[n][1] = seg[i][1], n++;
                    continue;
                }
                if (seg[i][0] < rx0 && n < 4) out[n][0] = seg[i][0], out[n][1] = rx0, n++;
                if (rx1 < seg[i][1] && n < 4) out[n][0] = rx1, out[n][1] = seg[i][1], n++;
            }
            memcpy(seg, out, sizeof(seg));
            nseg = n;
        }
        for (int i = 0; i < nseg; i++) {
            const int x0 = seg[i][0], width = seg[i][1] - x0;
            xSemaphoreTake(s_dimg_free, portMAX_DELAY);
            uint16_t *d = bufs[b];
            for (int r = y; r < yb; r++, d += width) memcpy(d, src + (size_t)(r + oy) * w + x0 + ox, width * 2);
            lab_panel_draw(x0, y, x0 + width, yb, bufs[b], dimg_done, NULL);
            b ^= 1;
        }
    }
    lab_panel_unlock();  // returns once every band is sent
    return true;
}

void ui_port_send(const char *json)
{
    // From the LVGL task. lab_handle_line never takes the LVGL lock (responses reach the UI
    // through the queue), so this can't deadlock.
    lab_handle_line(json);
}

void ui_port_app_event(const char *json) { lab_proto_send_text_notap(json); }

void ui_port_app_result(const char *json)
{
    if (s_app_waiting) {  // a host started this app: its registry worker reports the result
        s_app_result = strdup(json);
        xSemaphoreGive(s_app_done);
    } else {              // started on the device: tell the host directly (the UI already has it)
        lab_proto_send_text_notap(json);
    }
}

void ui_port_led(uint8_t r, uint8_t g, uint8_t b)
{
    if (lab_hw_rgb_init()) bsp_rgb_set(r, g, b);
}

void ui_port_synth(float hz, float amp, int wave) { lab_toy_synth(hz, amp, wave); }
void ui_port_power_off(void) { bsp_system_shutdown(); }
void ui_port_restart(void) { esp_restart(); }
const char *ui_port_name(void) { return "Watcher"; }
const char *ui_port_platform(void) { return "hw"; }
uint32_t ui_port_free_internal_kb(void) { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024; }
uint32_t ui_port_free_psram_kb(void) { return heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024; }

// ---------------------------------------------------------------- registry shim for UI apps

static void t_ui_app(lab_ctx_t *ctx)
{
    if (!s_ready) {
        lab_fail(ctx, "on-device UI not running");
        return;
    }
    s_app_result = NULL;
    xSemaphoreTake(s_app_done, 0);
    s_app_waiting = true;
    post(M_APP_OPEN, 0, lab_test_id(ctx), pdMS_TO_TICKS(200));
    // Wait for the user to finish (long-press) or for a host "stop", up to 10 minutes.
    int64_t waited = 0;
    bool stop_sent = false;
    while (xSemaphoreTake(s_app_done, pdMS_TO_TICKS(100)) != pdTRUE) {
        waited += 100;
        // Retry until the UI queue accepts it: a busy app (e.g. the showcase streaming fps events) can fill
        // the queue, and a dropped stop left the test running for 10 minutes (seen 2026-11-19).
        if ((lab_stopping(ctx) || waited > 600000) && !stop_sent) {
            stop_sent = post(M_APP_STOP, 0, NULL, pdMS_TO_TICKS(200));
        }
        if (waited > 605000) break;
    }
    s_app_waiting = false;
    cJSON *r = s_app_result ? cJSON_Parse(s_app_result) : NULL;
    free(s_app_result);
    s_app_result = NULL;
    if (!r) {
        lab_fail(ctx, "app did not report a result");
        return;
    }
    const cJSON *m;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(r, "metrics")) {
        const cJSON *b = cJSON_GetObjectItem(m, "better");
        lab_metric(ctx, cJSON_GetObjectItem(m, "name")->valuestring, cJSON_GetObjectItem(m, "value")->valuedouble,
                   cJSON_GetObjectItem(m, "unit")->valuestring, cJSON_IsString(b) ? b->valuestring : NULL);
    }
    const cJSON *notes = cJSON_GetObjectItem(r, "notes");
    if (cJSON_IsString(notes) && notes->valuestring[0]) lab_notef(ctx, "%s", notes->valuestring);
    cJSON_Delete(r);
}

const lab_impl_t lab_impls_ui[] = {
    {"knob.input", t_ui_app},
    {"touch.trace", t_ui_app},
    {"lcd.showcase", t_ui_app},
    {"toy.particles", t_ui_app},
    {"toy.touch", t_ui_app},
    {NULL, NULL},
};
