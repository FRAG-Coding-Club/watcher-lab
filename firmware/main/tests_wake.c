// Wake-word tests using Espressif WakeNet (esp-sr 2.x).
//
// wake.eval scores host-uploaded clips; wake.word listens to the Watcher's microphone.
// Neither runs in Espressif's QEMU (9.2.2, Apr 2026): esp-sr's dl_lib kernels use the FPU
// instruction recip0.s, which QEMU doesn't implement (IllegalInstruction). Model *loading* works
// there, and its memory numbers matched Espressif's (wn9_hiesp: 314 KB PSRAM, 19 KB SRAM).
//
// WakeNet gets raw single-microphone audio here (no AFE noise suppression/AGC), which is the
// worst case. A production pipeline would put esp-sr's AFE in front.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_hw.h"
#include "lab_registry.h"
#include "model_path.h"
#include "mww.h"
#include "sdkconfig.h"
#include "sensecap-watcher.h"

static const char *TAG = "lab_wake";
static srmodel_list_t *s_models;

typedef struct {
    const esp_wn_iface_t *wn;
    model_iface_data_t *m;
    int chunk;          // samples per detect() call
    double psram_kb;    // memory taken by create()
    double sram_kb;
    double load_ms;
    char word[48];
    float threshold;
} wake_t;

static bool wake_load(lab_ctx_t *ctx, wake_t *w, const char *model_name)
{
    memset(w, 0, sizeof(*w));
    if (!s_models) {
        s_models = esp_srmodel_init("model");
    }
    if (!s_models || s_models->num == 0) {
        lab_fail(ctx, "no esp-sr models found in the 'model' partition (was srmodels.bin flashed?)");
        return false;
    }
    if (esp_srmodel_exists(s_models, (char *)model_name) < 0) {
        lab_fail(ctx, "model %s is not packed into this firmware", model_name);
        return false;
    }
    w->wn = esp_wn_handle_from_name(model_name);
    if (!w->wn) {
        lab_fail(ctx, "no WakeNet interface for %s", model_name);
        return false;
    }
    size_t ps0 = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t in0 = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    int64_t t0 = esp_timer_get_time();
    // DET_MODE_95 ("aggressive") for every model, so WakeNet9 and WakeNet10 are compared alike.
    w->m = w->wn->create(model_name, DET_MODE_95);
    w->load_ms = (esp_timer_get_time() - t0) / 1000.0;
    if (!w->m) {
        lab_fail(ctx, "WakeNet create(%s) failed (out of PSRAM?)", model_name);
        return false;
    }
    w->psram_kb = ((double)ps0 - heap_caps_get_free_size(MALLOC_CAP_SPIRAM)) / 1024.0;
    w->sram_kb = ((double)in0 - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024.0;
    w->chunk = w->wn->get_samp_chunksize(w->m);
    const char *name = w->wn->get_word_name(w->m, 1);
    strlcpy(w->word, name ? name : "?", sizeof(w->word));
    w->threshold = w->wn->get_det_threshold(w->m, 1);
    ESP_LOGI(TAG, "%s loaded: word '%s', chunk %d, threshold %.3f, %.0f KB PSRAM, %.0f KB SRAM",
             model_name, w->word, w->chunk, w->threshold, w->psram_kb, w->sram_kb);
    return true;
}

static void wake_unload(wake_t *w)
{
    if (w->m) {
        w->wn->destroy(w->m);
        w->m = NULL;
    }
}

static void model_info(lab_ctx_t *ctx, const wake_t *w, const char *model)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "model", model);
    cJSON_AddStringToObject(d, "word", w->word);
    cJSON_AddNumberToObject(d, "threshold", w->threshold);
    cJSON_AddNumberToObject(d, "frame_samples", w->chunk);
    lab_set_data(ctx, "wakenet", d);
    lab_metric(ctx, "model_psram", w->psram_kb, "KB", "lower");
    lab_metric(ctx, "model_sram", w->sram_kb, "KB", "lower");
}

// ---------------------------------------------------------------- wake.models

static void t_wake_models(lab_ctx_t *ctx)
{
    if (!s_models) s_models = esp_srmodel_init("model");
    if (!s_models || s_models->num == 0) {
        lab_fail(ctx, "no esp-sr models found in the 'model' partition");
        return;
    }
    cJSON *list = cJSON_CreateArray();
    int loaded = 0;
    for (int i = 0; i < s_models->num; i++) {
        const char *name = s_models->model_name[i];
        if (strncmp(name, ESP_WN_PREFIX, strlen(ESP_WN_PREFIX)) != 0) continue;
        wake_t w;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "model", name);
#if CONFIG_LAB_PLATFORM_QEMU
        // Loading WakeNet10 polls the AES peripheral forever under QEMU (seen: aes_ll_get_state).
        if (strncmp(name, "wn10", 4) == 0) {
            cJSON_AddStringToObject(o, "skipped", "hangs in QEMU (AES peripheral); hardware only");
            cJSON_AddItemToArray(list, o);
            lab_notef(ctx, "%s skipped under QEMU.", name);
            continue;
        }
#endif
        lab_progress(ctx, i * 100 / s_models->num, name);
        if (wake_load(ctx, &w, name)) {
            cJSON_AddStringToObject(o, "word", w.word);
            cJSON_AddNumberToObject(o, "threshold", round(w.threshold * 1000) / 1000);
            cJSON_AddNumberToObject(o, "frame_samples", w.chunk);
            cJSON_AddNumberToObject(o, "psram_kb", round(w.psram_kb));
            cJSON_AddNumberToObject(o, "sram_kb", round(w.sram_kb));
            char metric[48];
            snprintf(metric, sizeof(metric), "%s_psram", name);
            lab_metric(ctx, metric, w.psram_kb, "KB", "lower");
            wake_unload(&w);
            loaded++;
        } else {
            cJSON_AddStringToObject(o, "error", "load failed");
        }
        cJSON_AddItemToArray(list, o);
    }
    lab_set_data(ctx, "models", list);
    lab_metric(ctx, "models_loaded", loaded, "", NULL);
    lab_notef(ctx, "Detection mode DET_MODE_95 for all. Memory is what create() allocated.");
}

// ---------------------------------------------------------------- wake.eval

static void t_wake_eval(lab_ctx_t *ctx)
{
    size_t n = 0;
    const int16_t *clip = lab_clip(&n);
    if (!clip) {
        lab_skip(ctx, "No clip uploaded. Use labctl.py wake-eval, or the dashboard's record button.");
        return;
    }
    const char *model = lab_arg_str(ctx, "word", "wn9_hiesp");
    wake_t w;
    if (!wake_load(ctx, &w, model)) return;
    int16_t *frame = heap_caps_malloc(w.chunk * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    if (!frame) {
        lab_fail(ctx, "out of memory");
        wake_unload(&w);
        return;
    }
    int frames = (int)(n / w.chunk), detections = 0;
    double first_ms = -1, compute_us = 0;
    cJSON *hits = cJSON_CreateArray();
    for (int f = 0; f < frames; f++) {
        memcpy(frame, clip + (size_t)f * w.chunk, w.chunk * sizeof(int16_t));
        uint32_t c0 = esp_cpu_get_cycle_count();
        wakenet_state_t r = w.wn->detect(w.m, frame);
        compute_us += (esp_cpu_get_cycle_count() - c0) / (double)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
        if (r > 0) {
            double at = (f + 1) * w.chunk * 1000.0 / 16000.0;  // end of the frame that triggered
            if (first_ms < 0) first_ms = at;
            detections++;
            cJSON_AddItemToArray(hits, cJSON_CreateNumber(round(at)));
        }
    }
    free(frame);
    model_info(ctx, &w, model);
    lab_set_data(ctx, "detections_at_ms", hits);
    lab_metric(ctx, "detected", detections > 0 ? 1 : 0, "", NULL);
    lab_metric(ctx, "detections", detections, "", NULL);
    lab_metric(ctx, "first_detect_at", first_ms, "ms", NULL);
    lab_metric(ctx, "clip_length", n / 16.0, "ms", NULL);
    lab_metric(ctx, "frame_compute", frames ? compute_us / frames / 1000.0 : 0, "ms", "lower");
    lab_metric(ctx, "model_load", w.load_ms, "ms", "lower");
    lab_notef(ctx, "'%s' %s in a %.1f s clip.", w.word, detections ? "detected" : "not detected", n / 16000.0);
    wake_unload(&w);
}

// ---------------------------------------------------------------- wake.word (live)

#define LAT_BINS 200  // 0.25 ms bins up to 50 ms, for the p99 frame-compute estimate

static void t_wake_word(lab_ctx_t *ctx)
{
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    const char *model = lab_arg_str(ctx, "word", "wn9_hiesp");
    const int max_s = lab_arg_int(ctx, "seconds");
    wake_t w;
    if (!wake_load(ctx, &w, model)) return;
    int16_t *frame = heap_caps_malloc(w.chunk * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    uint32_t *bins = calloc(LAT_BINS + 1, sizeof(uint32_t));
    if (!frame || !bins) {
        lab_fail(ctx, "out of memory");
        goto out;
    }
    const double frame_ms = w.chunk * 1000.0 / 16000.0;
    double floor_db = -60, win_sum = 0, total_us = 0, max_us = 0, onset_sum = 0;
    int64_t t_start = esp_timer_get_time(), onset_t = -1;
    int frames = 0, win_n = 0, quiet = 0, detections = 0, onset_n = 0;

    cJSON *ev = lab_event_new(ctx, "wake_ready");
    cJSON_AddStringToObject(ev, "word", w.word);
    lab_event_send(ev);

    uint32_t ovf0 = 0;
    bool first = true;
    while (!lab_stopping(ctx) && esp_timer_get_time() - t_start < (int64_t)max_s * 1000000) {
        bsp_get_feed_data(false, frame, w.chunk * sizeof(int16_t));
        if (first) ovf0 = lab_hw_audio_rx_ovf(), first = false;
        int64_t now = esp_timer_get_time();

        // Crude energy onset: >12 dB above the running noise floor after >=320 ms of quiet.
        double acc = 0;
        for (int i = 0; i < w.chunk; i++) acc += (double)frame[i] * frame[i];
        double lvl = 20 * log10(sqrt(acc / w.chunk) / 32768.0 + 1e-9);
        if (lvl < floor_db + 6) {
            floor_db = 0.95 * floor_db + 0.05 * lvl;
            quiet++;
        } else {
            if (lvl > floor_db + 12 && quiet >= 10) onset_t = now - (int64_t)(frame_ms * 1000);
            quiet = 0;
        }
        if (onset_t > 0 && now - onset_t > 3000000) onset_t = -1;

        uint32_t c0 = esp_cpu_get_cycle_count();
        wakenet_state_t r = w.wn->detect(w.m, frame);
        double us = (esp_cpu_get_cycle_count() - c0) / (double)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
        frames++;
        total_us += us;
        win_sum += us;
        win_n++;
        if (us > max_us) max_us = us;
        int b = (int)(us / 250.0);
        bins[b > LAT_BINS ? LAT_BINS : b]++;

        if (r > 0) {
            detections++;
            ev = lab_event_new(ctx, "wake");
            cJSON_AddStringToObject(ev, "word", w.word);
            cJSON_AddNumberToObject(ev, "t_ms", (double)((now - t_start) / 1000));
            if (onset_t > 0) {
                double lat = (now - onset_t) / 1000.0;
                onset_sum += lat;
                onset_n++;
                cJSON_AddNumberToObject(ev, "onset_to_detect_ms", round(lat));
                onset_t = -1;
            } else {
                cJSON_AddNullToObject(ev, "onset_to_detect_ms");
            }
            lab_event_send(ev);
        }
        if (win_n >= 16) {  // ~0.5 s
            ev = lab_event_new(ctx, "series");
            cJSON_AddStringToObject(ev, "name", "frame_ms");
            cJSON *v = cJSON_AddArrayToObject(ev, "v");
            cJSON_AddItemToArray(v, cJSON_CreateNumber(round(win_sum / win_n / 10.0) / 100.0));
            cJSON_AddNumberToObject(ev, "level_dbfs", round(lvl));
            lab_event_send(ev);
            win_sum = 0;
            win_n = 0;
        }
    }
    double secs = (esp_timer_get_time() - t_start) / 1e6;
    if (frames) {
        uint32_t target = (uint32_t)(frames * 0.99), seen = 0;
        int p99_bin = LAT_BINS;
        for (int i = 0; i <= LAT_BINS; i++) {
            seen += bins[i];
            if (seen >= target) { p99_bin = i; break; }
        }
        double avg_ms = total_us / frames / 1000.0;
        model_info(ctx, &w, model);
        lab_metric(ctx, "detections", detections, "", NULL);
        lab_metric(ctx, "detections_per_hour", detections / secs * 3600.0, "/h", NULL);
        lab_metric(ctx, "frame_compute_avg", avg_ms, "ms", "lower");
        lab_metric(ctx, "frame_compute_p99", (p99_bin + 1) * 0.25, "ms", "lower");
        lab_metric(ctx, "frame_compute_max", max_us / 1000.0, "ms", "lower");
        lab_metric(ctx, "cpu_load_one_core", avg_ms / frame_ms * 100.0, "%", "lower");
        lab_metric(ctx, "dropped_audio_blocks", lab_hw_audio_rx_ovf() - ovf0, "", "lower");
        if (onset_n) lab_metric(ctx, "onset_to_detect_avg", onset_sum / onset_n, "ms", "lower");
        lab_notef(ctx, "'%s' over %.0f s of raw mic audio (no AFE). If nobody said it, detections/h is the false-accept rate.", w.word, secs);
    }
out:
    free(frame);
    free(bins);
    wake_unload(&w);
}

// ---------------------------------------------------------------- custom wake word (microWakeWord)

static const mww_model_t *mww_pick(lab_ctx_t *ctx)
{
    const char *id = lab_arg_str(ctx, "word", "mww_hey_rock");
    const mww_model_t *m = mww_find(id);
    if (!m) {
        if (!strcmp(id, "mww_hey_rock")) {
            lab_skip(ctx, "\"Hey Rock\" isn't trained yet: run watcher-lab/training/train_overnight.sh, then rebuild.");
        } else {
            lab_fail(ctx, "model %s is not compiled into this firmware", id);
        }
    }
    return m;
}

static void mww_metrics(lab_ctx_t *ctx, mww_t *d, double audio_ms)
{
    mww_stats_t st;
    mww_get_stats(d, &st);
    lab_metric(ctx, "invoke_avg", st.invokes ? st.invoke_us / (double)st.invokes / 1000.0 : 0, "ms", "lower");
    lab_metric(ctx, "invoke_max", st.invoke_us_max / 1000.0, "ms", "lower");
    lab_metric(ctx, "frontend_per_slice", st.slices ? st.frontend_us / (double)st.slices / 1000.0 : 0, "ms", "lower");
    // Compute per second of audio = (model + front end) time / audio time, on one core.
    if (audio_ms > 0) lab_metric(ctx, "cpu_load_one_core", (st.invoke_us + st.frontend_us) / 1000.0 / audio_ms * 100.0, "%", "lower");
    lab_metric(ctx, "tensor_arena_used", st.arena_used / 1024.0, "KB", "lower");
}

static void t_wake_custom_eval(lab_ctx_t *ctx)
{
    size_t n = 0;
    const int16_t *clip = lab_clip(&n);
    if (!clip) {
        lab_skip(ctx, "No clip uploaded. Use labctl.py wake-eval, or the dashboard's record button.");
        return;
    }
    const mww_model_t *m = mww_pick(ctx);
    if (!m) return;
    mww_t *d = mww_create(m);
    if (!d) {
        lab_fail(ctx, "could not load %s", m->id);
        return;
    }
    const size_t chunk = 160;  // feed 10 ms at a time, like a live stream
    int detections = 0;
    double first_ms = -1;
    uint8_t maxp = 0, p = 0;
    cJSON *hits = cJSON_CreateArray();
    for (size_t off = 0; off < n; off += chunk) {
        size_t len = n - off < chunk ? n - off : chunk;
        if (mww_feed(d, clip + off, len, &p)) {
            double at = (off + len) / 16.0;
            if (first_ms < 0) first_ms = at;
            detections++;
            cJSON_AddItemToArray(hits, cJSON_CreateNumber(round(at)));
        }
        if (p > maxp) maxp = p;
    }
    lab_set_data(ctx, "detections_at_ms", hits);
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "model", m->id);
    cJSON_AddStringToObject(info, "wake_word", m->wake_word);
    cJSON_AddNumberToObject(info, "probability_cutoff", m->probability_cutoff);
    cJSON_AddNumberToObject(info, "sliding_window", m->sliding_window);
    lab_set_data(ctx, "model", info);
    lab_metric(ctx, "detected", detections > 0, "", NULL);
    lab_metric(ctx, "detections", detections, "", NULL);
    lab_metric(ctx, "first_detect_at", first_ms, "ms", NULL);
    lab_metric(ctx, "max_probability", maxp / 255.0, "", NULL);
    lab_metric(ctx, "clip_length", n / 16.0, "ms", NULL);
    mww_metrics(ctx, d, n / 16.0);
    lab_notef(ctx, "'%s' %s.", m->wake_word, detections ? "detected" : "not detected");
    mww_destroy(d);
}

static void t_wake_custom(lab_ctx_t *ctx)
{
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    const mww_model_t *m = mww_pick(ctx);
    if (!m) return;
    size_t in0 = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    mww_t *d = mww_create(m);
    if (!d) {
        lab_fail(ctx, "could not load %s", m->id);
        return;
    }
    size_t in1 = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const int max_s = lab_arg_int(ctx, "seconds");
    int16_t *buf = heap_caps_malloc(320 * sizeof(int16_t), MALLOC_CAP_INTERNAL);  // 20 ms
    cJSON *ev = lab_event_new(ctx, "wake_ready");
    cJSON_AddStringToObject(ev, "word", m->wake_word);
    lab_event_send(ev);
    int64_t t0 = esp_timer_get_time(), last_series = t0;
    int detections = 0;
    uint8_t p = 0;
    double audio_ms = 0;
    uint32_t ovf0 = 0;
    while (buf && !lab_stopping(ctx) && esp_timer_get_time() - t0 < (int64_t)max_s * 1000000) {
        bsp_get_feed_data(false, buf, 320 * sizeof(int16_t));
        if (audio_ms == 0) ovf0 = lab_hw_audio_rx_ovf();
        audio_ms += 20;
        if (mww_feed(d, buf, 320, &p)) {
            detections++;
            ev = lab_event_new(ctx, "wake");
            cJSON_AddStringToObject(ev, "word", m->wake_word);
            cJSON_AddNumberToObject(ev, "t_ms", (double)((esp_timer_get_time() - t0) / 1000));
            cJSON_AddNullToObject(ev, "onset_to_detect_ms");
            lab_event_send(ev);
        }
        if (esp_timer_get_time() - last_series > 500000) {
            last_series = esp_timer_get_time();
            ev = lab_event_new(ctx, "series");
            cJSON_AddStringToObject(ev, "name", "probability");
            cJSON *v = cJSON_AddArrayToObject(ev, "v");
            cJSON_AddItemToArray(v, cJSON_CreateNumber(round(p / 2.55)));
            lab_event_send(ev);
        }
    }
    double secs = (esp_timer_get_time() - t0) / 1e6;
    uint32_t dropped = lab_hw_audio_rx_ovf() - ovf0;
    lab_metric(ctx, "detections", detections, "", NULL);
    lab_metric(ctx, "detections_per_hour", detections / secs * 3600.0, "/h", NULL);
    mww_metrics(ctx, d, audio_ms);
    lab_metric(ctx, "model_sram", ((double)in0 - in1) / 1024.0, "KB", "lower");
    lab_metric(ctx, "dropped_audio_blocks", dropped, "", "lower");
    lab_notef(ctx, "'%s' on raw mic audio for %.0f s. With nobody saying it, detections/h is the false-accept rate.", m->wake_word, secs);
    free(buf);
    mww_destroy(d);
}

// ---------------------------------------------------------------- wake.record
// Records wake-word training audio through the Watcher's own microphone, with the same read the detectors
// use (bsp_get_feed_data: raw single mic, no AGC), and sends it to the host as PCM blobs; labctl's
// record-wake saves it as WAV files for training/. A reader task fills a ring in PSRAM the whole time, so
// sending a take over the serial link never stalls the mic (the I2S ring holds only 30 ms).

#define REC_RATE 16000
#define REC_RING_S 12
#define REC_BLOCK 320            // 20 ms, as the detectors read it
#define REC_LEAD_MS 500          // a take starts this long before "say it" ...
#define REC_TAKE_MS 3000         // ... and is this long in all
#define REC_COUNT_MS 500         // countdown step

typedef struct {
    int16_t *ring;
    uint32_t len;                // samples in the ring
    volatile uint32_t total;     // samples written since start (the ring holds the last `len` of them)
    volatile bool stop;
    SemaphoreHandle_t done;
} rec_t;

static void rec_reader(void *arg)
{
    rec_t *r = arg;
    int16_t blk[REC_BLOCK];
    while (!r->stop) {
        bsp_get_feed_data(false, blk, sizeof(blk));
        uint32_t at = r->total % r->len;
        for (int i = 0; i < REC_BLOCK; i++) {
            r->ring[at] = blk[i];
            if (++at == r->len) at = 0;
        }
        r->total += REC_BLOCK;
    }
    xSemaphoreGive(r->done);
    vTaskDelete(NULL);
}

// Copy samples [from, from+n) out of the ring; false if they are no longer (or not yet) all in it.
static bool rec_copy(const rec_t *r, uint32_t from, uint32_t n, int16_t *out)
{
    const uint32_t total = r->total;
    if (from + n > total || total - from > r->len) return false;
    for (uint32_t i = 0; i < n; i++) out[i] = r->ring[(from + i) % r->len];
    return true;
}

static bool rec_wait_until(lab_ctx_t *ctx, const rec_t *r, uint32_t sample)
{
    while (r->total < sample) {
        if (lab_stopping(ctx)) return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

// Peak and the loudest 100 ms against the quietest 100 ms (a rough SNR), in dB.
static void rec_levels(const int16_t *x, uint32_t n, double *peak_dbfs, double *snr_db)
{
    int peak = 1;
    double lo = 1e30, hi = 0;
    const uint32_t w = REC_RATE / 10;
    for (uint32_t i = 0; i < n; i++) peak = abs(x[i]) > peak ? abs(x[i]) : peak;
    for (uint32_t s = 0; s + w <= n; s += w / 2) {
        double e = 0;
        for (uint32_t i = s; i < s + w; i++) e += (double)x[i] * x[i];
        e = e / w + 1;
        lo = e < lo ? e : lo;
        hi = e > hi ? e : hi;
    }
    *peak_dbfs = 20 * log10(peak / 32768.0);
    *snr_db = 10 * log10(hi / lo);
}

static void rec_event(lab_ctx_t *ctx, const char *phase, int take, int takes, const char *word, int count)
{
    cJSON *ev = lab_event_new(ctx, "rec");
    cJSON_AddStringToObject(ev, "phase", phase);
    cJSON_AddNumberToObject(ev, "take", take);
    cJSON_AddNumberToObject(ev, "takes", takes);
    cJSON_AddStringToObject(ev, "word", word);
    if (count) cJSON_AddNumberToObject(ev, "count", count);
    lab_event_send(ev);
}

static void t_wake_record(lab_ctx_t *ctx)
{
    if (!lab_is_remote(ctx)) {
        lab_fail(ctx, "Start it from the Mac (labctl.py record-wake): the recordings are saved there.");
        return;
    }
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    const bool talk = !strcmp(lab_arg_str(ctx, "mode", "takes"), "talk");
    const char *word = lab_arg_str(ctx, "word", "Hey Rock");
    const int takes = lab_arg_int(ctx, "takes"), seconds = lab_arg_int(ctx, "seconds");
    rec_t r = {.len = REC_RING_S * REC_RATE};
    r.ring = heap_caps_malloc(r.len * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *out = heap_caps_malloc(REC_TAKE_MS * (REC_RATE / 1000) * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    r.done = xSemaphoreCreateBinary();
    if (!r.ring || !out || !r.done ||
        xTaskCreatePinnedToCore(rec_reader, "rec_mic", 3072, &r, 5, NULL, 1) != pdPASS) {
        lab_fail(ctx, "out of memory");
        free(r.ring);
        free(out);
        if (r.done) vSemaphoreDelete(r.done);
        return;
    }
    const uint32_t ovf0 = lab_hw_audio_rx_ovf();
    const int64_t t0 = esp_timer_get_time();
    int done = 0, lost = 0;
    double peak_max = -120, snr_min = 1e9, snr_sum = 0;
    char msg[64];
    if (talk) {
        // Continuous: one blob per second of audio, numbered from 0; the host joins them into one file.
        rec_event(ctx, "talk", 0, 0, word, 0);
        const uint32_t per = REC_RATE, end = (uint32_t)seconds * REC_RATE;
        uint32_t sent = 0;
        while (sent < end && rec_wait_until(ctx, &r, sent + per)) {
            if (!rec_copy(&r, sent, per, out)) {  // fell more than the ring behind: say so, carry on from now
                lost++;
                sent = r.total - per;
                continue;
            }
            lab_blob_send(ctx, "pcm", done++, "audio/L16;rate=16000", (const uint8_t *)out, per * sizeof(int16_t));
            sent += per;
            double pk, snr;
            rec_levels(out, per, &pk, &snr);
            peak_max = fmax(peak_max, pk);
            snprintf(msg, sizeof(msg), "%d of %d s, peak %.0f dBFS", done, seconds, pk);
            lab_progress(ctx, done * 100 / seconds, msg);
        }
    } else {
        const uint32_t lead = REC_LEAD_MS * (REC_RATE / 1000), n = REC_TAKE_MS * (REC_RATE / 1000);
        for (int i = 1; i <= takes && !lab_stopping(ctx); i++) {
            for (int c = 3; c >= 1 && !lab_stopping(ctx); c--) {
                rec_event(ctx, "ready", i, takes, word, c);
                vTaskDelay(pdMS_TO_TICKS(REC_COUNT_MS));
            }
            const uint32_t go = r.total;
            rec_event(ctx, "go", i, takes, word, 0);
            const uint32_t from = go > lead ? go - lead : 0;
            if (!rec_wait_until(ctx, &r, from + n)) break;
            if (!rec_copy(&r, from, n, out)) {
                lost++;
                continue;
            }
            lab_blob_send(ctx, "pcm", i, "audio/L16;rate=16000", (const uint8_t *)out, n * sizeof(int16_t));
            double pk, snr;
            rec_levels(out, n, &pk, &snr);
            peak_max = fmax(peak_max, pk);
            snr_min = fmin(snr_min, snr);
            snr_sum += snr;
            done++;
            cJSON *ev = lab_event_new(ctx, "rec");
            cJSON_AddStringToObject(ev, "phase", "saved");
            cJSON_AddNumberToObject(ev, "take", i);
            cJSON_AddNumberToObject(ev, "takes", takes);
            cJSON_AddStringToObject(ev, "word", word);
            cJSON_AddNumberToObject(ev, "peak_dbfs", round(pk));
            cJSON_AddNumberToObject(ev, "snr_db", round(snr));
            lab_event_send(ev);
            snprintf(msg, sizeof(msg), "take %d of %d: peak %.0f dBFS, %.0f dB over quiet", i, takes, pk, snr);
            lab_progress(ctx, i * 100 / takes, msg);
            vTaskDelay(pdMS_TO_TICKS(600));
        }
    }
    r.stop = true;
    xSemaphoreTake(r.done, portMAX_DELAY);
    vSemaphoreDelete(r.done);
    const uint32_t dropped = lab_hw_audio_rx_ovf() - ovf0;
    free(r.ring);
    free(out);
    lab_metric(ctx, talk ? "seconds_recorded" : "takes_recorded", done, talk ? "s" : "", NULL);
    lab_metric(ctx, "loudest_peak", peak_max, "dBFS", NULL);
    if (!talk && done) {
        lab_metric(ctx, "speech_over_quiet_min", snr_min, "dB", "higher");
        lab_metric(ctx, "speech_over_quiet_avg", snr_sum / done, "dB", "higher");
    }
    lab_metric(ctx, "dropped_audio_blocks", dropped, "", "lower");
    if (lost) lab_metric(ctx, "lost_to_slow_link", lost, talk ? "s" : "takes", "lower");
    lab_notef(ctx, "%s through the Watcher's mic (raw, no AGC, as the wake-word detectors hear it), %.0f s.%s",
              talk ? "Continuous talk" : "Prompted takes", (esp_timer_get_time() - t0) / 1e6,
              peak_max > -1 ? " Something clipped (peak at 0 dBFS): speak further from it." : "");
}

const lab_impl_t lab_impls_wake[] = {
    {"wake.word", t_wake_word},
    {"wake.eval", t_wake_eval},
    {"wake.models", t_wake_models},
    {"wake.custom", t_wake_custom},
    {"wake.custom_eval", t_wake_custom_eval},
    {"wake.record", t_wake_record},
    {NULL, NULL},
};
