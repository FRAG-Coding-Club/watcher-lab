// SoC-only tests: these run on real hardware and in QEMU.
// Under QEMU their numbers are NOT performance measurements (QEMU isn't cycle-accurate);
// they only prove the code paths work.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_cpu.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lab_registry.h"
#include "mbedtls/aes.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "dsps_dotprod.h"
#include "dsps_fft2r.h"

// ---------------------------------------------------------------- sys.info

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    default: return "other";
    }
}

static void t_sys_info(lab_ctx_t *ctx)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char macs[20];
    snprintf(macs, sizeof(macs), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "chip", CONFIG_IDF_TARGET);
    cJSON_AddNumberToObject(d, "revision", chip.revision);
    cJSON_AddNumberToObject(d, "cores", chip.cores);
    cJSON_AddBoolToObject(d, "wifi", chip.features & CHIP_FEATURE_WIFI_BGN);
    cJSON_AddBoolToObject(d, "ble", chip.features & CHIP_FEATURE_BLE);
    cJSON_AddNumberToObject(d, "flash_mb", flash / (1024 * 1024));
    cJSON_AddNumberToObject(d, "psram_mb", esp_psram_is_initialized() ? esp_psram_get_size() / (1024 * 1024) : 0);
    cJSON_AddStringToObject(d, "idf", esp_get_idf_version());
    cJSON_AddStringToObject(d, "app_version", esp_app_get_description()->version);
    cJSON_AddStringToObject(d, "build", esp_app_get_description()->date);
    cJSON_AddStringToObject(d, "reset_reason", reset_reason_str(esp_reset_reason()));
    cJSON_AddStringToObject(d, "mac", macs);
    lab_set_data(ctx, "chip", d);

    lab_metric(ctx, "cores", chip.cores, "", NULL);
    lab_metric(ctx, "flash", flash / (1024 * 1024), "MB", NULL);
    lab_metric(ctx, "psram", esp_psram_is_initialized() ? esp_psram_get_size() / (1024 * 1024) : 0, "MB", NULL);
    lab_notef(ctx, "%s rev %d.%d, %d cores, IDF %s.", CONFIG_IDF_TARGET, chip.revision / 100, chip.revision % 100,
              chip.cores, esp_get_idf_version());
#if !CONFIG_LAB_PLATFORM_QEMU
    if (flash < 32u * 1024 * 1024) {
        lab_fail(ctx, "expected 32 MB flash, found %lu MB", (unsigned long)(flash / (1024 * 1024)));
    } else if (!esp_psram_is_initialized()) {
        lab_fail(ctx, "PSRAM not initialized");
    }
#endif
}

// ---------------------------------------------------------------- sys.memory

static void heap_metrics(lab_ctx_t *ctx, const char *name, uint32_t caps)
{
    char n[48];
    snprintf(n, sizeof(n), "%s_free", name);
    lab_metric(ctx, n, heap_caps_get_free_size(caps) / 1024.0, "KB", "higher");
    snprintf(n, sizeof(n), "%s_largest", name);
    lab_metric(ctx, n, heap_caps_get_largest_free_block(caps) / 1024.0, "KB", "higher");
    // No "lowest ever" figure: heap_caps_get_minimum_free_size() adds up each heap's own low point, and those
    // happen at different times. It read 9.6 KB while ~88 KB was really free (the wake-word arena briefly
    // filled one small 32 KB heap; 2026-11-19), so it misleads more than it informs.
}

static void t_sys_memory(lab_ctx_t *ctx)
{
    heap_metrics(ctx, "internal", MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    heap_metrics(ctx, "dma", MALLOC_CAP_DMA);
    if (esp_psram_is_initialized()) {
        heap_metrics(ctx, "psram", MALLOC_CAP_SPIRAM);
    } else {
        lab_notef(ctx, "No PSRAM on this platform.");
    }
    lab_notef(ctx, "Internal RAM is several heaps (the main region, the 256 KB internal/DMA reserve, small leftovers); "
              "'largest' is the biggest single block in any of them.");
}

// ---------------------------------------------------------------- CPU workloads

typedef struct {
    int64_t until;
    uint32_t iters;
    float fsink;
    uint32_t isink;
    SemaphoreHandle_t done;
} cpu_job_t;

static uint32_t crc32_sw(const uint8_t *p, size_t n, uint32_t crc)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

// One "iteration" = CRC32 of 256 bytes + insertion sort of 32 ints + 8x8 int matmul.
static uint32_t int_iteration(uint32_t seed)
{
    uint32_t buf[64];
    uint32_t x = seed | 1;
    for (int i = 0; i < 64; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        buf[i] = x;
    }
    uint32_t c = crc32_sw((const uint8_t *)buf, sizeof(buf), 0);
    int32_t a[32];
    for (int i = 0; i < 32; i++) a[i] = (int32_t)buf[i];
    for (int i = 1; i < 32; i++) {
        int32_t v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; j--; }
        a[j + 1] = v;
    }
    int32_t m[8][8], r = 0;
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            int32_t s = 0;
            for (int k = 0; k < 8; k++) s += (int32_t)(buf[i * 8 + k] & 0xff) * (int32_t)(buf[k * 8 + j] >> 24);
            m[i][j] = s;
        }
        r += m[i][i];
    }
    return c ^ (uint32_t)a[16] ^ (uint32_t)r;
}

static void int_task(void *arg)
{
    cpu_job_t *job = arg;
    uint32_t sink = 0, n = 0;
    while (esp_timer_get_time() < job->until) {
        for (int i = 0; i < 16; i++) sink += int_iteration(sink + n + i);
        n += 16;
    }
    job->iters = n;
    job->isink = sink;
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static void float_task(void *arg)
{
    cpu_job_t *job = arg;
    float a0 = 1.0f, a1 = 1.1f, a2 = 1.2f, a3 = 1.3f, a4 = 1.4f, a5 = 1.5f, a6 = 1.6f, a7 = 1.7f;
    const float b = 0.999999f, c = 0.000001f;
    uint32_t n = 0;
    while (esp_timer_get_time() < job->until) {
        for (int i = 0; i < 256; i++) {
            a0 = a0 * b + c; a1 = a1 * b + c; a2 = a2 * b + c; a3 = a3 * b + c;
            a4 = a4 * b + c; a5 = a5 * b + c; a6 = a6 * b + c; a7 = a7 * b + c;
        }
        n += 256;
    }
    job->iters = n;  // each iteration = 8 multiply-adds = 16 FLOPs
    job->fsink = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

// Runs fn on core 0, then core 1, then both at once. Returns iterations/s in out[3].
static void run_on_cores(TaskFunction_t fn, int seconds, double out[3])
{
    cpu_job_t jobs[2];
    for (int phase = 0; phase < 3; phase++) {
        int first = phase == 1 ? 1 : 0;
        int count = phase == 2 ? 2 : 1;
        int64_t until = esp_timer_get_time() + (int64_t)seconds * 1000000;
        for (int i = 0; i < count; i++) {
            memset(&jobs[i], 0, sizeof(jobs[i]));
            jobs[i].until = until;
            jobs[i].done = xSemaphoreCreateBinary();
            xTaskCreatePinnedToCore(fn, "lab_cpu", 4096, &jobs[i], 4, NULL, first + i);
        }
        uint32_t total = 0;
        for (int i = 0; i < count; i++) {
            xSemaphoreTake(jobs[i].done, portMAX_DELAY);
            vSemaphoreDelete(jobs[i].done);
            total += jobs[i].iters;
        }
        out[phase] = (double)total / seconds;
    }
}

static void t_cpu_int(lab_ctx_t *ctx)
{
    int s = lab_arg_int(ctx, "seconds");
    double r[3];
    lab_progress(ctx, 0, "running integer workload");
    run_on_cores(int_task, s, r);
    lab_metric(ctx, "core0", r[0], "iter/s", "higher");
    lab_metric(ctx, "core1", r[1], "iter/s", "higher");
    lab_metric(ctx, "dual", r[2], "iter/s", "higher");
    double scaling = r[2] / ((r[0] + r[1]) / 2.0);  // 2.0 = perfect dual-core scaling
    lab_metric(ctx, "dual_scaling", scaling, "x", "higher");
    lab_notef(ctx, "Iteration = CRC32(256 B) + sort(32) + 8x8 int matmul. Dual-core scaling %.2fx (2.00 is ideal).", scaling);
}

static void t_cpu_float(lab_ctx_t *ctx)
{
    int s = lab_arg_int(ctx, "seconds");
    double r[3];
    run_on_cores(float_task, s, r);
    lab_metric(ctx, "core0", r[0] * 16 / 1e6, "MFLOPS", "higher");
    lab_metric(ctx, "core1", r[1] * 16 / 1e6, "MFLOPS", "higher");
    lab_metric(ctx, "dual", r[2] * 16 / 1e6, "MFLOPS", "higher");
}

// ---------------------------------------------------------------- cpu.dsp

static double time_us_per_call(void (*fn)(void *), void *arg, int reps)
{
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < reps; i++) fn(arg);
    return (double)(esp_timer_get_time() - t0) / reps;
}

#define FFT_N 1024
#define DOT_N 4096
static float *s_fft_buf;
static int16_t *s_dot_a, *s_dot_b;
static int16_t s_dot_out;

static void fft_opt(void *a) { (void)a; dsps_fft2r_fc32(s_fft_buf, FFT_N); }
static void fft_ansi(void *a) { (void)a; dsps_fft2r_fc32_ansi(s_fft_buf, FFT_N); }
static void dot_opt(void *a) { (void)a; dsps_dotprod_s16(s_dot_a, s_dot_b, &s_dot_out, DOT_N, 0); }
static void dot_ansi(void *a) { (void)a; dsps_dotprod_s16_ansi(s_dot_a, s_dot_b, &s_dot_out, DOT_N, 0); }

static void t_cpu_dsp(lab_ctx_t *ctx)
{
    if (dsps_fft2r_init_fc32(NULL, FFT_N) != ESP_OK) {
        lab_fail(ctx, "dsps_fft2r_init_fc32 failed");
        return;
    }
    s_fft_buf = heap_caps_aligned_alloc(16, FFT_N * 2 * sizeof(float), MALLOC_CAP_INTERNAL);
    s_dot_a = heap_caps_aligned_alloc(16, DOT_N * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    s_dot_b = heap_caps_aligned_alloc(16, DOT_N * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    if (!s_fft_buf || !s_dot_a || !s_dot_b) {
        lab_fail(ctx, "out of memory");
        goto out;
    }
    for (int i = 0; i < FFT_N * 2; i++) s_fft_buf[i] = sinf(i * 0.05f);
    for (int i = 0; i < DOT_N; i++) { s_dot_a[i] = (int16_t)(i * 7); s_dot_b[i] = (int16_t)(1000 - i); }

    double fo = time_us_per_call(fft_opt, NULL, 200);
    double fa = time_us_per_call(fft_ansi, NULL, 200);
    double dO = time_us_per_call(dot_opt, NULL, 500);
    double da = time_us_per_call(dot_ansi, NULL, 500);
    lab_metric(ctx, "fft1024_optimized", fo, "us", "lower");
    lab_metric(ctx, "fft1024_ansi", fa, "us", "lower");
    lab_metric(ctx, "fft_speedup", fa / fo, "x", "higher");
    lab_metric(ctx, "dot4096_s16_optimized", dO, "us", "lower");
    lab_metric(ctx, "dot4096_s16_ansi", da, "us", "lower");
    lab_metric(ctx, "dot_speedup", da / dO, "x", "higher");
out:
    free(s_fft_buf);
    free(s_dot_a);
    free(s_dot_b);
    dsps_fft2r_deinit_fc32();
}

// ---------------------------------------------------------------- rtos.latency

#define PINGS 2000
typedef struct {
    TaskHandle_t pinger;
    TaskHandle_t ponger;
    volatile bool quit;
} pingpong_t;

static void ponger_task(void *arg)
{
    pingpong_t *pp = arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (pp->quit) break;
        xTaskNotifyGive(pp->pinger);
    }
    xTaskNotifyGive(pp->pinger);
    vTaskDelete(NULL);
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

// Measures round trips from the calling task (pinned) to a ponger on `pong_core`.
static void measure_rtt(lab_ctx_t *ctx, const char *label, int pong_core)
{
    uint32_t *samples = malloc(PINGS * sizeof(uint32_t));
    if (!samples) {
        lab_fail(ctx, "out of memory");
        return;
    }
    pingpong_t pp = {.pinger = xTaskGetCurrentTaskHandle()};
    xTaskCreatePinnedToCore(ponger_task, "lab_pong", 3072, &pp, 6, &pp.ponger, pong_core);
    vTaskDelay(1);
    for (int i = 0; i < PINGS; i++) {
        uint32_t t0 = esp_cpu_get_cycle_count();
        xTaskNotifyGive(pp.ponger);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        samples[i] = esp_cpu_get_cycle_count() - t0;
    }
    pp.quit = true;
    xTaskNotifyGive(pp.ponger);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    qsort(samples, PINGS, sizeof(uint32_t), cmp_u32);
    double mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    char n[48];
    snprintf(n, sizeof(n), "%s_median", label);
    lab_metric(ctx, n, samples[PINGS / 2] / mhz, "us", "lower");
    snprintf(n, sizeof(n), "%s_p99", label);
    lab_metric(ctx, n, samples[PINGS * 99 / 100] / mhz, "us", "lower");
    free(samples);
}

typedef struct {
    lab_ctx_t *ctx;
    SemaphoreHandle_t done;
} rtt_job_t;

static void rtt_task(void *arg)
{
    rtt_job_t *j = arg;
    measure_rtt(j->ctx, "same_core", 0);
    measure_rtt(j->ctx, "cross_core", 1);
    xSemaphoreGive(j->done);
    vTaskDelete(NULL);
}

static void t_rtos_latency(lab_ctx_t *ctx)
{
    rtt_job_t j = {.ctx = ctx, .done = xSemaphoreCreateBinary()};
    xTaskCreatePinnedToCore(rtt_task, "lab_ping", 4096, &j, 6, NULL, 0);
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    lab_notef(ctx, "Round trip = notify other task + wait for its notify back (%d samples).", PINGS);
}

// ---------------------------------------------------------------- mem.bw

static double copy_mbps(void *dst, const void *src, size_t len, int ms)
{
    int64_t until = esp_timer_get_time() + ms * 1000;
    int64_t t0 = esp_timer_get_time();
    uint32_t n = 0;
    while (esp_timer_get_time() < until) {
        memcpy(dst, src, len);
        n++;
    }
    double s = (esp_timer_get_time() - t0) / 1e6;
    return n * (double)len / s / (1024 * 1024);
}

static double set_mbps(void *dst, size_t len, int ms)
{
    int64_t until = esp_timer_get_time() + ms * 1000;
    int64_t t0 = esp_timer_get_time();
    uint32_t n = 0;
    while (esp_timer_get_time() < until) {
        memset(dst, (int)n, len);
        n++;
    }
    double s = (esp_timer_get_time() - t0) / 1e6;
    return n * (double)len / s / (1024 * 1024);
}

static void t_mem_bw(lab_ctx_t *ctx)
{
    // Two internal blocks of up to 16 KB each: on hardware the largest free internal block was ~31 KB
    // (2026-11-19), so the earlier pair of 32 KB blocks could never be allocated.
    size_t blk = 16 * 1024;
    uint8_t *ia = heap_caps_malloc(blk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *ib = heap_caps_malloc(blk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!ia || !ib) {
        free(ia);
        free(ib);
        blk = 4 * 1024;
        ia = heap_caps_malloc(blk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        ib = heap_caps_malloc(blk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!ia || !ib) {
        lab_fail(ctx, "could not allocate internal buffers (largest free internal block %u B)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        goto out_int;
    }
    memset(ia, 0x5a, blk);
    lab_metric(ctx, "sram_memcpy", copy_mbps(ib, ia, blk, 300), "MB/s", "higher");
    lab_metric(ctx, "sram_memset", set_mbps(ib, blk, 300), "MB/s", "higher");
    lab_notef(ctx, "Internal SRAM measured with %u KB blocks.", (unsigned)(blk / 1024));
    if (esp_psram_is_initialized()) {
        const size_t pblk = 1024 * 1024;  // larger than the 32 KB data cache
        uint8_t *pa = heap_caps_malloc(pblk, MALLOC_CAP_SPIRAM);
        uint8_t *pb = heap_caps_malloc(pblk, MALLOC_CAP_SPIRAM);
        if (pa && pb) {
            memset(pa, 0xa5, pblk);
            lab_metric(ctx, "psram_memcpy", copy_mbps(pb, pa, pblk, 500), "MB/s", "higher");
            lab_metric(ctx, "psram_memset", set_mbps(pb, pblk, 500), "MB/s", "higher");
            lab_metric(ctx, "psram_to_sram", copy_mbps(ib, pa, blk, 300), "MB/s", "higher");
        } else {
            lab_fail(ctx, "could not allocate PSRAM buffers");
        }
        free(pa);
        free(pb);
    } else {
        lab_notef(ctx, "No PSRAM: only internal SRAM measured.");
    }
out_int:
    free(ia);
    free(ib);
}

// ---------------------------------------------------------------- flash.read

static void t_flash_read(lab_ctx_t *ctx)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "labdata");
    if (!p) {
        lab_fail(ctx, "labdata partition not found");
        return;
    }
    const size_t total = p->size < 1024 * 1024 ? p->size : 1024 * 1024;
    // 64 KB reads land in PSRAM (the flash driver bounces through a small internal buffer), so this needs
    // no large internal allocation; the 64 KB internal DMA buffer used before didn't fit on hardware.
    uint8_t *buf = heap_caps_malloc(64 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = heap_caps_malloc(64 * 1024, MALLOC_CAP_8BIT);
    if (!buf) {
        lab_fail(ctx, "out of memory");
        return;
    }
    const size_t chunks[] = {4096, 65536};
    for (int c = 0; c < 2; c++) {
        int64_t t0 = esp_timer_get_time();
        for (size_t off = 0; off < total; off += chunks[c]) {
            if (esp_partition_read(p, off, buf, chunks[c]) != ESP_OK) {
                lab_fail(ctx, "read error at 0x%x", (unsigned)off);
                free(buf);
                return;
            }
        }
        double s = (esp_timer_get_time() - t0) / 1e6;
        lab_metric(ctx, c == 0 ? "read_4k_chunks" : "read_64k_chunks", total / s / (1024 * 1024), "MB/s", "higher");
    }
    lab_notef(ctx, "Read %u KB from labdata @0x%lx into a %s buffer.", (unsigned)(total / 1024), (unsigned long)p->address, esp_ptr_external_ram(buf) ? "PSRAM" : "internal");
    free(buf);
}

// ---------------------------------------------------------------- nvs.rw

static void t_nvs_rw(lab_ctx_t *ctx)
{
    // nvs_flash_init() opens the partition labelled "nvs", which is the lab's own
    // (see partitions.csv). nvsfactory is never opened or erased.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase_partition("nvs");
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        lab_fail(ctx, "nvs_flash_init: %s", esp_err_to_name(err));
        return;
    }
    nvs_handle_t h;
    if (nvs_open("labbench", NVS_READWRITE, &h) != ESP_OK) {
        lab_fail(ctx, "nvs_open failed");
        return;
    }
    const int N = 200;
    char key[16];
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < N; i++) {
        snprintf(key, sizeof(key), "k%d", i % 20);
        nvs_set_i32(h, key, i);
        if (i % 10 == 9) nvs_commit(h);
    }
    nvs_commit(h);
    double ws = (esp_timer_get_time() - t0) / 1e6;
    t0 = esp_timer_get_time();
    int32_t v;
    int bad = 0;
    for (int i = 0; i < N; i++) {
        snprintf(key, sizeof(key), "k%d", i % 20);
        if (nvs_get_i32(h, key, &v) != ESP_OK) bad++;
    }
    double rs = (esp_timer_get_time() - t0) / 1e6;
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
    lab_metric(ctx, "write_ops", N / ws, "ops/s", "higher");
    lab_metric(ctx, "read_ops", N / rs, "ops/s", "higher");
    if (bad) lab_fail(ctx, "%d reads failed", bad);
    lab_notef(ctx, "%d writes with a commit every 10.", N);
}

// ---------------------------------------------------------------- crypto.hw

static void t_crypto_hw(lab_ctx_t *ctx)
{
    const size_t len = 16 * 1024;
    uint8_t *buf = heap_caps_malloc(len, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    uint8_t *out = heap_caps_malloc(len, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!buf || !out) {
        lab_fail(ctx, "out of memory");
        goto done;
    }
    memset(buf, 0x3c, len);
    uint8_t hash[32];
    int64_t until = esp_timer_get_time() + 400000, t0 = esp_timer_get_time();
    uint32_t n = 0;
    while (esp_timer_get_time() < until) {
        mbedtls_sha256(buf, len, hash, 0);
        n++;
    }
    lab_metric(ctx, "sha256", n * (double)len / ((esp_timer_get_time() - t0) / 1e6) / (1024 * 1024), "MB/s", "higher");

    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    uint8_t key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}, iv[16] = {0};
    mbedtls_aes_setkey_enc(&aes, key, 128);
    until = esp_timer_get_time() + 400000;
    t0 = esp_timer_get_time();
    n = 0;
    while (esp_timer_get_time() < until) {
        mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, len, iv, buf, out);
        n++;
    }
    lab_metric(ctx, "aes128_cbc", n * (double)len / ((esp_timer_get_time() - t0) / 1e6) / (1024 * 1024), "MB/s", "higher");
    mbedtls_aes_free(&aes);
done:
    free(buf);
    free(out);
}

// ---------------------------------------------------------------- heap probe (diagnostic, CONFIG_HEAP_USE_HOOKS)
// Records internal-RAM allocations of 4 KB or more (size, task, caller PCs) and whether they were freed, so
// transient peaks can be traced to their source. sys.tasks logs the table. Off in normal builds.
#ifdef CONFIG_HEAP_USE_HOOKS
#include "esp_debug_helpers.h"
#include "esp_cpu_utils.h"
#define PROBE_N 48
typedef struct {
    void *ptr;
    uint32_t size, pc[6];
    char task[12];
    bool freed;
} probe_t;
static DRAM_ATTR probe_t s_probe[PROBE_N];
static DRAM_ATTR volatile int s_probe_n;

void esp_heap_trace_alloc_hook(void *ptr, size_t size, uint32_t caps)
{
    if (!ptr || size < 4096 || !esp_ptr_internal(ptr) || s_probe_n >= PROBE_N) return;
    probe_t *e = &s_probe[s_probe_n++];
    e->ptr = ptr;
    e->size = size;
    e->freed = false;
    const char *tn = xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED ? "boot" : pcTaskGetName(NULL);
    for (int i = 0; i < 11 && tn[i]; i++) e->task[i] = tn[i], e->task[i + 1] = 0;
    esp_backtrace_frame_t f = {0};
    esp_backtrace_get_start(&f.pc, &f.sp, &f.next_pc);
    for (int i = 0; i < 6; i++) {
        e->pc[i] = esp_cpu_process_stack_pc(f.pc);
        if (!esp_backtrace_get_next_frame(&f)) break;
    }
}

void esp_heap_trace_free_hook(void *ptr)
{
    for (int i = 0; i < s_probe_n; i++) {
        if (s_probe[i].ptr == ptr && !s_probe[i].freed) {
            s_probe[i].freed = true;
            return;
        }
    }
}

static void probe_dump(void)
{
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);
    for (int i = 0; i < s_probe_n; i++) {
        probe_t *e = &s_probe[i];
        ESP_LOGI("probe", "%2d %6u B %-11s %s PC 0x%08lx 0x%08lx 0x%08lx 0x%08lx 0x%08lx 0x%08lx", i, (unsigned)e->size,
                 e->task, e->freed ? "freed" : "LIVE ", e->pc[0], e->pc[1], e->pc[2], e->pc[3], e->pc[4], e->pc[5]);
    }
}
#else
static void probe_dump(void) {}
#endif

// ---------------------------------------------------------------- sys.tasks

// Every FreeRTOS task: stack size, the least free it has had (high-water mark), and whether the stack is in
// internal RAM or PSRAM. Stacks are among the biggest users of internal RAM, so this shows where to trim.
static void t_sys_tasks(lab_ctx_t *ctx)
{
#if configUSE_TRACE_FACILITY
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *ts = heap_caps_malloc(n * sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ts) {
        lab_fail(ctx, "out of memory");
        return;
    }
    n = uxTaskGetSystemState(ts, n, NULL);
    size_t int_total = 0, int_unused = 0, ext_total = 0;
    cJSON *list = cJSON_CreateArray();
    for (UBaseType_t i = 0; i < n; i++) {
        size_t size = heap_caps_get_allocated_size(ts[i].pxStackBase);  // 0 for static stacks
        size_t minfree = ts[i].usStackHighWaterMark;                     // bytes on ESP-IDF
        bool ext = esp_ptr_external_ram(ts[i].pxStackBase);
        if (ext) ext_total += size;
        else {
            int_total += size;
            int_unused += minfree;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", ts[i].pcTaskName);
        cJSON_AddNumberToObject(o, "stack", size);
        cJSON_AddNumberToObject(o, "min_free", minfree);
        cJSON_AddStringToObject(o, "where", ext ? "psram" : "internal");
        BaseType_t core = xTaskGetCoreID(ts[i].xHandle);
        cJSON_AddNumberToObject(o, "core", core == tskNO_AFFINITY ? -1 : core);
        cJSON_AddItemToArray(list, o);
    }
    free(ts);
    probe_dump();
    lab_set_data(ctx, "tasks", list);
    lab_metric(ctx, "tasks", n, "", NULL);
    lab_metric(ctx, "internal_stacks", int_total / 1024.0, "KB", "lower");
    lab_metric(ctx, "internal_stack_never_used", int_unused / 1024.0, "KB", NULL);
    lab_metric(ctx, "psram_stacks", ext_total / 1024.0, "KB", NULL);
    lab_notef(ctx, "%u tasks; per-task stack sizes and high-water marks are in the result's data.", (unsigned)n);
    const char *peak_test;
    uint32_t peak = lab_worker_stack_peak(&peak_test);
    if (peak) {
        lab_metric(ctx, "test_worker_peak", peak / 1024.0, "KB", NULL);
        lab_notef(ctx, "Test worker stack: most used since boot %u B, by %s.", (unsigned)peak, peak_test);
    }
#else
    lab_fail(ctx, "needs CONFIG_FREERTOS_USE_TRACE_FACILITY");
#endif
}

const lab_impl_t lab_impls_core[] = {
    {"sys.tasks", t_sys_tasks},
    {"sys.info", t_sys_info},
    {"sys.memory", t_sys_memory},
    {"cpu.int", t_cpu_int},
    {"cpu.float", t_cpu_float},
    {"cpu.dsp", t_cpu_dsp},
    {"rtos.latency", t_rtos_latency},
    {"mem.bw", t_mem_bw},
    {"flash.read", t_flash_read},
    {"nvs.rw", t_nvs_rw},
    {"crypto.hw", t_crypto_hw},
    {NULL, NULL},
};
