// Home sensing (see lab_sense.h). Three tasks:
//   manager (1 per boot): every 500 ms reads VBUS and decides whether home sensing should run;
//   face: lab_face_watch() on the HX6538 (face firmware), matching against the enrolled faces;
//   wake: microWakeWord "Hey Rock" on the raw mic, 20 ms blocks.
// Start/stop go through s_mtx, so a test start (lab_sense_pause from the registry worker) waits for a start
// in progress and then for both tasks to finish, including the Himax leaving face mode.
#include "lab_sense.h"

#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_registry.h"

#if CONFIG_LAB_PLATFORM_HW
#include "lab_hw.h"
#include "lab_ui_port.h"
#include "mww.h"
#include "sensecap-watcher.h"
#include "ui.h"

static const char *TAG = "lab_sense";

#define SENSE_START_DELAY_US (3 * 1000000LL)  // on home this long before starting: browsing past it costs nothing
#define SENSE_IDLE_US (8 * 1000000LL)         // and no test for this long (a host suite runs tests back to back)
#define SENSE_WAKE_GAP_US (2 * 1000000LL)     // one "Hey Rock" per utterance
#define SENSE_FACE_THRESHOLD 0.30f            // cosine, face.id's default
#define FACE_STACK 6144  // 2.9 KB left unused (home.sense, 2026-11-21)
// Above every task that can hold core 1 for longer than the 30 ms mic ring: LVGL (4), sscma_client_process (5,
// parses each camera reply) and lab_console (6, builds host replies). None of them is pinned. At priority 3, with
// a face in view, Invoke took up to 35 ms and 16-67 mic blocks were dropped in 66 s; with nobody in view it was
// 3.8 ms and 0 (2026-12-01). It runs about 3 ms at a time, then blocks on the mic.
#define WAKE_PRIO 7
#define WAKE_STACK 6144  // 10 KB left 7.4 KB unused (home.sense, 2026-11-21)

typedef enum { OWNER_NONE, OWNER_HOME, OWNER_LOAD } owner_t;

static SemaphoreHandle_t s_mtx, s_done;
static volatile bool s_stop;
static owner_t s_owner;
static int s_tasks;  // face/wake tasks running (each gives s_done when it ends)
static bool s_face_on, s_wake_on;
static bool s_face_broken, s_wake_broken;  // failed to start once: not retried until reboot
static volatile bool s_wanted;
static int64_t s_wanted_since, s_last_busy;
static volatile bool s_usb;
static bool s_usb_known;

static struct {
    uint32_t sessions, face_frames, faces_seen, recognised, strangers, wake_detections, dropped_blocks;
    uint32_t invoke_us_max, face_stack_min, wake_stack_min, int_free_min;
    double run_s, face_s, invoke_us_sum;
    uint32_t invokes;
    int64_t t_start;
    char last_name[32];
} S = {.face_stack_min = UINT32_MAX, .wake_stack_min = UINT32_MAX, .int_free_min = UINT32_MAX};

static void note_int_free(void)
{
    const uint32_t f = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (f < S.int_free_min) S.int_free_min = f;
}

static void notify_state(void)
{
    lab_ui_port_sense(UI_SENSE_STATE, (s_face_on ? 1 : 0) | (s_wake_on ? 2 : 0), NULL);
}

// ---------------------------------------------------------------- face

typedef struct {
    int last_value;
    char last_name[32];
    int64_t last_us;
    char who[32];     // last enrolled person matched, and when: kept for SENSE_WHO_HOLD_US so frames
    int64_t who_us;   // without an embedding (2 of every 3) or a near-miss don't flip the greeting
    int unmatched;    // checked frames in a row where a face was in view and nobody enrolled matched
} face_note_t;

// "Stranger" needs this many checked frames in a row with no match (embeddings come about 4-5 times a second
// at 14 fps) and no match in the last SENSE_WHO_HOLD_US, so an enrolled face that misses once isn't greeted
// as a stranger.
#define SENSE_STRANGER_CHECKS 5
#define SENSE_WHO_HOLD_US 3000000

static void on_face(int n, const char *name, float sim, void *user)
{
    face_note_t *fn = user;
    S.face_frames++;
    if (n) S.faces_seen++;
    const int64_t now = esp_timer_get_time();
    if (name) {
        S.recognised++;
        snprintf(S.last_name, sizeof(S.last_name), "%s", name);
        snprintf(fn->who, sizeof(fn->who), "%s", name);
        fn->who_us = now;
        fn->unmatched = 0;
    } else if (!n) {
        fn->unmatched = 0;
    } else if (sim >= 0) {
        fn->unmatched++;
    }
    const bool held = fn->who[0] && now - fn->who_us < SENSE_WHO_HOLD_US;
    const char *nm = n && held ? fn->who : "";
    int value = n;
    if (n && !held && fn->unmatched >= SENSE_STRANGER_CHECKS) value |= UI_FACE_STRANGER;
    if ((value & UI_FACE_STRANGER) && !(fn->last_value & UI_FACE_STRANGER)) S.strangers++;
    // Tell the UI on any change, and every second while someone is there (it times the effect out otherwise).
    if (value != fn->last_value || strcmp(nm, fn->last_name) || (n && now - fn->last_us > 1000000)) {
        lab_ui_port_sense(UI_SENSE_FACE, value, nm[0] ? nm : NULL);
        fn->last_value = value;
        snprintf(fn->last_name, sizeof(fn->last_name), "%s", nm);
        fn->last_us = now;
    }
}

static void face_task(void *arg)
{
    (void)arg;
    face_note_t fn = {.last_value = -1};
    const int64_t t0 = esp_timer_get_time();
    const int r = lab_face_watch(&s_stop, SENSE_FACE_THRESHOLD, on_face, &fn);
    if (r < 0) {
        ESP_LOGW(TAG, "face part unavailable (%d): not retried until reboot", r);
        s_face_broken = true;
        s_face_on = false;
        notify_state();
    } else {
        S.face_s += (esp_timer_get_time() - t0) / 1e6;
    }
    if (fn.last_value > 0) lab_ui_port_sense(UI_SENSE_FACE, 0, NULL);
    const uint32_t hw = uxTaskGetStackHighWaterMark(NULL);
    if (hw < S.face_stack_min) S.face_stack_min = hw;
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------- wake word

static void wake_task(void *arg)
{
    (void)arg;
    const mww_model_t *m = mww_find("mww_hey_rock");
    mww_t *d = m && lab_hw_audio_init() ? mww_create(m) : NULL;
    int16_t *buf = heap_caps_malloc(320 * sizeof(int16_t), MALLOC_CAP_INTERNAL);  // 20 ms
    if (!d || !buf) {
        ESP_LOGW(TAG, "wake part unavailable (%s): not retried until reboot",
                 !m ? "no hey_rock model in this build" : !d ? "codec or model init failed" : "out of memory");
        s_wake_broken = true;
        s_wake_on = false;
        notify_state();
    } else {
        note_int_free();
        int64_t last_det = 0;
        const uint32_t ovf0 = lab_hw_audio_rx_ovf();
        while (!s_stop) {
            bsp_get_feed_data(false, buf, 320 * sizeof(int16_t));
            if (mww_feed(d, buf, 320, NULL)) {
                const int64_t now = esp_timer_get_time();
                if (now - last_det > SENSE_WAKE_GAP_US) {
                    S.wake_detections++;
                    lab_ui_port_sense(UI_SENSE_WAKE, 1, m->wake_word);
                }
                last_det = now;
            }
        }
        S.dropped_blocks += lab_hw_audio_rx_ovf() - ovf0;
        mww_stats_t st;
        mww_get_stats(d, &st);
        if (st.invoke_us_max > S.invoke_us_max) S.invoke_us_max = st.invoke_us_max;
        S.invoke_us_sum += st.invoke_us;
        S.invokes += st.invokes;
    }
    if (d) mww_destroy(d);
    free(buf);
    const uint32_t hw = uxTaskGetStackHighWaterMark(NULL);
    if (hw < S.wake_stack_min) S.wake_stack_min = hw;
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------- start / stop (s_mtx held)

static void stop_locked(void)
{
    if (s_owner == OWNER_NONE) return;
    s_stop = true;
    const int64_t t0 = esp_timer_get_time();
    for (; s_tasks > 0; s_tasks--) {
        if (xSemaphoreTake(s_done, pdMS_TO_TICKS(8000)) != pdTRUE) {
            ESP_LOGE(TAG, "a sensing task did not stop within 8 s");
            break;
        }
    }
    S.run_s += (esp_timer_get_time() - S.t_start) / 1e6;
    ESP_LOGI(TAG, "stopped in %lld ms", (long long)((esp_timer_get_time() - t0) / 1000));
    s_owner = OWNER_NONE;
    s_face_on = s_wake_on = false;
    s_tasks = 0;
    notify_state();
}

static bool start_locked(owner_t owner)
{
    if (s_owner != OWNER_NONE) return true;
    s_stop = false;
    s_tasks = 0;
    s_face_on = !s_face_broken &&
                xTaskCreatePinnedToCore(face_task, "lab_sense_face", FACE_STACK, NULL, 2, NULL, 0) == pdPASS;
    s_tasks += s_face_on;
    s_wake_on = !s_wake_broken &&
                xTaskCreatePinnedToCore(wake_task, "lab_sense_wake", WAKE_STACK, NULL, WAKE_PRIO, NULL, 1) == pdPASS;
    s_tasks += s_wake_on;
    if (!s_tasks) return false;
    s_owner = owner;
    S.sessions++;
    S.t_start = esp_timer_get_time();
    note_int_free();
    ESP_LOGI(TAG, "started (%s%s%s)", s_face_on ? "face" : "", s_face_on && s_wake_on ? " + " : "", s_wake_on ? "Hey Rock" : "");
    notify_state();
    return true;
}

// ---------------------------------------------------------------- manager

bool lab_usb_power(void) { return s_usb_known ? s_usb : bsp_exp_io_get_level(BSP_PWR_VBUS_IN_DET) == 0; }

static void manager_task(void *arg)
{
    (void)arg;
    bool last_read = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        const bool now_usb = bsp_exp_io_get_level(BSP_PWR_VBUS_IN_DET) == 0;  // active low
        if (now_usb == last_read) {  // two reads in a row agree
            s_usb = now_usb;
            s_usb_known = true;
        }
        last_read = now_usb;
        const int64_t now = esp_timer_get_time();
        if (lab_busy()) s_last_busy = now;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        const bool want = s_wanted && s_usb && !lab_busy() && now - s_wanted_since > SENSE_START_DELAY_US &&
                          now - s_last_busy > SENSE_IDLE_US && !(s_face_broken && s_wake_broken);
        if (want && s_owner == OWNER_NONE) {
            start_locked(OWNER_HOME);
        } else if (!want && s_owner == OWNER_HOME) {
            stop_locked();
        }
        if (s_owner != OWNER_NONE) note_int_free();
        xSemaphoreGive(s_mtx);
    }
}

void lab_sense_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    s_done = xSemaphoreCreateCounting(2, 0);
    if (!s_mtx || !s_done || xTaskCreate(manager_task, "lab_sense", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start");
    }
}

void lab_sense_set_wanted(bool on)
{
    if (on && !s_wanted) s_wanted_since = esp_timer_get_time();
    s_wanted = on;
}

void lab_sense_pause(void)
{
    if (!s_mtx) return;
    s_last_busy = esp_timer_get_time();  // the 500 ms poll misses short tests: restart only 8 s after this one
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_owner == OWNER_HOME) stop_locked();
    xSemaphoreGive(s_mtx);
}

bool lab_sense_load_start(void)
{
    if (!s_mtx) return false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_owner == OWNER_HOME) stop_locked();
    const bool ok = start_locked(OWNER_LOAD);
    xSemaphoreGive(s_mtx);
    return ok;
}

void lab_sense_load_stop(void)
{
    if (!s_mtx) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_owner == OWNER_LOAD) stop_locked();
    xSemaphoreGive(s_mtx);
}

void lab_sense_parts(bool *face, bool *wake)
{
    *face = s_face_on;
    *wake = s_wake_on;
}

void lab_sense_stats(cJSON *o)
{
    cJSON_AddNumberToObject(o, "sessions", S.sessions);
    cJSON_AddNumberToObject(o, "seconds", round(S.run_s));
    cJSON_AddNumberToObject(o, "face_frames", S.face_frames);
    cJSON_AddNumberToObject(o, "face_fps", S.face_s > 1 ? round(S.face_frames / S.face_s * 10) / 10 : 0);
    cJSON_AddNumberToObject(o, "faces_seen", S.faces_seen);
    cJSON_AddNumberToObject(o, "recognised", S.recognised);
    cJSON_AddStringToObject(o, "last_recognised", S.last_name);
    cJSON_AddNumberToObject(o, "strangers_greeted", S.strangers);
    cJSON_AddNumberToObject(o, "wake_detections", S.wake_detections);
    cJSON_AddNumberToObject(o, "dropped_mic_blocks", S.dropped_blocks);
    cJSON_AddNumberToObject(o, "invoke_ms_avg", S.invokes ? round(S.invoke_us_sum / S.invokes / 10) / 100 : 0);
    cJSON_AddNumberToObject(o, "invoke_ms_max", S.invoke_us_max / 1000.0);
    cJSON_AddNumberToObject(o, "face_stack_free_min", S.face_stack_min == UINT32_MAX ? -1 : (double)S.face_stack_min);
    cJSON_AddNumberToObject(o, "wake_stack_free_min", S.wake_stack_min == UINT32_MAX ? -1 : (double)S.wake_stack_min);
    cJSON_AddNumberToObject(o, "internal_free_min_kb", S.int_free_min == UINT32_MAX ? -1 : S.int_free_min / 1024.0);
    cJSON_AddBoolToObject(o, "face_unavailable", s_face_broken);
    cJSON_AddBoolToObject(o, "wake_unavailable", s_wake_broken);
}

#else  // QEMU: nothing to sense

void lab_sense_init(void) {}
void lab_sense_set_wanted(bool on) { (void)on; }
void lab_sense_pause(void) {}
bool lab_usb_power(void) { return false; }
bool lab_sense_load_start(void) { return false; }
void lab_sense_load_stop(void) {}
void lab_sense_parts(bool *face, bool *wake) { *face = *wake = false; }
void lab_sense_stats(cJSON *o) { cJSON_AddNumberToObject(o, "sessions", 0); }

#endif
