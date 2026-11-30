// Radio tests: Wi-Fi scan and BLE scan. Hardware only (QEMU has no ESP32-S3 radio model).
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lab_registry.h"
#include "nvs_flash.h"

#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

// ---------------------------------------------------------------- shared init

static bool nvs_ready(void)
{
    // Wi-Fi and NimBLE store calibration/bonding data in the partition labelled "nvs",
    // which is the lab's own. nvsfactory is never touched.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase_partition("nvs");
        err = nvs_flash_init();
    }
    return err == ESP_OK;
}

// ---------------------------------------------------------------- wifi.scan

static bool s_wifi_up;
static esp_netif_t *s_sta;

static esp_err_t wifi_start(void)
{
    if (s_wifi_up) return ESP_OK;
    if (!nvs_ready()) return ESP_FAIL;
    esp_netif_init();
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return e;
    if (!s_sta) s_sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    // Wi-Fi needs ~70 KB of internal RAM while up (measured: free internal dipped to ~15 KB during a scan).
    e = esp_wifi_init(&cfg);
    if (e != ESP_OK) {
        ESP_LOGE("lab", "esp_wifi_init: %s (free internal %u B, largest %u B)", esp_err_to_name(e),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return e;
    }
    if ((e = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK || (e = esp_wifi_start()) != ESP_OK) {
        ESP_LOGE("lab", "wifi start: %s", esp_err_to_name(e));
        esp_wifi_stop();
        esp_wifi_deinit();  // leave nothing half-initialised for the next attempt
        return e;
    }
    s_wifi_up = true;
    return ESP_OK;
}

// The Wi-Fi driver holds tens of KB of internal RAM while it is up. On hardware (2026-11-19) leaving it
// running after a scan dropped free internal RAM to ~20 KB and starved later tests, so stop it each time.
static void wifi_stop(void)
{
    if (!s_wifi_up) return;
    esp_wifi_stop();
    esp_wifi_deinit();
    s_wifi_up = false;
}

// toy.stress: one blocking scan with Wi-Fi left up between calls; lab_wifi_release() shuts it down.
int lab_wifi_scan_once(void)
{
    if (wifi_start() != ESP_OK) return -1;
    if (esp_wifi_scan_start(NULL, true) != ESP_OK) return -1;
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    esp_wifi_clear_ap_list();
    return n;
}

void lab_wifi_release(void)
{
    if (s_wifi_up) wifi_stop();
}

static void t_wifi_scan(lab_ctx_t *ctx)
{
    if (wifi_start() != ESP_OK) {
        lab_fail(ctx, "Wi-Fi init failed (free internal RAM %u B, largest block %u B)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return;
    }
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = esp_wifi_scan_start(NULL, true);
    double scan_ms = (esp_timer_get_time() - t0) / 1000.0;
    if (e != ESP_OK) {
        wifi_stop();
        lab_fail(ctx, "scan failed: %s", esp_err_to_name(e));
        return;
    }
    uint16_t n = 40;
    wifi_ap_record_t *recs = calloc(n, sizeof(*recs));
    if (!recs) {
        wifi_stop();
        lab_fail(ctx, "out of memory");
        return;
    }
    esp_wifi_scan_get_ap_records(&n, recs);
    wifi_stop();
    int per_channel[15] = {0};
    int best = -127;
    cJSON *aps = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        if (recs[i].primary < 15) per_channel[recs[i].primary]++;
        if (recs[i].rssi > best) best = recs[i].rssi;
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "ssid", (const char *)recs[i].ssid);
        cJSON_AddNumberToObject(a, "rssi", recs[i].rssi);
        cJSON_AddNumberToObject(a, "channel", recs[i].primary);
        cJSON_AddBoolToObject(a, "open", recs[i].authmode == WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(aps, a);
    }
    free(recs);
    cJSON *ch = cJSON_CreateIntArray(per_channel + 1, 14);
    lab_set_data(ctx, "aps", aps);
    lab_set_data(ctx, "per_channel", ch);
    lab_metric(ctx, "ap_count", n, "", NULL);
    lab_metric(ctx, "strongest_rssi", n ? best : 0, "dBm", "higher");
    lab_metric(ctx, "scan_time", scan_ms, "ms", "lower");
    if (n == 0) {
        lab_fail(ctx, "no access points found");
    }
}

// ---------------------------------------------------------------- ble.scan

#define MAX_ADV 128
static SemaphoreHandle_t s_ble_synced;
static bool s_ble_up;
static struct {
    ble_addr_t addr[MAX_ADV];
    int8_t rssi[MAX_ADV];
    int count;
    int reports;
    SemaphoreHandle_t done;
} s_scan;

static void ble_on_sync(void) { xSemaphoreGive(s_ble_synced); }

static void ble_host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    if (ev->type == BLE_GAP_EVENT_DISC) {
        s_scan.reports++;
        for (int i = 0; i < s_scan.count; i++) {
            if (ble_addr_cmp(&s_scan.addr[i], &ev->disc.addr) == 0) {
                if (ev->disc.rssi > s_scan.rssi[i]) s_scan.rssi[i] = ev->disc.rssi;
                return 0;
            }
        }
        if (s_scan.count < MAX_ADV) {
            s_scan.addr[s_scan.count] = ev->disc.addr;
            s_scan.rssi[s_scan.count] = ev->disc.rssi;
            s_scan.count++;
        }
    } else if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        xSemaphoreGive(s_scan.done);
    }
    return 0;
}

// BLE is shut down after every scan: left running, the NimBLE host and controller kept enough internal
// RAM that later tests couldn't even create a task (measured on hardware, 2026-11-19).
static void ble_stop(void)
{
    if (!s_ble_up) return;
    if (nimble_port_stop() == 0) nimble_port_deinit();  // stops the host task, frees host + controller
    s_ble_up = false;
}

static void t_ble_scan(lab_ctx_t *ctx)
{
    if (!s_ble_up) {
        if (!s_ble_synced) s_ble_synced = xSemaphoreCreateBinary();
        if (!s_scan.done) s_scan.done = xSemaphoreCreateBinary();
        if (!nvs_ready() || nimble_port_init() != ESP_OK) {
            lab_fail(ctx, "NimBLE init failed");
            return;
        }
        xSemaphoreTake(s_ble_synced, 0);
        ble_hs_cfg.sync_cb = ble_on_sync;
        nimble_port_freertos_init(ble_host_task);
        s_ble_up = true;
        if (xSemaphoreTake(s_ble_synced, pdMS_TO_TICKS(5000)) != pdTRUE) {
            ble_stop();
            lab_fail(ctx, "NimBLE host did not sync");
            return;
        }
    }
    const int secs = lab_arg_int(ctx, "seconds");
    s_scan.count = 0;
    s_scan.reports = 0;
    uint8_t own_addr_type;
    ble_hs_id_infer_auto(0, &own_addr_type);
    struct ble_gap_disc_params p = {.passive = 1, .filter_duplicates = 0, .itvl = 0, .window = 0};
    xSemaphoreTake(s_scan.done, 0);
    int rc = ble_gap_disc(own_addr_type, secs * 1000, &p, gap_event, NULL);
    if (rc != 0) {
        ble_stop();
        lab_fail(ctx, "ble_gap_disc rc=%d", rc);
        return;
    }
    int64_t t0 = esp_timer_get_time();
    while (xSemaphoreTake(s_scan.done, pdMS_TO_TICKS(500)) != pdTRUE) {
        if (lab_stopping(ctx)) {
            ble_gap_disc_cancel();
            break;
        }
        lab_progress(ctx, (int)((esp_timer_get_time() - t0) / 10000 / secs), "scanning");
    }
    ble_stop();
    int near = 0, mid = 0, far = 0, best = -127;
    for (int i = 0; i < s_scan.count; i++) {
        int r = s_scan.rssi[i];
        if (r > best) best = r;
        if (r >= -60) near++; else if (r >= -80) mid++; else far++;
    }
    lab_metric(ctx, "advertisers", s_scan.count, "", NULL);
    lab_metric(ctx, "adv_reports", s_scan.reports, "", NULL);
    lab_metric(ctx, "strongest_rssi", s_scan.count ? best : 0, "dBm", "higher");
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "near_ge_-60", near);
    cJSON_AddNumberToObject(d, "mid_-60_to_-80", mid);
    cJSON_AddNumberToObject(d, "far_lt_-80", far);
    lab_set_data(ctx, "rssi_buckets", d);
    lab_notef(ctx, "Passive scan, %d s.", secs);
}

const lab_impl_t lab_impls_radio[] = {
    {"wifi.scan", t_wifi_scan},
    {"ble.scan", t_ble_scan},
    {NULL, NULL},
};
