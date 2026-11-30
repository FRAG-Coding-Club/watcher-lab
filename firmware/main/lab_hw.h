// Lazy bring-up of Watcher peripherals through Seeed's BSP. Never called in the QEMU build:
// the BSP aborts (ESP_ERROR_CHECK) when the IO expander doesn't answer.
#pragma once
#include <stdbool.h>
#include "lvgl.h"

bool lab_hw_base_init(void);   // IO expander + LVGL display/touch/knob. Called at boot on hardware.
bool lab_hw_audio_init(void);  // ES8311/ES7243 codecs at 16 kHz mono
// I2S blocks dropped since boot (queue overflows): RX = mic audio not read in time, TX = played before refilled.
uint32_t lab_hw_audio_rx_ovf(void);
uint32_t lab_hw_audio_tx_ovf(void);
// Face recognition without a test (lab_sense.c): see tests_hw.c.
typedef void (*lab_face_cb_t)(int n_faces, const char *name, float similarity, void *user);
int lab_face_watch(volatile bool *stop, float threshold, lab_face_cb_t cb, void *user);
// Shared with the Toybox (tests_toy.c).
#include "lab_registry.h"
#include <stddef.h>
#include <stdint.h>
// live: if not NULL, incremented on every result. quiet: on failure return -1 without failing the test.
int lab_himax_boxes(lab_ctx_t *ctx, bool send_events, volatile bool *halt, volatile uint32_t *live, bool quiet);

// Himax streams for the Toybox (tests_himax_toys.c): any stored model, any sensor mode, boxes and/or JPEGs, or raw
// frames with no model. One stream at a time. Every lab_himax_begin, successful or not, has to be paired with
// lab_himax_end, which breaks the stream and switches the chip back to model 2 at 240x240.
// Person detection at 0xA00000: present in the stock layout AND after the face firmware (himax/face-fw), which
// overwrites model 1 (0x400000, now SCRFD) and model 2 (pet detection at 0x600000, now MobileFaceNet's tail).
// himax.camera, toy.eyes, toy.pong and toy.visitors use it, and every Himax test puts the chip back on it.
#define LAB_HIMAX_DEFAULT_MODEL 4
#define LAB_HX_MAX_CLASSES 8
typedef enum {
    LAB_HX_BOXES,   // AT+INVOKE, results only
    LAB_HX_IMAGES,  // AT+INVOKE with a JPEG per result
    LAB_HX_SAMPLE,  // AT+SAMPLE: camera frames, no model
} lab_hx_mode_t;
typedef struct {
    int model;       // stored model id to switch to (1-4); 0 = whatever is loaded
    int sensor_opt;  // 0 = 240x240, 1 = 416x416, 2 = 480x480, 3 = 640x480
    lab_hx_mode_t mode;
    int vts;  // OV5647 frame length in lines (0x380e/0x380f) for this stream; 0 = leave it. Restored at the end.
    bool vts_required;  // fail the stream if vts can't be set (otherwise run at the sensor's own timing, with a note)
} lab_hx_cfg_t;
typedef struct {
    double model_switch_ms;  // AT+MODEL=n round trip (0 if not switched)
    int model_id;
    char model_name[32];
    char classes[LAB_HX_MAX_CLASSES][16];  // target index -> class name, from the chip
    int n_classes;
    int vts_before;  // frame length the sensor had before this stream (-1 if unread)
    int vts_set;     // frame length set for this stream (0 = left alone)
} lab_hx_info_t;
typedef struct {
    int results;             // results (or frames) the chip sent
    double secs;             // since the stream started
    double first_result_ms;  // start command -> first result taken by lab_himax_next
    double perf_ms[3];       // chip-reported preprocess / inference / postprocess averages (0 when absent)
    double age_ms;           // average age of an image when lab_himax_next took it
    int replaced;            // images overwritten by a newer one before lab_himax_next took them
    uint16_t ev_gap[41];     // gaps between results as they reach the ESP32's callback, 5 ms bins (40 = 200+ ms)
} lab_hx_stats_t;
bool lab_himax_begin(lab_ctx_t *ctx, const lab_hx_cfg_t *cfg, lab_hx_info_t *info);
// Waits up to timeout_ms for a result newer than the last one taken (older ones are skipped). Returns its sequence
// number, or 0 on timeout or stop. *boxes (cJSON array of [x, y, w, h, score, target], x/y = box centre) and *b64
// (base64 JPEG) become the caller's to cJSON_Delete / free; either may come back NULL. Pass NULL to skip one.
int lab_himax_next(lab_ctx_t *ctx, int timeout_ms, cJSON **boxes, char **b64, int *b64_len);
void lab_himax_stats(lab_hx_stats_t *out);
cJSON *lab_himax_raw(void);  // copy of the latest result's "data" without the image (what keys it carries), or NULL
bool lab_himax_end(lab_ctx_t *ctx);
// Camera-sensor registers through the Himax firmware's AT+GETREG / AT+SETREG. The chip runs them between frames,
// so they work mid-stream. Values written stay until the Himax resets (or re-sends its init table after an error).
bool lab_himax_reg_get(uint16_t addr, uint8_t *val);
bool lab_himax_reg_set(uint16_t addr, uint8_t val);
int lab_himax_reg_get16(uint16_t addr);  // addr = high byte, addr+1 = low byte; -1 on failure  // false (and the test failed) if model 2 could not be restored
// Base64 JPEG from lab_himax_next -> RGB565 in LVGL byte order. Refuses images over max_px before decoding.
bool lab_himax_decode(const char *b64, int b64_len, uint8_t *rgb, size_t max_px, int *w, int *h, size_t *jpeg_len);
cJSON *lab_himax_box_objects(const cJSON *boxes);  // [[x,y,w,h,score,target]...] -> WLP box objects (NULL -> [])
int lab_wifi_scan_once(void);
void lab_wifi_release(void);
void lab_toy_synth(float hz, float amp, int wave);  // theremin: set by the UI from touch
bool lab_hw_rgb_init(void);
lv_disp_t *lab_hw_disp(void);
lv_indev_t *lab_hw_encoder(void);  // knob registered with LVGL as an encoder, or NULL
