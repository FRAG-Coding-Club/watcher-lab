// Toybox demos that use the HX6538 in ways the lab hadn't: other stored models, other sensor modes, raw frames.
//   toy.rps      Rock Paper Scissors against the Watcher: model 3 (gesture), one round per run, beeps on the speaker.
//   toy.pong     Body Pong: the person model (LAB_HIMAX_DEFAULT_MODEL), boxes only; the game itself runs in the UI (ui.c) at the refresh rate.
//   toy.mirror   Camera FX mirror: raw frames (AT+SAMPLE, no model) decoded here; the UI applies the effects.
//   toy.visitors Visitor log: the default model (person) with images; arrivals and departures debounced here.
// Every run goes through lab_himax_begin / lab_himax_end (tests_hw.c), which switch the model and sensor and put
// the chip back on the default model at 240x240 on every exit path, stop and failure included.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_hw.h"
#include "lab_registry.h"
#include "lab_ui_port.h"
#include "sensecap-watcher.h"

static const char *TAG = "lab_hxtoy";

static double round1(double v) { return round(v * 10) / 10; }

// ---------------------------------------------------------------- beeper (toy.rps)

// Short tones on the speaker, rendered by the same loop that polls the Himax: one 5 ms block per iteration. Writing
// a block blocks while the 30 ms I2S ring is full, which also paces the loop, so beats land within ~5 ms.
#define BP_FS 16000
#define BP_BLOCK 80   // 5 ms
#define BP_RAMP 80    // 5 ms attack and release: no clicks
#define BP_AMP 9000.0f

typedef struct {
    float hz;
    int ms;  // hz 0 = a rest
} note_t;

typedef struct {
    note_t q[6];
    int n, i;
    int pos, len;  // samples into / length of the current note
    float phase;
    bool audio;    // codec up; without it the loop is paced by the clock instead
} beeper_t;

static void bp_play(beeper_t *b, const note_t *notes, int n)
{
    if (n > (int)(sizeof(b->q) / sizeof(b->q[0]))) n = sizeof(b->q) / sizeof(b->q[0]);
    memcpy(b->q, notes, n * sizeof(note_t));
    b->n = n;
    b->i = 0;
    b->pos = 0;
    b->len = n ? notes[0].ms * BP_FS / 1000 : 0;
}

static bool bp_busy(const beeper_t *b) { return b->i < b->n; }

static void bp_block(beeper_t *b)
{
    if (!b->audio) {
        vTaskDelay(1);
        // Keep the queue moving so bp_busy() still ends.
        b->pos += BP_BLOCK;
        while (b->i < b->n && b->pos >= b->len) {
            b->pos -= b->len;
            if (++b->i < b->n) b->len = b->q[b->i].ms * BP_FS / 1000;
        }
        return;
    }
    int16_t out[BP_BLOCK];
    for (int k = 0; k < BP_BLOCK; k++) {
        float v = 0;
        if (b->i < b->n) {
            const note_t *nt = &b->q[b->i];
            if (nt->hz > 0) {
                const int left = b->len - b->pos;
                float env = 1.0f;
                if (b->pos < BP_RAMP) env = b->pos / (float)BP_RAMP;
                if (left < BP_RAMP) env = fminf(env, left / (float)BP_RAMP);
                v = sinf(6.28318531f * b->phase) * env * BP_AMP;
                b->phase += nt->hz / BP_FS;
                if (b->phase >= 1.0f) b->phase -= 1.0f;
            }
            if (++b->pos >= b->len) {
                b->pos = 0;
                b->phase = 0;
                if (++b->i < b->n) b->len = b->q[b->i].ms * BP_FS / 1000;
            }
        }
        out[k] = (int16_t)v;
    }
    size_t wr;
    bsp_i2s_write(out, sizeof(out), &wr, 100);
}

static void bp_silence(beeper_t *b, int ms)
{
    bp_play(b, NULL, 0);
    for (int i = 0; i < ms / 5; i++) bp_block(b);
}

// ---------------------------------------------------------------- toy.rps

#define RPS_MODEL 3          // Gesture Detection: paper, rock, scissors
#define RPS_BEAT_US 650000   // "rock", "paper", "scissors", "shoot!"
#define RPS_LEAD_US 400000   // from the first result to the first beat
// The gesture is the most confident box over ~0.5 s around "shoot". Results arrive ~0.1 s after their frame
// (7 ms preprocess + ~78 ms inference + SPI), so the window is shifted by that much.
#define RPS_WIN_FROM_US (-150000)
#define RPS_WIN_TO_US 450000
#define RPS_GRACE_US 1500000  // nothing seen in the window: keep looking this long after "shoot"

static const char *const k_hands[3] = {"rock", "paper", "scissors"};  // our order: hand (h + 1) % 3 beats hand h

static int hand_of(const char *name)
{
    for (int i = 0; i < 3; i++)
        if (!strcmp(name, k_hands[i])) return i;
    return -1;
}

// Best (most confident) gesture in one result: hand 0-2, or -1 for none.
static int rps_best(const cJSON *boxes, const int *hand_of_target, int n_targets, int *score)
{
    int best = -1;
    *score = 0;
    const cJSON *b;
    cJSON_ArrayForEach(b, boxes) {
        if (!cJSON_IsArray(b) || cJSON_GetArraySize(b) < 6) continue;
        const int sc = cJSON_GetArrayItem(b, 4)->valueint, tg = cJSON_GetArrayItem(b, 5)->valueint;
        if (tg < 0 || tg >= n_targets || hand_of_target[tg] < 0 || sc <= *score) continue;
        *score = sc;
        best = hand_of_target[tg];
    }
    return best;
}

// Every event carries the whole state, so the UI is right even if it dropped the one before (its queue drops
// non-result messages when full).
static void rps_event(lab_ctx_t *ctx, const char *phase, int beat, int see, int see_score, int you, int you_score,
                      int me, int outcome)
{
    cJSON *ev = lab_event_new(ctx, "rps");
    cJSON_AddStringToObject(ev, "phase", phase);
    cJSON_AddNumberToObject(ev, "beat", beat);
    if (see >= 0) cJSON_AddStringToObject(ev, "see", k_hands[see]);
    cJSON_AddNumberToObject(ev, "see_score", see_score);
    if (you >= 0) cJSON_AddStringToObject(ev, "you", k_hands[you]);
    cJSON_AddNumberToObject(ev, "you_score", you_score);
    if (me >= 0) cJSON_AddStringToObject(ev, "me", k_hands[me]);
    if (outcome > -2) cJSON_AddNumberToObject(ev, "outcome", outcome);
    lab_event_send(ev);
}

static void t_toy_rps(lab_ctx_t *ctx)
{
    beeper_t bp = {.audio = lab_hw_audio_init()};
    if (bp.audio) {
        bsp_codec_volume_set(75, NULL);
        bsp_codec_mute_set(false);
        bp_silence(&bp, 40);  // fill the TX ring before timing anything
    }
    lab_hx_info_t info;
    const lab_hx_cfg_t cfg = {.model = RPS_MODEL, .sensor_opt = 0, .mode = LAB_HX_BOXES};
    if (!lab_himax_begin(ctx, &cfg, &info)) return;
    int hand_of_target[LAB_HX_MAX_CLASSES], found = 0;
    for (int i = 0; i < LAB_HX_MAX_CLASSES; i++) {
        hand_of_target[i] = i < info.n_classes ? hand_of(info.classes[i]) : -1;
        if (hand_of_target[i] >= 0) found |= 1 << hand_of_target[i];
    }
    if (found != 7) {
        lab_fail(ctx, "model %d (\"%s\") doesn't have rock, paper and scissors classes", RPS_MODEL, info.model_name);
        lab_himax_end(ctx);
        return;
    }
    // The model has just loaded: start the count only once it delivers results, or the window could be empty.
    rps_event(ctx, "ready", 0, -1, 0, -1, 0, -1, -2);
    int64_t t_wait = esp_timer_get_time();
    bool live = false;
    while (!lab_stopping(ctx) && esp_timer_get_time() - t_wait < 5000000) {
        cJSON *boxes = NULL;
        live = lab_himax_next(ctx, 0, &boxes, NULL, NULL) > 0;
        cJSON_Delete(boxes);
        if (live) break;
        bp_block(&bp);
    }
    if (!live) {
        if (!lab_stopping(ctx)) lab_fail(ctx, "no results from the gesture model within 5 s");
        lab_himax_end(ctx);
        return;
    }
    const int me = (int)(esp_random() % 3);
    const int64_t t_go = esp_timer_get_time() + RPS_LEAD_US, t_shoot = t_go + 3 * RPS_BEAT_US;
    int beat = 0, see = -1, you = -1, you_score = 0, results = 0, in_window = 0;
    int64_t latency_sum = 0;
    while (!lab_stopping(ctx)) {
        bp_block(&bp);
        const int64_t now = esp_timer_get_time();
        if (beat < 4 && now >= t_go + beat * (int64_t)RPS_BEAT_US) {
            static const note_t tick[] = {{660, 110}}, shoot[] = {{990, 260}};
            bp_play(&bp, beat < 3 ? tick : shoot, 1);
            // The Watcher's hand is revealed with "shoot".
            rps_event(ctx, beat < 3 ? "count" : "shoot", beat, see, 0, -1, 0, beat < 3 ? -1 : me, -2);
            beat++;
        }
        cJSON *boxes = NULL;
        if (lab_himax_next(ctx, 0, &boxes, NULL, NULL)) {
            results++;
            int sc = 0;
            const int h = rps_best(boxes, hand_of_target, info.n_classes, &sc);
            const int64_t dt = now - t_shoot;
            if (h >= 0 && dt >= RPS_WIN_FROM_US && (dt <= RPS_WIN_TO_US || (you < 0 && dt <= RPS_GRACE_US))) {
                in_window++;
                if (sc > you_score) {
                    you = h;
                    you_score = sc;
                    latency_sum = dt;
                }
            }
            if (h != see && beat < 4) {  // live hint while counting: what the camera sees right now
                rps_event(ctx, beat ? "count" : "ready", beat ? beat - 1 : 0, h, sc, -1, 0, -1, -2);
            }
            see = h;
            cJSON_Delete(boxes);
        }
        if (now >= t_shoot + RPS_WIN_TO_US && you >= 0) break;
        if (now >= t_shoot + RPS_GRACE_US) break;
    }
    const bool stopped = lab_stopping(ctx) && beat < 4;
    int outcome = -2;  // -2: no round (stopped, or no hand seen)
    if (!stopped && you >= 0) {
        const int d = (you - me + 3) % 3;
        outcome = d == 1 ? 1 : (d == 2 ? -1 : 0);
        static const note_t win[] = {{784, 120}, {0, 30}, {1047, 220}}, lose[] = {{392, 160}, {0, 30}, {262, 260}},
                            draw[] = {{523, 140}, {0, 60}, {523, 140}};
        bp_play(&bp, outcome > 0 ? win : (outcome < 0 ? lose : draw), 3);
    } else if (!stopped) {
        static const note_t none[] = {{330, 300}};
        bp_play(&bp, none, 1);
    }
    if (!stopped) rps_event(ctx, "result", 4, see, 0, you, you_score, me, outcome);
    while (bp_busy(&bp) && !lab_stopping(ctx)) bp_block(&bp);
    if (bp.audio) bp_silence(&bp, 100);  // so the DMA ring holds no sound when the codec idles
    lab_hx_stats_t st;
    lab_himax_stats(&st);
    if (!lab_himax_end(ctx)) return;

    lab_metric(ctx, "model_switch", info.model_switch_ms, "ms", "lower");
    lab_metric(ctx, "first_result", st.first_result_ms, "ms", "lower");
    if (st.secs > 0.5) lab_metric(ctx, "results_per_s", st.results / st.secs, "results/s", "higher");
    if (stopped) {
        lab_notef(ctx, "Stopped before \"shoot\".");
        return;
    }
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "watcher", k_hands[me]);
    if (you >= 0) {
        lab_metric(ctx, "you", you, "", NULL);
        lab_metric(ctx, "watcher", me, "", NULL);
        lab_metric(ctx, "outcome", outcome, "", NULL);
        lab_metric(ctx, "your_score", you_score, "%", NULL);
        lab_metric(ctx, "seen_at", latency_sum / 1000.0, "ms", NULL);
        cJSON_AddStringToObject(d, "you", k_hands[you]);
        cJSON_AddStringToObject(d, "outcome", outcome > 0 ? "you win" : (outcome < 0 ? "watcher wins" : "draw"));
        lab_notef(ctx, "You: %s (%d%%), Watcher: %s. %s Hands: 0 rock, 1 paper, 2 scissors; outcome 1 = you win, "
                  "-1 = Watcher wins; seen_at = result time relative to \"shoot\".", k_hands[you], you_score,
                  k_hands[me], outcome > 0 ? "You win." : (outcome < 0 ? "The Watcher wins." : "Draw."));
    } else {
        lab_notef(ctx, "No hand seen within %.1f s of \"shoot\" (%d results). The Watcher had %s.",
                  RPS_GRACE_US / 1e6, results, k_hands[me]);
    }
    lab_set_data(ctx, "rps", d);
    ESP_LOGI(TAG, "rps: you %d (%d%%), me %d, outcome %d, %d results, %d in window", you, you_score, me, outcome,
             results, in_window);
}

// ---------------------------------------------------------------- toy.pong

// The game runs in the UI at the refresh rate; this only streams the person model's boxes as "boxes" events,
// like toy.eyes. The person model has one class, so every box is a body.
#define PONG_MODEL LAB_HIMAX_DEFAULT_MODEL

static void t_toy_pong(lab_ctx_t *ctx)
{
    lab_hx_info_t info;
    const lab_hx_cfg_t cfg = {.model = PONG_MODEL, .sensor_opt = 0, .mode = LAB_HX_BOXES};
    if (!lab_himax_begin(ctx, &cfg, &info)) return;
    int n = 0, seen = 0;
    while (!lab_stopping(ctx)) {
        cJSON *boxes = NULL;
        if (!lab_himax_next(ctx, 200, &boxes, NULL, NULL)) continue;
        n++;
        if (cJSON_GetArraySize(boxes) > 0) seen++;
        cJSON *ev = lab_event_new(ctx, "boxes");
        cJSON_AddNumberToObject(ev, "frame", n);
        cJSON_AddNumberToObject(ev, "w", 240);
        cJSON_AddNumberToObject(ev, "h", 240);
        cJSON_AddItemToObject(ev, "boxes", lab_himax_box_objects(boxes));
        lab_event_send(ev);
        cJSON_Delete(boxes);
    }
    lab_hx_stats_t st;
    lab_himax_stats(&st);
    if (!lab_himax_end(ctx)) return;
    lab_metric(ctx, "model_switch", info.model_switch_ms, "ms", "lower");
    if (st.secs > 0.5) lab_metric(ctx, "results_per_s", st.results / st.secs, "results/s", "higher");
    if (n) lab_metric(ctx, "person_seen", 100.0 * seen / n, "%", NULL);
    lab_notef(ctx, "Model %d (%s), boxes only. %d results; a person was in %d of them.", info.model_id,
              info.model_name, n, seen);
}

// ---------------------------------------------------------------- toy.mirror

// Raw camera frames with no model (AT+SAMPLE), decoded here into two PSRAM buffers in turn and handed to the UI,
// which applies the effect chosen with the knob (ui.c, mirror_*). The UI copies each frame into its own buffer
// while holding the LVGL lock, so it never shows a half-written frame and the decoder can reuse ours.
//
// Two stages in two tasks, so they run on both cores at once: this one waits for the chip and decodes (~52 ms
// for a 416 px JPEG), mirror_fx_task runs the effect (18-58 ms). Run one after the other (before 2026-11-20)
// they gave 9.2-12.9 fps of the chip's ~14.5.
// Camera sensor frame length for Camera FX (the Himax firmware's OV5647 table leaves it at 1968 lines: 14.7 fps).
// 1350 lines = 21.5 fps, about what the decoder takes (~45 ms a frame): in 16 runs the chip sent 21.2-21.6 fps and
// the light effects lost 0-1 frames. Measured 2026-11-20 (416 px, decoder pinned to core 0), shown fps at 1968 ->
// 1350 lines: mirror/thermal/pixels 14.7 -> 21.0-21.4, trails 20.2-20.7, motion 19.2, pop art 18.8-19.0, edges
// 14.6 -> 15.0. At 1230 lines mirror gave 22.2 once and 17.4 once (frames reached the decoder unevenly); below
// ~1040 the Himax re-armed too late and caught only every 2nd frame. Cost: auto-exposure can't expose longer than
// about the frame length (68% of stock), so in dim light the picture gets noisier or, at the gain ceiling, darker.
// vts=1968 runs the stock timing.
#define MIR_VTS 1350

typedef struct {
    uint8_t *rgb[2];
    QueueHandle_t q;          // mir_job_t: a decoded buffer for the effect; buf < 0 = finish
    SemaphoreHandle_t free;   // counts buffers the decoder may write (both start free; released in order)
    SemaphoreHandle_t done;   // the effect task has finished
    int shown, missed;
    double wait_ms, fx_ms, fx_max, idle_ms;  // idle: the effect task waiting for a decoded frame
} mir_pipe_t;

typedef struct {
    int buf, w, h;
} mir_job_t;

static void mirror_fx_task(void *arg)
{
    mir_pipe_t *p = arg;
    mir_job_t job;
    for (;;) {
        const int64_t i0 = esp_timer_get_time();
        if (xQueueReceive(p->q, &job, portMAX_DELAY) != pdTRUE || job.buf < 0) break;
        p->idle_ms += (esp_timer_get_time() - i0) / 1000.0;
        // The wait for the LVGL lock (LVGL still drawing the last frame) is measured apart from the effect,
        // which runs inside lab_ui_port_camera_frame (the lock is recursive).
        const int64_t d1 = esp_timer_get_time();
        const bool locked = lvgl_port_lock(200);
        const int64_t d2 = esp_timer_get_time();
        if (locked) {
            lab_ui_port_camera_frame(p->rgb[job.buf], job.w, job.h);
            lvgl_port_unlock();
            const double f_ms = (esp_timer_get_time() - d2) / 1000.0;
            p->wait_ms += (d2 - d1) / 1000.0;
            p->fx_ms += f_ms;
            if (f_ms > p->fx_max) p->fx_max = f_ms;
            p->shown++;
        } else {
            p->missed++;  // LVGL busy for 200 ms: skip this frame rather than fall further behind
        }
        xSemaphoreGive(p->free);
    }
    xSemaphoreGive(p->done);
    vTaskDelete(NULL);
}

static void mirror_run(lab_ctx_t *ctx)
{
    int opt = lab_arg_int(ctx, "sensor");
    if (opt < 0 || opt > 3) opt = 1;
    const size_t max_px = opt == 3 ? 640 * 480 : 480 * 480;
    extern int g_lab_jpeg_impl;
    g_lab_jpeg_impl = lab_arg_int(ctx, "decoder");
#if !LAB_NEW_JPEG
    if (g_lab_jpeg_impl) {
        lab_fail(ctx, "decoder=%d needs a LAB_NEW_JPEG=1 build (see main/CMakeLists.txt)", g_lab_jpeg_impl);
        g_lab_jpeg_impl = 0;
        return;
    }
#endif
    static mir_pipe_t pipe;  // one Camera FX at a time (the registry runs one test)
    mir_pipe_t *p = &pipe;
    memset(p, 0, sizeof(*p));
    p->rgb[0] = heap_caps_aligned_alloc(16, max_px * 2, MALLOC_CAP_SPIRAM);
    p->rgb[1] = heap_caps_aligned_alloc(16, max_px * 2, MALLOC_CAP_SPIRAM);
    p->q = xQueueCreate(2, sizeof(mir_job_t));
    p->free = xSemaphoreCreateCounting(2, 2);
    p->done = xSemaphoreCreateBinary();
    // Pinned to core 1 above the decoder (this task, priority 5, pinned to core 0 by t_toy_mirror). Unpinned at
    // priority 3 (2026-11-20) the decoder kept waking on the effect's core and pausing it for a whole decode
    // (~46 ms), so thermal/edges/motion ran slower than with no overlap at all. LVGL still gets the lock between
    // frames: the effect task waits for the next frame with the lock released. The 6 KB stack holds edges' 640 px
    // luma rows.
    if (!p->rgb[0] || !p->rgb[1] || !p->q || !p->free || !p->done ||
        xTaskCreatePinnedToCore(mirror_fx_task, "lab_mirror_fx", 6144, p, 6, NULL, 1) != pdPASS) {
        lab_fail(ctx, "out of memory");
        goto cleanup;
    }
    lab_hx_info_t info;
    const int vts_arg = lab_arg_int(ctx, "vts");
    const lab_hx_cfg_t cfg = {.sensor_opt = opt, .mode = LAB_HX_SAMPLE, .vts = vts_arg > 0 ? vts_arg : MIR_VTS,
                              .vts_required = vts_arg > 0};
    if (!lab_himax_begin(ctx, &cfg, &info)) {
        const mir_job_t quit = {.buf = -1};
        xQueueSend(p->q, &quit, portMAX_DELAY);
        xSemaphoreTake(p->done, portMAX_DELAY);
        goto cleanup;
    }
    // Tell the UI which effect to start with (a host run can choose it; the knob changes it on the device).
    cJSON *ev = lab_event_new(ctx, "mirror");
    cJSON_AddNumberToObject(ev, "fx", lab_arg_int(ctx, "fx"));
    cJSON_AddNumberToObject(ev, "sensor", opt);
    cJSON_AddNumberToObject(ev, "disc", lab_arg_int(ctx, "disc"));
    cJSON_AddNumberToObject(ev, "direct", lab_arg_int(ctx, "direct"));
    lab_event_send(ev);

    int decoded = 0, bad = 0, buf_i = 0, w = 0, h = 0;
    double jpeg_bytes = 0, decode_ms = 0, free_wait_ms = 0;
    // Gaps between frames as the decoder takes them, in 5 ms bins up to 200 ms (arrival_gap_ms_hist has the gaps
    // as frames reach the ESP32). The Himax re-arms its single-shot capture only after each frame is encoded; if
    // that comes too late, it catches every 2nd frame and gaps cluster at twice the sensor's frame time.
    static uint16_t gap_hist[41];
    memset(gap_hist, 0, sizeof(gap_hist));
    int64_t last_arrival = 0;
    cJSON *keys = NULL;
    const int64_t t0 = esp_timer_get_time();
    double next_ms = 0, rest_ms = 0;  // decoder loop: waiting in lab_himax_next / everything after the decode
    int no_img = 0;
    while (!lab_stopping(ctx)) {
        char *b64 = NULL;
        int b64_len = 0;
        const int64_t n0 = esp_timer_get_time();
        const int got = lab_himax_next(ctx, 300, NULL, &b64, &b64_len);
        if (decoded) next_ms += (esp_timer_get_time() - n0) / 1000.0;
        if (!got) continue;
        if (!b64) {
            no_img++;
            continue;
        }
        const int64_t arrival = esp_timer_get_time();
        if (last_arrival) {
            const int bin = (int)((arrival - last_arrival) / 5000);
            gap_hist[bin < 40 ? bin : 40]++;
        }
        last_arrival = arrival;
        size_t jlen = 0;
        const int64_t f0 = esp_timer_get_time();
        xSemaphoreTake(p->free, portMAX_DELAY);  // the effect is done with rgb[buf_i]
        const int64_t d0 = esp_timer_get_time();
        free_wait_ms += (d0 - f0) / 1000.0;
        if (lab_himax_decode(b64, b64_len, p->rgb[buf_i], max_px, &w, &h, &jlen)) {
            decode_ms += (esp_timer_get_time() - d0) / 1000.0;
            jpeg_bytes += jlen;
            decoded++;
            const mir_job_t job = {.buf = buf_i, .w = w, .h = h};
            const int64_t r0 = esp_timer_get_time();
            xQueueSend(p->q, &job, portMAX_DELAY);
            rest_ms += (esp_timer_get_time() - r0) / 1000.0;
            buf_i ^= 1;
        } else {
            xSemaphoreGive(p->free);
            bad++;
        }
        free(b64);
        if (!keys) {  // what an AT+SAMPLE event carries besides the image (logged once: the format wasn't documented)
            cJSON *raw = lab_himax_raw();
            if (raw) {
                keys = cJSON_CreateArray();
                const cJSON *it;
                cJSON_ArrayForEach(it, raw) cJSON_AddItemToArray(keys, cJSON_CreateString(it->string));
                char *txt = cJSON_PrintUnformatted(raw);
                ESP_LOGI(TAG, "AT+SAMPLE data (image removed): %s", txt ? txt : "?");
                free(txt);
                cJSON_Delete(raw);
            }
        }
    }
    const mir_job_t quit = {.buf = -1};
    xQueueSend(p->q, &quit, portMAX_DELAY);
    xSemaphoreTake(p->done, portMAX_DELAY);  // the effect task has finished with both buffers
    const double secs = (esp_timer_get_time() - t0) / 1e6;
    lab_hx_stats_t st;
    lab_himax_stats(&st);
    lab_ui_port_camera_frame(NULL, 0, 0);  // detach before freeing the buffers
    const int64_t exit0 = esp_timer_get_time();
    // OV5647 timing and gain while the stream still runs (AT+GETREG between frames): line length (HTS), frame
    // length (VTS), gain. Frame time = HTS x VTS / pixel clock (78.3 MHz from PLL 0x3034-0x3037 = 1a 21 62 03 on a
    // 24 MHz clock, read 2026-11-20). Raw register bytes. The exposure register (0x3500-2) isn't read: it kept
    // saying 1968 lines with the frame length at 1350, so it isn't the exposure actually used.
    static const uint16_t regs[] = {0x380c, 0x380d, 0x380e, 0x380f, 0x350a, 0x350b};
    uint8_t rv[sizeof(regs) / sizeof(regs[0])];
    cJSON *sregs = cJSON_CreateObject();
    bool regs_ok = true;
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        char k[8];
        snprintf(k, sizeof(k), "%04x", regs[i]);
        if (lab_himax_reg_get(regs[i], &rv[i])) {
            cJSON_AddNumberToObject(sregs, k, rv[i]);
        } else {
            cJSON_AddNullToObject(sregs, k);
            regs_ok = false;
        }
    }
    const bool ok = lab_himax_end(ctx);
    lab_metric(ctx, "exit_ms", (esp_timer_get_time() - exit0) / 1000.0, "ms", "lower");
    lab_metric(ctx, "stack_free_min", uxTaskGetStackHighWaterMark(NULL), "B", NULL);
    lab_set_data(ctx, "sensor_regs", sregs);
    if (info.vts_before >= 0) lab_metric(ctx, "sensor_vts_before", info.vts_before, "lines", NULL);
    if (regs_ok) {
        lab_metric(ctx, "sensor_hts", rv[0] << 8 | rv[1], "", NULL);
        lab_metric(ctx, "sensor_vts", rv[2] << 8 | rv[3], "lines", NULL);
        lab_metric(ctx, "sensor_gain", (rv[4] & 0x03) << 8 | rv[5], "/16", NULL);
    }
    const int shown = p->shown, missed = p->missed;
    if (keys) lab_set_data(ctx, "sample_data_keys", keys);
    cJSON *gaps = cJSON_CreateObject();  // "65" = gaps of 65-69 ms; "200" = 200 ms or more
    for (int i = 0; i <= 40; i++) {
        if (!gap_hist[i]) continue;
        char k[8];
        snprintf(k, sizeof(k), "%d", i * 5);
        cJSON_AddNumberToObject(gaps, k, gap_hist[i]);
    }
    lab_set_data(ctx, "frame_gap_ms_hist", gaps);
    cJSON *evg = cJSON_CreateObject();  // the same, for frames as they reach the ESP32 (before the decoder takes them)
    for (int i = 0; i <= 40; i++) {
        if (!st.ev_gap[i]) continue;
        char k[8];
        snprintf(k, sizeof(k), "%d", i * 5);
        cJSON_AddNumberToObject(evg, k, st.ev_gap[i]);
    }
    lab_set_data(ctx, "arrival_gap_ms_hist", evg);
    lab_metric(ctx, "frames_replaced", st.replaced, "", NULL);
    lab_metric(ctx, "frame_age_when_taken", st.age_ms, "ms", NULL);
    if (decoded > 1) lab_metric(ctx, "decoder_waits_in_next", next_ms / (decoded - 1), "ms", NULL);
    if (decoded) lab_metric(ctx, "decoder_queue_send", rest_ms / decoded, "ms", NULL);
    lab_metric(ctx, "results_without_image", no_img, "", NULL);
    lab_metric(ctx, "frames_undecodable", bad, "", NULL);
    lab_metric(ctx, "frames_skipped", missed, "", NULL);
    if (!ok) goto cleanup;
    if (!shown) {
        lab_fail(ctx, "no frames shown (%d results, %d undecodable, %d skipped)", st.results, bad, missed);
        goto cleanup;
    }
    lab_metric(ctx, "fps_from_chip", st.results / secs, "frames/s", "higher");
    lab_metric(ctx, "fps_shown", shown / secs, "frames/s", "higher");
    lab_metric(ctx, "frame_width", w, "px", NULL);
    lab_metric(ctx, "frame_height", h, "px", NULL);
    lab_metric(ctx, "avg_jpeg", jpeg_bytes / decoded / 1024, "KB", NULL);
    lab_metric(ctx, "jpeg_decode", decode_ms / decoded, "ms", "lower");
    lab_metric(ctx, "lvgl_wait", p->wait_ms / shown, "ms", "lower");
    lab_metric(ctx, "ui_effect", p->fx_ms / shown, "ms", "lower");
    lab_metric(ctx, "ui_effect_max", p->fx_max, "ms", "lower");
    // Which stage holds the other up: the decoder waiting for a free buffer (effect too slow) or the effect
    // waiting for a frame (camera or decode too slow).
    lab_metric(ctx, "decoder_waits_for_effect", free_wait_ms / decoded, "ms", NULL);
    lab_metric(ctx, "effect_waits_for_frame", p->idle_ms / shown, "ms", NULL);
    lab_notef(ctx, "AT+SAMPLE (no model), sensor option %d. lvgl_wait = waiting for LVGL to finish drawing the previous "
              "frame; ui_effect = the UI copying the frame through the effect (only while the mirror screen is open). "
              "Decode and effect run in parallel tasks. %d frames undecodable, %d skipped (LVGL busy).", opt, bad, missed);
cleanup:
    g_lab_jpeg_impl = 0;
    if (p->q) vQueueDelete(p->q);
    if (p->free) vSemaphoreDelete(p->free);
    if (p->done) vSemaphoreDelete(p->done);
    free(p->rgb[0]);
    free(p->rgb[1]);
}

// The decoder must stay off the effect's core. Left unpinned (the test worker is), it sometimes ran on core 1
// while the effect was idle; handing over a frame then woke the effect, which took core 1 back mid-xQueueSend,
// and the decoder sat ~40 ms waiting for a core: one frame in two lost (edges at 11 instead of 15 fps, 2026-11-20,
// seen once the camera sent frames faster than the decoder took them). So the run happens in a task pinned to
// core 0 while the worker waits. 8 KB of internal RAM while it runs: it used ~4.1 KB of 16 (stack_free_min).
typedef struct {
    lab_ctx_t *ctx;
    SemaphoreHandle_t done;
} mir_runner_t;

static void mirror_runner_task(void *arg)
{
    mir_runner_t *r = arg;
    mirror_run(r->ctx);
    xSemaphoreGive(r->done);
    vTaskDelete(NULL);
}

static void t_toy_mirror(lab_ctx_t *ctx)
{
    mir_runner_t r = {.ctx = ctx, .done = xSemaphoreCreateBinary()};
    if (!r.done || xTaskCreatePinnedToCore(mirror_runner_task, "lab_mirror", 8192, &r, 5, NULL, 0) != pdPASS) {
        if (r.done) vSemaphoreDelete(r.done);
        lab_fail(ctx, "out of memory");
        return;
    }
    xSemaphoreTake(r.done, portMAX_DELAY);
    vSemaphoreDelete(r.done);
}

// ---------------------------------------------------------------- toy.visitors

// The default model runs continuously with a 240x240 JPEG per result (about 2.4 KB, cheap on the 12 MHz SPI link). A class
// counts as arrived once its count has held for VIS_HOLD_US, and as gone the same way, so a box that flickers for a
// frame or two neither arrives nor leaves. Only the frame of an arrival is decoded: the UI copies it as the visit's
// snapshot (thumbnail + large view) from the camera-frame call, which comes just before the "visit" event.
#define VIS_MODEL LAB_HIMAX_DEFAULT_MODEL
#define VIS_HOLD_US 1000000
#define VIS_MIN_SCORE 45
#define VIS_MAX_CLASSES 3

typedef struct {
    int stable;          // debounced count
    int cand;            // count seen lately
    int64_t cand_since;  // when the count changed to cand
    int arrivals;
} vis_track_t;

static void vis_event(lab_ctx_t *ctx, const char *what, int cls, int n, double t_s, int visit_id,
                      const vis_track_t *tr, const lab_hx_info_t *info)
{
    cJSON *ev = lab_event_new(ctx, "visit");
    cJSON_AddStringToObject(ev, "ev", what);
    if (cls >= 0) cJSON_AddStringToObject(ev, "cls", info->classes[cls]);
    cJSON_AddNumberToObject(ev, "n", n);
    cJSON_AddNumberToObject(ev, "t_s", round1(t_s));
    cJSON_AddNumberToObject(ev, "id", visit_id);
    cJSON *now = cJSON_AddObjectToObject(ev, "now");  // the whole debounced state: a dropped event can't stick
    for (int c = 0; c < info->n_classes && c < VIS_MAX_CLASSES; c++) cJSON_AddNumberToObject(now, info->classes[c], tr[c].stable);
    lab_event_send(ev);
}

static void t_toy_visitors(lab_ctx_t *ctx)
{
    uint8_t *rgb = heap_caps_aligned_alloc(16, 240 * 240 * 2, MALLOC_CAP_SPIRAM);
    if (!rgb) {
        lab_fail(ctx, "out of PSRAM");
        return;
    }
    lab_hx_info_t info;
    const lab_hx_cfg_t cfg = {.model = VIS_MODEL, .sensor_opt = 0, .mode = LAB_HX_IMAGES};
    if (!lab_himax_begin(ctx, &cfg, &info)) {
        free(rgb);
        return;
    }
    const int nc = info.n_classes < VIS_MAX_CLASSES ? info.n_classes : VIS_MAX_CLASSES;
    vis_track_t tr[VIS_MAX_CLASSES] = {0};
    const bool to_host = lab_is_remote(ctx);
    cJSON *log = cJSON_CreateArray();
    int visits = 0, results = 0;
    const int64_t t0 = esp_timer_get_time();
    vis_event(ctx, "start", -1, 0, 0, 0, tr, &info);
    while (!lab_stopping(ctx)) {
        cJSON *boxes = NULL;
        char *b64 = NULL;
        int b64_len = 0;
        if (!lab_himax_next(ctx, 200, &boxes, &b64, &b64_len)) continue;
        results++;
        const int64_t now = esp_timer_get_time();
        const double t_s = (now - t0) / 1e6;
        int count[VIS_MAX_CLASSES] = {0};
        const cJSON *b;
        cJSON_ArrayForEach(b, boxes) {
            if (!cJSON_IsArray(b) || cJSON_GetArraySize(b) < 6) continue;
            const int sc = cJSON_GetArrayItem(b, 4)->valueint, tg = cJSON_GetArrayItem(b, 5)->valueint;
            if (tg >= 0 && tg < nc && sc >= VIS_MIN_SCORE) count[tg]++;
        }
        bool snapped = false;
        for (int c = 0; c < nc; c++) {
            vis_track_t *t = &tr[c];
            if (count[c] != t->cand) {
                t->cand = count[c];
                t->cand_since = now;
            }
            if (t->cand == t->stable || now - t->cand_since < VIS_HOLD_US) continue;
            const int diff = t->cand - t->stable;
            t->stable = t->cand;
            if (diff > 0) {
                // This frame becomes the snapshot. One decode serves every class arriving in it.
                if (!snapped && b64) {
                    int w = 0, h = 0;
                    if (lab_himax_decode(b64, b64_len, rgb, 240 * 240, &w, &h, NULL)) lab_ui_port_camera_frame(rgb, w, h);
                    if (to_host) lab_blob_send_b64(ctx, "jpeg", visits + 1, "image/jpeg", b64, b64_len);
                    snapped = true;
                }
                visits++;
                t->arrivals += diff;
                vis_event(ctx, "arrive", c, diff, t_s, visits, tr, &info);
                cJSON *e = cJSON_CreateObject();
                cJSON_AddStringToObject(e, "cls", info.classes[c]);
                cJSON_AddNumberToObject(e, "n", diff);
                cJSON_AddNumberToObject(e, "t_s", round1(t_s));
                if (cJSON_GetArraySize(log) >= 50) cJSON_DeleteItemFromArray(log, 0);
                cJSON_AddItemToArray(log, e);
            } else {
                vis_event(ctx, "leave", c, -diff, t_s, visits, tr, &info);
            }
        }
        cJSON_Delete(boxes);
        free(b64);
    }
    lab_hx_stats_t st;
    lab_himax_stats(&st);
    lab_ui_port_camera_frame(NULL, 0, 0);
    const bool ok = lab_himax_end(ctx);
    free(rgb);
    lab_set_data(ctx, "visits", log);
    if (!ok) return;
    if (st.secs > 0.5) lab_metric(ctx, "results_per_s", st.results / st.secs, "results/s", "higher");
    lab_metric(ctx, "visits", visits, "", NULL);
    for (int c = 0; c < nc; c++) {
        char name[32];
        snprintf(name, sizeof(name), "%s_arrivals", info.classes[c]);
        lab_metric(ctx, name, tr[c].arrivals, "", NULL);
    }
    lab_notef(ctx, "Model %d (%s). An arrival or departure counts once it has held for %.1f s (boxes scoring %d+). "
              "%d results in %.0f s.", info.model_id, info.model_name, VIS_HOLD_US / 1e6, VIS_MIN_SCORE, results,
              st.secs);
}

const lab_impl_t lab_impls_himax_toy[] = {
    {"toy.rps", t_toy_rps},
    {"toy.pong", t_toy_pong},
    {"toy.mirror", t_toy_mirror},
    {"toy.visitors", t_toy_visitors},
    {NULL, NULL},
};
