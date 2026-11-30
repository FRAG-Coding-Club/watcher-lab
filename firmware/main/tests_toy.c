// Toybox demos (catalog group "toybox"): toy.theremin, toy.eyes, toy.plasma, toy.stress.
// toy.particles lives in the UI (lab_ui_port.c), toy.doom in toy_doom.c.
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "driver/temperature_sensor.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_hw.h"
#include "lab_panel.h"
#include "lab_registry.h"
#include "sensecap-watcher.h"

static const char *TAG = "lab_toy";

// ---------------------------------------------------------------- helper tasks

// Helper tasks get their stack from a chosen heap (PSRAM where they never touch flash, to spare internal RAM
// for Wi-Fi). A task created "WithCaps" can't delete itself, so each one ends with task_exit() and its owner
// deletes it in task_join() once it has really stopped running.
typedef struct {
    TaskHandle_t h;
    volatile bool done;
} helper_t;

static bool task_spawn(helper_t *t, TaskFunction_t fn, const char *name, uint32_t stack, UBaseType_t prio,
                       BaseType_t core, bool psram_stack)
{
    const UBaseType_t caps = (psram_stack ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL) | MALLOC_CAP_8BIT;
    t->done = false;
    t->h = NULL;
    if (xTaskCreatePinnedToCoreWithCaps(fn, name, stack, t, prio, &t->h, core, caps) != pdPASS) t->h = NULL;
    return t->h != NULL;
}

static void task_exit(helper_t *t)
{
    t->done = true;
    vTaskSuspend(NULL);
}

// Wait until the task has finished and is parked in vTaskSuspend (only then is it safe to delete: it must not
// be running on the other core). false = still running after timeout_ms; it is then left alone.
static bool task_join(helper_t *t, int timeout_ms)
{
    if (!t->h) return true;
    for (int waited = 0;; waited += 10) {
        if (t->done && eTaskGetState(t->h) == eSuspended) {
            vTaskDeleteWithCaps(t->h);
            t->h = NULL;
            return true;
        }
        if (waited >= timeout_ms) return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ---------------------------------------------------------------- synth (toy.theremin, toy.stress)

#define SYN_FS 16000
#define SYN_BLOCK 80                    // 5 ms: short blocks keep touch-to-sound latency low
#define SYN_FULL 16000.0f               // amp 1.0 = about half of full scale, like audio.tone at 0.5
#define SYN_GLIDE 0.004158f             // 1 - exp(-1 / (15 ms * 16 kHz)): one-pole glide, ~15 ms time constant
#define SYN_TWO_PI 6.28318531f

// Targets set by the UI (ui_port_synth, from the LVGL task on every touch move). Plain 32-bit stores, read
// once per block by the audio loop: no lock needed.
static volatile float s_syn_hz = 440.0f, s_syn_amp;
static volatile int s_syn_wave;

void lab_toy_synth(float hz, float amp, int wave)
{
    if (!(hz >= 20.0f)) hz = 20.0f;  // also catches NaN
    if (hz > 5000.0f) hz = 5000.0f;
    if (!(amp >= 0.0f)) amp = 0.0f;
    if (amp > 1.0f) amp = 1.0f;
    s_syn_hz = hz;
    s_syn_amp = amp;
    s_syn_wave = (wave >= 0 && wave <= 3) ? wave : 0;
}

typedef struct {
    float hz, amp;        // glided towards the targets every sample
    float phase;          // 0..1
    int wave, prev_wave;  // a waveform change crossfades over one block
    int xfade;            // samples of crossfade left
} synth_t;

// Corrects the saw's jump so it doesn't alias as badly (polyBLEP): only the sample either side of the reset.
static inline float poly_blep(float t, float dt)
{
    if (t < dt) {
        t /= dt;
        return t + t - t * t - 1.0f;
    }
    if (t > 1.0f - dt) {
        t = (t - 1.0f) / dt;
        return t * t + t + t + 1.0f;
    }
    return 0.0f;
}

// Single-precision only: the S3's FPU has no doubles (see play_tone in tests_hw.c).
static inline float wave_sample(int wave, float p, float dt)
{
    switch (wave) {
    case 1:  // triangle
        return 4.0f * fabsf(p - 0.5f) - 1.0f;
    case 2: {  // soft square: a sine pushed into a soft clipper, rounder than a hard square and less aliasing
        float s = 3.0f * sinf(SYN_TWO_PI * p);
        return 1.33f * s / (1.0f + fabsf(s));
    }
    case 3:  // saw
        return 2.0f * p - 1.0f - poly_blep(p, dt);
    default:
        return sinf(SYN_TWO_PI * p);
    }
}

// Glide pitch and amplitude per sample so touch moves never click. When silent, jump straight to the new
// pitch instead of sliding into the note from the last one.
static void synth_render(synth_t *s, int16_t *out, int n, float hz_t, float amp_t, int wave)
{
    if (wave != s->wave) {
        s->prev_wave = s->wave;
        s->wave = wave;
        s->xfade = SYN_BLOCK;
    }
    if (s->amp < 1e-4f) s->hz = hz_t;
    for (int i = 0; i < n; i++) {
        s->hz += (hz_t - s->hz) * SYN_GLIDE;
        s->amp += (amp_t - s->amp) * SYN_GLIDE;
        const float dt = s->hz * (1.0f / SYN_FS);
        float v = wave_sample(s->wave, s->phase, dt);
        if (s->xfade > 0) {
            const float m = s->xfade * (1.0f / SYN_BLOCK);
            v = v * (1.0f - m) + wave_sample(s->prev_wave, s->phase, dt) * m;
            s->xfade--;
        }
        out[i] = (int16_t)(v * s->amp * SYN_FULL);
        s->phase += dt;
        if (s->phase >= 1.0f) s->phase -= 1.0f;
    }
}

static void audio_write(const int16_t *buf, int n)
{
    size_t wr;
    bsp_i2s_write((void *)buf, n * sizeof(int16_t), &wr, 100);
}

// ---------------------------------------------------------------- toy.theremin

static void t_toy_theremin(lab_ctx_t *ctx)
{
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    s_syn_amp = 0;  // start silent whatever the UI left behind; keep its pitch and waveform
    bsp_codec_volume_set(75, NULL);
    bsp_codec_mute_set(false);
    synth_t syn = {.hz = s_syn_hz, .wave = s_syn_wave, .prev_wave = s_syn_wave};
    int16_t buf[SYN_BLOCK];
    // 40 ms of silence first: it fills the 30 ms TX ring, so underruns from the idle time before aren't counted.
    memset(buf, 0, sizeof(buf));
    for (int i = 0; i < 8; i++) audio_write(buf, SYN_BLOCK);
    const uint32_t tx0 = lab_hw_audio_tx_ovf();
    lab_event_send(lab_event_new(ctx, "synth_ready"));

    uint32_t sound_blocks = 0, touches = 0;
    bool touching = false;
    while (!lab_stopping(ctx)) {
        const float amp = s_syn_amp;
        // Hysteresis: a finger near the centre hovers around zero volume, which shouldn't count as many touches.
        if (!touching && amp > 0.02f) {
            touching = true;
            touches++;
        } else if (touching && amp <= 0.005f) {
            touching = false;
        }
        synth_render(&syn, buf, SYN_BLOCK, s_syn_hz, amp, s_syn_wave);
        if (syn.amp > 0.02f) sound_blocks++;
        audio_write(buf, SYN_BLOCK);  // blocks while the ring is full: this paces the loop at 5 ms
    }
    const uint32_t underruns = lab_hw_audio_tx_ovf() - tx0;
    // Fade out (100 ms is ~7 glide time constants), then 100 ms of silence so the DMA ring holds no sound.
    for (int i = 0; i < 20; i++) {
        synth_render(&syn, buf, SYN_BLOCK, syn.hz, 0, syn.wave);
        audio_write(buf, SYN_BLOCK);
    }
    memset(buf, 0, sizeof(buf));
    for (int i = 0; i < 20; i++) audio_write(buf, SYN_BLOCK);
    s_syn_amp = 0;

    lab_metric(ctx, "played", sound_blocks * (SYN_BLOCK / (double)SYN_FS), "s", NULL);
    lab_metric(ctx, "touches", touches, "", NULL);
    lab_metric(ctx, "tx_underrun_blocks", underruns, "", "lower");
    lab_notef(ctx, "Touch to sound: up to 15 ms touch poll + 5 ms block + 15 ms I2S queue.");
}

// ---------------------------------------------------------------- toy.eyes

// The UI draws the eyes from the "boxes" events (x, y = box centres in 240x240). lab_himax_boxes doesn't say
// how many results had a box, so only the result rate is reported.
static void t_toy_eyes(lab_ctx_t *ctx)
{
    const int64_t t0 = esp_timer_get_time();
    const int n = lab_himax_boxes(ctx, true, NULL, NULL, false);
    if (n < 0) return;  // already failed, with the reason
    const double secs = (esp_timer_get_time() - t0) / 1e6;
    if (secs > 0.5) lab_metric(ctx, "results_per_s", n / secs, "results/s", "higher");
    lab_notef(ctx, "%d detection results in %.1f s, boxes only (no images).", n, secs);
}

// ---------------------------------------------------------------- toy.plasma

// Rendered per pixel in 12-line stripes, two DMA buffers per renderer (4 x 9.9 KB of internal RAM): one fills
// while the other is on the bus. Stripe k of a frame always comes from renderer k % active, so the worker can
// pick them up in screen order from each renderer's ready queue.
#define PL_W DRV_LCD_H_RES
#define PL_H DRV_LCD_V_RES
#define PL_LINES 12
#define PL_STRIPES ((PL_H + PL_LINES - 1) / PL_LINES)
#define PL_BUF_BYTES (PL_W * PL_LINES * 2)
#define PL_PHASE_US (5 * 1000000LL)

typedef struct {
    uint16_t *px;
    QueueHandle_t free_q;  // where the panel's done callback returns this buffer
} pl_buf_t;

typedef struct {
    int active;             // renderers in use this frame
    int t1, t2, t3, t4, tc;  // phases of the wave terms and the palette
    int c1x, c1y, c2x, c2y;  // moving ring centres
} pl_frame_t;

typedef struct {
    int id;
    helper_t task;
    SemaphoreHandle_t go;          // one give per frame: renderers never run ahead into a frame not yet set up
    QueueHandle_t free_q, ready_q; // of pl_buf_t *
    pl_buf_t bufs[2];
} pl_renderer_t;

// Internal RAM: the tables are read per pixel, and pl_buf_t is touched from the SPI interrupt.
typedef struct {
    int8_t sin8[256];
    uint16_t pal[256];  // byte-swapped RGB565, ready for the panel
    pl_renderer_t r[2];
    pl_frame_t frame;   // written by the worker only while both renderers wait on "go"
    volatile bool quit;
} plasma_t;

static plasma_t *s_pl;

// Integer only: five table look-ups and two squared distances per pixel. The ring terms use d^2 rather than
// a square root, so rings tighten towards the edge, which suits the effect.
static void pl_render_stripe(uint16_t *out, int stripe, const pl_frame_t *f)
{
    const int8_t *sn = s_pl->sin8;
    const uint16_t *pal = s_pl->pal;
    const int y0 = stripe * PL_LINES, y1 = y0 + PL_LINES > PL_H ? PL_H : y0 + PL_LINES;
    for (int y = y0; y < y1; y++) {
        const int dy1 = y - f->c1y, dy2 = y - f->c2y;
        const int e1 = dy1 * dy1, e2 = dy2 * dy2;
        const int row = sn[(uint8_t)(y * 2 + f->t2)] + f->tc;
        uint8_t ph_x = (uint8_t)f->t1, ph_d = (uint8_t)(y + f->t3);
        int dx1 = -f->c1x, dx2 = -f->c2x;
        for (int x = 0; x < PL_W; x++) {
            const int v = row + sn[ph_x] + sn[ph_d] + sn[(uint8_t)(((dx1 * dx1 + e1) >> 7) + f->t4)] +
                          sn[(uint8_t)(((dx2 * dx2 + e2) >> 8) - f->t4)];
            *out++ = pal[(uint8_t)v];
            ph_x += 3;
            ph_d += 1;
            dx1++;
            dx2++;
        }
    }
}

static void pl_render_task(void *arg)
{
    pl_renderer_t *r = (pl_renderer_t *)((char *)arg - offsetof(pl_renderer_t, task));  // arg is &r->task
    for (;;) {
        xSemaphoreTake(r->go, portMAX_DELAY);
        if (s_pl->quit) break;
        const pl_frame_t f = s_pl->frame;
        for (int s = r->id; s < PL_STRIPES; s += f.active) {
            pl_buf_t *b;
            xQueueReceive(r->free_q, &b, portMAX_DELAY);
            pl_render_stripe(b->px, s, &f);
            xQueueSend(r->ready_q, &b, portMAX_DELAY);
        }
    }
    task_exit(&r->task);
}

// Runs in the SPI interrupt when a stripe has gone out (lab_panel's done callback): FromISR calls only.
// lab_panel's own handler only requests a context switch after the last region, so wake the renderer here,
// or it would wait for the next tick and the frame rate would measure the tick instead.
static void IRAM_ATTR pl_done(void *arg)
{
    pl_buf_t *b = arg;
    BaseType_t woken = pdFALSE;
    xQueueSendFromISR(b->free_q, &b, &woken);
    if (woken == pdTRUE) portYIELD_FROM_ISR();
}

// Set up the next frame and release the renderers for it. Animation follows the clock, not the frame count,
// so both phases move at the same speed.
static void pl_go(int active, int64_t t0)
{
    const int a = (int)((esp_timer_get_time() - t0) / 16000);  // ~62 steps/s
    const int8_t *sn = s_pl->sin8;
    pl_frame_t *f = &s_pl->frame;
    f->active = active;
    f->t1 = a * 2;
    f->t2 = -a * 3;
    f->t3 = a;
    f->t4 = a * 4;
    f->tc = a;
    f->c1x = PL_W / 2 + sn[(uint8_t)a] * 150 / 64;
    f->c1y = PL_H / 2 + sn[(uint8_t)(a + 64)] * 130 / 64;
    f->c2x = PL_W / 2 + sn[(uint8_t)(a * 3 / 2 + 100)] * 140 / 64;
    f->c2y = PL_H / 2 + sn[(uint8_t)(a * 5 / 4 + 30)] * 150 / 64;
    for (int i = 0; i < active; i++) xSemaphoreGive(s_pl->r[i].go);
}

// Frees what was set up. Renderers that didn't stop are left running with their buffers (leaked) rather than
// freed under them.
static bool pl_teardown(void)
{
    bool clean = true;
    s_pl->quit = true;
    for (int i = 0; i < 2; i++) {
        pl_renderer_t *r = &s_pl->r[i];
        if (r->task.h) {
            xSemaphoreGive(r->go);
            if (!task_join(&r->task, 1000)) clean = false;
        }
    }
    if (!clean) return false;
    for (int i = 0; i < 2; i++) {
        pl_renderer_t *r = &s_pl->r[i];
        for (int k = 0; k < 2; k++) heap_caps_free(r->bufs[k].px);
        if (r->go) vSemaphoreDelete(r->go);
        if (r->free_q) vQueueDelete(r->free_q);
        if (r->ready_q) vQueueDelete(r->ready_q);
    }
    heap_caps_free(s_pl);
    s_pl = NULL;
    return true;
}

static bool pl_setup(lab_ctx_t *ctx)
{
    const uint32_t dma = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
    const size_t largest = heap_caps_get_largest_free_block(dma), free_dma = heap_caps_get_free_size(dma);
    // Four stripe buffers, two 3 KB renderer stacks, and room left for LVGL and the rest of the system.
    if (largest < PL_BUF_BYTES + 1024 || free_dma < 4 * PL_BUF_BYTES + 16 * 1024) {
        lab_fail(ctx, "not enough internal DMA RAM: %u B free, largest block %u B, need 4 x %u B",
                 (unsigned)free_dma, (unsigned)largest, (unsigned)PL_BUF_BYTES);
        return false;
    }
    s_pl = heap_caps_calloc(1, sizeof(plasma_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_pl) {
        lab_fail(ctx, "out of internal RAM");
        return false;
    }
    // Init-time float is fine; the per-pixel work is integer.
    for (int i = 0; i < 256; i++) {
        const float a = i * (SYN_TWO_PI / 256.0f);
        s_pl->sin8[i] = (int8_t)lroundf(63.0f * sinf(a));
        const int r = (int)(127.5f + 127.0f * sinf(a)), g = (int)(127.5f + 127.0f * sinf(a + 2.1f)),
                  b = (int)(127.5f + 127.0f * sinf(a + 4.2f));
        const uint16_t c = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        s_pl->pal[i] = (uint16_t)((c >> 8) | (c << 8));  // panel is big-endian RGB565
    }
    for (int i = 0; i < 2; i++) {
        pl_renderer_t *r = &s_pl->r[i];
        r->id = i;
        r->go = xSemaphoreCreateBinary();
        r->free_q = xQueueCreate(2, sizeof(pl_buf_t *));
        r->ready_q = xQueueCreate(2, sizeof(pl_buf_t *));
        if (!r->go || !r->free_q || !r->ready_q) {
            lab_fail(ctx, "out of memory (queues)");
            return false;
        }
        for (int k = 0; k < 2; k++) {
            pl_buf_t *b = &r->bufs[k];
            b->free_q = r->free_q;
            b->px = heap_caps_malloc(PL_BUF_BYTES, dma);
            if (!b->px) {
                lab_fail(ctx, "out of internal DMA RAM for stripe buffers");
                return false;
            }
            xQueueSend(r->free_q, &b, 0);
        }
    }
    for (int i = 0; i < 2; i++) {
        // Priority 2: below the worker (3), which hands stripes to the panel, and the LVGL task (4).
        if (!task_spawn(&s_pl->r[i].task, pl_render_task, i ? "plasma1" : "plasma0", 3072, 2, i, false)) {
            lab_fail(ctx, "could not start the renderer task on core %d", i);
            return false;
        }
    }
    return true;
}

static void t_toy_plasma(lab_ctx_t *ctx)
{
    if (!lab_panel_init()) {
        lab_fail(ctx, "no LCD panel");
        return;
    }
    const UBaseType_t prio0 = uxTaskPriorityGet(NULL);
    // Below LVGL (4) so it can take its lock between frames and pass on the knob press that stops us.
    vTaskPrioritySet(NULL, 3);
    double fps[2] = {0, 0};
    bool ran[2] = {false, false}, ok = pl_setup(ctx);
    const int64_t t_anim = esp_timer_get_time();
    for (int ph = 0; ph < 2 && ok && !lab_stopping(ctx); ph++) {
        const int active = ph + 1;
        lab_progress(ctx, ph * 50, active == 1 ? "one core" : "two cores");
        int frames = 0;
        const int64_t t0 = esp_timer_get_time();
        pl_go(active, t_anim);
        for (bool more = true; more;) {
            lab_panel_lock();
            for (int s = 0; s < PL_STRIPES; s++) {
                pl_buf_t *b;
                if (xQueueReceive(s_pl->r[s % active].ready_q, &b, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    ok = false;
                    break;
                }
                const int y0 = s * PL_LINES, y1 = y0 + PL_LINES > PL_H ? PL_H : y0 + PL_LINES;
                lab_panel_draw(0, y0, PL_W, y1, b->px, pl_done, b);
            }
            frames++;
            more = ok && !lab_stopping(ctx) && esp_timer_get_time() - t0 < PL_PHASE_US;
            if (more) pl_go(active, t_anim);  // the next frame renders while this one's last stripes go out
            lab_panel_unlock();               // waits for every stripe, then lets LVGL in
        }
        const double secs = (esp_timer_get_time() - t0) / 1e6;
        if (!ok) {
            lab_fail(ctx, "a renderer stalled (no stripe within 1 s)");
            break;
        }
        if (secs >= 1.0) {  // a phase cut short by a stop still gives a fair rate after a second
            fps[ph] = frames / secs;
            ran[ph] = true;
        }
    }
    if (s_pl && !pl_teardown()) lab_fail(ctx, "a renderer task did not stop; its buffers were left allocated");
    lvgl_port_lock(0);
    lv_obj_invalidate(lv_scr_act());  // repaint everything we drew over
    lvgl_port_unlock();
    vTaskPrioritySet(NULL, prio0);
    if (!ok) return;
    if (ran[0]) {
        lab_metric(ctx, "fps_one_core", fps[0], "frames/s", "higher");
        lab_metric(ctx, "frame_ms_one_core", 1000.0 / fps[0], "ms", "lower");
    }
    if (ran[1]) {
        lab_metric(ctx, "fps_two_cores", fps[1], "frames/s", "higher");
        lab_metric(ctx, "frame_ms_two_cores", 1000.0 / fps[1], "ms", "lower");
    }
    if (ran[0] && ran[1]) lab_metric(ctx, "dual_core_speedup", fps[1] / fps[0], "x", "higher");
    lab_notef(ctx, "%dx%d per-pixel plasma (integer maths) in %d-line stripes, straight to the panel. Full-screen "
              "transfers alone top out at ~90 fps (lcd.fill), which caps the two-core rate.", PL_W, PL_H, PL_LINES);
}

// ---------------------------------------------------------------- toy.stress

#define ST_CPU_ITERS 512
#define ST_CPU_OPS (ST_CPU_ITERS * 8)  // 4 chains x (mul + add) per iteration
#define ST_REPORT_US 500000
#define ST_TICK_MS 50

// Static rather than on the worker's stack: a helper that failed to stop can't then write into freed memory.
static struct {
    lab_ctx_t *ctx;
    volatile bool quit;
    volatile bool npu_halt;            // stops lab_himax_boxes
    volatile uint32_t cpu_chunks[2];   // ST_CPU_OPS each
    volatile float cpu_sink;           // keeps the float work from being optimised away
    volatile uint32_t wifi_scans, wifi_aps, wifi_fails;
    volatile uint32_t npu_results;     // live count from lab_himax_boxes
    volatile bool npu_failed;
    volatile uint32_t rx_dropped, tx_underruns;
    helper_t cpu[2], wifi, npu, audio;
    bool stragglers;                   // a helper from an earlier run never stopped
} s_st;


// Four independent multiply-add chains keep the FPU pipeline busy; they converge, so no inf/NaN slow paths.
// Priority 1 and a 1-tick sleep every ~20 ms let the idle task and everything above run.
static void st_cpu_task(void *arg)
{
    helper_t *self = arg;
    const int core = self == &s_st.cpu[1];
    float x0 = 0.1f, x1 = 0.2f, x2 = 0.3f, x3 = 0.4f;
    int64_t next_yield = esp_timer_get_time() + 20000;
    while (!s_st.quit) {
        for (int i = 0; i < ST_CPU_ITERS; i++) {
            x0 = x0 * 0.9990f + 0.0010f;
            x1 = x1 * 0.9980f + 0.0020f;
            x2 = x2 * 0.9970f + 0.0030f;
            x3 = x3 * 0.9960f + 0.0040f;
        }
        s_st.cpu_chunks[core]++;
        const int64_t now = esp_timer_get_time();
        if (now >= next_yield) {
            vTaskDelay(1);
            next_yield = now + 20000;
        }
    }
    s_st.cpu_sink = x0 + x1 + x2 + x3;
    task_exit(self);
}

static void st_wifi_task(void *arg)
{
    while (!s_st.quit) {
        const int n = lab_wifi_scan_once();
        if (n < 0) {
            s_st.wifi_fails++;
            for (int i = 0; i < 20 && !s_st.quit; i++) vTaskDelay(pdMS_TO_TICKS(100));  // back off 2 s
            continue;
        }
        s_st.wifi_scans++;
        s_st.wifi_aps = n;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    task_exit(arg);
}

// One continuous run; lab_himax_boxes bumps npu_results on every result, and the worker turns that into a
// rate. quiet: a missing or unresponsive HX6538 shows as 0, it doesn't fail the burn-in.
static void st_npu_task(void *arg)
{
    if (lab_himax_boxes(s_st.ctx, false, &s_st.npu_halt, &s_st.npu_results, true) < 0) s_st.npu_failed = true;
    task_exit(arg);
}

// A quiet arpeggio through the theremin synth while reading the mic, both in 5 ms blocks. Writing and reading
// in one loop keeps them in step: both rings run off the same I2S clock.
static void st_audio_task(void *arg)
{
    static const float notes[] = {523.25f, 659.25f, 783.99f, 1046.5f, 783.99f, 659.25f};
    synth_t syn = {.hz = notes[0]};
    int16_t out[SYN_BLOCK], in[SYN_BLOCK];
    memset(out, 0, sizeof(out));
    // Drain what the RX ring collected while nobody read (reads that return at once), so the loop starts with
    // the most headroom, then let a few blocks settle before counting overflows.
    for (int i = 0; i < 20; i++) {
        const int64_t t = esp_timer_get_time();
        bsp_get_feed_data(false, in, sizeof(in));
        if (esp_timer_get_time() - t > 2000) break;
    }
    uint32_t rx0 = 0, tx0 = 0;
    int note = 0;
    int64_t next_note = esp_timer_get_time();
    for (int blk = 0; !s_st.quit; blk++) {
        const int64_t now = esp_timer_get_time();
        if (now >= next_note) {
            note = (note + 1) % (int)(sizeof(notes) / sizeof(notes[0]));
            next_note = now + 160000;
        }
        synth_render(&syn, out, SYN_BLOCK, notes[note], 0.12f, 1);
        audio_write(out, SYN_BLOCK);
        bsp_get_feed_data(false, in, sizeof(in));
        if (blk == 10) {
            rx0 = lab_hw_audio_rx_ovf();
            tx0 = lab_hw_audio_tx_ovf();
        } else if (blk > 10) {
            s_st.rx_dropped = lab_hw_audio_rx_ovf() - rx0;
            s_st.tx_underruns = lab_hw_audio_tx_ovf() - tx0;
        }
    }
    for (int i = 0; i < 20; i++) {  // fade out, then silence so the DMA ring holds no sound
        synth_render(&syn, out, SYN_BLOCK, syn.hz, 0, syn.wave);
        audio_write(out, SYN_BLOCK);
    }
    memset(out, 0, sizeof(out));
    for (int i = 0; i < 20; i++) audio_write(out, SYN_BLOCK);
    task_exit(arg);
}

static void hue_rgb(int h, uint8_t *r, uint8_t *g, uint8_t *b)
{
    const int s = h / 60, f = (h % 60) * 255 / 60, q = 255 - f;
    const uint8_t c[6][3] = {{255, f, 0}, {q, 255, 0}, {0, 255, f}, {0, q, 255}, {f, 0, 255}, {255, 0, q}};
    *r = c[s][0];
    *g = c[s][1];
    *b = c[s][2];
}

static double round1(double v) { return round(v * 10) / 10; }

static void t_toy_stress(lab_ctx_t *ctx)
{
    if (s_st.stragglers) {
        lab_fail(ctx, "a task from an earlier burn-in never stopped; restart the device");
        return;
    }
    int seconds = lab_arg_int(ctx, "seconds");
    if (seconds < 10) seconds = 10;
    if (seconds > 600) seconds = 600;
    memset(&s_st, 0, sizeof(s_st));
    s_st.ctx = ctx;

    temperature_sensor_handle_t ts = NULL;
    const temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&tcfg, &ts) != ESP_OK) {
        ts = NULL;
    } else if (temperature_sensor_enable(ts) != ESP_OK) {
        temperature_sensor_uninstall(ts);
        ts = NULL;
    }
    float temp = NAN, temp_start = NAN, temp_max = NAN;
    if (ts && temperature_sensor_get_celsius(ts, &temp) == ESP_OK) temp_start = temp_max = temp;

    const bool audio = lab_hw_audio_init(), led = lab_hw_rgb_init();
    if (audio) {
        bsp_codec_volume_set(75, NULL);
        bsp_codec_mute_set(false);
    }
    // CPU, NPU and audio stacks in PSRAM (they never write flash); Wi-Fi's in internal RAM, since bringing
    // Wi-Fi up touches NVS, which needs the flash cache off.
    bool started = task_spawn(&s_st.cpu[0], st_cpu_task, "burn_cpu0", 2048, 1, 0, true);
    started &= task_spawn(&s_st.cpu[1], st_cpu_task, "burn_cpu1", 2048, 1, 1, true);
    started &= task_spawn(&s_st.wifi, st_wifi_task, "burn_wifi", 6144, 3, tskNO_AFFINITY, false);
    started &= task_spawn(&s_st.npu, st_npu_task, "burn_npu", 5120, 3, tskNO_AFFINITY, true);
    if (audio) started &= task_spawn(&s_st.audio, st_audio_task, "burn_audio", 4096, 6, tskNO_AFFINITY, true);
    if (!started) lab_notef(ctx, "Some load tasks could not start (out of memory); their numbers stay at 0.");

    const int64_t t0 = esp_timer_get_time();
    int64_t next_report = t0, last_t = t0;
    uint32_t last_chunks[2] = {0, 0}, last_npu = 0;
    double npu_fps = 0;
    size_t int_min = SIZE_MAX;
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        const int64_t now = esp_timer_get_time();
        const double el = (now - t0) / 1e6;
        const bool last = lab_stopping(ctx) || el >= seconds;
        const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (int_free < int_min) int_min = int_free;
        if (led) {  // a hue circle every 3 s, at a quarter brightness like led.rgb
            uint8_t r, g, b;
            hue_rgb((int)(now / 1000 % 3000) * 360 / 3000, &r, &g, &b);
            bsp_rgb_set(r / 4, g / 4, b / 4);
        }
        if (now >= next_report || last) {
            if (ts && temperature_sensor_get_celsius(ts, &temp) == ESP_OK) {
                if (isnan(temp_start)) temp_start = temp;
                if (isnan(temp_max) || temp > temp_max) temp_max = temp;
            }
            const double dt_us = now > last_t ? (double)(now - last_t) : 1;
            double mops[2];
            for (int c = 0; c < 2; c++) {
                const uint32_t ch = s_st.cpu_chunks[c];
                mops[c] = (ch - last_chunks[c]) * (double)ST_CPU_OPS / dt_us;  // ops/us = M ops/s
                last_chunks[c] = ch;
            }
            const uint32_t npu = s_st.npu_results;
            npu_fps = (npu - last_npu) * 1e6 / dt_us;
            last_npu = npu;
            last_t = now;
            int pct = (int)(el * 100 / seconds);
            if (pct > 100) pct = 100;
            cJSON *ev = lab_event_new(ctx, "stress");
            cJSON_AddNumberToObject(ev, "t_s", round1(el));
            if (ts && !isnan(temp)) cJSON_AddNumberToObject(ev, "temp_c", round1(temp));
            else cJSON_AddNullToObject(ev, "temp_c");
            cJSON_AddNumberToObject(ev, "cpu0_mops", round1(mops[0]));
            cJSON_AddNumberToObject(ev, "cpu1_mops", round1(mops[1]));
            cJSON_AddNumberToObject(ev, "wifi_scans", s_st.wifi_scans);
            cJSON_AddNumberToObject(ev, "wifi_aps", s_st.wifi_aps);
            cJSON_AddNumberToObject(ev, "npu_fps", round1(npu_fps));
            cJSON_AddNumberToObject(ev, "int_free_kb", (double)(int_free / 1024));
            cJSON_AddNumberToObject(ev, "audio_dropped", s_st.rx_dropped + s_st.tx_underruns);
            cJSON_AddNumberToObject(ev, "pct", pct);
            lab_event_send(ev);
            lab_progress(ctx, pct, "burn-in");
            next_report += ST_REPORT_US;
        }
        if (last) break;
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(ST_TICK_MS));
    }
    const double secs = (esp_timer_get_time() - t0) / 1e6;

    // Shut down: flag everything, then wait for each helper to confirm. A Wi-Fi scan in progress can take a few
    // seconds to finish, and Wi-Fi is released only once its task is out of the driver.
    s_st.quit = true;
    s_st.npu_halt = true;
    bool joined = task_join(&s_st.cpu[0], 1000) & task_join(&s_st.cpu[1], 1000);
    joined &= task_join(&s_st.audio, 2000);
    joined &= task_join(&s_st.npu, 5000);
    const bool wifi_joined = task_join(&s_st.wifi, 15000);
    if (wifi_joined) lab_wifi_release();
    if (!(joined && wifi_joined)) {
        s_st.stragglers = true;
        lab_fail(ctx, "a load task did not stop%s", wifi_joined ? "" : " (Wi-Fi left up)");
    }
    if (led) bsp_rgb_set(0, 0, 0);
    if (ts) {
        temperature_sensor_disable(ts);
        temperature_sensor_uninstall(ts);
    }
    ESP_LOGI(TAG, "burn-in done: %.1f s, cpu sink %.3f", secs, (double)s_st.cpu_sink);

    if (!isnan(temp_start)) {
        lab_metric(ctx, "temp_start", temp_start, "C", NULL);
        lab_metric(ctx, "temp_max", temp_max, "C", "lower");
        lab_metric(ctx, "temp_rise", temp_max - temp_start, "C", "lower");
    } else {
        lab_notef(ctx, "Temperature sensor unavailable.");
    }
    lab_metric(ctx, "cpu_mops_total",
               ((double)s_st.cpu_chunks[0] + s_st.cpu_chunks[1]) * ST_CPU_OPS / (secs * 1e6), "M ops/s", "higher");
    lab_metric(ctx, "wifi_scans", s_st.wifi_scans, "", NULL);
    lab_metric(ctx, "npu_results_per_s", s_st.npu_results / secs, "results/s", "higher");
    if (audio) {
        lab_metric(ctx, "dropped_audio_blocks", s_st.rx_dropped, "", "lower");
        lab_metric(ctx, "tx_underrun_blocks", s_st.tx_underruns, "", "lower");
    } else {
        lab_notef(ctx, "Codec init failed: ran without audio.");
    }
    lab_metric(ctx, "internal_free_min_kb", int_min / 1024.0, "KB", "higher");
    lab_notef(ctx, "%.0f s with both cores (float, priority 1), Wi-Fi scans (%u failed to start), HX6538 boxes "
              "(%s), speaker + mic in 5 ms blocks and the LED. M ops = million float multiply/adds per second. "
              "Internal RAM sampled every %d ms.", secs, (unsigned)s_st.wifi_fails,
              s_st.npu_failed ? "not available" : "continuous", ST_TICK_MS);
}

const lab_impl_t lab_impls_toy[] = {
    {"toy.theremin", t_toy_theremin},
    {"toy.eyes", t_toy_eyes},
    {"toy.plasma", t_toy_plasma},
    {"toy.stress", t_toy_stress},
    {NULL, NULL},
};
