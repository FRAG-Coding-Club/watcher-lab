// Watcher peripheral tests. They compile into both builds but only run on real hardware:
// under QEMU the registry marks them unavailable because their "needs" features are absent.
// Driver usage follows Seeed's SDK examples (sscma_client_monitor, knob_rgb, speech_recognize).
// NONE of this has run on a device yet.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "driver/gpio.h"
#include "driver/i2c.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_hw.h"
#include "lab_ui_port.h"
#include "face_db.h"
#include "lab_registry.h"
#include "sdkconfig.h"
#include "sensecap-watcher.h"
#include "sscma_client_ops.h"
#include "mbedtls/base64.h"

#include "dsps_fft2r.h"
#include "dsps_wind_hann.h"
#include "esp_jpeg_dec.h"
#if LAB_NEW_JPEG
#include "jpeg_new.h"
#endif

static const char *TAG = "lab_hw";

static esp_io_expander_handle_t s_io_exp;
static lv_disp_t *s_disp;
#define LAB_LVGL_BUF_LINES 40  // per draw buffer (x2), internal DMA RAM: 412 x 40 x 2 B = 33 KB each
static lv_indev_t *s_encoder;
static bool s_audio_ok, s_rgb_ok;

// ---------------------------------------------------------------- bring-up

bool lab_hw_base_init(void)
{
#if CONFIG_LAB_PLATFORM_QEMU
    return false;
#else
    // The SD card and the Himax share SPI2. Until the Himax driver starts, its chip select (GPIO21) floats, the
    // Himax answers on MISO too, and SD transfers crawl through CRC retries (1 MB read took ~3 min; 2026-11-19).
    // Hold it high (deselected) from boot; the SPI driver takes the pin over when the Himax is initialised.
    gpio_set_direction(BSP_SSCMA_CLIENT_SPI_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(BSP_SSCMA_CLIENT_SPI_CS, 1);
    s_io_exp = bsp_io_expander_init();
    if (!s_io_exp) {
        ESP_LOGE(TAG, "IO expander init failed");
        return false;
    }
    // LCD + touch (+ knob as LVGL encoder, disabled in sdkconfig). Instead of the BSP default (two
    // full-screen draw buffers in PSRAM, flushed through an internal bounce buffer), use two 40-line
    // buffers in internal DMA RAM: LVGL renders the next strip while DMA sends the previous one, with no
    // PSRAM copy. Costs ~66 KB of internal RAM, affordable since the 2026-11-19 RAM work. Falls back to
    // the BSP default if that RAM isn't there.
    bsp_display_cfg_t dcfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = DRV_LCD_H_RES * LAB_LVGL_BUF_LINES,
        .double_buffer = true,
        .flags = {.buff_dma = true, .buff_spiram = false},
    };
    dcfg.lvgl_port_cfg.task_priority = CONFIG_LVGL_PORT_TASK_PRIORITY;
    dcfg.lvgl_port_cfg.task_affinity = CONFIG_LVGL_PORT_TASK_AFFINITY;
    dcfg.lvgl_port_cfg.task_stack = CONFIG_LVGL_PORT_TASK_STACK_SIZE;
    dcfg.lvgl_port_cfg.task_max_sleep_ms = CONFIG_LVGL_PORT_TASK_MAX_SLEEP_MS;
    dcfg.lvgl_port_cfg.timer_period_ms = CONFIG_LVGL_PORT_TIMER_PERIOD_MS;
    s_disp = bsp_lvgl_init_with_cfg(&dcfg);
    if (!s_disp) {
        ESP_LOGW(TAG, "internal LVGL buffers failed, using the BSP default (PSRAM)");
        s_disp = bsp_lvgl_init();
    }
    if (!s_disp) {
        ESP_LOGE(TAG, "LVGL init failed");
        return false;
    }
    for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i)) {
        if (i->driver->type == LV_INDEV_TYPE_ENCODER) {
            s_encoder = i;
        }
    }
    return true;
#endif
}

lv_disp_t *lab_hw_disp(void) { return s_disp; }
lv_indev_t *lab_hw_encoder(void) { return s_encoder; }

// I2S queue overflows: the driver counts a block as dropped when its queue is full. On RX that is mic audio
// nobody read in time; on TX, a block that played before software refilled it. Both also happen whenever
// nothing is reading/playing, so tests count the change while they stream (lab_hw_audio_rx/tx_ovf).
static volatile uint32_t s_rx_ovf, s_tx_ovf;
static bool IRAM_ATTR ovf_rx(i2s_chan_handle_t h, i2s_event_data_t *e, void *u) { s_rx_ovf++; return false; }
static bool IRAM_ATTR ovf_tx(i2s_chan_handle_t h, i2s_event_data_t *e, void *u) { s_tx_ovf++; return false; }
uint32_t lab_hw_audio_rx_ovf(void) { return s_rx_ovf; }
uint32_t lab_hw_audio_tx_ovf(void) { return s_tx_ovf; }

// (Re)attach I2S callbacks: the overflow counters always, plus optional on_recv/on_sent (audio.loopback).
// Callbacks can only change on a disabled channel. TX first: in full duplex it drives the clock.
static esp_err_t audio_callbacks(i2s_isr_callback_t on_recv, i2s_isr_callback_t on_sent, void *user)
{
    i2s_chan_handle_t tx, rx;
    if (bsp_audio_get_i2s_channels(&tx, &rx) != ESP_OK) return ESP_ERR_INVALID_STATE;
    i2s_event_callbacks_t cbr = {.on_recv = on_recv, .on_recv_q_ovf = ovf_rx};
    i2s_event_callbacks_t cbt = {.on_sent = on_sent, .on_send_q_ovf = ovf_tx};
    i2s_channel_disable(rx);
    i2s_channel_disable(tx);
    esp_err_t e = i2s_channel_register_event_callback(tx, &cbt, user);
    e |= i2s_channel_register_event_callback(rx, &cbr, user);
    e |= i2s_channel_enable(tx);
    e |= i2s_channel_enable(rx);
    return e;
}

bool lab_hw_audio_init(void)
{
    if (!s_audio_ok) {
        s_audio_ok = bsp_codec_init() == ESP_OK;
        if (s_audio_ok) {
            bsp_codec_set_fs(16000, 16, 1);
            audio_callbacks(NULL, NULL, NULL);
        }
    }
    return s_audio_ok;
}

bool lab_hw_rgb_init(void)
{
    if (!s_rgb_ok) {
        s_rgb_ok = bsp_rgb_init() == ESP_OK;
    }
    return s_rgb_ok;
}

// ---------------------------------------------------------------- io.i2c_scan

typedef struct {
    int port;
    uint8_t addr;
    const char *part;
    bool alt;  // one of two acceptable alternatives
} expected_dev_t;

// 7-bit addresses from sensecap-watcher.h and the drivers it uses.
static const expected_dev_t k_expected[] = {
    {0, 0x21, "PCA9535 IO expander", false},
    {0, 0x18, "ES8311 speaker codec", false},
    {0, 0x13, "ES7243 mic ADC", true},
    {0, 0x14, "ES7243E mic ADC", true},
    {0, 0x51, "PCF8563 RTC", false},
    {1, 0x53, "SPD2010 touch", false},
};

static bool i2c_probe(int port, uint8_t addr)
{
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (addr << 1) | I2C_MASTER_WRITE, true);
    i2c_master_stop(cmd);
    esp_err_t r = i2c_master_cmd_begin(port, cmd, pdMS_TO_TICKS(20));
    i2c_cmd_link_delete(cmd);
    return r == ESP_OK;
}

static void t_i2c_scan(lab_ctx_t *ctx)
{
    cJSON *found = cJSON_CreateArray();
    int count[2] = {0, 0};
    bool present[2][128] = {{0}};
    for (int port = 0; port < 2; port++) {
        for (int a = 0x08; a < 0x78; a++) {
            if (i2c_probe(port, a)) {
                present[port][a] = true;
                count[port]++;
                const char *name = "unknown";
                for (size_t k = 0; k < sizeof(k_expected) / sizeof(k_expected[0]); k++) {
                    if (k_expected[k].port == port && k_expected[k].addr == a) name = k_expected[k].part;
                }
                cJSON *d = cJSON_CreateObject();
                cJSON_AddNumberToObject(d, "bus", port);
                char hex[8];
                snprintf(hex, sizeof(hex), "0x%02x", a);
                cJSON_AddStringToObject(d, "addr", hex);
                cJSON_AddStringToObject(d, "part", name);
                cJSON_AddItemToArray(found, d);
            }
        }
    }
    lab_set_data(ctx, "devices", found);
    lab_metric(ctx, "bus0_devices", count[0], "", NULL);
    lab_metric(ctx, "bus1_devices", count[1], "", NULL);
    bool alt_ok = false;
    char missing[160] = "";
    for (size_t k = 0; k < sizeof(k_expected) / sizeof(k_expected[0]); k++) {
        const expected_dev_t *e = &k_expected[k];
        if (e->alt) {
            alt_ok |= present[e->port][e->addr];
        } else if (!present[e->port][e->addr]) {
            strlcat(missing, e->part, sizeof(missing));
            strlcat(missing, "; ", sizeof(missing));
        }
    }
    if (!alt_ok) strlcat(missing, "ES7243/ES7243E mic ADC; ", sizeof(missing));
    if (missing[0]) {
        lab_fail(ctx, "missing: %s", missing);
    }
    lab_notef(ctx, "Unknown addresses on bus 0 are likely Grove/header devices.");
}

// ---------------------------------------------------------------- power.battery

static void t_battery(lab_ctx_t *ctx)
{
    bool present = bsp_battery_is_present();
    bool charging = bsp_system_is_charging();
    bool standby = bsp_system_is_standby();
    bool vbus = bsp_exp_io_get_level(BSP_PWR_VBUS_IN_DET) == 0;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "battery_present", present);
    cJSON_AddBoolToObject(d, "charging", charging);
    cJSON_AddBoolToObject(d, "charge_complete", standby);
    cJSON_AddBoolToObject(d, "usb_power", vbus);
    lab_set_data(ctx, "power", d);
    // Read the voltage regardless of the detect pin: on the first unit tested (2026-11-19) BAT_DET said
    // "absent" while CHRG/STDBY both said active, so one pin alone isn't trusted.
    uint16_t mv = bsp_battery_get_voltage();
    lab_metric(ctx, "voltage", mv, "mV", NULL);
    lab_metric(ctx, "percent", bsp_battery_get_percent(), "%", NULL);
    cJSON_AddNumberToObject(d, "voltage_mv", mv);
    lab_notef(ctx, "Detect pin: %s. %s, CHRG=%d STDBY=%d.", present ? "battery present" : "no battery",
              vbus ? "USB power present" : "on battery", charging, standby);
    if (!present && (mv < 3000 || mv > 4400)) {
        lab_fail(ctx, "battery not detected (detect pin and %u mV)", (unsigned)mv);
    }
}

// ---------------------------------------------------------------- led.rgb

static void hsv_to_rgb(float h, uint8_t *r, uint8_t *g, uint8_t *b)
{
    float x = 1 - fabsf(fmodf(h / 60.0f, 2) - 1);
    float rr = 0, gg = 0, bb = 0;
    if (h < 60) { rr = 1; gg = x; } else if (h < 120) { rr = x; gg = 1; } else if (h < 180) { gg = 1; bb = x; }
    else if (h < 240) { gg = x; bb = 1; } else if (h < 300) { rr = x; bb = 1; } else { rr = 1; bb = x; }
    *r = rr * 255; *g = gg * 255; *b = bb * 255;
}

static void t_led_rgb(lab_ctx_t *ctx)
{
    if (!lab_hw_rgb_init()) {
        lab_fail(ctx, "bsp_rgb_init failed");
        return;
    }
    for (int i = 0; i < 360 && !lab_stopping(ctx); i += 2) {
        uint8_t r, g, b;
        hsv_to_rgb(i, &r, &g, &b);
        bsp_rgb_set(r / 4, g / 4, b / 4);
        vTaskDelay(pdMS_TO_TICKS(16));
    }
    const uint8_t steps[][3] = {{64, 0, 0}, {0, 64, 0}, {0, 0, 64}, {64, 64, 64}, {0, 0, 0}};
    const char *names[] = {"red", "green", "blue", "white", "off"};
    for (int i = 0; i < 5 && !lab_stopping(ctx); i++) {
        bsp_rgb_set(steps[i][0], steps[i][1], steps[i][2]);
        lab_progress(ctx, (i + 1) * 20, names[i]);
        vTaskDelay(pdMS_TO_TICKS(600));
    }
    bsp_rgb_set(0, 0, 0);
    lab_notef(ctx, "Visual check: hue sweep, then red, green, blue, white.");
}

// ---------------------------------------------------------------- lcd.fill

static void t_lcd_fill(lab_ctx_t *ctx)
{
    esp_lcd_panel_handle_t panel = bsp_lcd_get_panel_handle();
    if (!panel) {
        lab_fail(ctx, "no LCD panel handle");
        return;
    }
    // Stripe height: at most one SPI chunk (1/CONFIG_BSP_LCD_SPI_DMA_SIZE_DIV of the screen, 25 lines at 16)
    // and no more than the largest free internal DMA block. On hardware that block was 32 KB (2026-11-19),
    // so the original fixed 52-line (42.8 KB) stripe failed.
    // 'size': fill a centred size x size square instead of the whole screen (the ceiling for partial updates).
    int sz = lab_arg_int(ctx, "size");
    if (sz <= 0 || sz > DRV_LCD_H_RES) sz = DRV_LCD_H_RES;
    const int W = sz, H = sz, X0 = (DRV_LCD_H_RES - sz) / 2, Y0 = (DRV_LCD_V_RES - sz) / 2;
    int stripe = DRV_LCD_V_RES / CONFIG_BSP_LCD_SPI_DMA_SIZE_DIV * DRV_LCD_H_RES / W;  // same bytes per chunk
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if ((size_t)(W * stripe * 2) + 4096 > largest) stripe = (int)((largest > 4096 ? largest - 4096 : 0) / (W * 2));
    if (stripe > H) stripe = H;
    const int STRIPE = stripe;
    uint16_t *buf = STRIPE >= 4 ? heap_caps_malloc(W * STRIPE * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) : NULL;
    if (!buf) {
        lab_fail(ctx, "out of DMA memory (largest internal DMA block %u B)", (unsigned)largest);
        return;
    }
    const uint16_t colors[] = {0xF800, 0x07E0, 0x001F, 0xFFFF, 0x0000, 0xFFE0};
    const int frames = 60;
    lvgl_port_lock(0);  // keep LVGL from drawing while we own the panel
    int64_t t0 = esp_timer_get_time();
    for (int f = 0; f < frames && !lab_stopping(ctx); f++) {
        uint16_t c = colors[f % 6];
        c = (c >> 8) | (c << 8);  // panel expects big-endian RGB565 (LV_COLOR_16_SWAP)
        for (int i = 0; i < W * STRIPE; i++) buf[i] = c;
        for (int y = 0; y < H; y += STRIPE) {
            int h = y + STRIPE > H ? H - y : STRIPE;
            esp_lcd_panel_draw_bitmap(panel, X0, Y0 + y, X0 + W, Y0 + y + h, buf);
        }
    }
    vTaskDelay(pdMS_TO_TICKS(30));  // let the last queued transfers finish
    double secs = (esp_timer_get_time() - t0) / 1e6;
    lv_obj_invalidate(lv_scr_act());
    lvgl_port_unlock();
    free(buf);
    double fps = frames / secs;
    lab_metric(ctx, "fps", fps, "frames/s", "higher");
    lab_metric(ctx, "throughput", fps * W * H * 2 / (1024 * 1024), "MB/s", "higher");
    lab_notef(ctx, "%dx%d solid fills (%s) in %d-line stripes over QSPI @ %d MHz.", W, H,
              sz == DRV_LCD_H_RES ? "full screen" : "centred square", STRIPE, DRV_LCD_PIXEL_CLK_HZ / 1000000);
}

// ---------------------------------------------------------------- lcd.partial

static volatile uint32_t s_mon_frames, s_mon_ms, s_mon_px;
static void partial_monitor(lv_disp_drv_t *drv, uint32_t time_ms, uint32_t px)
{
    (void)drv;
    s_mon_frames++;
    s_mon_ms += time_ms;
    s_mon_px += px;
}

static void anim_x(void *obj, int32_t v) { lv_obj_set_x(obj, v); }

static void t_lcd_partial(lab_ctx_t *ctx)
{
    if (!s_disp) {
        lab_fail(ctx, "no LVGL display");
        return;
    }
    int sz = lab_arg_int(ctx, "size"), secs = lab_arg_int(ctx, "seconds");
    if (sz < 20) sz = 20;
    if (sz > DRV_LCD_H_RES) sz = DRV_LCD_H_RES;
    lvgl_port_lock(0);
    lv_obj_t *sq = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(sq);
    lv_obj_set_size(sq, sz, sz);
    lv_obj_set_style_bg_color(sq, lv_color_hex(0x4c9aff), 0);
    lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
    lv_obj_set_y(sq, (DRV_LCD_V_RES - sz) / 2);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, sq);
    lv_anim_set_exec_cb(&a, anim_x);
    lv_anim_set_values(&a, 30, DRV_LCD_H_RES - sz - 30 > 30 ? DRV_LCD_H_RES - sz - 30 : 31);
    lv_anim_set_time(&a, 800);
    lv_anim_set_playback_time(&a, 800);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
    void (*old_mon)(lv_disp_drv_t *, uint32_t, uint32_t) = s_disp->driver->monitor_cb;
    s_disp->driver->monitor_cb = partial_monitor;
    lvgl_port_unlock();

    vTaskDelay(pdMS_TO_TICKS(300));  // let it settle, then measure
    s_mon_frames = s_mon_ms = s_mon_px = 0;
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < secs * 10 && !lab_stopping(ctx); i++) vTaskDelay(pdMS_TO_TICKS(100));
    double el = (esp_timer_get_time() - t0) / 1e6;
    uint32_t frames = s_mon_frames, ms = s_mon_ms, px = s_mon_px;

    lvgl_port_lock(0);
    s_disp->driver->monitor_cb = old_mon;
    lv_anim_del(sq, anim_x);
    lv_obj_del(sq);
    lvgl_port_unlock();

    lab_metric(ctx, "fps", frames / el, "frames/s", "higher");
    lab_metric(ctx, "frame_time", frames ? (double)ms / frames : 0, "ms", "lower");
    lab_metric(ctx, "px_per_frame", frames ? (double)px / frames : 0, "px", NULL);
    lab_notef(ctx, "%dx%d square animated over %.1f s. LVGL refresh period %d ms (ceiling %d fps); "
              "frame_time = LVGL render + flush.", sz, sz, el, LV_DISP_DEF_REFR_PERIOD, 1000 / LV_DISP_DEF_REFR_PERIOD);
}

// ---------------------------------------------------------------- audio

#define FS 16000

// Sine tone, or a log sweep f0 -> f1 when f1 > 0. Per sample this is only single-precision float work
// (the S3's FPU has no doubles): the frequency is stepped geometrically and the phase wrapped. The old
// version called double pow() and sin() per sample, which took up to 17 ms of every 20 ms chunk on the
// sweep, so the I2S buffer ran dry and the sweep crackled (heard 2026-11-19).
static void play_tone(float f0, float f1, float seconds, float amp, lab_ctx_t *ctx)
{
    const int chunk = 320;  // 20 ms
    int16_t *buf = malloc(chunk * sizeof(int16_t));
    if (!buf) return;
    int total = (int)(seconds * FS);
    const float two_pi = 6.28318531f;
    float w = two_pi * f0 / FS;                                                 // radians per sample
    const float k = f1 > 0 ? (float)pow(f1 / f0, 1.0 / (total > 1 ? total - 1 : 1)) : 1.0f;  // per-sample step
    float phase = 0, a = amp * 32767;
    int64_t synth_max = 0;
    for (int n = 0; n < total && !lab_stopping(ctx); n += chunk) {
        int64_t t0 = esp_timer_get_time();
        for (int i = 0; i < chunk; i++) {
            buf[i] = (int16_t)(a * sinf(phase));
            phase += w;
            if (phase >= two_pi) phase -= two_pi;
            w *= k;
        }
        int64_t dt = esp_timer_get_time() - t0;
        if (dt > synth_max) synth_max = dt;
        size_t wr;
        bsp_i2s_write(buf, chunk * sizeof(int16_t), &wr, 100);
    }
    free(buf);
    ESP_LOGI("tone", "%.0f-%.0f Hz: synth max %lld us per 20 ms chunk", f0, f1, synth_max);
}

static void t_audio_tone(lab_ctx_t *ctx)
{
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    bsp_codec_volume_set(lab_arg_int(ctx, "volume"), NULL);
    bsp_codec_mute_set(false);
    play_tone(1, 0, 0.02f, 0, ctx);  // fill the queue first, so idle overflows aren't counted
    uint32_t tx_ovf0 = lab_hw_audio_tx_ovf();
    lab_progress(ctx, 10, "440 Hz");
    play_tone(440, 0, 1.0f, 0.5f, ctx);
    lab_progress(ctx, 40, "sweep 100 Hz to 8 kHz");
    play_tone(100, 7900, 3.0f, 0.5f, ctx);
    lab_progress(ctx, 80, "melody");
    const float notes[] = {523.25f, 659.25f, 783.99f, 1046.5f};
    for (int i = 0; i < 4 && !lab_stopping(ctx); i++) play_tone(notes[i], 0, 0.18f, 0.5f, ctx);
    play_tone(1, 0, 0.1f, 0, ctx);  // trailing silence flushes the DMA buffer
    lab_metric(ctx, "tx_underrun_blocks", lab_hw_audio_tx_ovf() - tx_ovf0, "", "lower");
    lab_notef(ctx, "Audible check. Listen for distortion at the top of the sweep.");
}

static void level_dbfs(const int16_t *s, int n, double *rms_db, double *peak_db)
{
    double acc = 0;
    int peak = 0;
    for (int i = 0; i < n; i++) {
        acc += (double)s[i] * s[i];
        int a = abs(s[i]);
        if (a > peak) peak = a;
    }
    double rms = sqrt(acc / n);
    *rms_db = 20 * log10((rms + 1e-9) / 32768.0);
    *peak_db = 20 * log10((peak + 1e-9) / 32768.0);
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void t_mic_level(lab_ctx_t *ctx)
{
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    const int chunk = 400;  // 25 ms windows
    int16_t *buf = malloc(chunk * sizeof(int16_t));
    double *hist = malloc(2400 * sizeof(double));  // 60 s
    if (!buf || !hist) {
        lab_fail(ctx, "out of memory");
        free(buf);
        free(hist);
        return;
    }
    int nh = 0;
    double max_peak = -200;
    cJSON *ev = NULL, *rv = NULL, *pv = NULL;
    uint32_t ovf0 = 0;
    while (!lab_stopping(ctx) && nh < 2400) {
        bsp_get_feed_data(false, buf, chunk * sizeof(int16_t));
        if (!nh) ovf0 = lab_hw_audio_rx_ovf();  // the queue overflowed while idle: count from the first read
        double r, p;
        level_dbfs(buf, chunk, &r, &p);
        hist[nh++] = r;
        if (p > max_peak) max_peak = p;
        if (!ev) {
            ev = lab_event_new(ctx, "series");
            cJSON_AddStringToObject(ev, "name", "rms_dbfs");
            rv = cJSON_AddArrayToObject(ev, "v");
            pv = cJSON_AddArrayToObject(ev, "peak");
        }
        cJSON_AddItemToArray(rv, cJSON_CreateNumber(round(r * 10) / 10));
        cJSON_AddItemToArray(pv, cJSON_CreateNumber(round(p * 10) / 10));
        if (cJSON_GetArraySize(rv) >= 2) {  // one event per 50 ms: the on-screen meter animates between them
            lab_event_send(ev);
            ev = NULL;
        }
    }
    uint32_t dropped = lab_hw_audio_rx_ovf() - ovf0;
    if (ev) lab_event_send(ev);
    lab_metric(ctx, "dropped_audio_blocks", dropped, "", "lower");
    qsort(hist, nh, sizeof(double), cmp_double);
    lab_metric(ctx, "noise_floor", hist[nh / 10], "dBFS", "lower");
    lab_metric(ctx, "median_level", hist[nh / 2], "dBFS", NULL);
    lab_metric(ctx, "max_peak", max_peak, "dBFS", NULL);
    lab_notef(ctx, "Noise floor = 10th percentile of 25 ms RMS windows over %.1f s.", nh * 0.025);
    free(buf);
    free(hist);
}

#define SPEC_N 512
#define SPEC_BINS 64

static void t_mic_spectrum(lab_ctx_t *ctx)
{
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    if (dsps_fft2r_init_fc32(NULL, SPEC_N) != ESP_OK) {
        lab_fail(ctx, "fft init failed");
        return;
    }
    int16_t *pcm = malloc(SPEC_N * sizeof(int16_t));
    float *win = heap_caps_aligned_alloc(16, SPEC_N * sizeof(float), MALLOC_CAP_INTERNAL);
    float *fft = heap_caps_aligned_alloc(16, SPEC_N * 2 * sizeof(float), MALLOC_CAP_INTERNAL);
    if (!pcm || !win || !fft) {
        lab_fail(ctx, "out of memory");
        goto out;
    }
    dsps_wind_hann_f32(win, SPEC_N);
    // 64 log-spaced bands from 60 Hz to 8 kHz.
    int edges[SPEC_BINS + 1];
    for (int b = 0; b <= SPEC_BINS; b++) {
        double f = 60.0 * pow(8000.0 / 60.0, (double)b / SPEC_BINS);
        int k = (int)(f * SPEC_N / FS);
        edges[b] = k < 1 ? 1 : (k > SPEC_N / 2 ? SPEC_N / 2 : k);
    }
    int frames = 0;
    double dominant_sum = 0;
    uint32_t ovf0 = 0;
    while (!lab_stopping(ctx) && frames < 1000) {
        bsp_get_feed_data(false, pcm, SPEC_N * sizeof(int16_t));
        if (!frames) ovf0 = lab_hw_audio_rx_ovf();
        for (int i = 0; i < SPEC_N; i++) {
            fft[2 * i] = pcm[i] / 32768.0f * win[i];
            fft[2 * i + 1] = 0;
        }
        dsps_fft2r_fc32(fft, SPEC_N);
        dsps_bit_rev_fc32(fft, SPEC_N);
        cJSON *ev = lab_event_new(ctx, "spectrum");
        cJSON *bins = cJSON_AddArrayToObject(ev, "bins");
        float best = -1;
        int best_k = 0;
        for (int b = 0; b < SPEC_BINS; b++) {
            float mx = 1e-12f;
            int hi = edges[b + 1] > edges[b] ? edges[b + 1] : edges[b] + 1;
            for (int k = edges[b]; k < hi && k < SPEC_N / 2; k++) {
                float m = fft[2 * k] * fft[2 * k] + fft[2 * k + 1] * fft[2 * k + 1];
                if (m > mx) mx = m;
                if (m > best) { best = m; best_k = k; }
            }
            cJSON_AddItemToArray(bins, cJSON_CreateNumber(roundf(10 * log10f(mx))));
        }
        cJSON_AddNumberToObject(ev, "f_lo", 60);
        cJSON_AddNumberToObject(ev, "f_hi", 8000);
        cJSON_AddNumberToObject(ev, "dominant_hz", best_k * (float)FS / SPEC_N);
        dominant_sum += best_k * (double)FS / SPEC_N;
        frames++;
        if (frames % 2 == 0) {  // ~15 updates/s: every frame would overrun the 115200-baud host link (64 bins/event)
            lab_event_send(ev);
        } else {
            cJSON_Delete(ev);
        }
    }
    lab_metric(ctx, "dropped_audio_blocks", lab_hw_audio_rx_ovf() - ovf0, "", "lower");
    lab_metric(ctx, "frames", frames, "", NULL);
    lab_metric(ctx, "mean_dominant_freq", frames ? dominant_sum / frames : 0, "Hz", NULL);
out:
    free(pcm);
    free(win);
    free(fft);
    dsps_fft2r_deinit_fc32();
}

// Find a known sound in a recording: the lag (from `from`, searching `span` samples) where the
// cross-correlation with `ref` peaks, and that peak's ratio to the mean |correlation| in dB.
static int xcorr_find(const float *ref, int len, const int16_t *rec, int from, int span, double *snr_db)
{
    double best = 0, sum_abs = 0;
    int best_lag = -1, n = 0;
    for (int lag = from; lag < from + span; lag++) {
        double acc = 0;
        for (int i = 0; i < len; i += 2) acc += ref[i] * rec[lag + i];
        acc = fabs(acc);
        sum_abs += acc;
        n++;
        if (acc > best) {
            best = acc;
            best_lag = lag;
        }
    }
    *snr_db = n ? 20 * log10(best / (sum_abs / n + 1e-9)) : 0;
    return best_lag;
}

// A windowed linear chirp f0 -> f1 Hz, `len` samples: written to ref (unit amplitude) and into play.
static void make_chirp(float *ref, int16_t *play, int len, double f0, double f1)
{
    double T = (double)len / FS;
    for (int i = 0; i < len; i++) {
        double t = (double)i / FS;
        double ph = 2 * M_PI * (f0 * t + ((f1 - f0) / (2 * T)) * t * t);
        ref[i] = (float)(sin(M_PI * i / len) * sin(ph));  // smooth window
        play[i] = (int16_t)(16000 * ref[i]);
    }
}

// Timestamps of every I2S DMA block while the loopback test runs. The callbacks run in the I2S ISR when a
// 15 ms block has finished going out (TX) or coming in (RX), so they say when samples really left and
// arrived, independent of how much audio was queued in the driver. (The old version timed by sample count
// from its own write/read calls, so the result moved in 5-20 ms steps with the buffers' fill state:
// 68-103 ms across runs on 2026-11-19, while the two sounds within a run always agreed.)
#define LB_MAXBUF 200
#define LB_THR 8  // |sample| that counts as "sound has started"
typedef struct {
    volatile bool armed;
    int16_t *rec;
    volatile int rec_n;
    int rec_cap;
    volatile int nrx, ntx;
    int64_t rx_t[LB_MAXBUF], tx_t[LB_MAXBUF];
    int rx_start[LB_MAXBUF], rx_len[LB_MAXBUF];
    int16_t tx_nz[LB_MAXBUF], tx_len[LB_MAXBUF];  // first sample >= LB_THR in the block (-1: silent)
} lb_cap_t;

static bool IRAM_ATTR lb_on_recv(i2s_chan_handle_t h, i2s_event_data_t *e, void *u)
{
    lb_cap_t *c = u;
    int k = c->nrx;
    if (!c->armed || k >= LB_MAXBUF) return false;
    int n = e->size / 2, m = n;
    if (c->rec_n + m > c->rec_cap) m = c->rec_cap - c->rec_n;
    if (m < 0) m = 0;
    c->rx_t[k] = esp_timer_get_time();
    c->rx_start[k] = c->rec_n;
    c->rx_len[k] = m;
    if (m) memcpy(c->rec + c->rec_n, e->dma_buf, m * 2);
    c->rec_n += m;
    c->nrx = k + 1;
    return false;
}

static bool IRAM_ATTR lb_on_sent(i2s_chan_handle_t h, i2s_event_data_t *e, void *u)
{
    lb_cap_t *c = u;
    int k = c->ntx;
    if (!c->armed || k >= LB_MAXBUF) return false;
    const int16_t *x = e->dma_buf;
    int n = e->size / 2, nz = -1;
    for (int i = 0; i < n; i++) {
        if (x[i] >= LB_THR || x[i] <= -LB_THR) {
            nz = i;
            break;
        }
    }
    c->tx_t[k] = esp_timer_get_time();
    c->tx_nz[k] = nz;
    c->tx_len[k] = n;
    c->ntx = k + 1;
    return false;
}

static esp_err_t lb_callbacks(i2s_chan_handle_t tx, i2s_chan_handle_t rx, lb_cap_t *c)
{
    (void)tx;
    (void)rx;
    return c ? audio_callbacks(lb_on_recv, lb_on_sent, c) : audio_callbacks(NULL, NULL, NULL);
}

// Time (us) at which captured sample j arrived: its block finished at rx_t, j is (end - 1 - j) samples earlier.
static double lb_rx_time(const lb_cap_t *c, int j)
{
    for (int k = 0; k < c->nrx; k++) {
        if (j >= c->rx_start[k] && j < c->rx_start[k] + c->rx_len[k]) {
            return c->rx_t[k] - (c->rx_start[k] + c->rx_len[k] - 1 - j) * 1e6 / FS;
        }
    }
    return -1;
}

// First captured sample index that arrived at or after time t (us), or -1.
static int lb_rx_index(const lb_cap_t *c, double t)
{
    for (int k = 0; k < c->nrx; k++) {
        if (c->rx_t[k] >= t) {
            int j = c->rx_start[k] + c->rx_len[k] - 1 - (int)((c->rx_t[k] - t) * FS / 1e6);
            return j < 0 ? 0 : j;
        }
    }
    return -1;
}

// When play[from] left the chip (us): find the first non-silent TX block at or after block `k0`, take the
// first loud sample in it, and step back to `from` (the sounds start with a few near-zero samples).
static double lb_emit_time(const lb_cap_t *c, const int16_t *play, int from, int k0, int *k_found)
{
    int p = from;
    while (abs(play[p]) < LB_THR) p++;  // the sample the ISR will have flagged
    for (int k = k0; k < c->ntx; k++) {
        if (c->tx_nz[k] >= 0) {
            *k_found = k;
            double t_p = c->tx_t[k] - (c->tx_len[k] - 1 - c->tx_nz[k]) * 1e6 / FS;
            return t_p - (p - from) * 1e6 / FS;
        }
    }
    return -1;
}

static void t_audio_loopback(lab_ctx_t *ctx)
{
    if (!lab_hw_audio_init()) {
        lab_fail(ctx, "codec init failed");
        return;
    }
    i2s_chan_handle_t tx, rx;
    if (bsp_audio_get_i2s_channels(&tx, &rx) != ESP_OK) {
        lab_fail(ctx, "no I2S channels");
        return;
    }
    bsp_codec_volume_set(70, NULL);
    bsp_codec_mute_set(false);
    // Two sounds: a 100 ms chirp (1 -> 4 kHz), 0.5 s of silence, then a 20 ms click-like chirp (2 -> 6 kHz).
    const int chunk = 160;                       // 10 ms writes
    const int c1_at = FS / 5, c1_len = FS / 10;  // 200 ms in, 100 ms long
    const int c2_at = c1_at + c1_len + FS / 2;   // 0.5 s after the first ends
    const int c2_len = FS / 50;                  // 20 ms
    const int total = c2_at + FS * 3 / 10;       // then 300 ms of silence (covers the ~90 ms TX queue + echo)
    const int search = FS * 3 / 10;              // look up to 300 ms after each sound left the chip
    int16_t *play = heap_caps_calloc(total, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    float *ref1 = malloc(c1_len * sizeof(float)), *ref2 = malloc(c2_len * sizeof(float));
    lb_cap_t *c = heap_caps_calloc(1, sizeof(lb_cap_t), MALLOC_CAP_INTERNAL);
    int16_t *rec = heap_caps_calloc(total + FS / 2, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    bool cbs = false;
    if (!play || !rec || !ref1 || !ref2 || !c) {
        lab_fail(ctx, "out of memory");
        goto out;
    }
    make_chirp(ref1, play + c1_at, c1_len, 1000, 4000);
    make_chirp(ref2, play + c2_at, c2_len, 2000, 6000);
    c->rec = rec;
    c->rec_cap = total + FS / 2;
    if (lb_callbacks(tx, rx, c) != ESP_OK) {
        lab_fail(ctx, "could not attach the I2S callbacks");
        goto out;
    }
    cbs = true;
    // Let the restarted stream settle on silence, then record every block while playing.
    size_t io;
    for (int i = 0; i < 10; i++) bsp_i2s_write(play, chunk * sizeof(int16_t), &io, 100);
    c->armed = true;
    uint32_t tx_ovf0 = lab_hw_audio_tx_ovf();
    int64_t t_write1 = 0;
    for (int n = 0; n + chunk <= total && !lab_stopping(ctx); n += chunk) {
        bsp_i2s_write(play + n, chunk * sizeof(int16_t), &io, 100);
        if (!t_write1 && n + chunk > c1_at) t_write1 = esp_timer_get_time();  // the write that queued sound 1
    }
    uint32_t tx_ovf = lab_hw_audio_tx_ovf() - tx_ovf0;
    vTaskDelay(pdMS_TO_TICKS(150));  // the last queued audio plays out and comes back
    c->armed = false;
    lb_callbacks(tx, rx, NULL);
    cbs = false;
    if (lab_stopping(ctx)) goto out;

    int k1 = -1, k2 = -1;
    double e1 = lb_emit_time(c, play, c1_at, 0, &k1);
    // Sound 2 is the next loud block after sound 1's blocks (at least 20 silent blocks = 300 ms later).
    int k_after = k1;
    while (k_after >= 0 && k_after < c->ntx && c->tx_nz[k_after] >= 0) k_after++;
    double e2 = k_after >= 0 ? lb_emit_time(c, play, c2_at, k_after, &k2) : -1;
    int j1 = e1 > 0 ? lb_rx_index(c, e1) : -1, j2 = e2 > 0 ? lb_rx_index(c, e2) : -1;
    if (e1 < 0 || e2 < 0 || j1 < 0 || j2 < 0) {
        lab_fail(ctx, "sounds not found in the DMA timestamps (TX blocks %d, RX blocks %d)", c->ntx, c->nrx);
        goto out;
    }
    int span1 = search, span2 = search;
    if (j1 + span1 + c1_len > c->rec_n) span1 = c->rec_n - c1_len - j1;
    if (j2 + span2 + c2_len > c->rec_n) span2 = c->rec_n - c2_len - j2;
    if (span1 <= 0 || span2 <= 0) {
        lab_fail(ctx, "recording too short");
        goto out;
    }
    double snr1, snr2;
    int lag1 = xcorr_find(ref1, c1_len, rec, j1, span1, &snr1);
    int lag2 = xcorr_find(ref2, c2_len, rec, j2, span2, &snr2);
    double lat1 = (lb_rx_time(c, lag1) - e1) / 1000.0, lat2 = (lb_rx_time(c, lag2) - e2) / 1000.0;
    ESP_LOGI("loopback", "TX blocks %d (%d samples, %.2f ms apart), RX blocks %d (%d samples, %.2f ms apart)",
             c->ntx, c->tx_len[0], c->ntx > 1 ? (c->tx_t[c->ntx - 1] - c->tx_t[0]) / 1000.0 / (c->ntx - 1) : 0,
             c->nrx, c->rx_len[0], c->nrx > 1 ? (c->rx_t[c->nrx - 1] - c->rx_t[0]) / 1000.0 / (c->nrx - 1) : 0);
    lab_metric(ctx, "round_trip_latency", lat1, "ms", "lower");
    lab_metric(ctx, "correlation_snr", snr1, "dB", "higher");
    lab_metric(ctx, "click_latency", lat2, "ms", "lower");
    lab_metric(ctx, "click_snr", snr2, "dB", "higher");
    lab_metric(ctx, "latency_difference", lat2 - lat1, "ms", NULL);
    lab_metric(ctx, "output_queue", (e1 - t_write1) / 1000.0, "ms", NULL);
    lab_metric(ctx, "tx_underrun_blocks", tx_ovf, "", "lower");
    if (snr1 < 10) {
        lab_fail(ctx, "chirp not clearly detected (SNR %.1f dB); is the speaker muted or blocked?", snr1);
    } else if (snr2 < 10) {
        lab_fail(ctx, "click not clearly detected (SNR %.1f dB)", snr2);
    }
    lab_notef(ctx, "Latency = sound leaving the I2S DMA -> codec -> speaker -> air -> mic -> codec -> arriving in RX DMA, "
              "timed from DMA-block interrupts. output_queue = how long audio written by software waits before it plays "
              "(the I2S DMA ring, BSP_I2S_DMA_DESC_NUM x FRAME_NUM). Sounds: 100 ms chirp 1-4 kHz, then 20 ms chirp 2-6 kHz 0.5 s later.");
out:
    if (cbs) lb_callbacks(tx, rx, NULL);
    free(play);
    free(rec);
    free(ref1);
    free(ref2);
    free(c);
}

// ---------------------------------------------------------------- sd.rw

static void t_sd_rw(lab_ctx_t *ctx)
{
    if (!bsp_sdcard_is_inserted()) {
        lab_skip(ctx, "No microSD card inserted.");
        return;
    }
    static bool mounted;
    if (!mounted) {
        if (bsp_sdcard_init_default() != ESP_OK) {
            lab_fail(ctx, "mount failed (card must be FAT32)");
            return;
        }
        mounted = true;
    }
    const int mb = lab_arg_int(ctx, "mb");
    const size_t blk = 32 * 1024;
    uint8_t *buf = heap_caps_malloc(blk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) {
        lab_fail(ctx, "out of memory");
        return;
    }
    for (size_t i = 0; i < blk; i++) buf[i] = (uint8_t)(i * 31);
    const char *path = DRV_BASE_PATH_SD "/labtest.bin";
    const int blocks = mb * 1024 * 1024 / blk;
    FILE *f = fopen(path, "wb");
    if (!f) {
        lab_fail(ctx, "cannot create %s", path);
        free(buf);
        return;
    }
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < blocks && !lab_stopping(ctx); i++) {
        if (fwrite(buf, 1, blk, f) != blk) {
            lab_fail(ctx, "write error at block %d (card full?)", i);
            break;
        }
        if (i % 32 == 0) lab_progress(ctx, i * 50 / blocks, "writing");
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    double ws = (esp_timer_get_time() - t0) / 1e6;
    f = fopen(path, "rb");
    t0 = esp_timer_get_time();
    int bad = 0, read_blocks = 0;
    while (f && fread(buf, 1, blk, f) == blk) {
        if (buf[100] != (uint8_t)(100 * 31)) bad++;
        if (++read_blocks % 32 == 0) lab_progress(ctx, 50 + read_blocks * 50 / blocks, "reading");
    }
    double rs = (esp_timer_get_time() - t0) / 1e6;
    if (f) fclose(f);
    unlink(path);
    free(buf);
    lab_metric(ctx, "write", mb / ws, "MB/s", "higher");
    lab_metric(ctx, "read", (double)read_blocks * blk / (1024 * 1024) / rs, "MB/s", "higher");
    if (bad) lab_fail(ctx, "%d blocks read back corrupted", bad);
    lab_notef(ctx, "%d MB sequential, 32 KB blocks, SPI mode.", mb);
}

// ---------------------------------------------------------------- Himax (SSCMA over SPI)

static sscma_client_handle_t s_sscma;
static SemaphoreHandle_t s_cam_lock;

typedef struct {
    lab_ctx_t *ctx;
    volatile int events;
    double perf_sum[3];
    int perf_n;
    char *latest_img;      // base64 JPEG, owned, guarded by s_cam_lock
    int latest_len;
    cJSON *latest_boxes;   // owned, guarded by s_cam_lock
    cJSON *latest_faces;   // face mode: data.faces (owned, guarded by s_cam_lock)
    int faces_seq;         // bumps on every face-mode result
    int res_w, res_h;      // face mode: data.resolution (box coordinate space)
    bool want_images;
    cJSON *latest_raw;     // himax.caps: the whole "data" of the latest result (image dropped), owned
    bool want_raw;
    volatile int seq;      // bumped under s_cam_lock once a result's data is stored (events is bumped before)
    int replaced;          // images overwritten before anyone took them
    int64_t img_us;        // when latest_img was stored
    double age_ms_sum;     // lab_himax_next: how old each image was when taken
    int taken;
    int64_t ev_last_us;    // when the previous event reached this callback
    uint16_t ev_gap[41];   // gaps between events as they reach this callback, 5 ms bins (40 = 200 ms or more)
} cam_state_t;

static cam_state_t *volatile s_cam;
static bool himax_init_quiet(void);
static bool hx_ensure_default_model(void);
static void cam_begin(cam_state_t *st, lab_ctx_t *ctx, bool images);
static void cam_end(cam_state_t *st);

static void sscma_on_event(sscma_client_handle_t client, const sscma_client_reply_t *reply, void *user)
{
    (void)client; (void)user;
    cam_state_t *st = s_cam;
    if (!st) return;
    st->events++;
    const int64_t now_us = esp_timer_get_time();
    if (st->ev_last_us) {
        const int bin = (int)((now_us - st->ev_last_us) / 5000);
        st->ev_gap[bin < 40 ? bin : 40]++;
    }
    st->ev_last_us = now_us;
    cJSON *data = cJSON_GetObjectItem(reply->payload, "data");
    cJSON *perf = cJSON_GetObjectItem(data, "perf");
    if (cJSON_IsArray(perf) && cJSON_GetArraySize(perf) >= 3) {
        for (int i = 0; i < 3; i++) st->perf_sum[i] += cJSON_GetArrayItem(perf, i)->valuedouble;
        st->perf_n++;
    }
    cJSON *boxes = cJSON_GetObjectItem(data, "boxes");
    char *img = NULL;
    int img_len = 0;
    if (st->want_images) {
        sscma_utils_fetch_image_from_reply(reply, &img, &img_len);
    }
    // Face mode (sscma_face) omits "faces" when nobody is in frame: treat that as an empty list so
    // the camera view keeps updating. It reports at most one (the best) face per frame.
    cJSON *faces = cJSON_GetObjectItem(data, "faces");
    const cJSON *mode = cJSON_GetObjectItem(data, "mode");
    cJSON *empty = NULL;
    if (!faces && cJSON_IsString(mode) && !strcmp(mode->valuestring, "face")) faces = empty = cJSON_CreateArray();
    xSemaphoreTake(s_cam_lock, portMAX_DELAY);
    if (boxes) {
        cJSON_Delete(st->latest_boxes);
        st->latest_boxes = cJSON_Duplicate(boxes, true);
    }
    const cJSON *res = cJSON_GetObjectItem(data, "resolution");
    if (cJSON_IsArray(res) && cJSON_GetArraySize(res) >= 2) {
        st->res_w = cJSON_GetArrayItem(res, 0)->valueint;
        st->res_h = cJSON_GetArrayItem(res, 1)->valueint;
    }
    if (faces) {
        cJSON_Delete(st->latest_faces);
        st->latest_faces = cJSON_Duplicate(faces, true);
        st->faces_seq++;
    }
    cJSON_Delete(empty);
    if (st->want_raw && data) {
        // Drop the image from the reply before copying: duplicating a 30-60 KB base64 string per frame only to
        // delete it again cost real time at 416/480 px. The library frees the reply after this callback.
        cJSON_DeleteItemFromObject(data, "image");
        cJSON_Delete(st->latest_raw);
        st->latest_raw = cJSON_Duplicate(data, true);
    }
    if (img) {
        if (st->latest_img) st->replaced++;
        st->img_us = esp_timer_get_time();
        free(st->latest_img);
        st->latest_img = img;
        st->latest_len = img_len;
    }
    st->seq++;
    xSemaphoreGive(s_cam_lock);
}

static bool himax_init(lab_ctx_t *ctx)
{
    if (s_sscma) return true;
    if (!s_cam_lock) s_cam_lock = xSemaphoreCreateMutex();
    s_sscma = bsp_sscma_client_init();
    if (!s_sscma) {
        lab_fail(ctx, "bsp_sscma_client_init failed");
        return false;
    }
    const sscma_client_callback_t cb = {.on_event = sscma_on_event};
    sscma_client_register_callback(s_sscma, &cb, NULL);
    if (sscma_client_init(s_sscma) != ESP_OK) {
        lab_fail(ctx, "sscma_client_init failed (see SDK issue #69 if built with -Os)");
        s_sscma = NULL;
        return false;
    }
    return true;
}

// himax_init without failing a test (burn-in runs the NPU as a side load).
static bool himax_init_quiet(void)
{
    if (s_sscma) return true;
    if (!s_cam_lock) s_cam_lock = xSemaphoreCreateMutex();
    s_sscma = bsp_sscma_client_init();
    if (!s_sscma) return false;
    const sscma_client_callback_t cb = {.on_event = sscma_on_event};
    sscma_client_register_callback(s_sscma, &cb, NULL);
    if (sscma_client_init(s_sscma) != ESP_OK) {
        s_sscma = NULL;
        return false;
    }
    return true;
}

// What the HX6538's firmware offers: models, sensors and their modes, algorithms, triggers. Raw AT replies go
// into the result's data, so new demos can be designed around what is really there.
static void t_himax_caps(lab_ctx_t *ctx)
{
    if (!himax_init(ctx)) return;
    static const char *const cmds[] = {"AT+MODELS?\r\n", "AT+MODEL?\r\n", "AT+SENSORS?\r\n", "AT+SENSOR?\r\n",
                                       "AT+ALGOS?\r\n", "AT+ACTION?\r\n", "AT+TSCORE?\r\n", "AT+TIOU?\r\n",
                                       "AT+STAT?\r\n", "AT+LED?\r\n"};
    cJSON *d = cJSON_CreateObject();
    int ok = 0;
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        sscma_client_reply_t reply = {0};
        char key[24];
        snprintf(key, sizeof(key), "%.*s", (int)(strcspn(cmds[i] + 3, "?") ), cmds[i] + 3);
        if (sscma_client_request(s_sscma, cmds[i], &reply, true, pdMS_TO_TICKS(2000)) == ESP_OK && reply.payload) {
            cJSON_AddItemToObject(d, key, cJSON_Duplicate(reply.payload, true));
            ok++;
        } else {
            cJSON_AddNullToObject(d, key);
        }
        sscma_client_reply_clear(&reply);
    }
    // Each stored model: switch to it, read its name and classes, and keep one raw result (what keys it returns:
    // boxes, classes, points, keypoints...). Then switch back to the one that was active.
    cJSON *models = cJSON_AddArrayToObject(d, "model_probe");
    int active = -1;
    sscma_client_model_t *cur = NULL;
    if (sscma_client_get_model(s_sscma, &cur, false) == ESP_OK && cur) active = cur->id;
    for (int id = 1; id <= 4 && !lab_stopping(ctx); id++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddNumberToObject(m, "id", id);
        cJSON_AddItemToArray(models, m);
        if (sscma_client_set_model(s_sscma, id) != ESP_OK) {
            cJSON_AddStringToObject(m, "error", "set_model failed");
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(300));
        sscma_client_model_t *info = NULL;
        if (sscma_client_get_model(s_sscma, &info, false) == ESP_OK && info) {
            cJSON_AddStringToObject(m, "name", info->name ? info->name : "");
            cJSON_AddStringToObject(m, "version", info->ver ? info->ver : "");
            cJSON_AddStringToObject(m, "uuid", info->uuid ? info->uuid : "");
            cJSON *cls = cJSON_AddArrayToObject(m, "classes");
            for (int i = 0; i < SSCMA_CLIENT_MODEL_MAX_CLASSES && info->classes[i]; i++)
                cJSON_AddItemToArray(cls, cJSON_CreateString(info->classes[i]));
        }
        cam_state_t st;
        cam_begin(&st, ctx, false);
        st.want_raw = true;
        int64_t t0 = esp_timer_get_time();
        if (sscma_client_invoke(s_sscma, 5, false, false) == ESP_OK) {
            while (st.events < 5 && esp_timer_get_time() - t0 < 4000000) vTaskDelay(pdMS_TO_TICKS(20));
        }
        double secs = (esp_timer_get_time() - t0) / 1e6;
        xSemaphoreTake(s_cam_lock, portMAX_DELAY);
        if (st.latest_raw) cJSON_AddItemToObject(m, "result", cJSON_Duplicate(st.latest_raw, true));
        xSemaphoreGive(s_cam_lock);
        cJSON_AddNumberToObject(m, "results", st.events);
        cJSON_AddNumberToObject(m, "results_per_s", st.events / secs);
        cam_end(&st);
    }
    if (active > 0) sscma_client_set_model(s_sscma, active);
    lab_set_data(ctx, "himax_caps", d);
    lab_metric(ctx, "queries_answered", ok, "", NULL);
    lab_notef(ctx, "Raw AT replies (models, sensors, algorithms, actions, thresholds) are in the result's data.");
}

static void t_himax_info(lab_ctx_t *ctx)
{
    if (!himax_init(ctx)) return;
    sscma_client_info_t *info = NULL;
    if (sscma_client_get_info(s_sscma, &info, false) != ESP_OK || !info) {
        lab_fail(ctx, "AT+INFO query failed");
        return;
    }
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "id", info->id ? info->id : "");
    cJSON_AddStringToObject(d, "name", info->name ? info->name : "");
    cJSON_AddStringToObject(d, "hw_ver", info->hw_ver ? info->hw_ver : "");
    cJSON_AddStringToObject(d, "sw_ver", info->sw_ver ? info->sw_ver : "");
    cJSON_AddStringToObject(d, "fw_ver", info->fw_ver ? info->fw_ver : "");
    sscma_client_model_t *model = NULL;
    if (sscma_client_get_model(s_sscma, &model, false) == ESP_OK && model) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddNumberToObject(m, "id", model->id);
        cJSON_AddStringToObject(m, "name", model->name ? model->name : "");
        cJSON_AddStringToObject(m, "version", model->ver ? model->ver : "");
        cJSON *cls = cJSON_AddArrayToObject(m, "classes");
        for (int i = 0; i < SSCMA_CLIENT_MODEL_MAX_CLASSES && model->classes[i]; i++) {
            cJSON_AddItemToArray(cls, cJSON_CreateString(model->classes[i]));
        }
        cJSON_AddItemToObject(d, "model", m);
    } else {
        lab_notef(ctx, "No model info (no model loaded?).");
    }
    lab_set_data(ctx, "himax", d);
    lab_notef(ctx, "HX6538 firmware %s.", info->fw_ver ? info->fw_ver : "?");
}

static void cam_begin(cam_state_t *st, lab_ctx_t *ctx, bool images)
{
    memset(st, 0, sizeof(*st));
    st->ctx = ctx;
    st->want_images = images;
    s_cam = st;
}

static void cam_end(cam_state_t *st)
{
    sscma_client_break(s_sscma);
    s_cam = NULL;
    vTaskDelay(pdMS_TO_TICKS(50));
    xSemaphoreTake(s_cam_lock, portMAX_DELAY);
    free(st->latest_img);
    cJSON_Delete(st->latest_boxes);
    cJSON_Delete(st->latest_faces);
    cJSON_Delete(st->latest_raw);
    st->latest_raw = NULL;
    st->latest_img = NULL;
    st->latest_boxes = NULL;
    st->latest_faces = NULL;
    xSemaphoreGive(s_cam_lock);
}

static void t_himax_invoke(lab_ctx_t *ctx)
{
    if (!himax_init(ctx)) return;
    const int frames = lab_arg_int(ctx, "frames");
    cam_state_t st;
    cam_begin(&st, ctx, false);
    int64_t t0 = esp_timer_get_time();
    if (sscma_client_invoke(s_sscma, frames, false, false) != ESP_OK) {
        lab_fail(ctx, "AT+INVOKE failed");
        cam_end(&st);
        return;
    }
    int64_t deadline = t0 + 60 * 1000000LL;
    int last_reported = -1;
    while (st.events < frames && !lab_stopping(ctx) && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(20));
        if (st.events / 10 != last_reported) {
            last_reported = st.events / 10;
            lab_progress(ctx, st.events * 100 / frames, "invoking");
        }
    }
    double secs = (esp_timer_get_time() - t0) / 1e6;
    int got = st.events;
    cam_end(&st);
    if (got == 0) {
        lab_fail(ctx, "no inference results within 60 s");
        return;
    }
    lab_metric(ctx, "rate", got / secs, "inferences/s", "higher");
    lab_metric(ctx, "end_to_end", secs * 1000 / got, "ms", "lower");
    if (st.perf_n) {
        lab_metric(ctx, "preprocess", st.perf_sum[0] / st.perf_n, "ms", "lower");
        lab_metric(ctx, "inference", st.perf_sum[1] / st.perf_n, "ms", "lower");
        lab_metric(ctx, "postprocess", st.perf_sum[2] / st.perf_n, "ms", "lower");
    } else {
        lab_notef(ctx, "Chip did not report per-stage perf.");
    }
    lab_notef(ctx, "%d results, no images transferred.", got);
}

// max_px: the output buffer's size in pixels. The size is checked from the header BEFORE decoding: callers used
// to compare w * h afterwards, by which time a 640x480 frame would already have overrun a 480x480 buffer.
// Which JPEG decoder lab_himax_decode uses: 0 Seeed's esp_jpeg_simd, 1 Espressif's esp_new_jpeg, 2 the same in block
// mode (jpeg_new.c, only in LAB_NEW_JPEG=1 builds). Set by toy.mirror's "decoder" arg (experiment, 2026-11-20).
int g_lab_jpeg_impl;

static int jpeg_decode(const uint8_t *in, int len, uint8_t *out, size_t max_px, int *w, int *h)
{
#if LAB_NEW_JPEG
    if (g_lab_jpeg_impl) return lab_jpeg_new_decode(in, len, out, max_px, w, h, g_lab_jpeg_impl == 2);
#endif
    jpeg_dec_config_t cfg = {.output_type = JPEG_RAW_TYPE_RGB565_BE, .rotate = JPEG_ROTATE_0D};
    jpeg_dec_handle_t dec = jpeg_dec_open(&cfg);
    if (!dec) return -1;
    jpeg_dec_io_t io = {.inbuf = (uint8_t *)in, .inbuf_len = len};
    jpeg_dec_header_info_t hdr;
    int ret = jpeg_dec_parse_header(dec, &io, &hdr);
    if (ret >= 0 && (size_t)hdr.width * hdr.height > max_px) ret = -1;
    if (ret >= 0) {
        *w = hdr.width;
        *h = hdr.height;
        io.outbuf = out;
        int used = io.inbuf_len - io.inbuf_remain;
        io.inbuf = (uint8_t *)in + used;
        io.inbuf_len = io.inbuf_remain;
        ret = jpeg_dec_process(dec, &io);
    }
    jpeg_dec_close(dec);
    return ret;
}

// SSCMA reports each box as [x, y, w, h, score, target] (AT protocol doc, "Box Type").
// WLP sends objects. x/y is the box CENTRE: verified on hardware 2026-11-19 (stock pet-detection model,
// a "person" box drawn centre-based framed the face exactly; top-left-based was offset by half a box).
static cJSON *boxes_to_objects(const cJSON *arr)
{
    cJSON *out = cJSON_CreateArray();
    const cJSON *b;
    cJSON_ArrayForEach(b, arr) {
        if (!cJSON_IsArray(b) || cJSON_GetArraySize(b) < 6) continue;
        cJSON *o = cJSON_CreateObject();
        const char *k[] = {"x", "y", "w", "h", "score", "target"};
        for (int i = 0; i < 6; i++) cJSON_AddNumberToObject(o, k[i], cJSON_GetArrayItem(b, i)->valuedouble);
        cJSON_AddItemToArray(out, o);
    }
    return out;
}

// Detection results only (no images): what toy.eyes and toy.stress use. Without JPEGs to send and decode the
// HX6538 just runs its model. Sends "boxes" events if asked. Returns the number of results (-1 on failure).
int lab_himax_boxes(lab_ctx_t *ctx, bool send_events, volatile bool *halt, volatile uint32_t *live, bool quiet)
{
    if (quiet ? !himax_init_quiet() : !himax_init(ctx)) return -1;
    if (!hx_ensure_default_model() && !quiet)
        lab_notef(ctx, "Could not select model %d; using the chip's current model.", LAB_HIMAX_DEFAULT_MODEL);
    cam_state_t st;
    cam_begin(&st, ctx, false);
    sscma_client_set_sensor(s_sscma, 1, 0, true);  // 240x240
    vTaskDelay(pdMS_TO_TICKS(50));
    if (sscma_client_invoke(s_sscma, -1, false, false) != ESP_OK) {
        if (!quiet) lab_fail(ctx, "AT+INVOKE failed");
        cam_end(&st);
        return -1;
    }
    int seen = 0;
    while (!lab_stopping(ctx) && !(halt && *halt)) {
        if (st.events == seen) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (live) *live += st.events - seen;
        seen = st.events;
        xSemaphoreTake(s_cam_lock, portMAX_DELAY);
        cJSON *boxes = st.latest_boxes;
        st.latest_boxes = NULL;
        xSemaphoreGive(s_cam_lock);
        if (send_events) {
            cJSON *ev = lab_event_new(ctx, "boxes");
            cJSON_AddNumberToObject(ev, "frame", seen);
            cJSON_AddNumberToObject(ev, "w", 240);
            cJSON_AddNumberToObject(ev, "h", 240);
            cJSON_AddItemToObject(ev, "boxes", boxes ? boxes_to_objects(boxes) : cJSON_CreateArray());
            lab_event_send(ev);
        }
        cJSON_Delete(boxes);
    }
    cam_end(&st);
    return seen;
}

static void t_himax_camera(lab_ctx_t *ctx)
{
    if (!himax_init(ctx)) return;
    const size_t max_px = 480 * 480;
    // Two decode buffers: the UI shows one while the next frame decodes into the other.
    uint8_t *rgb[2] = {heap_caps_aligned_alloc(16, max_px * 2, MALLOC_CAP_SPIRAM),
                       heap_caps_aligned_alloc(16, max_px * 2, MALLOC_CAP_SPIRAM)};
    uint8_t *jpg = heap_caps_malloc(96 * 1024, MALLOC_CAP_SPIRAM);
    if (!rgb[0] || !rgb[1] || !jpg) {
        lab_fail(ctx, "out of PSRAM");
        free(rgb[0]);
        free(rgb[1]);
        free(jpg);
        return;
    }
    // Images go to the host only when a host started the run: at 115200 baud a frame takes
    // seconds, which would throttle the on-screen view for no one.
    const bool to_host = lab_is_remote(ctx);
    if (!hx_ensure_default_model())
        lab_notef(ctx, "Could not select model %d; using the chip's current model.", LAB_HIMAX_DEFAULT_MODEL);
    cam_state_t st;
    cam_begin(&st, ctx, true);
    sscma_client_set_sensor(s_sscma, 1, 0, true);  // opt 0 = 240x240 (fastest)
    vTaskDelay(pdMS_TO_TICKS(50));
    if (sscma_client_invoke(s_sscma, -1, false, true) != ESP_OK) {
        lab_fail(ctx, "AT+INVOKE failed");
        goto out;
    }
    int64_t t0 = esp_timer_get_time();
    int frames_sent = 0, buf_i = 0;
    double jpeg_bytes = 0, decode_ms = 0;
    while (!lab_stopping(ctx) && esp_timer_get_time() - t0 < 120 * 1000000LL) {
        char *b64 = NULL;
        int b64_len = 0;
        cJSON *boxes = NULL;
        xSemaphoreTake(s_cam_lock, portMAX_DELAY);
        if (st.latest_img) {
            b64 = st.latest_img;
            b64_len = st.latest_len;
            st.latest_img = NULL;
            boxes = st.latest_boxes;
            st.latest_boxes = NULL;
        }
        xSemaphoreGive(s_cam_lock);
        if (!b64) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        // Decode and show on the device (the UI draws the boxes from the event below).
        size_t jlen = 0;
        int w = 0, h = 0;
        if (mbedtls_base64_decode(jpg, 96 * 1024, &jlen, (const unsigned char *)b64, b64_len) == 0) {
            jpeg_bytes += jlen;
            int64_t d0 = esp_timer_get_time();
            if (jpeg_decode(jpg, jlen, rgb[buf_i], max_px, &w, &h) >= 0) {
                decode_ms += (esp_timer_get_time() - d0) / 1000.0;
                lab_ui_port_camera_frame(rgb[buf_i], w, h);
                buf_i ^= 1;
            }
        }
        cJSON *ev = lab_event_new(ctx, "boxes");
        cJSON_AddNumberToObject(ev, "frame", frames_sent);
        cJSON_AddNumberToObject(ev, "w", w ? w : 240);
        cJSON_AddNumberToObject(ev, "h", h ? h : 240);
        cJSON_AddItemToObject(ev, "boxes", boxes ? boxes_to_objects(boxes) : cJSON_CreateArray());
        cJSON_Delete(boxes);
        lab_event_send(ev);
        if (to_host) lab_blob_send_b64(ctx, "jpeg", frames_sent, "image/jpeg", b64, b64_len);
        free(b64);
        frames_sent++;
    }
    double secs = (esp_timer_get_time() - t0) / 1e6;
    if (frames_sent) {
        lab_metric(ctx, "fps_delivered", frames_sent / secs, "frames/s", "higher");
        lab_metric(ctx, "fps_from_chip", st.events / secs, "frames/s", "higher");
        lab_metric(ctx, "avg_jpeg", jpeg_bytes / frames_sent / 1024, "KB", NULL);
        lab_metric(ctx, "jpeg_decode", decode_ms / frames_sent, "ms", "lower");
        lab_notef(ctx, to_host ? "Delivered fps is limited by the host link; chip fps counts every result."
                               : "Started on the device: frames shown on screen only (not sent to a host).");
    } else {
        lab_fail(ctx, "no frames received");
    }
out:
    cam_end(&st);
    lab_ui_port_camera_frame(NULL, 0, 0);  // detach before freeing the buffers
    free(rgb[0]);
    free(rgb[1]);
    free(jpg);
}

// ---------------------------------------------------------------- Himax streams for the Toybox
// tests_himax_toys.c runs other stored models, other sensor modes and raw frames (AT+SAMPLE). One stream at a time
// (the chip runs one command). lab_himax_end() always puts the chip back the way himax.camera and toy.eyes expect
// it: LAB_HIMAX_DEFAULT_MODEL (person) at 240x240. The state is static because the stream outlives each call.

#define HX_JPG_MAX (96 * 1024)  // CONFIG_SSCMA_RX_BUFFER_SIZE: no base64 image larger than this ever arrives

static cam_state_t s_hx;
static bool s_hx_on, s_hx_model_switched, s_hx_sensor_changed;
static int s_hx_seen;
static int64_t s_hx_t0, s_hx_first_us;
static uint8_t *s_hx_jpg;  // base64-decoded JPEG scratch in PSRAM (image modes only)

static bool hx_model_is(int id)
{
    sscma_client_model_t *m = NULL;
    return sscma_client_get_model(s_sscma, &m, false) == ESP_OK && m && m->id == id;
}

// AT+MODEL=2, read back (the reply alone has said OK for a model that then didn't run), once more if needed.
static bool hx_restore_model(void)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (sscma_client_set_model(s_sscma, LAB_HIMAX_DEFAULT_MODEL) == ESP_OK && hx_model_is(LAB_HIMAX_DEFAULT_MODEL))
            return true;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return false;
}

// The chip keeps its selected model across resets (checked 2026-11-20: model 3 was still active after an ESP32
// reset), so a toy that died mid-run would leave toy.eyes and himax.camera on the wrong model. They call this
// first: one AT+MODEL? query, and a switch only when needed.
static bool hx_ensure_default_model(void)
{
    return hx_model_is(LAB_HIMAX_DEFAULT_MODEL) || hx_restore_model();
}

static int s_hx_vts_restore = -1;  // frame length to put back in lab_himax_end (-1 = untouched)

bool lab_himax_reg_get(uint16_t addr, uint8_t *val)
{
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+GETREG=\"%04X\"\r\n", addr);
    sscma_client_reply_t reply = {0};
    bool ok = false;
    if (sscma_client_request(s_sscma, cmd, &reply, true, pdMS_TO_TICKS(1000)) == ESP_OK && reply.payload) {
        const cJSON *c = cJSON_GetObjectItem(reply.payload, "code"), *d = cJSON_GetObjectItem(reply.payload, "data");
        if (cJSON_IsNumber(c) && c->valueint == 0 && cJSON_IsNumber(d)) {
            *val = (uint8_t)d->valueint;
            ok = true;
        }
    }
    sscma_client_reply_clear(&reply);
    return ok;
}

bool lab_himax_reg_set(uint16_t addr, uint8_t val)
{
    char cmd[40];
    snprintf(cmd, sizeof(cmd), "AT+SETREG=\"%04X\",\"%02X\"\r\n", addr, val);
    sscma_client_reply_t reply = {0};
    bool ok = false;
    if (sscma_client_request(s_sscma, cmd, &reply, true, pdMS_TO_TICKS(1000)) == ESP_OK && reply.payload) {
        const cJSON *c = cJSON_GetObjectItem(reply.payload, "code");
        ok = cJSON_IsNumber(c) && c->valueint == 0;
    }
    sscma_client_reply_clear(&reply);
    return ok;
}

int lab_himax_reg_get16(uint16_t addr)
{
    uint8_t hi, lo;
    return lab_himax_reg_get(addr, &hi) && lab_himax_reg_get(addr + 1, &lo) ? (hi << 8) | lo : -1;
}

// Writes the frame length and reads it back; one retry (a register read failed in ~3 of 45 Camera FX runs).
static bool hx_set_vts(int vts)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (lab_himax_reg_set(0x380e, (vts >> 8) & 0xff) && lab_himax_reg_set(0x380f, vts & 0xff) &&
            lab_himax_reg_get16(0x380e) == vts)
            return true;
    }
    return false;
}

bool lab_himax_begin(lab_ctx_t *ctx, const lab_hx_cfg_t *cfg, lab_hx_info_t *info)
{
    memset(info, 0, sizeof(*info));
    if (s_hx_on) {
        lab_fail(ctx, "a Himax stream is already open");
        return false;
    }
    if (!himax_init(ctx)) return false;
    s_hx_on = true;  // from here on, every exit goes through lab_himax_end, which restores the default model
    s_hx_model_switched = s_hx_sensor_changed = false;
    if (cfg->mode != LAB_HX_BOXES && !(s_hx_jpg = heap_caps_malloc(HX_JPG_MAX, MALLOC_CAP_SPIRAM))) {
        lab_fail(ctx, "out of PSRAM");
        goto fail;
    }
    // Already loaded (visitors asks for the default model, which is the usual state): skip the switch and the restore.
    if (cfg->model > 0 && !hx_model_is(cfg->model)) {
        s_hx_model_switched = true;
        const int64_t t = esp_timer_get_time();
        const esp_err_t e = sscma_client_set_model(s_sscma, cfg->model);
        info->model_switch_ms = (esp_timer_get_time() - t) / 1000.0;
        if (e != ESP_OK) {
            lab_fail(ctx, "AT+MODEL=%d failed", cfg->model);
            goto fail;
        }
    }
    if (cfg->mode != LAB_HX_SAMPLE) {
        // Class names come from the chip (target index -> name), not from a table here.
        sscma_client_model_t *m = NULL;
        if (sscma_client_get_model(s_sscma, &m, false) == ESP_OK && m) {
            info->model_id = m->id;
            snprintf(info->model_name, sizeof(info->model_name), "%s", m->name ? m->name : "");
            for (int i = 0; i < SSCMA_CLIENT_MODEL_MAX_CLASSES && i < LAB_HX_MAX_CLASSES && m->classes[i]; i++) {
                snprintf(info->classes[i], sizeof(info->classes[i]), "%s", m->classes[i]);
                info->n_classes = i + 1;
            }
        }
        if (cfg->model > 0 && info->model_id != cfg->model) {
            lab_fail(ctx, "model %d did not load (the chip reports model %d)", cfg->model, info->model_id);
            goto fail;
        }
    }
    s_hx_sensor_changed = cfg->sensor_opt != 0;
    if (sscma_client_set_sensor(s_sscma, 1, cfg->sensor_opt, true) != ESP_OK) {
        lab_fail(ctx, "AT+SENSOR=1,1,%d failed", cfg->sensor_opt);
        goto fail;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    info->vts_before = lab_himax_reg_get16(0x380e);
    if (info->vts_before < 0) info->vts_before = lab_himax_reg_get16(0x380e);  // one retry
    if (cfg->vts > 0 && cfg->vts != info->vts_before) {
        // Without the old value there's nothing safe to put back, so the stream runs at whatever the sensor has.
        if (info->vts_before < 0) {
            if (cfg->vts_required) {
                lab_fail(ctx, "could not read the sensor's frame length (AT+GETREG)");
                goto fail;
            }
            lab_notef(ctx, "Couldn't read the camera sensor's frame length, so it was left alone for this run.");
        } else {
            s_hx_vts_restore = info->vts_before;
            if (hx_set_vts(cfg->vts)) {
                info->vts_set = cfg->vts;
            } else if (cfg->vts_required) {
                lab_fail(ctx, "could not set the sensor's frame length to %d lines (AT+SETREG)", cfg->vts);
                goto fail;
            } else {
                lab_notef(ctx, "Couldn't set the camera sensor's frame length to %d lines; ran at %d.", cfg->vts,
                          info->vts_before);
            }
        }
    }
    cam_begin(&s_hx, ctx, cfg->mode != LAB_HX_BOXES);
    s_hx.want_raw = true;  // the latest result's data minus the image: lab_himax_raw() reports what keys it has
    s_hx_seen = 0;
    s_hx_first_us = 0;
    s_hx_t0 = esp_timer_get_time();
    const esp_err_t e = cfg->mode == LAB_HX_SAMPLE ? sscma_client_sample(s_sscma, -1)
                                                   : sscma_client_invoke(s_sscma, -1, false, cfg->mode == LAB_HX_IMAGES);
    if (e != ESP_OK) {
        lab_fail(ctx, cfg->mode == LAB_HX_SAMPLE ? "AT+SAMPLE failed" : "AT+INVOKE failed");
        goto fail;
    }
    return true;
fail:
    lab_himax_end(ctx);
    return false;
}

int lab_himax_next(lab_ctx_t *ctx, int timeout_ms, cJSON **boxes, char **b64, int *b64_len)
{
    if (boxes) *boxes = NULL;
    if (b64) {
        *b64 = NULL;
        *b64_len = 0;
    }
    if (!s_hx_on || s_cam != &s_hx) return 0;
    const int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        int seq = 0;
        xSemaphoreTake(s_cam_lock, portMAX_DELAY);
        if (s_hx.seq != s_hx_seen) {
            seq = s_hx_seen = s_hx.seq;
            if (boxes) {
                *boxes = s_hx.latest_boxes;
                s_hx.latest_boxes = NULL;
            }
            if (b64) {
                if (s_hx.latest_img) {
                    s_hx.age_ms_sum += (esp_timer_get_time() - s_hx.img_us) / 1000.0;
                    s_hx.taken++;
                }
                *b64 = s_hx.latest_img;
                *b64_len = s_hx.latest_len;
                s_hx.latest_img = NULL;
            }
        }
        xSemaphoreGive(s_cam_lock);
        const int64_t now = esp_timer_get_time();
        if (seq) {
            if (!s_hx_first_us) s_hx_first_us = now - s_hx_t0;
            return seq;
        }
        if (now >= until || lab_stopping(ctx)) return 0;
        vTaskDelay(pdMS_TO_TICKS(timeout_ms < 5 ? 1 : 5));
    }
}

void lab_himax_stats(lab_hx_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->results = s_hx.events;
    out->secs = (esp_timer_get_time() - s_hx_t0) / 1e6;
    out->first_result_ms = s_hx_first_us / 1000.0;
    out->replaced = s_hx.replaced;
    out->age_ms = s_hx.taken ? s_hx.age_ms_sum / s_hx.taken : 0;
    memcpy(out->ev_gap, s_hx.ev_gap, sizeof(out->ev_gap));
    for (int i = 0; i < 3 && s_hx.perf_n; i++) out->perf_ms[i] = s_hx.perf_sum[i] / s_hx.perf_n;
}

cJSON *lab_himax_raw(void)
{
    if (!s_cam_lock) return NULL;
    xSemaphoreTake(s_cam_lock, portMAX_DELAY);
    cJSON *r = s_hx.latest_raw ? cJSON_Duplicate(s_hx.latest_raw, true) : NULL;
    xSemaphoreGive(s_cam_lock);
    return r;
}

bool lab_himax_end(lab_ctx_t *ctx)
{
    if (!s_hx_on) return true;
    s_hx_on = false;
    if (s_cam == &s_hx) cam_end(&s_hx);  // AT+BREAK, then frees whatever the last result left
    bool ok = true;
    if (s_hx_vts_restore >= 0) {
        if (!hx_set_vts(s_hx_vts_restore)) {
            lab_fail(ctx, "could not put the sensor's frame length back to %d lines", s_hx_vts_restore);
            ok = false;
        }
        s_hx_vts_restore = -1;
    }
    if (s_hx_sensor_changed && sscma_client_set_sensor(s_sscma, 1, 0, true) != ESP_OK) ok = false;
    if (s_hx_model_switched && !hx_restore_model()) {
        lab_fail(ctx, "could not switch the HX6538 back to model %d; himax.camera and toy.eyes expect it",
                 LAB_HIMAX_DEFAULT_MODEL);
        ok = false;
    }
    free(s_hx_jpg);
    s_hx_jpg = NULL;
    return ok;
}

bool lab_himax_decode(const char *b64, int b64_len, uint8_t *rgb, size_t max_px, int *w, int *h, size_t *jpeg_len)
{
    size_t jlen = 0;
    if (!s_hx_jpg || mbedtls_base64_decode(s_hx_jpg, HX_JPG_MAX, &jlen, (const unsigned char *)b64, b64_len) != 0)
        return false;
    if (jpeg_len) *jpeg_len = jlen;
    return jpeg_decode(s_hx_jpg, jlen, rgb, max_px, w, h) >= 0;
}

cJSON *lab_himax_box_objects(const cJSON *boxes) { return boxes ? boxes_to_objects(boxes) : cJSON_CreateArray(); }

// ---------------------------------------------------------------- face ID (needs sscma_face Himax firmware)
// Protocol (suharvest/sscma-example-we2, app sscma_face): AT+FACE=1 switches INVOKE to face mode;
// each event then carries data.faces[] = {box[x,y,w,h], score, quality, landmarks[5][2], embedding[128]}.

static bool face_mode(lab_ctx_t *ctx, bool on)
{
    sscma_client_reply_t reply = {0};
    const char *cmd = on ? "AT+FACE=1\r\n" : "AT+FACE=0\r\n";
    esp_err_t e = sscma_client_request(s_sscma, cmd, &reply, true, pdMS_TO_TICKS(3000));
    int code = -1;
    if (e == ESP_OK && reply.payload) {
        cJSON *c = cJSON_GetObjectItem(reply.payload, "code");
        code = cJSON_IsNumber(c) ? c->valueint : -1;
    }
    sscma_client_reply_clear(&reply);
    if (on && code != 0) {
        if (ctx) lab_fail(ctx, "The Himax has no face mode (stock firmware?). Flash watcher-lab/himax/face-fw first (see its README).");
        return false;
    }
    return code == 0;
}

static bool face_embedding(const cJSON *face, float out[FACE_DIM])
{
    const cJSON *emb = cJSON_GetObjectItem(face, "embedding");
    if (!cJSON_IsArray(emb) || cJSON_GetArraySize(emb) != FACE_DIM) return false;
    int i = 0;
    const cJSON *v;
    cJSON_ArrayForEach(v, emb) out[i++] = (float)v->valuedouble;
    face_normalize(out);
    return true;
}

// Runs face-mode inference, showing frames on the UI, and calls on_faces() for each new result.
// Returns frames processed. on_faces returns false to stop.
typedef bool (*face_cb_t)(lab_ctx_t *ctx, const cJSON *faces, cJSON *boxes_out, void *user);

static int face_loop(lab_ctx_t *ctx, int max_s, face_cb_t on_faces, void *user, double *fps)
{
    const size_t max_px = 480 * 480;
    uint8_t *rgb[2] = {heap_caps_aligned_alloc(16, max_px * 2, MALLOC_CAP_SPIRAM),
                       heap_caps_aligned_alloc(16, max_px * 2, MALLOC_CAP_SPIRAM)};
    uint8_t *jpg = heap_caps_malloc(96 * 1024, MALLOC_CAP_SPIRAM);
    int frames = 0, buf_i = 0, seen_seq = 0;
    cam_state_t st;
    cam_begin(&st, ctx, true);
    int64_t t0 = esp_timer_get_time();
    if (!rgb[0] || !rgb[1] || !jpg) {
        lab_fail(ctx, "out of PSRAM");
        goto out;
    }
    if (sscma_client_invoke(s_sscma, -1, false, true) != ESP_OK) {
        lab_fail(ctx, "AT+INVOKE failed");
        goto out;
    }
    while (!lab_stopping(ctx) && esp_timer_get_time() - t0 < (int64_t)max_s * 1000000) {
        char *b64 = NULL;
        int b64_len = 0;
        cJSON *faces = NULL;
        xSemaphoreTake(s_cam_lock, portMAX_DELAY);
        if (st.faces_seq != seen_seq && st.latest_faces) {
            seen_seq = st.faces_seq;
            faces = st.latest_faces;
            st.latest_faces = NULL;
            b64 = st.latest_img;
            b64_len = st.latest_len;
            st.latest_img = NULL;
        }
        xSemaphoreGive(s_cam_lock);
        if (!faces) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        // sscma_face sends no image over SPI (only over UART), so usually there is no picture;
        // boxes are in the sensor's resolution.
        int w = st.res_w ? st.res_w : 240, h = st.res_h ? st.res_h : 240;
        size_t jlen = 0;
        if (b64 && mbedtls_base64_decode(jpg, 96 * 1024, &jlen, (const unsigned char *)b64, b64_len) == 0 &&
            jpeg_decode(jpg, jlen, rgb[buf_i], max_px, &w, &h) >= 0) {
            lab_ui_port_camera_frame(rgb[buf_i], w, h);
            buf_i ^= 1;
        }
        cJSON *ev = lab_event_new(ctx, "boxes");
        cJSON_AddNumberToObject(ev, "frame", frames);
        cJSON_AddNumberToObject(ev, "w", w);
        cJSON_AddNumberToObject(ev, "h", h);
        cJSON *boxes = cJSON_AddArrayToObject(ev, "boxes");
        bool more = on_faces(ctx, faces, boxes, user);
        lab_event_send(ev);
        if (b64 && lab_is_remote(ctx)) lab_blob_send_b64(ctx, "jpeg", frames, "image/jpeg", b64, b64_len);
        free(b64);
        cJSON_Delete(faces);
        frames++;
        if (!more) break;
    }
out:
    *fps = frames / ((esp_timer_get_time() - t0) / 1e6);
    cam_end(&st);
    lab_ui_port_camera_frame(NULL, 0, 0);
    free(rgb[0]);
    free(rgb[1]);
    free(jpg);
    return frames;
}

// Home sensing and the battery bench (lab_sense.c): face recognition with no test context, nothing sent to the
// host and no camera picture. cb gets every face-mode result: faces in view, and the best-matching enrolled
// person (NULL if none). similarity is that match's cosine, 0 if faces were checked and nobody matched, and
// -1 if no face in the result carried an embedding (the NPU recomputes them every 3rd frame), so "nobody
// matched" can be told apart from "not checked". Returns results processed, or < 0 if it couldn't start (-1 Himax, -2 no face mode,
// -3 out of memory, -4 AT+INVOKE). The caller must make sure no test uses the Himax meanwhile.
int lab_face_watch(volatile bool *stop, float threshold, lab_face_cb_t cb, void *user)
{
    if (!himax_init_quiet()) return -1;
    if (!face_mode(NULL, true)) return -2;
    face_db_t *db = calloc(1, sizeof(face_db_t));
    if (!db) {
        face_mode(NULL, false);
        return -3;
    }
    face_db_load(db);
    int frames = 0, seen_seq = 0;
    cam_state_t st;
    cam_begin(&st, NULL, false);
    if (sscma_client_invoke(s_sscma, -1, false, true) != ESP_OK) {
        frames = -4;
    } else {
        while (!*stop) {
            cJSON *faces = NULL;
            xSemaphoreTake(s_cam_lock, portMAX_DELAY);
            if (st.faces_seq != seen_seq && st.latest_faces) {
                seen_seq = st.faces_seq;
                faces = st.latest_faces;
                st.latest_faces = NULL;
            }
            xSemaphoreGive(s_cam_lock);
            if (!faces) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            const char *best = NULL;
            float best_sim = -1;  // stays -1 when no face in this result carried an embedding (none checked)
            const cJSON *f;
            cJSON_ArrayForEach(f, faces) {
                float emb[FACE_DIM], sim = 0;
                if (!face_embedding(f, emb)) continue;
                if (best_sim < 0) best_sim = 0;
                if (!db->count) continue;
                const int who = face_db_match(db, emb, threshold, &sim);
                if (who >= 0 && sim > best_sim) {
                    best = db->people[who].name;
                    best_sim = sim;
                }
            }
            cb(cJSON_GetArraySize(faces), best, best_sim, user);
            cJSON_Delete(faces);
            frames++;
        }
    }
    cam_end(&st);
    face_mode(NULL, false);
    free(db);
    return frames;
}

// Box for the UI/host in centre coordinates (SSCMA convention), with an optional label.
static void face_box(cJSON *boxes, const cJSON *face, const char *label, int score)
{
    const cJSON *b = cJSON_GetObjectItem(face, "box");
    if (!cJSON_IsArray(b) || cJSON_GetArraySize(b) < 4) return;
    double x = cJSON_GetArrayItem(b, 0)->valuedouble, y = cJSON_GetArrayItem(b, 1)->valuedouble;
    double bw = cJSON_GetArrayItem(b, 2)->valuedouble, bh = cJSON_GetArrayItem(b, 3)->valuedouble;
    cJSON *o = cJSON_CreateObject();
    // sscma_face reports x,y as the top-left corner (unverified); convert to centre like SSCMA boxes.
    cJSON_AddNumberToObject(o, "x", x + bw / 2);
    cJSON_AddNumberToObject(o, "y", y + bh / 2);
    cJSON_AddNumberToObject(o, "w", bw);
    cJSON_AddNumberToObject(o, "h", bh);
    cJSON_AddNumberToObject(o, "score", score);
    cJSON_AddNumberToObject(o, "target", 0);
    if (label) cJSON_AddStringToObject(o, "label", label);
    cJSON_AddItemToArray(boxes, o);
}

typedef struct {
    float sum[FACE_DIM];
    int got, want;
    float min_quality;
} enroll_t;

static bool enroll_cb(lab_ctx_t *ctx, const cJSON *faces, cJSON *boxes, void *user)
{
    enroll_t *e = user;
    int n = cJSON_GetArraySize(faces);
    const cJSON *f = cJSON_GetArrayItem(faces, 0);
    const cJSON *q = cJSON_GetObjectItem(f, "quality");
    float emb[FACE_DIM];
    if (n == 1 && (!cJSON_IsNumber(q) || q->valuedouble >= e->min_quality) && face_embedding(f, emb)) {
        for (int i = 0; i < FACE_DIM; i++) e->sum[i] += emb[i];
        e->got++;
        lab_progress(ctx, e->got * 100 / e->want, "capturing");
    } else if (n == 0) {
        lab_progress(ctx, e->got * 100 / e->want, "looking for a face");
    }
    for (int i = 0; i < n; i++) face_box(boxes, cJSON_GetArrayItem(faces, i), n == 1 ? "enrolling" : "?", 0);
    return e->got < e->want;
}

static void t_face_enroll(lab_ctx_t *ctx)
{
    if (!himax_init(ctx) || !face_mode(ctx, true)) return;
    face_db_t *db = calloc(1, sizeof(face_db_t));
    enroll_t *e = calloc(1, sizeof(enroll_t));
    if (!db || !e) {
        lab_fail(ctx, "out of memory");
        goto out;
    }
    face_db_load(db);
    const char *arg = lab_arg_str(ctx, "name", "auto");
    bool autoname = !strcmp(arg, "auto");
    e->want = lab_arg_int(ctx, "samples");
    e->min_quality = 0.5f;
    double fps = 0;
    int frames = face_loop(ctx, 60, enroll_cb, e, &fps);
    if (e->got < e->want) {
        if (!lab_stopping(ctx)) lab_fail(ctx, "only %d of %d good single-face frames in 60 s", e->got, e->want);
        goto out;
    }
    float mean[FACE_DIM], sim = 0;
    memcpy(mean, e->sum, sizeof(mean));
    face_normalize(mean);
    // Without a name, a face that is already enrolled adds to its profile (more captures, more angles and
    // lighting) instead of becoming "Person N+1"; a named enrolment replaces that name's profile.
    int slot = -1;
    bool added = false;
    if (autoname) {
        slot = face_db_match(db, mean, FACE_SAME_PERSON, &sim);
        added = slot >= 0;
    } else {
        for (int i = 0; i < db->count; i++) if (!strcmp(db->people[i].name, arg)) slot = i;
    }
    if (slot < 0 && db->count >= FACE_MAX_PEOPLE) {
        lab_fail(ctx, "database full (%d people); run face.db forget_all", FACE_MAX_PEOPLE);
        goto out;
    }
    if (slot < 0) {
        slot = db->count++;
        memset(&db->people[slot], 0, sizeof(db->people[slot]));
        if (autoname) {  // lowest free "Person N"
            for (int n = 1;; n++) {
                snprintf(db->people[slot].name, FACE_NAME_LEN, "Person %d", n);
                bool used = false;
                for (int i = 0; i < db->count - 1; i++) used |= !strcmp(db->people[i].name, db->people[slot].name);
                if (!used) break;
            }
        }
    }
    face_person_t *p = &db->people[slot];
    if (!autoname) {
        snprintf(p->name, sizeof(p->name), "%s", arg);
        p->samples = 0;  // replace
    }
    if (added) face_person_add(p, e->sum, e->got);
    else {
        memcpy(p->emb, mean, sizeof(p->emb));
        p->samples = e->got;
    }
    const char *name = p->name;
    // How well separated is this profile? Report the nearest *other* person: low = well separated.
    float other = -1;
    for (int i = 0; i < db->count; i++) {
        if (i != slot) other = fmaxf(other, face_cosine(p->emb, db->people[i].emb));
    }
    if (!face_db_save(db)) {
        lab_fail(ctx, "could not save to NVS");
        goto out;
    }
    lab_metric(ctx, "samples", e->got, "", NULL);
    lab_metric(ctx, "frames_seen", frames, "", NULL);
    lab_metric(ctx, "fps", fps, "frames/s", "higher");
    if (other > -1) lab_metric(ctx, "closest_other_person", other, "cosine", "lower");
    lab_metric(ctx, "people_enrolled", db->count, "", NULL);
    if (added) {
        lab_metric(ctx, "match_before_adding", sim, "cosine", "higher");
        lab_notef(ctx, "Recognised as \"%s\" (%.2f): added %d captures to that profile, now %d.", name, sim, e->got,
                  p->samples);
    } else {
        lab_notef(ctx, "Enrolled \"%s\" from %d captures.", name, e->got);
    }
out:
    face_mode(ctx, false);
    free(db);
    free(e);
}

typedef struct {
    face_db_t db;
    float threshold;
    int faces, known, per_person[FACE_MAX_PEOPLE];
    double sim_sum;
    char last_name[FACE_NAME_LEN];
} ident_t;

static bool ident_cb(lab_ctx_t *ctx, const cJSON *faces, cJSON *boxes, void *user)
{
    ident_t *t = user;
    const cJSON *f;
    cJSON_ArrayForEach(f, faces) {
        float emb[FACE_DIM], sim = 0;
        if (!face_embedding(f, emb)) continue;
        t->faces++;
        int who = face_db_match(&t->db, emb, t->threshold, &sim);
        const char *label = who >= 0 ? t->db.people[who].name : "unknown";
        if (who >= 0) {
            t->known++;
            t->per_person[who]++;
            t->sim_sum += sim;
            if (strcmp(t->last_name, label)) {  // announce identity changes
                snprintf(t->last_name, sizeof(t->last_name), "%s", label);
                cJSON *ev = lab_event_new(ctx, "identity");
                cJSON_AddStringToObject(ev, "name", label);
                cJSON_AddNumberToObject(ev, "similarity", round(sim * 1000) / 1000);
                lab_event_send(ev);
            }
        }
        face_box(boxes, f, label, (int)lroundf(sim * 100));
    }
    return true;
}

static void t_face_id(lab_ctx_t *ctx)
{
    ident_t *t = calloc(1, sizeof(ident_t));
    if (!t) {
        lab_fail(ctx, "out of memory");
        return;
    }
    face_db_load(&t->db);
    if (!t->db.count) {
        lab_skip(ctx, "No faces enrolled yet: run face.enroll first.");
        free(t);
        return;
    }
    if (!himax_init(ctx) || !face_mode(ctx, true)) {
        free(t);
        return;
    }
    t->threshold = lab_arg_int(ctx, "threshold") / 100.0f;
    double fps = 0;
    face_loop(ctx, lab_arg_int(ctx, "seconds"), ident_cb, t, &fps);
    face_mode(ctx, false);
    lab_metric(ctx, "fps", fps, "frames/s", "higher");
    lab_metric(ctx, "faces_seen", t->faces, "", NULL);
    lab_metric(ctx, "recognised", t->known, "", NULL);
    if (t->known) lab_metric(ctx, "avg_similarity_when_recognised", t->sim_sum / t->known, "cosine", "higher");
    cJSON *pp = cJSON_CreateObject();
    for (int i = 0; i < t->db.count; i++) cJSON_AddNumberToObject(pp, t->db.people[i].name, t->per_person[i]);
    lab_set_data(ctx, "recognitions", pp);
    lab_notef(ctx, "Threshold %.2f (cosine). Embeddings come from MobileFaceNet on the HX6538 NPU (recomputed every 3rd frame); matching runs on the ESP32. Face mode sends no camera image over SPI.", t->threshold);
    free(t);
}

static void t_face_db(lab_ctx_t *ctx)
{
    const char *action = lab_arg_str(ctx, "action", "list");
    if (!strcmp(action, "forget_all")) {
        if (!face_db_clear()) {
            lab_fail(ctx, "could not clear NVS");
            return;
        }
        lab_notef(ctx, "All enrolled faces forgotten.");
    }
    face_db_t *db = calloc(1, sizeof(face_db_t));
    if (!db) return;
    face_db_load(db);
    if (!strcmp(action, "rename")) {
        const char *from = lab_arg_str(ctx, "from", ""), *to = lab_arg_str(ctx, "to", "");
        int at = -1, clash = -1;
        for (int i = 0; i < db->count; i++) {
            if (!strcmp(db->people[i].name, from)) at = i;
            if (!strcmp(db->people[i].name, to)) clash = i;
        }
        if (!to[0] || strlen(to) >= FACE_NAME_LEN) {
            lab_fail(ctx, "to= needs a name of 1-%d characters", FACE_NAME_LEN - 1);
        } else if (at < 0) {
            lab_fail(ctx, "nobody enrolled as '%s'", from);
        } else if (clash >= 0 && clash != at) {
            lab_fail(ctx, "'%s' is already enrolled; merge or forget first", to);
        } else {
            snprintf(db->people[at].name, FACE_NAME_LEN, "%s", to);
            if (!face_db_save(db)) {
                lab_fail(ctx, "could not save to NVS");
            } else {
                lab_notef(ctx, "Renamed '%s' to '%s'.", from, to);
            }
        }
    }
    if (!strcmp(action, "merge")) {
        int removed = face_db_merge_similar(db, FACE_SAME_PERSON);
        if (removed && !face_db_save(db)) {
            lab_fail(ctx, "could not save to NVS");
            free(db);
            return;
        }
        lab_notef(ctx, "Merged %d profile%s that matched another at %.2f or more.", removed, removed == 1 ? "" : "s",
                  FACE_SAME_PERSON);
    }
    cJSON *list = cJSON_CreateArray();
    for (int i = 0; i < db->count; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", db->people[i].name);
        cJSON_AddNumberToObject(o, "samples", db->people[i].samples);
        cJSON_AddItemToArray(list, o);
    }
    lab_set_data(ctx, "people", list);
    // Cosine between every pair of stored profiles: two entries of one person score high (same-face
    // captures in face.id were ~0.4-0.8 on 2026-11-20), different people should score low.
    cJSON *sim = cJSON_CreateArray();
    float closest = -2;
    for (int i = 0; i < db->count; i++) {
        cJSON *row = cJSON_CreateArray();
        for (int j = 0; j < db->count; j++) {
            float c = face_cosine(db->people[i].emb, db->people[j].emb);
            cJSON_AddItemToArray(row, cJSON_CreateNumber(round(c * 1000) / 1000));
            if (j > i) closest = fmaxf(closest, c);
        }
        cJSON_AddItemToArray(sim, row);
    }
    lab_set_data(ctx, "similarity", sim);
    if (db->count > 1) lab_metric(ctx, "closest_pair", closest, "cosine", "lower");
    lab_metric(ctx, "people_enrolled", db->count, "", NULL);
    lab_metric(ctx, "capacity", FACE_MAX_PEOPLE, "", NULL);
    free(db);
}

const lab_impl_t lab_impls_hw[] = {
    {"io.i2c_scan", t_i2c_scan},
    {"power.battery", t_battery},
    {"led.rgb", t_led_rgb},
    {"lcd.fill", t_lcd_fill},
    {"lcd.partial", t_lcd_partial},
    {"audio.tone", t_audio_tone},
    {"mic.level", t_mic_level},
    {"mic.spectrum", t_mic_spectrum},
    {"audio.loopback", t_audio_loopback},
    {"sd.rw", t_sd_rw},
    {"himax.info", t_himax_info},
    {"himax.caps", t_himax_caps},
    {"himax.invoke", t_himax_invoke},
    {"himax.camera", t_himax_camera},
    {"face.enroll", t_face_enroll},
    {"face.id", t_face_id},
    {"face.db", t_face_db},
    {NULL, NULL},
};
