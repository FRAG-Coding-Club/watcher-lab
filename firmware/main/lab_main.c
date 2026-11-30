// Watcher Lab firmware entry point.
#include <string.h>
#include "esp_attr.h"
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

void app_main(void)
{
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
