// Watcher Lab firmware entry point.
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lab_hw.h"
#include "lab_proto.h"
#include "lab_registry.h"
#include "lab_sense.h"
#include "lab_ui_port.h"
#include "sdkconfig.h"

static const char *TAG = "lab";

static void console_task(void *arg)
{
    static EXT_RAM_BSS_ATTR char line[8192];  // upload chunks are ~4 KB of base64; PSRAM, to spare internal RAM
    const size_t plen = strlen(LAB_PROTO_PREFIX);
    while (true) {
        int n = lab_proto_read_line(line, sizeof(line), portMAX_DELAY);
        if (n > (int)plen && strncmp(line, LAB_PROTO_PREFIX, plen) == 0) {
            lab_handle_line(line + plen);
        }
    }
}

// cJSON makes one small allocation per value, and malloc() puts anything under 1 KB in internal RAM
// (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL). One "list" reply (the whole catalog, copied) during home sensing left
// 7.5-11 KB of internal RAM free, and 12 in a row left about 30 bytes (2026-12-01). So cJSON goes to PSRAM, or
// internal RAM if PSRAM is full or absent. free() handles both.
static void *json_malloc(size_t n)
{
    return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
}

void app_main(void)
{
    cJSON_Hooks hooks = {.malloc_fn = json_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);  // before anything uses cJSON: the registry loads the catalog next
    lab_proto_init();
    lab_registry_init();
    lab_bench_boot_check();
#if CONFIG_LAB_PLATFORM_HW
    if (lab_hw_base_init()) {
        lab_ui_port_init();
        lab_sense_init();
    } else {
        ESP_LOGE(TAG, "hardware bring-up failed; SoC-only tests still available");
    }
#else
    ESP_LOGW(TAG, "QEMU build: peripheral tests are unavailable and timings are not measurements");
#endif
    xTaskCreate(console_task, "lab_console", 4096, NULL, 6, NULL);  // 6 KB before 2026-11-19; it has never used more than ~2.1 KB
    ESP_LOGI(TAG, "Watcher Lab ready (protocol: watcher-lab/protocol/PROTOCOL.md)");
}
