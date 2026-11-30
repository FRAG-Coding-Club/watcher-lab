// microWakeWord detector for plain ESP-IDF: TFLite Micro + the TFLM audio front end, reproducing
// ESPHome's micro_wake_word component (esphome/components/micro_wake_word, Nov 2026) so that
// models trained with OHF-Voice/micro-wake-word behave the same here.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *id;           // e.g. "mww_hey_rock"
    const char *wake_word;    // e.g. "Hey Rock"
    const uint8_t *model;     // .tflite flatbuffer
    size_t model_size;
    float probability_cutoff; // from the model's JSON manifest
    int sliding_window;       // from the manifest
    size_t tensor_arena;      // from the manifest (probed upwards if too small)
} mww_model_t;

typedef struct mww mww_t;

// Models compiled into this firmware (NULL-terminated).
const mww_model_t *mww_models(void);
const mww_model_t *mww_find(const char *id);

mww_t *mww_create(const mww_model_t *m);
void mww_destroy(mww_t *d);
void mww_reset(mww_t *d);

// Feed 16 kHz mono PCM. Returns true if the wake word was detected in this chunk (the detector
// then resets itself, as ESPHome does). Optional outputs may be NULL.
bool mww_feed(mww_t *d, const int16_t *pcm, size_t n, uint8_t *last_prob);

// Stats since create: feature slices, Invoke() calls, total Invoke time, front-end time.
typedef struct {
    uint32_t slices, invokes;
    uint64_t invoke_us, frontend_us;
    uint32_t invoke_us_max;
    size_t arena_used, arena_size;
} mww_stats_t;
void mww_get_stats(const mww_t *d, mww_stats_t *out);

#ifdef __cplusplus
}
#endif
