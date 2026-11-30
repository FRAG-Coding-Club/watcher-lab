// Test registry: loads the embedded catalog.json, maps test ids to C implementations,
// decides availability per platform, and runs one test at a time in a worker task.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"

typedef struct lab_ctx lab_ctx_t;
typedef void (*lab_test_fn)(lab_ctx_t *ctx);

typedef struct {
    const char *id;
    lab_test_fn fn;
} lab_impl_t;

// Implementation tables, one per source file, each terminated by {NULL, NULL}.
extern const lab_impl_t lab_impls_core[];
extern const lab_impl_t lab_impls_hw[];
extern const lab_impl_t lab_impls_radio[];
extern const lab_impl_t lab_impls_wake[];
extern const lab_impl_t lab_impls_ui[];
extern const lab_impl_t lab_impls_toy[];   // tests_toy.c
extern const lab_impl_t lab_impls_doom[];  // toy_doom.c
extern const lab_impl_t lab_impls_himax_toy[];  // tests_himax_toys.c
extern const lab_impl_t lab_impls_bench[];  // tests_bench.c
void lab_bench_boot_check(void);  // tests_bench.c: close a battery bench the power cut short

// ---- Registry ----
void lab_registry_init(void);
void lab_handle_line(const char *line);       // handle one host line (prefix already stripped)
bool lab_run_local(const char *test_id);      // start a test from the on-device UI
const char *lab_platform(void);               // "hw" or "qemu"
bool lab_has_feature(const char *feature);
cJSON *lab_catalog_tests(void);               // borrowed reference to the catalog "tests" array
bool lab_test_available(const cJSON *desc, const char **why);
bool lab_busy(void);
const char *lab_current_test(void);
void lab_set_result_listener(void (*cb)(const char *test, const char *status, const char *summary));

// Audio clip uploaded by the host with the "upload" op (16 kHz mono PCM16). NULL if none.
const int16_t *lab_clip(size_t *num_samples);

// ---- Helpers for test implementations ----
const char *lab_test_id(lab_ctx_t *ctx);
int lab_arg_int(lab_ctx_t *ctx, const char *name);  // host arg, else catalog default, else 0
const char *lab_arg_str(lab_ctx_t *ctx, const char *name, const char *def);
bool lab_stopping(lab_ctx_t *ctx);
bool lab_is_remote(lab_ctx_t *ctx);  // started by a host (false = started on the device itself)
void lab_metric(lab_ctx_t *ctx, const char *name, double value, const char *unit, const char *better);
void lab_notef(lab_ctx_t *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void lab_fail(lab_ctx_t *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void lab_skip(lab_ctx_t *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void lab_set_data(lab_ctx_t *ctx, const char *key, cJSON *value);  // takes ownership
// Most stack any test has used since boot, and which test (for sizing the worker's stack).
uint32_t lab_worker_stack_peak(const char **test);
void lab_progress(lab_ctx_t *ctx, int pct, const char *msg);

// Events: create with lab_event_new, add fields, then lab_event_send (which frees it).
cJSON *lab_event_new(lab_ctx_t *ctx, const char *kind);
void lab_event_send(cJSON *evt);
// Send base64 text (already encoded) as a chunked blob.
void lab_blob_send_b64(lab_ctx_t *ctx, const char *stream, int frame, const char *mime, const char *b64, size_t b64_len);
// Encode and send raw bytes as a chunked blob.
void lab_blob_send(lab_ctx_t *ctx, const char *stream, int frame, const char *mime, const uint8_t *data, size_t len);
