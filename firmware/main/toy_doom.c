// toy.doom: the original DOOM engine (doomgeneric, GPL-2.0) playing the shareware DOOM1.WAD v1.9.
//
// Controls: knob detent = turn, knob held = fire, on-screen stick = move/strafe (full deflection runs),
// USE button = open doors / respawn (hold it 2 s: restart the level), hold the knob 5 s to quit.
//
// How it fits together:
// - The WAD lives raw in the "doomwad" flash partition (tools/lab.sh flash PORT --doom). This worker task
//   (lab_test, internal stack) checks it; the engine then reads lumps on demand into its zone heap, where it
//   caches them like vanilla DOOM reading from disk. The reads run in a small helper task with an internal
//   stack: flash calls are never made from the game task, whose stack is in PSRAM and would crash while the
//   flash cache is off.
// - The engine runs in its own task (32 KB stack in PSRAM, core 1, priority 3: below LVGL's 4, so the UI
//   keeps draining input). It renders 320x200 palette indices; DG_DrawFrame scales them 1.15x (nearest
//   neighbour) to big-endian RGB565 in DMA stripes and sends them straight to the panel through lab_panel.
// - Input arrives in the LVGL task (knob/button through the lab_ui_port key hook, touch through LVGL widgets)
//   and crosses to the game task through a FreeRTOS queue. Key holds are timed in tics, not milliseconds.
// - Nothing writes flash: the component stubs every file call (components/doomgeneric/src/dg_watcher.h).
// - Quitting pauses DOOM rather than ending it: DOOM's globals can't be reset, so the engine is started once
//   and kept (game task, zone heap with its cached lumps, framebuffer: ~3.2 MB of PSRAM). The next launch resumes where the player left
//   off, with DOOM's clock frozen while paused. The screen, key hook, DMA stripes (internal RAM) and panel use
//   are torn down on every quit and rebuilt on every launch. Only an engine error (I_Error) ends it for good.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "doomgeneric_watcher.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_hw.h"
#include "lab_panel.h"
#include "lab_registry.h"
#include "lab_ui_port.h"
#include "lvgl.h"
#include "ui.h"

static const char *TAG = "toy.doom";

// ---------------------------------------------------------------- layout (412 x 412 round panel)
// The 320x200 frame is shown 1.15x (368x230, nearest neighbour). Placed so the bottom corners (status bar)
// stay inside the circle (worst corner 204 px from the centre) and only the top corners clip a little: at the
// top row about 36 px per side are cut, fading out by y 118. x starts on a multiple of 4 and the width is a
// multiple of 4 (SPD2010; the BSP's LVGL rounder does the same). Stick and USE fit in the 120 px below.
#define VIEW_W 368
#define VIEW_H 230
#define VIEW_X 24
#define VIEW_Y 62
#define JOY_CX 140  // stick base centre; base fits inside the circle and below the view
#define JOY_CY 344
#define JOY_D 100
#define THUMB_D 40
#define JOY_TRAVEL 34  // thumb travel from the centre, px
#define USE_CX 270
#define USE_CY 340
#define USE_D 80
#define FPS_PERIOD_MS 500

// ---------------------------------------------------------------- tuning
#define DETENT_DEG 15.0f      // turn per knob detent (5 was far too slow, user 2026-11-20); fast spins turn 1.5x
#define AXIS_ON 0.35f         // stick deflection (0..1) that starts a move...
#define AXIS_OFF 0.22f        // ...and the smaller one that stops it (hysteresis)
#define RUN_ON 0.92f          // near the rim: run
#define RUN_OFF 0.80f
#define MIN_HOLD_TICS 2       // every key press reaches at least this many ticcmds, however short the tap
#define QUIT_HOLD_MS 5000
#define WAD_NAME "doom1.wad"
#define WAD_SUBTYPE 0x41

// ---------------------------------------------------------------- state shared between tasks

typedef struct {
    uint8_t kind;  // IN_KEY or IN_DETENT
    uint8_t key;   // engine key code (IN_KEY)
    int8_t v;      // IN_KEY: 1 down / 0 up; IN_DETENT: +1 right / -1 left
} in_msg_t;
enum { IN_KEY, IN_DETENT, IN_RESTART };
#define RESTART_HOLD_MS 2000  // hold USE this long to restart the current level

static QueueHandle_t s_inq;              // LVGL task -> game task
static SemaphoreHandle_t s_done;         // game task -> worker: paused (quit) or stopped (engine error)
static SemaphoreHandle_t s_resume;       // worker -> game task: play again
static SemaphoreHandle_t s_free_bufs;    // DMA stripe buffers not in flight (counting, 2)
static TaskHandle_t s_task;
static volatile bool s_quit;
static volatile uint32_t s_btn_down_ms;  // knob held since (ms, never 0), 0 = released
static bool s_engine_dead;               // the engine stopped for good (error): it can't start again this boot
static uint32_t s_launches;              // launches of this engine instance (1 = started fresh)

static volatile int s_exit_code;
static volatile bool s_exited;           // the engine called exit()/I_Error
static EXT_RAM_BSS_ATTR char s_exit_msg[160];

static int64_t s_base_us, s_first_frame_us, s_end_us;
static int64_t s_paused_us;              // time spent paused, hidden from DOOM's clock
static uint32_t s_frames;

// Stripes: 2 DMA buffers in internal RAM, refilled while the other is on the bus.
static uint16_t *s_stripe[2];
static int s_stripe_h;
static EXT_RAM_BSS_ATTR uint16_t s_lut[256];  // palette -> big-endian RGB565 (stays in the data cache)
static EXT_RAM_BSS_ATTR uint16_t s_xmap[VIEW_W];  // view column -> source column

// LVGL objects (touched only with the LVGL lock held)
static lv_obj_t *s_scr, *s_prev_scr, *s_thumb, *s_fps_lbl;
static lv_timer_t *s_fps_timer;
static uint32_t s_fps_frames, s_fps_ms;
static int s_joy_axis_x, s_joy_axis_y;  // -1 / 0 / +1 after hysteresis
static bool s_joy_run;

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// ---------------------------------------------------------------- input: LVGL task side

static void send_in(uint8_t kind, uint8_t key, int8_t v)
{
    in_msg_t m = {.kind = kind, .key = key, .v = v};
    if (s_inq) xQueueSend(s_inq, &m, 0);  // full (game stalled): drop rather than block the UI
}

static bool key_hook(int key, void *arg)
{
    (void)arg;
    switch (key) {
    case UI_KEY_NEXT: send_in(IN_DETENT, 0, +1); break;
    case UI_KEY_PREV: send_in(IN_DETENT, 0, -1); break;
    case UI_KEY_DOWN:
        s_btn_down_ms = now_ms() | 1;
        send_in(IN_KEY, DG_KEY_FIRE, 1);
        break;
    case UI_KEY_UP:
        s_btn_down_ms = 0;
        send_in(IN_KEY, DG_KEY_FIRE, 0);
        break;
    default: break;  // UI_KEY_OK / UI_KEY_BACK (click, long press): swallowed while DOOM runs
    }
    return true;
}

static int axis_update(int state, float v)
{
    if (state == 0) return v > AXIS_ON ? 1 : v < -AXIS_ON ? -1 : 0;
    if (state > 0) return v < -AXIS_ON ? -1 : v < AXIS_OFF ? 0 : 1;
    return v > AXIS_ON ? 1 : v > -AXIS_OFF ? 0 : -1;
}

static void joy_set(int ax, int ay, bool run)
{
    if (ay != s_joy_axis_y) {
        if (s_joy_axis_y) send_in(IN_KEY, s_joy_axis_y < 0 ? DG_KEY_UPARROW : DG_KEY_DOWNARROW, 0);
        if (ay) send_in(IN_KEY, ay < 0 ? DG_KEY_UPARROW : DG_KEY_DOWNARROW, 1);
        s_joy_axis_y = ay;
    }
    if (ax != s_joy_axis_x) {
        if (s_joy_axis_x) send_in(IN_KEY, s_joy_axis_x < 0 ? DG_KEY_STRAFE_L : DG_KEY_STRAFE_R, 0);
        if (ax) send_in(IN_KEY, ax < 0 ? DG_KEY_STRAFE_L : DG_KEY_STRAFE_R, 1);
        s_joy_axis_x = ax;
    }
    if (run != s_joy_run) {
        send_in(IN_KEY, DG_KEY_RSHIFT, run);
        s_joy_run = run;
    }
}

static void joy_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
        lv_point_t p;
        lv_indev_get_point(lv_indev_get_act(), &p);
        float dx = (float)(p.x - JOY_CX), dy = (float)(p.y - JOY_CY);
        float r = sqrtf(dx * dx + dy * dy);
        if (r > JOY_TRAVEL) {
            dx *= JOY_TRAVEL / r;
            dy *= JOY_TRAVEL / r;
        }
        lv_obj_set_pos(s_thumb, (JOY_D - THUMB_D) / 2 + (int)dx, (JOY_D - THUMB_D) / 2 + (int)dy);
        float m = r / JOY_TRAVEL;
        joy_set(axis_update(s_joy_axis_x, dx / JOY_TRAVEL), axis_update(s_joy_axis_y, dy / JOY_TRAVEL),
                s_joy_run ? m > RUN_OFF : m > RUN_ON);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        lv_obj_set_pos(s_thumb, (JOY_D - THUMB_D) / 2, (JOY_D - THUMB_D) / 2);
        joy_set(0, 0, false);
    }
}

static uint32_t s_use_down_ms;  // LVGL task only
static bool s_use_restarted;

static void use_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *btn = lv_event_get_target(e);
    if (code == LV_EVENT_PRESSED) {
        s_use_down_ms = now_ms();
        s_use_restarted = false;
        send_in(IN_KEY, DG_KEY_USE, 1);
    } else if (code == LV_EVENT_PRESSING && !s_use_restarted && now_ms() - s_use_down_ms >= RESTART_HOLD_MS) {
        s_use_restarted = true;  // once per hold
        send_in(IN_RESTART, 0, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0xa02020), LV_STATE_PRESSED);  // feedback: it happened
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        send_in(IN_KEY, DG_KEY_USE, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x606060), LV_STATE_PRESSED);
    }
}

static void scr_deleted(lv_event_t *e)
{
    (void)e;
    s_scr = NULL;  // someone else deleted our screen (e.g. the UI changed screens): don't touch it again
    s_thumb = NULL;
    s_fps_lbl = NULL;
}

static void fps_tick(lv_timer_t *t)  // LVGL task, twice a second
{
    (void)t;
    uint32_t f = s_frames, ms = now_ms();
    if (s_fps_lbl && ms > s_fps_ms) {
        lv_label_set_text_fmt(s_fps_lbl, "%lu fps", (unsigned long)((f - s_fps_frames) * 1000 + (ms - s_fps_ms) / 2) / (ms - s_fps_ms));
    }
    s_fps_frames = f;
    s_fps_ms = ms;
}

static lv_obj_t *round_obj(lv_obj_t *parent, int d, uint32_t bg, uint32_t border)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, d, d);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(border), 0);
    lv_obj_set_style_border_width(o, 2, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN);
    return o;
}

// Black screen, controls only outside the game view (LVGL must never draw over DOOM's rectangle).
static void build_screen(void)
{
    joy_set(0, 0, false);  // a rebuilt screen: release whatever the old stick or USE button held
    send_in(IN_KEY, DG_KEY_USE, 0);
    lv_obj_t *s = lv_obj_create(NULL);
    lv_obj_remove_style_all(s);
    lv_obj_set_style_bg_color(s, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s, scr_deleted, LV_EVENT_DELETE, NULL);

    lv_obj_t *joy = round_obj(s, JOY_D, 0x202020, 0x606060);
    lv_obj_set_pos(joy, JOY_CX - JOY_D / 2, JOY_CY - JOY_D / 2);
    lv_obj_add_flag(joy, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_set_ext_click_area(joy, 16);
    lv_obj_add_event_cb(joy, joy_event, LV_EVENT_ALL, NULL);
    s_thumb = round_obj(joy, THUMB_D, 0x8a1c1c, 0xd04040);
    lv_obj_clear_flag(s_thumb, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_thumb, (JOY_D - THUMB_D) / 2, (JOY_D - THUMB_D) / 2);

    lv_obj_t *use = round_obj(s, USE_D, 0x303030, 0x808080);
    lv_obj_set_pos(use, USE_CX - USE_D / 2, USE_CY - USE_D / 2);
    lv_obj_add_flag(use, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_set_style_bg_color(use, lv_color_hex(0x606060), LV_STATE_PRESSED);
    lv_obj_add_event_cb(use, use_event, LV_EVENT_ALL, NULL);
    lv_obj_t *ul = lv_label_create(use);
    lv_label_set_text(ul, "USE");
    lv_obj_set_style_text_color(ul, lv_color_white(), 0);
    lv_obj_set_style_text_font(ul, &lv_font_montserrat_20, 0);
    lv_obj_center(ul);

    // fps, tiny, at the very top (Montserrat 14 is the smallest font in this build).
    s_fps_lbl = lv_label_create(s);
    lv_label_set_text(s_fps_lbl, "");
    lv_obj_set_style_text_color(s_fps_lbl, lv_color_hex(0x909090), 0);
    lv_obj_set_style_text_font(s_fps_lbl, &lv_font_montserrat_14, 0);
    lv_obj_align(s_fps_lbl, LV_ALIGN_TOP_MID, 0, 0);
    s_fps_frames = s_frames;
    s_fps_ms = now_ms();
    if (!s_fps_timer) s_fps_timer = lv_timer_create(fps_tick, FPS_PERIOD_MS, NULL);

    s_scr = s;
    lv_scr_load(s);
}

// ---------------------------------------------------------------- input: game task side

#define N_HELD 8
static const uint8_t HELD_KEYS[N_HELD] = {DG_KEY_UPARROW, DG_KEY_DOWNARROW, DG_KEY_STRAFE_L, DG_KEY_STRAFE_R,
                                          DG_KEY_RSHIFT,  DG_KEY_FIRE,      DG_KEY_USE,      0};
static bool s_want[N_HELD], s_latch[N_HELD], s_sent[N_HELD];
static uint32_t s_sent_pass[N_HELD], s_pass;
static struct {
    uint8_t key, down;
} s_evq[32];
static int s_evq_head, s_evq_tail;

static void evq_push(uint8_t key, uint8_t down)
{
    if (s_evq_tail - s_evq_head >= (int)(sizeof(s_evq) / sizeof(s_evq[0]))) return;
    s_evq[s_evq_tail % 32].key = key;
    s_evq[s_evq_tail % 32].down = down;
    s_evq_tail++;
}

// Once per ticcmd (patched I_GetEvent). Turns from the knob are injected as mouse motion: an exact angle
// per detent, summed within a tic. Keys are re-derived from the wanted state, each press held for at least
// MIN_HOLD_TICS ticcmds, so a tap shorter than a tic still registers.
void DG_StartTic(void)
{
    s_pass++;
    in_msg_t m;
    int detents = 0;
    while (s_inq && xQueueReceive(s_inq, &m, 0) == pdTRUE) {
        if (m.kind == IN_DETENT) {
            detents += m.v;
            continue;
        }
        if (m.kind == IN_RESTART) {
            DG_RestartLevel();  // takes effect at the next G_Ticker
            continue;
        }
        for (int i = 0; i < N_HELD; i++) {
            if (HELD_KEYS[i] == m.key) {
                s_want[i] = m.v != 0;
                if (m.v) s_latch[i] = true;
            }
        }
    }
    if (detents) {
        // BAM units: 65536 per turn; G_BuildTiccmd turns by mousex * 8.
        float units = fabsf((float)detents) * DETENT_DEG * 65536.0f / 360.0f / 8.0f;
        if (detents >= 2 || detents <= -2) units *= 1.5f;
        DG_PostMouseTurn(detents > 0 ? (int)units : -(int)units);
    }
    for (int i = 0; i < N_HELD && HELD_KEYS[i]; i++) {
        bool want = s_want[i] || s_latch[i];
        if (want && !s_sent[i]) {
            evq_push(HELD_KEYS[i], 1);
            s_sent[i] = true;
            s_sent_pass[i] = s_pass;
        } else if (!want && s_sent[i] && s_pass - s_sent_pass[i] >= MIN_HOLD_TICS) {
            evq_push(HELD_KEYS[i], 0);
            s_sent[i] = false;
        }
        s_latch[i] = false;  // that press has been seen (it is down now, for at least MIN_HOLD_TICS)
    }
}

// Game task, while the engine isn't ticking (pause and resume): forget queued input and release every key
// DOOM thinks is held, so nothing stays stuck across a pause. The key-ups reach DOOM on the next tic.
static void release_all_keys(void)
{
    in_msg_t m;
    while (s_inq && xQueueReceive(s_inq, &m, 0) == pdTRUE) {
    }
    for (int i = 0; i < N_HELD && HELD_KEYS[i]; i++) {
        if (s_sent[i]) evq_push(HELD_KEYS[i], 0);
        s_sent[i] = s_want[i] = s_latch[i] = false;
    }
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    if (s_evq_head == s_evq_tail) return 0;
    *key = s_evq[s_evq_head % 32].key;
    *pressed = s_evq[s_evq_head % 32].down;
    s_evq_head++;
    return 1;
}

// ---------------------------------------------------------------- platform functions

void DG_Init(void) {}
void DG_SetWindowTitle(const char *title) { (void)title; }
void DG_Log(const char *line) { ESP_LOGI("doom", "%s", line); }

// DOOM's clock: stopped while paused, so a resume doesn't fast-forward through the missed tics.
uint32_t DG_GetTicksMs(void) { return (uint32_t)((esp_timer_get_time() - s_base_us - s_paused_us) / 1000) + 1; }

void DG_SleepMs(uint32_t ms)
{
    TickType_t t = pdMS_TO_TICKS(ms);
    vTaskDelay(t ? t : 1);
}

// ISR (lab_panel's IRAM completion callback, which may run while the flash cache is off): IRAM too.
static void IRAM_ATTR stripe_done(void *arg)  // one stripe has left the bus
{
    (void)arg;
    xSemaphoreGiveFromISR(s_free_bufs, NULL);
}

// View rows y0..y0+rows-1 (in view coordinates), scaled nearest-neighbour from the 320x200 frame.
static void convert_rows(uint16_t *dst, const uint8_t *fb, int y0, int rows)
{
    for (int y = y0; y < y0 + rows; y++) {
        const uint8_t *src = fb + (y * DG_RESY / VIEW_H) * DG_RESX;
        const uint16_t *xm = s_xmap;
        uint32_t *d = (uint32_t *)dst;
        for (int n = VIEW_W / 2; n > 0; n--, xm += 2) *d++ = s_lut[src[xm[0]]] | ((uint32_t)s_lut[src[xm[1]]] << 16);
        dst += VIEW_W;
    }
}

void DG_DrawFrame(void)
{
    DG_TakePalette(s_lut);
    const uint8_t *fb = DG_VideoBuffer();
    const int H = s_stripe_h;
    int b = 0;
    if (!s_xmap[VIEW_W - 1]) {
        for (int x = 0; x < VIEW_W; x++) s_xmap[x] = (uint16_t)(x * DG_RESX / VIEW_W);
    }
    xSemaphoreTake(s_free_bufs, portMAX_DELAY);
    convert_rows(s_stripe[b], fb, 0, H < VIEW_H ? H : VIEW_H);

    lab_panel_lock();
    // LVGL can release its lock with its last flush still on the bus; lab_panel's completion routing assumes
    // no LVGL transfer is in flight when ours start, so wait for it.
    lv_disp_t *disp = lab_hw_disp();
    if (disp) {
        lv_disp_draw_buf_t *db = lv_disp_get_draw_buf(disp);
        for (int i = 0; db && db->flushing && i < 100; i++) vTaskDelay(1);
    }
    for (int y = 0; y < VIEW_H; y += H) {
        int h = y + H > VIEW_H ? VIEW_H - y : H;
        lab_panel_draw(VIEW_X, VIEW_Y + y, VIEW_X + VIEW_W, VIEW_Y + y + h, s_stripe[b], stripe_done, NULL);
        int ny = y + H;
        if (ny < VIEW_H) {
            b ^= 1;
            xSemaphoreTake(s_free_bufs, portMAX_DELAY);  // that buffer's previous stripe has been sent
            convert_rows(s_stripe[b], fb, ny, ny + H > VIEW_H ? VIEW_H - ny : H);
        }
    }
    lab_panel_unlock();  // returns once every stripe is sent (both buffers free again)

    if (!s_frames++) s_first_frame_us = esp_timer_get_time();
}

void DG_Exited(int code, const char *msg)
{
    s_exit_code = code;
    snprintf(s_exit_msg, sizeof(s_exit_msg), "%s", msg ? msg : "");
    s_exited = true;
    s_end_us = esp_timer_get_time();
    xSemaphoreGive(s_done);
    vTaskSuspend(NULL);  // the worker deletes this task
    for (;;) vTaskDelay(portMAX_DELAY);
}

static void game_task(void *arg)
{
    (void)arg;
    // E1M1, "Hurt me plenty", no title screen or menus.
    static char *argv[] = {"doom", "-iwad", WAD_NAME, "-skill", "3", "-warp", "1", "1", "-nogui", NULL};
    s_base_us = esp_timer_get_time();
    s_paused_us = 0;
    doomgeneric_Create(9, argv);  // D_DoomMain: init, then the first tick
    for (;;) {
        while (!s_quit) {
            doomgeneric_Tick();
            uint32_t down = s_btn_down_ms;
            if (down && now_ms() - down >= QUIT_HOLD_MS) s_quit = true;
        }
        // Quit = pause. The worker tears down the screen and stripes; DOOM keeps its state and memory.
        int64_t paused_at = esp_timer_get_time();
        s_end_us = paused_at;
        release_all_keys();
        xSemaphoreGive(s_done);
        xSemaphoreTake(s_resume, portMAX_DELAY);  // the next launch (it has reset s_quit and rebuilt the screen)
        s_paused_us += esp_timer_get_time() - paused_at;
        release_all_keys();
    }
}

// ---------------------------------------------------------------- WAD from the doomwad partition
// Read on demand. esp_partition_read reaches above 16 MB (the flash cache doesn't, on this quad flash), but it
// turns the cache off while it runs, which a task with its stack in PSRAM must never be doing: the game task
// hands each read to a helper task with a small internal stack, which exists only while DOOM is playing.

static const esp_partition_t *s_wad_part;
static size_t s_wad_len;
static TaskHandle_t s_reader;
static SemaphoreHandle_t s_rd_req, s_rd_done;
static struct {
    unsigned int off;
    void *buf;
    size_t len;
    esp_err_t err;
} s_rd;
static volatile uint32_t s_rd_count;
static volatile int64_t s_rd_us;  // time the game task spent waiting for flash, this session

static void reader_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_rd_req, portMAX_DELAY);
        s_rd.err = esp_partition_read(s_wad_part, s_rd.off, s_rd.buf, s_rd.len);
        xSemaphoreGive(s_rd_done);
    }
}

static size_t wad_read(unsigned int off, void *buf, size_t len)  // game task (via the engine's W_Read)
{
    int64_t t = esp_timer_get_time();
    s_rd.off = off;
    s_rd.buf = buf;
    s_rd.len = len;
    xSemaphoreGive(s_rd_req);
    xSemaphoreTake(s_rd_done, portMAX_DELAY);
    s_rd_us += esp_timer_get_time() - t;
    s_rd_count++;
    if (s_rd.err != ESP_OK) {
        ESP_LOGE(TAG, "WAD read at %u (%u B): %s", off, (unsigned)len, esp_err_to_name(s_rd.err));
        return 0;  // the engine reports it (W_ReadLump -> I_Error) and stops cleanly
    }
    return len;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// Worker task: the partition is there, holds an IWAD, and how long it is.
static bool wad_check(lab_ctx_t *ctx)
{
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, WAD_SUBTYPE, "doomwad");
    if (!part) {
        lab_fail(ctx, "No \"doomwad\" partition in this firmware's table. Flash it: tools/lab.sh flash PORT --doom");
        return false;
    }
    uint8_t hdr[12];
    esp_err_t err = esp_partition_read(part, 0, hdr, sizeof(hdr));
    if (err != ESP_OK) {
        lab_fail(ctx, "Can't read the doomwad partition at 0x%lx (%s): this flash chip may not support reads above 16 MB",
                 (unsigned long)part->address, esp_err_to_name(err));
        return false;
    }
    if (memcmp(hdr, "IWAD", 4)) {
        lab_fail(ctx, "WAD not flashed: tools/lab.sh flash PORT --doom");
        return false;
    }
    uint32_t nlumps = le32(hdr + 4), dirofs = le32(hdr + 8);
    if (nlumps == 0 || nlumps > 8192 || dirofs >= part->size || dirofs + nlumps * 16 > part->size) {
        lab_fail(ctx, "The WAD in flash looks corrupt (header: %lu lumps, directory at %lu). Reflash: tools/lab.sh flash PORT --doom",
                 (unsigned long)nlumps, (unsigned long)dirofs);
        return false;
    }
    // Length = the furthest byte the directory or any lump uses (read in 4 KB pieces: 256 entries each).
    uint8_t *dir = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!dir) {
        lab_fail(ctx, "Out of internal memory");
        return false;
    }
    size_t len = dirofs + nlumps * 16;
    for (uint32_t i = 0; i < nlumps && err == ESP_OK; i += 256) {
        uint32_t n = nlumps - i < 256 ? nlumps - i : 256;
        err = esp_partition_read(part, dirofs + i * 16, dir, n * 16);
        for (uint32_t k = 0; err == ESP_OK && k < n; k++) {
            size_t end = (size_t)le32(dir + k * 16) + le32(dir + k * 16 + 4);
            if (end > len) len = end;
        }
    }
    heap_caps_free(dir);
    if (err != ESP_OK || len > part->size) {
        lab_fail(ctx, "The WAD directory in flash is unreadable or corrupt. Reflash: tools/lab.sh flash PORT --doom");
        return false;
    }
    s_wad_part = part;
    s_wad_len = len;
    return true;
}

static bool reader_start(void)
{
    if (!s_rd_req) s_rd_req = xSemaphoreCreateBinary();
    if (!s_rd_done) s_rd_done = xSemaphoreCreateBinary();
    if (!s_rd_req || !s_rd_done) return false;
    s_rd_us = 0;
    s_rd_count = 0;
    return xTaskCreate(reader_task, "doom_wad", 4096, NULL, 4, &s_reader) == pdPASS;
}

static void reader_stop(void)  // only while the game task is paused or gone (no read in flight)
{
    if (s_reader) vTaskDelete(s_reader);
    s_reader = NULL;
}

// ---------------------------------------------------------------- the test

// Per launch (the game task is paused or not started yet, so nothing else touches these).
static void reset_session(void)
{
    s_quit = false;
    s_btn_down_ms = 0;
    s_frames = 0;
    s_first_frame_us = s_end_us = 0;
    s_joy_axis_x = s_joy_axis_y = 0;
    s_joy_run = false;
}

// The engine is gone for good (error, or it wouldn't pause): free everything it had.
static void engine_destroy(void)
{
    if (s_task) vTaskDeleteWithCaps(s_task);
    s_task = NULL;
    reader_stop();
    DG_FreeAll();
    s_engine_dead = true;
}

static void free_stripes(void)
{
    heap_caps_free(s_stripe[0]);
    heap_caps_free(s_stripe[1]);
    s_stripe[0] = s_stripe[1] = NULL;
}

static void restore_screen(void)
{
    // Under the LVGL lock: no LVGL event (joystick, USE) or key hook can run while this tears down.
    lab_ui_port_set_key_hook(NULL, NULL);
    if (s_fps_timer) lv_timer_del(s_fps_timer);
    s_fps_timer = NULL;
    if (s_prev_scr && lv_obj_is_valid(s_prev_scr)) lv_scr_load(s_prev_scr);
    else if (s_scr && lv_scr_act() == s_scr) lv_scr_load(lv_obj_create(NULL));  // never delete the active screen
    if (s_scr) lv_obj_del(s_scr);  // clears s_scr through scr_deleted
    s_scr = NULL;
    s_thumb = NULL;
    s_prev_scr = NULL;
    lv_obj_invalidate(lv_scr_act());
}

static void t_doom(lab_ctx_t *ctx)
{
    if (s_engine_dead) {
        lab_fail(ctx, "DOOM stopped with an engine error earlier (%s); restart the Watcher to play again", s_exit_msg);
        return;
    }
    if (!lab_panel_init() || !lab_hw_disp()) {
        lab_skip(ctx, "no LCD panel");
        return;
    }
    const bool fresh = s_task == NULL;
    if (!wad_check(ctx)) return;  // every launch: a reflash in between would otherwise go unnoticed
    if (!fresh && s_wad_len != DG_WadLength()) {
        lab_fail(ctx, "The WAD in flash changed while DOOM was paused; restart the Watcher to play again");
        return;
    }
    // Created once, kept with the engine.
    if (!s_inq) s_inq = xQueueCreate(64, sizeof(in_msg_t));
    if (!s_done) s_done = xSemaphoreCreateBinary();
    if (!s_resume) s_resume = xSemaphoreCreateBinary();
    if (!s_free_bufs) s_free_bufs = xSemaphoreCreateCounting(2, 2);

    // Two DMA stripes in internal RAM (each under the QSPI bus's 21 KB max transfer), only while playing.
    for (s_stripe_h = 20; s_stripe_h >= 5; s_stripe_h /= 2) {
        s_stripe[0] = heap_caps_malloc(VIEW_W * s_stripe_h * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        s_stripe[1] = heap_caps_malloc(VIEW_W * s_stripe_h * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (s_stripe[0] && s_stripe[1]) break;
        free_stripes();
    }
    if (!s_stripe[0] || !s_inq || !s_done || !s_resume || !s_free_bufs || !reader_start()) {
        lab_fail(ctx, "Out of internal memory for the display stripes or the WAD reader (largest DMA block %u B)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        free_stripes();
        reader_stop();
        return;
    }
    reset_session();
    xSemaphoreTake(s_done, 0);  // nothing stale

    // The UI has just switched to its test screen: let that settle, then put ours on top.
    vTaskDelay(pdMS_TO_TICKS(150));
    lvgl_port_lock(0);
    s_prev_scr = lv_scr_act();
    build_screen();
    lab_ui_port_set_key_hook(key_hook, NULL);
    lvgl_port_unlock();

    if (fresh) {
        DG_SetWadReader(WAD_NAME, s_wad_len, wad_read);
        s_exited = false;
        s_exit_msg[0] = 0;
        if (xTaskCreatePinnedToCoreWithCaps(game_task, "doom", 32 * 1024, NULL, 3, &s_task, 1,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            s_task = NULL;
            lab_fail(ctx, "Couldn't start the game task");
            lvgl_port_lock(0);
            restore_screen();
            lvgl_port_unlock();
            free_stripes();
            reader_stop();  // the engine never ran: a later launch can start it
            return;
        }
    } else {
        xSemaphoreGive(s_resume);
    }
    s_launches = fresh ? 1 : s_launches + 1;

    int64_t quit_at = 0;
    bool stuck = false;
    while (xSemaphoreTake(s_done, pdMS_TO_TICKS(50)) != pdTRUE) {
        if (lab_stopping(ctx)) s_quit = true;
        // If the UI switched screens over ours (it reacts to test events), put the controls back on top.
        lvgl_port_lock(0);
        if (!s_quit && lv_scr_act() != s_scr) {
            lv_obj_t *other = lv_scr_act();
            if (s_scr) lv_scr_load(s_scr);
            else build_screen();
            s_prev_scr = other;
        }
        lvgl_port_unlock();
        if (s_quit && !quit_at) quit_at = esp_timer_get_time();
        if (quit_at && esp_timer_get_time() - quit_at > 15 * 1000000LL) {
            stuck = true;
            break;
        }
    }
    size_t heap_used = DG_HeapBytes(), zone = DG_ZoneBytes(), zone_used = 0, zone_locked = 0;
    if (!stuck && !s_exited) DG_ZoneUsage(&zone_used, &zone_locked);  // the game task is paused: safe to walk
    if (!stuck) reader_stop();

    lvgl_port_lock(0);
    restore_screen();
    lvgl_port_unlock();
    free_stripes();  // DOOM is paused (or gone): it draws nothing until the next launch

    if (s_frames) {
        double secs = (s_end_us - s_first_frame_us) / 1e6;
        if (secs < 0.001) secs = 0.001;
        lab_metric(ctx, "fps", s_frames / secs, "frames/s", "higher");
        lab_metric(ctx, "frames", s_frames, "frames", NULL);
        lab_metric(ctx, "play_seconds", secs, "s", NULL);
    }
    if (s_launches == 1) {
        lab_notef(ctx, "Started fresh: E1M1, Hurt me plenty.");
    } else {
        lab_notef(ctx, "Resumed where you left off (launch %lu of this engine; tics played so far: %d).",
                  (unsigned long)s_launches, DG_GameTic());
    }
    lab_notef(ctx, "doomgeneric (GPL-2.0), shareware DOOM1.WAD v1.9, read from flash on demand: %lu reads, %.0f ms "
              "waiting this session. PSRAM kept while paused: zone %u KB (%u KB in use) + engine %u KB + framebuffer "
              "64 KB. View 1.15x, %d-line DMA stripes.",
              (unsigned long)s_rd_count, s_rd_us / 1000.0, (unsigned)(zone / 1024), (unsigned)(zone_used / 1024),
              (unsigned)((heap_used - zone) / 1024), s_stripe_h);
    if (stuck) {
        engine_destroy();
        lab_fail(ctx, "The engine didn't pause within 15 s of quitting; stopped it. Restart the Watcher to play again.");
    } else if (s_exited) {
        engine_destroy();
        if (s_quit) lab_notef(ctx, "Engine error while quitting: %s", s_exit_msg);
        else lab_fail(ctx, "DOOM stopped: %s", s_exit_msg);
    }
    ESP_LOGI(TAG, "%lu frames, %s", (unsigned long)s_frames, s_exited ? s_exit_msg : "paused");
}

const lab_impl_t lab_impls_doom[] = {
    {"toy.doom", t_doom},
    {NULL, NULL},
};
