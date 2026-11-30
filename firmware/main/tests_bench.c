// power.bench: charge to full, then drain on battery under a fixed load (home sensing: face recognition on the
// HX6538 + "Hey Rock" on the mic, screen on at the BSP's 100% backlight, no Wi-Fi) and log the voltage until the
// floor voltage or the power cuts out. Every sample goes to the lab's NVS as it is taken, because the run ends
// with the USB link gone and usually with the power gone: "report" (any time later) turns the log into a
// voltage -> runtime-left table. home.sense: home sensing's stats since boot.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lab_registry.h"
#include "lab_sense.h"
#include "nvs.h"
#include "nvs_flash.h"

#if CONFIG_LAB_PLATFORM_HW
#include "sensecap-watcher.h"
#endif

static const char *TAG = "lab_bench";

#define BENCH_NS "batbench"
#define BENCH_MAGIC 0x42454E31u  // "BEN1"
#define CHUNK 64                 // samples per NVS blob
#define MAX_SAMPLES 8192         // 22 h at 10 s
#define FULL_HOLD_S 60           // charger's STDBY ("done") on and >= FULL_MV this long = full
#define FULL_MV 4150
// The charger's CHRG and STDBY pins (IO expander). Seeed's bsp_system_is_charging() returns true when CHRG is
// HIGH, but chargers of this kind (TP4056-style) pull CHRG low while charging. On this unit, at 4.19 V on USB,
// CHRG read high and STDBY low (2026-11-21): "charging and full" in Seeed's reading, "not charging, full" if
// CHRG is active-low. Unconfirmed, so "full" ignores CHRG (STDBY + voltage) and the log keeps both raw levels.

typedef enum { ST_NONE, ST_CHARGING, ST_WAIT_UNPLUG, ST_DRAINING, ST_ENDED } bench_state_t;
typedef enum { END_NONE, END_FLOOR, END_POWER_LOST, END_STOPPED, END_USB_BACK, END_LOG_FULL, END_RESET } bench_end_t;
static const char *const k_end_name[] = {"not ended", "floor voltage reached (powered off)", "power lost (brown-out)",
                                         "stopped", "USB plugged back in", "log full", "reset before the drain"};

enum { F_USB = 1, F_CHRG_HI = 2, F_STDBY = 4, F_DRAIN = 8 };  // F_CHRG_HI: raw CHRG pin high; F_STDBY: STDBY low

typedef struct {
    uint32_t magic, run_id;
    uint8_t state, ended_by, full_verified, on_usb_test;
    uint16_t interval_s, floor_mv;
    uint32_t n, drain_first;  // samples logged; index of the first drain sample (UINT32_MAX = none)
    uint32_t charge_s;        // charging time until full (0 = not measured)
    uint8_t face, wake, backlight, pad;
} bench_meta_t;

typedef struct {
    uint32_t t_s;   // since the run started
    uint16_t mv;    // average of 16 ADC reads
    uint8_t flags;  // F_*
    uint8_t pct;    // Seeed's formula, for comparison
} sample_t;

static bool nvs_ok(void)
{
    esp_err_t err = nvs_flash_init();  // the lab's own "nvs" partition, never nvsfactory
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase_partition("nvs");
        err = nvs_flash_init();
    }
    return err == ESP_OK;
}

static bool meta_load(bench_meta_t *m)
{
    nvs_handle_t h;
    memset(m, 0, sizeof(*m));
    if (!nvs_ok() || nvs_open(BENCH_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = sizeof(*m);
    const esp_err_t e = nvs_get_blob(h, "meta", m, &len);
    nvs_close(h);
    return e == ESP_OK && len == sizeof(*m) && m->magic == BENCH_MAGIC;
}

static bool meta_save(nvs_handle_t h, const bench_meta_t *m)
{
    return nvs_set_blob(h, "meta", m, sizeof(*m)) == ESP_OK && nvs_commit(h) == ESP_OK;
}

// Samples [0, n) from NVS into a malloc'd array (PSRAM-sized arrays are fine: 64 KB at most).
static sample_t *samples_load(uint32_t n)
{
    // Whole chunks: if the power went between a chunk write and the meta write, the last chunk holds one more
    // sample than n, and nvs_get_blob would write it past an n-sized array.
    sample_t *s = calloc(((n + CHUNK - 1) / CHUNK + 1) * CHUNK, sizeof(sample_t));
    nvs_handle_t h;
    if (!s || nvs_open(BENCH_NS, NVS_READONLY, &h) != ESP_OK) return s;
    for (uint32_t c = 0; c * CHUNK < n; c++) {
        char key[8];
        snprintf(key, sizeof(key), "c%03lu", (unsigned long)c);
        size_t len = CHUNK * sizeof(sample_t);
        nvs_get_blob(h, key, s + c * CHUNK, &len);
    }
    nvs_close(h);
    return s;
}

// Called once at boot: a run that was still going when the chip restarted is closed at its last sample.
void lab_bench_boot_check(void)
{
    bench_meta_t m;
    if (!meta_load(&m) || m.state == ST_ENDED || m.state == ST_NONE) return;
    m.ended_by = m.state == ST_DRAINING ? END_POWER_LOST : END_RESET;
    m.state = ST_ENDED;
    nvs_handle_t h;
    if (nvs_open(BENCH_NS, NVS_READWRITE, &h) == ESP_OK) {
        meta_save(h, &m);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "battery bench closed at boot: %s, %lu samples", k_end_name[m.ended_by], (unsigned long)m.n);
}

static uint8_t seeed_pct(int mv)  // Seeed's BSP formula (bsp_battery_get_percent), without its 10 reads and log
{
    int p = (-1 * mv * mv + 9016 * mv - 19189000) / 10000;
    return (uint8_t)(p > 100 ? 100 : p < 0 ? 0 : p);
}

#if CONFIG_LAB_PLATFORM_HW

static uint16_t read_mv(void)
{
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) sum += bsp_battery_get_voltage();  // not bsp_battery_get_percent: it logs per call
    return (uint16_t)(sum / 16);
}

static void fmt_dur(char *out, size_t n, uint32_t s)
{
    snprintf(out, n, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
}

static void bench_run(lab_ctx_t *ctx)
{
    const char *start = lab_arg_str(ctx, "start", "when_full");
    bench_meta_t m = {.magic = BENCH_MAGIC, .run_id = esp_random(), .drain_first = UINT32_MAX, .backlight = 100};
    m.interval_s = (uint16_t)lab_arg_int(ctx, "interval_s");
    m.floor_mv = (uint16_t)lab_arg_int(ctx, "floor_mv");
    m.on_usb_test = !strcmp(start, "now_on_usb");
    m.state = m.on_usb_test ? ST_DRAINING : !strcmp(start, "now") ? ST_WAIT_UNPLUG : ST_CHARGING;
    nvs_handle_t h;
    if (!nvs_ok() || nvs_open(BENCH_NS, NVS_READWRITE, &h) != ESP_OK) {
        lab_fail(ctx, "lab NVS not available");
        return;
    }
    nvs_erase_all(h);  // the previous run's log
    if (!meta_save(h, &m)) {
        nvs_close(h);
        lab_fail(ctx, "could not write to the lab NVS");
        return;
    }
    sample_t *chunk = calloc(CHUNK, sizeof(sample_t));
    if (!chunk) {
        nvs_close(h);
        lab_fail(ctx, "out of memory");
        return;
    }
    const int64_t t0 = esp_timer_get_time();
    int64_t full_since = 0, drain_t0 = 0;
    int below_floor = 0;
    bool load = false;
    if (m.state == ST_DRAINING) {
        load = lab_sense_load_start();
        bool f, w;
        lab_sense_parts(&f, &w);
        m.face = f, m.wake = w;
        drain_t0 = t0;
    }
    while (m.state != ST_ENDED) {
        // Wait out the interval, checking for a stop every 100 ms.
        const int64_t due = t0 + (int64_t)m.n * m.interval_s * 1000000LL;
        while (!lab_stopping(ctx) && esp_timer_get_time() < due) vTaskDelay(pdMS_TO_TICKS(100));
        if (lab_stopping(ctx)) {
            m.state = ST_ENDED;
            m.ended_by = END_STOPPED;
            break;
        }
        const int64_t now = esp_timer_get_time();
        const bool usb = lab_usb_power();
        const bool chrg_hi = bsp_exp_io_get_level(BSP_PWR_CHRG_DET) != 0, stdby = bsp_system_is_standby();
        const uint16_t mv = read_mv();
        // State changes first, so the sample is tagged with the phase it belongs to.
        if (m.state == ST_CHARGING) {
            if (usb && stdby && mv >= FULL_MV) {
                if (!full_since) full_since = now;
                if (now - full_since >= FULL_HOLD_S * 1000000LL) {
                    m.state = ST_WAIT_UNPLUG;
                    m.full_verified = 1;
                    m.charge_s = (uint32_t)((now - t0) / 1000000);
                    meta_save(h, &m);
                }
            } else {
                full_since = 0;
            }
        } else if (m.state == ST_WAIT_UNPLUG && !usb) {
            m.state = ST_DRAINING;
            load = lab_sense_load_start();
            bool f, w;
            lab_sense_parts(&f, &w);
            m.face = f, m.wake = w;
            drain_t0 = now;
        } else if (m.state == ST_DRAINING && usb && !m.on_usb_test) {
            m.state = ST_ENDED;
            m.ended_by = END_USB_BACK;
        }
        sample_t smp = {.t_s = (uint32_t)((now - t0) / 1000000), .mv = mv,
                        .flags = (usb ? F_USB : 0) | (chrg_hi ? F_CHRG_HI : 0) | (stdby ? F_STDBY : 0) |
                                 (m.state == ST_DRAINING ? F_DRAIN : 0),
                        .pct = seeed_pct(mv)};
        if (m.state == ST_DRAINING && m.drain_first == UINT32_MAX) m.drain_first = m.n;
        chunk[m.n % CHUNK] = smp;
        char key[8];
        snprintf(key, sizeof(key), "c%03lu", (unsigned long)(m.n / CHUNK));
        m.n++;
        // Only the filled part of the chunk: report reads n samples.
        const bool saved = nvs_set_blob(h, key, chunk, ((m.n - 1) % CHUNK + 1) * sizeof(sample_t)) == ESP_OK;
        if (!saved || !meta_save(h, &m)) ESP_LOGE(TAG, "sample %lu not saved", (unsigned long)m.n);
        if (m.n % CHUNK == 0) memset(chunk, 0, CHUNK * sizeof(sample_t));
        if (m.n >= MAX_SAMPLES && m.state != ST_ENDED) {
            m.state = ST_ENDED;
            m.ended_by = END_LOG_FULL;
        }

        char msg[96], dur[16];
        if (m.state == ST_CHARGING) {
            fmt_dur(dur, sizeof(dur), smp.t_s);
            if (usb) {
                snprintf(msg, sizeof(msg), "Charging %s: %.2f V, STDBY %s, CHRG pin %s", dur, mv / 1000.0,
                         stdby ? "on (done)" : "off", chrg_hi ? "high" : "low");
            } else {
                snprintf(msg, sizeof(msg), "Plug in USB to charge: %.2f V", mv / 1000.0);
            }
            lab_progress(ctx, smp.pct, msg);
        } else if (m.state == ST_WAIT_UNPLUG) {
            snprintf(msg, sizeof(msg), "%s Unplug USB to start the drain. %.2f V",
                     m.full_verified ? "Full." : "Not checked full.", mv / 1000.0);
            lab_progress(ctx, 100, msg);
        } else if (m.state == ST_DRAINING) {
            fmt_dur(dur, sizeof(dur), (uint32_t)((now - drain_t0) / 1000000));
            snprintf(msg, sizeof(msg), "Draining %s: %.2f V (%lu samples)", dur, mv / 1000.0, (unsigned long)m.n);
            lab_progress(ctx, smp.pct, msg);
            below_floor = m.floor_mv && mv < m.floor_mv ? below_floor + 1 : 0;
            if (below_floor >= 3) {  // three in a row, so one dip under a load spike doesn't end it
                m.state = ST_ENDED;
                m.ended_by = END_FLOOR;
            }
        }
    }
    if (load) lab_sense_load_stop();
    meta_save(h, &m);
    nvs_close(h);
    free(chunk);
    ESP_LOGI(TAG, "bench ended: %s, %lu samples", k_end_name[m.ended_by], (unsigned long)m.n);
    if (m.ended_by == END_FLOOR && !lab_usb_power()) {
        ESP_LOGW(TAG, "floor voltage reached on battery: powering off");
        vTaskDelay(pdMS_TO_TICKS(300));
        bsp_system_shutdown();
    }
}

#endif  // CONFIG_LAB_PLATFORM_HW

// Linear interpolation of the (smoothed) drain voltage at time t.
static double mv_at(const double *t, const double *v, int n, double at)
{
    if (at <= t[0]) return v[0];
    for (int i = 1; i < n; i++) {
        if (at <= t[i]) return v[i - 1] + (v[i] - v[i - 1]) * (at - t[i - 1]) / (t[i] - t[i - 1] > 0 ? t[i] - t[i - 1] : 1);
    }
    return v[n - 1];
}

static int cmp_u16(const void *a, const void *b) { return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b; }

static void bench_report(lab_ctx_t *ctx)
{
    bench_meta_t m;
    if (!meta_load(&m) || !m.n) {
        lab_skip(ctx, "No battery bench recorded yet: run power.bench with action 'run' first (turn the knob to 'run').");
        return;
    }
    sample_t *s = samples_load(m.n);
    if (!s) {
        lab_fail(ctx, "out of memory");
        return;
    }
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "state", m.state == ST_ENDED ? "ended" : "in progress or interrupted");
    cJSON_AddStringToObject(info, "ended_by", k_end_name[m.ended_by < 7 ? m.ended_by : 0]);
    cJSON_AddBoolToObject(info, "full_verified", m.full_verified);
    cJSON_AddBoolToObject(info, "drain_on_usb_test", m.on_usb_test);
    cJSON_AddNumberToObject(info, "interval_s", m.interval_s);
    cJSON_AddNumberToObject(info, "floor_mv", m.floor_mv);
    cJSON_AddStringToObject(info, "load", m.face && m.wake ? "face recognition + Hey Rock + screen" :
                                          m.face ? "face recognition + screen" : m.wake ? "Hey Rock + screen" : "screen only");
    cJSON_AddNumberToObject(info, "backlight_pct", m.backlight);
    lab_set_data(ctx, "bench", info);
    lab_metric(ctx, "samples", m.n, "", NULL);
    if (m.charge_s) lab_metric(ctx, "charge_time", m.charge_s / 60.0, "min", NULL);

    // Every sample, thinned to at most 400 points: [t_s, mV, flags].
    cJSON *arr = cJSON_CreateArray();
    const uint32_t step = m.n > 400 ? (m.n + 399) / 400 : 1;
    for (uint32_t i = 0; i < m.n; i += step) {
        cJSON *p = cJSON_CreateArray();
        cJSON_AddItemToArray(p, cJSON_CreateNumber(s[i].t_s));
        cJSON_AddItemToArray(p, cJSON_CreateNumber(s[i].mv));
        cJSON_AddItemToArray(p, cJSON_CreateNumber(s[i].flags));
        cJSON_AddItemToArray(arr, p);
    }
    lab_set_data(ctx, "samples", arr);

    // Drain samples only: charging voltage isn't comparable.
    int nd = 0;
    for (uint32_t i = 0; i < m.n; i++) nd += !!(s[i].flags & F_DRAIN);
    if (nd < 10) {
        lab_notef(ctx, "%d drain samples: not enough for a curve. Ended: %s.", nd, k_end_name[m.ended_by < 7 ? m.ended_by : 0]);
        free(s);
        return;
    }
    double *t = malloc(nd * sizeof(double)), *v = malloc(nd * sizeof(double));
    if (!t || !v) {
        free(t), free(v), free(s);
        lab_fail(ctx, "out of memory");
        return;
    }
    // Median of 5 around each sample: ADC noise and load spikes (Himax, mic) out, the trend kept.
    sample_t *d = s;
    int k = 0;
    for (uint32_t i = 0; i < m.n; i++) if (s[i].flags & F_DRAIN) d[k++] = s[i];  // compacts in place (k <= i)
    for (int i = 0; i < nd; i++) {
        uint16_t w[5];
        int c = 0;
        for (int j = i - 2; j <= i + 2; j++) if (j >= 0 && j < nd) w[c++] = d[j].mv;
        qsort(w, c, sizeof(uint16_t), cmp_u16);
        t[i] = d[i].t_s - d[0].t_s;
        v[i] = w[c / 2];
    }
    const double T = t[nd - 1];
    cJSON *curve = cJSON_CreateArray();
    uint16_t table[21];
    for (int p = 100, j = 0; p >= 0; p -= 5, j++) {
        const double mv = mv_at(t, v, nd, (1.0 - p / 100.0) * T);
        table[j] = (uint16_t)lround(mv);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "runtime_left_pct", p);
        cJSON_AddNumberToObject(o, "mv", table[j]);
        cJSON_AddNumberToObject(o, "seeed_pct", seeed_pct(table[j]));
        cJSON_AddItemToArray(curve, o);
    }
    lab_set_data(ctx, "curve", curve);
    lab_metric(ctx, "drain_time", T / 60.0, "min", NULL);
    lab_metric(ctx, "mv_start", v[0], "mV", NULL);
    lab_metric(ctx, "mv_at_50pct", table[10], "mV", NULL);
    lab_metric(ctx, "mv_at_20pct", table[16], "mV", NULL);
    lab_metric(ctx, "mv_at_10pct", table[18], "mV", NULL);
    lab_metric(ctx, "mv_end", v[nd - 1], "mV", NULL);
    // Kept for later use by the battery gauge; nothing reads it yet.
    nvs_handle_t h;
    if ((m.ended_by == END_FLOOR || m.ended_by == END_POWER_LOST) && !m.on_usb_test) {
        if (nvs_open(BENCH_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_blob(h, "curve", table, sizeof(table));
            nvs_commit(h);
            nvs_close(h);
        }
    }
    lab_notef(ctx, "%s%s'Percent' here is runtime left at this load (%s, backlight %d%%), from %d drain samples over "
              "%.0f min. Ended: %s. Full charge %s.",
              m.on_usb_test ? "TEST RUN ON USB: the numbers mean nothing. " : "",
              m.ended_by == END_STOPPED || m.ended_by == END_USB_BACK ? "The drain was cut short, so 0% is not empty. " : "",
              cJSON_GetObjectItem(info, "load")->valuestring, m.backlight, nd, T / 60.0,
              k_end_name[m.ended_by < 7 ? m.ended_by : 0], m.full_verified ? "verified by the charger" : "NOT verified");
    free(t), free(v), free(s);
}

static void t_power_bench(lab_ctx_t *ctx)
{
    const char *action = lab_arg_str(ctx, "action", "report");  // live tests start on open: never erase by default
    if (!strcmp(action, "report")) {
        bench_report(ctx);
        return;
    }
#if CONFIG_LAB_PLATFORM_HW
    bench_run(ctx);
    if (!lab_stopping(ctx)) bench_report(ctx);  // what it has (the usual end is the power going, with no report)
    else lab_notef(ctx, "Stopped. Run with action 'report' for the log so far.");
#else
    lab_skip(ctx, "Needs the Watcher's battery.");
#endif
}

static void t_home_sense(lab_ctx_t *ctx)
{
    cJSON *o = cJSON_CreateObject();
    lab_sense_stats(o);
    const char *nums[] = {"sessions", "seconds", "face_fps", "faces_seen", "recognised", "wake_detections",
                          "dropped_mic_blocks", "invoke_ms_avg", "invoke_ms_max", "face_stack_free_min",
                          "wake_stack_free_min", "internal_free_min_kb"};
    for (size_t i = 0; i < sizeof(nums) / sizeof(nums[0]); i++) {
        const cJSON *v = cJSON_GetObjectItem(o, nums[i]);
        if (cJSON_IsNumber(v)) lab_metric(ctx, nums[i], v->valuedouble, "", NULL);
    }
    const cJSON *fu = cJSON_GetObjectItem(o, "face_unavailable"), *wu = cJSON_GetObjectItem(o, "wake_unavailable");
    lab_notef(ctx, "Home sensing since boot (paused for this check). Face part %s, wake part %s.",
              cJSON_IsTrue(fu) ? "UNAVAILABLE" : "ok", cJSON_IsTrue(wu) ? "UNAVAILABLE" : "ok");
    lab_set_data(ctx, "sense", o);
}

const lab_impl_t lab_impls_bench[] = {
    {"power.bench", t_power_bench},
    {"home.sense", t_home_sense},
    {NULL, NULL},
};
