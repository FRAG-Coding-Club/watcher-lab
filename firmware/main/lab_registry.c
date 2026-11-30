#include "lab_registry.h"
#include "lab_sense.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_proto.h"
#include "mbedtls/base64.h"
#include "sdkconfig.h"

static const char *TAG = "lab";

extern const char catalog_json_start[] asm("_binary_catalog_json_start");

struct lab_ctx {
    char id[32];
    int req_id;               // host request id, or -1 for local runs
    cJSON *args;              // owned
    const cJSON *desc;        // borrowed from catalog
    lab_test_fn fn;
    volatile bool stop;
    cJSON *metrics;           // owned until result is sent
    cJSON *data;              // owned until result is sent
    char status[12];
    char notes[384];
    char error[160];
    int64_t t_start;
};

static cJSON *s_catalog;
static cJSON *s_tests;
static lab_ctx_t *volatile s_running;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_dispatch_lock;
static void (*s_result_cb)(const char *, const char *, const char *);

// Host-uploaded clip (see "upload" op). Capped at 15 s of 16 kHz PCM16.
#define CLIP_MAX_BYTES (15 * 16000 * 2)
static uint8_t *s_clip;
static size_t s_clip_len;
static bool s_clip_complete;

const int16_t *lab_clip(size_t *num_samples)
{
    if (!s_clip || !s_clip_complete) {
        *num_samples = 0;
        return NULL;
    }
    *num_samples = s_clip_len / 2;
    return (const int16_t *)s_clip;
}

// {"op":"upload","seq":i,"n":N,"b64":"..."}: seq 0 starts a new clip; the last chunk completes it.
static const char *handle_upload(const cJSON *msg, cJSON *data)
{
    const cJSON *seq = cJSON_GetObjectItem(msg, "seq"), *n = cJSON_GetObjectItem(msg, "n");
    const cJSON *b64 = cJSON_GetObjectItem(msg, "b64");
    if (!cJSON_IsNumber(seq) || !cJSON_IsNumber(n) || !cJSON_IsString(b64)) return "need seq, n, b64";
    if (s_running) return "busy";
    if (!s_clip) {
        uint32_t caps = esp_psram_is_initialized() ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL;
        s_clip = heap_caps_malloc(CLIP_MAX_BYTES, caps);
        if (!s_clip) return "out of memory for clip buffer";
    }
    static int expected_seq;
    static size_t last_chunk_len;
    if (seq->valueint == 0) {
        s_clip_len = 0;
        s_clip_complete = false;
        expected_seq = 0;
    } else if (seq->valueint == expected_seq - 1) {
        // Host is resending the previous chunk because our ack was lost: undo and re-apply it.
        s_clip_len -= last_chunk_len;
        expected_seq--;
    } else if (seq->valueint != expected_seq) {
        return "out-of-order chunk (restart from seq 0)";
    }
    size_t out = 0, in_len = strlen(b64->valuestring);
    if (s_clip_len + in_len * 3 / 4 > CLIP_MAX_BYTES) return "clip too long (max 15 s)";
    if (mbedtls_base64_decode(s_clip + s_clip_len, CLIP_MAX_BYTES - s_clip_len, &out,
                              (const unsigned char *)b64->valuestring, in_len) != 0) {
        return "bad base64";
    }
    s_clip_len += out;
    last_chunk_len = out;
    expected_seq = seq->valueint + 1;
    s_clip_complete = seq->valueint == n->valueint - 1;
    cJSON_AddNumberToObject(data, "bytes", (double)s_clip_len);
    cJSON_AddBoolToObject(data, "complete", s_clip_complete);
    return NULL;
}

// ---------------------------------------------------------------- platform

const char *lab_platform(void)
{
#if CONFIG_LAB_PLATFORM_QEMU
    return "qemu";
#else
    return "hw";
#endif
}

bool lab_has_feature(const char *f)
{
    if (strcmp(f, "psram") == 0) {
        return esp_psram_is_initialized();
    }
#if CONFIG_LAB_PLATFORM_QEMU
    return false;  // QEMU emulates the SoC only: no LCD, codec, radios, Himax, ...
#else
    return true;   // individual tests report "skip" for runtime-absent parts (e.g. no SD card)
#endif
}

static lab_test_fn find_impl(const char *id)
{
    const lab_impl_t *tables[] = {lab_impls_core, lab_impls_hw, lab_impls_radio, lab_impls_wake, lab_impls_ui, lab_impls_toy, lab_impls_doom, lab_impls_himax_toy, lab_impls_bench};
    for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]); t++) {
        for (const lab_impl_t *i = tables[t]; i->id; i++) {
            if (strcmp(i->id, id) == 0) {
                return i->fn;
            }
        }
    }
    return NULL;
}

static const cJSON *find_desc(const char *id)
{
    const cJSON *t;
    cJSON_ArrayForEach(t, s_tests) {
        const cJSON *tid = cJSON_GetObjectItem(t, "id");
        if (cJSON_IsString(tid) && strcmp(tid->valuestring, id) == 0) {
            return t;
        }
    }
    return NULL;
}

bool lab_test_available(const cJSON *desc, const char **why)
{
    static char reason[96];
    if (cJSON_IsTrue(cJSON_GetObjectItem(desc, "planned"))) {
        *why = "planned, not implemented yet";
        return false;
    }
    const char *id = cJSON_GetObjectItem(desc, "id")->valuestring;
    if (!find_impl(id)) {
        *why = "no implementation in this firmware";
        return false;
    }
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(desc, "needs")) {
        if (cJSON_IsString(f) && !lab_has_feature(f->valuestring)) {
            snprintf(reason, sizeof(reason), "needs %s (not present on %s)", f->valuestring, lab_platform());
            *why = reason;
            return false;
        }
    }
    *why = NULL;
    return true;
}

cJSON *lab_catalog_tests(void) { return s_tests; }
bool lab_busy(void) { return s_running != NULL; }
const char *lab_current_test(void) { return s_running ? s_running->id : NULL; }
void lab_set_result_listener(void (*cb)(const char *, const char *, const char *)) { s_result_cb = cb; }

void lab_registry_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_dispatch_lock = xSemaphoreCreateMutex();
    s_catalog = cJSON_Parse(catalog_json_start);
    if (!s_catalog) {
        ESP_LOGE(TAG, "catalog.json failed to parse");
        abort();
    }
    s_tests = cJSON_GetObjectItem(s_catalog, "tests");
    // Warn about implementations that the catalog doesn't know about.
    const lab_impl_t *tables[] = {lab_impls_core, lab_impls_hw, lab_impls_radio, lab_impls_wake, lab_impls_ui, lab_impls_toy, lab_impls_doom, lab_impls_himax_toy, lab_impls_bench};
    for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]); t++) {
        for (const lab_impl_t *i = tables[t]; i->id; i++) {
            if (!find_desc(i->id)) {
                ESP_LOGW(TAG, "test '%s' is implemented but missing from catalog.json", i->id);
            }
        }
    }
    ESP_LOGI(TAG, "catalog loaded: %d tests, platform=%s", cJSON_GetArraySize(s_tests), lab_platform());
}

// ---------------------------------------------------------------- responses

static void send_res(int id, bool ok, cJSON *data, const char *err)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "id", id);
    cJSON_AddStringToObject(r, "t", "res");
    cJSON_AddBoolToObject(r, "ok", ok);
    if (data) {
        cJSON_AddItemToObject(r, "data", data);
    }
    if (err) {
        cJSON_AddStringToObject(r, "err", err);
    }
    lab_proto_send(r);
    cJSON_Delete(r);
}

static cJSON *hello_data(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "proto", 1);
    cJSON_AddStringToObject(d, "fw", esp_app_get_description()->version);
    cJSON_AddStringToObject(d, "platform", lab_platform());
    cJSON_AddStringToObject(d, "chip", CONFIG_IDF_TARGET);
    cJSON_AddNumberToObject(d, "cores", chip.cores);
    cJSON_AddNumberToObject(d, "cpu_mhz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    cJSON_AddNumberToObject(d, "flash_mb", flash / (1024 * 1024));
    cJSON_AddNumberToObject(d, "psram_mb", esp_psram_is_initialized() ? esp_psram_get_size() / (1024 * 1024) : 0);
    cJSON_AddStringToObject(d, "idf", esp_get_idf_version());
    cJSON_AddNumberToObject(d, "uptime_ms", esp_timer_get_time() / 1000);
    cJSON_AddNumberToObject(d, "baud", lab_proto_get_baud());
    if (s_running) {
        cJSON_AddStringToObject(d, "running", s_running->id);
    }
    return d;
}

static cJSON *list_data(void)
{
    cJSON *d = cJSON_CreateObject();
    cJSON *arr = cJSON_AddArrayToObject(d, "tests");
    const cJSON *t;
    cJSON_ArrayForEach(t, s_tests) {
        cJSON *c = cJSON_Duplicate(t, true);
        const char *why = NULL;
        bool ok = lab_test_available(t, &why);
        cJSON_AddBoolToObject(c, "available", ok);
        if (why) {
            cJSON_AddStringToObject(c, "why_unavailable", why);
        } else {
            cJSON_AddNullToObject(c, "why_unavailable");
        }
        cJSON_AddItemToArray(arr, c);
    }
    return d;
}

// ---------------------------------------------------------------- running tests

static void send_result(lab_ctx_t *ctx)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "t", "result");
    cJSON_AddStringToObject(r, "test", ctx->id);
    cJSON_AddStringToObject(r, "status", ctx->status);
    cJSON_AddStringToObject(r, "platform", lab_platform());
    cJSON_AddNumberToObject(r, "duration_ms", (double)((esp_timer_get_time() - ctx->t_start) / 1000));
    cJSON_AddItemToObject(r, "metrics", ctx->metrics);
    ctx->metrics = NULL;
    if (ctx->data) {
        cJSON_AddItemToObject(r, "data", ctx->data);
        ctx->data = NULL;
    }
    cJSON_AddStringToObject(r, "notes", ctx->notes);
    if (ctx->error[0]) {
        cJSON_AddStringToObject(r, "error", ctx->error);
    } else {
        cJSON_AddNullToObject(r, "error");
    }
    lab_proto_send(r);
    cJSON_Delete(r);
}

#define LAB_WORKER_STACK 16384
static uint32_t s_worker_peak;      // most stack any test has used (bytes), for sizing LAB_WORKER_STACK
static char s_worker_peak_test[32];

uint32_t lab_worker_stack_peak(const char **test)
{
    if (test) *test = s_worker_peak_test;
    return s_worker_peak;
}

static void worker(void *arg)
{
    lab_ctx_t *ctx = arg;
    ESP_LOGI(TAG, "run %s", ctx->id);
    lab_sense_pause();  // home sensing off (Himax out of face mode, mic and model released) before any test
    ctx->t_start = esp_timer_get_time();
    ctx->fn(ctx);
    uint32_t used = LAB_WORKER_STACK - uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGI(TAG, "%s used %lu of %d B stack", ctx->id, (unsigned long)used, LAB_WORKER_STACK);
    if (used > s_worker_peak) {
        s_worker_peak = used;
        snprintf(s_worker_peak_test, sizeof(s_worker_peak_test), "%s", ctx->id);
    }
    if (ctx->stop && strcmp(ctx->status, "pass") == 0) {
        strcpy(ctx->status, "stopped");
    }
    if (s_result_cb) {
        s_result_cb(ctx->id, ctx->status, ctx->error[0] ? ctx->error : ctx->notes);
    }
    // Mark idle *before* the result goes out: a host may send the next "run" the moment it
    // sees the result. ctx is private to this task from here on.
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_running = NULL;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "done %s: %s", ctx->id, ctx->status);
    send_result(ctx);
    cJSON_Delete(ctx->args);
    cJSON_Delete(ctx->metrics);
    cJSON_Delete(ctx->data);
    free(ctx);
    vTaskDelete(NULL);
}

// Returns NULL on success, otherwise an error string.
static const char *start_test(const char *test_id, const cJSON *args, int req_id)
{
    const cJSON *desc = find_desc(test_id);
    if (!desc) {
        return "unknown test";
    }
    const char *why = NULL;
    lab_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return "out of memory";
    }
    strlcpy(ctx->id, test_id, sizeof(ctx->id));
    ctx->req_id = req_id;
    ctx->desc = desc;
    ctx->args = args ? cJSON_Duplicate(args, true) : cJSON_CreateObject();
    ctx->metrics = cJSON_CreateArray();
    strcpy(ctx->status, "pass");

    if (!lab_test_available(desc, &why)) {
        // Report the skip as a normal result so batch runs get a full record.
        strcpy(ctx->status, "skip");
        strlcpy(ctx->notes, why, sizeof(ctx->notes));
        ctx->t_start = esp_timer_get_time();
        send_result(ctx);
        cJSON_Delete(ctx->args);
        cJSON_Delete(ctx->metrics);
        free(ctx);
        return NULL;
    }
    ctx->fn = find_impl(test_id);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_running) {
        xSemaphoreGive(s_lock);
        cJSON_Delete(ctx->args);
        cJSON_Delete(ctx->metrics);
        free(ctx);
        return "busy";
    }
    s_running = ctx;
    xSemaphoreGive(s_lock);
    // 16 KB stack in internal RAM; tests allocate big buffers on the heap.
    if (xTaskCreate(worker, "lab_test", LAB_WORKER_STACK, ctx, 5, NULL) != pdPASS) {
        s_running = NULL;
        cJSON_Delete(ctx->args);
        cJSON_Delete(ctx->metrics);
        free(ctx);
        return "could not start task";
    }
    return NULL;
}

bool lab_run_local(const char *test_id)
{
    return start_test(test_id, NULL, -1) == NULL;
}

static void handle_line_locked(const char *line);

// Called by the console task (host) and the on-device UI (LVGL task); one at a time.
void lab_handle_line(const char *line)
{
    xSemaphoreTake(s_dispatch_lock, portMAX_DELAY);
    handle_line_locked(line);
    xSemaphoreGive(s_dispatch_lock);
}

static void handle_line_locked(const char *line)
{
    cJSON *msg = cJSON_Parse(line);
    if (!msg) {
        return;
    }
    const cJSON *idj = cJSON_GetObjectItem(msg, "id");
    const cJSON *opj = cJSON_GetObjectItem(msg, "op");
    int id = cJSON_IsNumber(idj) ? idj->valueint : 0;
    const char *op = cJSON_IsString(opj) ? opj->valuestring : "";

    if (strcmp(op, "hello") == 0) {
        send_res(id, true, hello_data(), NULL);
    } else if (strcmp(op, "list") == 0) {
        send_res(id, true, list_data(), NULL);
    } else if (strcmp(op, "run") == 0) {
        const cJSON *tj = cJSON_GetObjectItem(msg, "test");
        if (!cJSON_IsString(tj)) {
            send_res(id, false, NULL, "missing test");
        } else {
            // Acknowledge first so the response always precedes events and the result.
            const cJSON *desc = find_desc(tj->valuestring);
            if (!desc) {
                send_res(id, false, NULL, "unknown test");
            } else if (s_running) {
                send_res(id, false, NULL, "busy");
            } else {
                cJSON *d = cJSON_CreateObject();
                cJSON_AddStringToObject(d, "test", tj->valuestring);
                send_res(id, true, d, NULL);
                const char *err = start_test(tj->valuestring, cJSON_GetObjectItem(msg, "args"), id);
                if (err) {
                    // Already acknowledged: close the run with an error result so the host isn't left waiting.
                    ESP_LOGW(TAG, "start %s failed after ack: %s", tj->valuestring, err);
                    cJSON *r = cJSON_CreateObject();
                    cJSON_AddStringToObject(r, "t", "result");
                    cJSON_AddStringToObject(r, "test", tj->valuestring);
                    cJSON_AddStringToObject(r, "status", "error");
                    cJSON_AddStringToObject(r, "platform", lab_platform());
                    cJSON_AddNumberToObject(r, "duration_ms", 0);
                    cJSON_AddItemToObject(r, "metrics", cJSON_CreateArray());
                    cJSON_AddStringToObject(r, "notes", "");
                    cJSON_AddStringToObject(r, "error", err);
                    lab_proto_send(r);
                    cJSON_Delete(r);
                }
            }
        }
    } else if (strcmp(op, "stop") == 0) {
        bool had = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_running) {
            s_running->stop = true;
            had = true;
        }
        xSemaphoreGive(s_lock);
        cJSON *d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "stopping", had);
        send_res(id, true, d, NULL);
    } else if (strcmp(op, "upload") == 0) {
        cJSON *d = cJSON_CreateObject();
        const char *err = handle_upload(msg, d);
        if (err) {
            cJSON_Delete(d);
            send_res(id, false, NULL, err);
        } else {
            send_res(id, true, d, NULL);
        }
    } else if (strcmp(op, "baud") == 0) {
        const cJSON *rj = cJSON_GetObjectItem(msg, "rate");
        int rate = cJSON_IsNumber(rj) ? rj->valueint : 0;
        if (rate != 115200 && rate != 230400 && rate != 460800 && rate != 921600 && rate != 2000000) {
            send_res(id, false, NULL, "unsupported rate");
        } else {
            cJSON *d = cJSON_CreateObject();
            cJSON_AddNumberToObject(d, "rate", rate);
            send_res(id, true, d, NULL);
            lab_proto_set_baud(rate);
        }
    } else {
        send_res(id, false, NULL, "unknown op");
    }
    cJSON_Delete(msg);
}

// ---------------------------------------------------------------- helpers for tests

const char *lab_test_id(lab_ctx_t *ctx) { return ctx->id; }
bool lab_stopping(lab_ctx_t *ctx) { return ctx->stop; }
bool lab_is_remote(lab_ctx_t *ctx) { return ctx->req_id >= 0 && ctx->req_id < 1000000; }

int lab_arg_int(lab_ctx_t *ctx, const char *name)
{
    const cJSON *v = cJSON_GetObjectItem(ctx->args, name);
    const cJSON *spec = cJSON_GetObjectItem(cJSON_GetObjectItem(ctx->desc, "args"), name);
    int val = 0;
    if (cJSON_IsNumber(v)) {
        val = v->valueint;
    } else if (spec && cJSON_IsNumber(cJSON_GetObjectItem(spec, "default"))) {
        val = cJSON_GetObjectItem(spec, "default")->valueint;
    }
    if (spec) {
        const cJSON *mn = cJSON_GetObjectItem(spec, "min");
        const cJSON *mx = cJSON_GetObjectItem(spec, "max");
        if (cJSON_IsNumber(mn) && val < mn->valueint) val = mn->valueint;
        if (cJSON_IsNumber(mx) && val > mx->valueint) val = mx->valueint;
    }
    return val;
}

const char *lab_arg_str(lab_ctx_t *ctx, const char *name, const char *def)
{
    const cJSON *v = cJSON_GetObjectItem(ctx->args, name);
    const cJSON *spec = cJSON_GetObjectItem(cJSON_GetObjectItem(ctx->desc, "args"), name);
    const cJSON *dflt = spec ? cJSON_GetObjectItem(spec, "default") : NULL;
    const cJSON *choices = spec ? cJSON_GetObjectItem(spec, "choices") : NULL;
    if (cJSON_IsString(v)) {
        if (!cJSON_IsArray(choices)) return v->valuestring;
        const cJSON *c;
        cJSON_ArrayForEach(c, choices) {
            if (cJSON_IsString(c) && strcmp(c->valuestring, v->valuestring) == 0) return v->valuestring;
        }
        ESP_LOGW(TAG, "arg %s=%s not in choices; using default", name, v->valuestring);
    }
    return cJSON_IsString(dflt) ? dflt->valuestring : def;
}

void lab_metric(lab_ctx_t *ctx, const char *name, double value, const char *unit, const char *better)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "name", name);
    cJSON_AddNumberToObject(m, "value", value);
    cJSON_AddStringToObject(m, "unit", unit ? unit : "");
    if (better) {
        cJSON_AddStringToObject(m, "better", better);
    }
    cJSON_AddItemToArray(ctx->metrics, m);
}

static void append_note(lab_ctx_t *ctx, const char *fmt, va_list ap)
{
    size_t n = strlen(ctx->notes);
    if (n && n + 2 < sizeof(ctx->notes)) {
        strcat(ctx->notes, " ");
        n++;
    }
    vsnprintf(ctx->notes + n, sizeof(ctx->notes) - n, fmt, ap);
}

void lab_notef(lab_ctx_t *ctx, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    append_note(ctx, fmt, ap);
    va_end(ap);
}

void lab_fail(lab_ctx_t *ctx, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ctx->error, sizeof(ctx->error), fmt, ap);
    va_end(ap);
    strcpy(ctx->status, "fail");
}

void lab_skip(lab_ctx_t *ctx, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    append_note(ctx, fmt, ap);
    va_end(ap);
    strcpy(ctx->status, "skip");
}

void lab_set_data(lab_ctx_t *ctx, const char *key, cJSON *value)
{
    if (!ctx->data) {
        ctx->data = cJSON_CreateObject();
    }
    cJSON_DeleteItemFromObject(ctx->data, key);
    cJSON_AddItemToObject(ctx->data, key, value);
}

cJSON *lab_event_new(lab_ctx_t *ctx, const char *kind)
{
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "t", "evt");
    cJSON_AddStringToObject(e, "kind", kind);
    cJSON_AddStringToObject(e, "test", ctx->id);
    return e;
}

void lab_event_send(cJSON *evt)
{
    lab_proto_send(evt);
    cJSON_Delete(evt);
}

void lab_progress(lab_ctx_t *ctx, int pct, const char *msg)
{
    cJSON *e = lab_event_new(ctx, "progress");
    cJSON_AddNumberToObject(e, "pct", pct);
    cJSON_AddStringToObject(e, "msg", msg ? msg : "");
    lab_event_send(e);
}

#define BLOB_CHUNK_B64 4096  // 3 KB decoded per line

void lab_blob_send_b64(lab_ctx_t *ctx, const char *stream, int frame, const char *mime, const char *b64, size_t b64_len)
{
    int n = (int)((b64_len + BLOB_CHUNK_B64 - 1) / BLOB_CHUNK_B64);
    char *chunk = malloc(BLOB_CHUNK_B64 + 1);
    if (!chunk) {
        return;
    }
    for (int seq = 0; seq < n; seq++) {
        size_t off = (size_t)seq * BLOB_CHUNK_B64;
        size_t len = b64_len - off < BLOB_CHUNK_B64 ? b64_len - off : BLOB_CHUNK_B64;
        memcpy(chunk, b64 + off, len);
        chunk[len] = 0;
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "t", "blob");
        cJSON_AddStringToObject(e, "test", ctx->id);
        cJSON_AddStringToObject(e, "stream", stream);
        cJSON_AddNumberToObject(e, "frame", frame);
        cJSON_AddNumberToObject(e, "seq", seq);
        cJSON_AddNumberToObject(e, "n", n);
        cJSON_AddStringToObject(e, "mime", mime);
        cJSON_AddStringToObject(e, "b64", chunk);
        lab_event_send(e);
    }
    free(chunk);
}

void lab_blob_send(lab_ctx_t *ctx, const char *stream, int frame, const char *mime, const uint8_t *data, size_t len)
{
    size_t out_len = 0;
    mbedtls_base64_encode(NULL, 0, &out_len, data, len);
    unsigned char *b64 = malloc(out_len + 1);
    if (!b64) {
        return;
    }
    if (mbedtls_base64_encode(b64, out_len + 1, &out_len, data, len) == 0) {
        lab_blob_send_b64(ctx, stream, frame, mime, (const char *)b64, out_len);
    }
    free(b64);
}
