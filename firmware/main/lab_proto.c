#include "lab_proto.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#define LAB_UART UART_NUM_0

static SemaphoreHandle_t s_tx_lock;
static int s_baud = 115200;

void lab_proto_init(void)
{
    s_tx_lock = xSemaphoreCreateMutex();
    // Install the UART driver so we can read host input, and route stdout through it so
    // ESP_LOG output and protocol lines share one buffered, thread-safe path.
    ESP_ERROR_CHECK(uart_driver_install(LAB_UART, 8192, 16384, 0, NULL, 0));
    uart_vfs_dev_use_driver(LAB_UART);
    s_baud = CONFIG_ESP_CONSOLE_UART_BAUDRATE;
}

static void (*s_tap)(const char *json);

void lab_proto_set_tap(void (*tap)(const char *json)) { s_tap = tap; }

static void send_text(const char *json, bool tap)
{
    if (!json) {
        return;
    }
    size_t n = strlen(json);
    // Blobs (camera JPEGs) are for the host only: the UI gets frames directly from the test.
    if (tap && s_tap && !strstr(json, "\"t\":\"blob\"")) {
        s_tap(json);
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    // One write call per line: newlib's stdout lock keeps it from interleaving with logs.
    char *line = malloc(n + sizeof(LAB_PROTO_PREFIX) + 1);
    if (line) {
        memcpy(line, LAB_PROTO_PREFIX, sizeof(LAB_PROTO_PREFIX) - 1);
        memcpy(line + sizeof(LAB_PROTO_PREFIX) - 1, json, n);
        line[sizeof(LAB_PROTO_PREFIX) - 1 + n] = '\n';
        fwrite(line, 1, sizeof(LAB_PROTO_PREFIX) + n, stdout);
        fflush(stdout);
        free(line);
    }
    xSemaphoreGive(s_tx_lock);
}

void lab_proto_send_text(const char *json) { send_text(json, true); }
void lab_proto_send_text_notap(const char *json) { send_text(json, false); }

void lab_proto_send(const cJSON *obj)
{
    char *json = cJSON_PrintUnformatted(obj);
    if (json) {
        lab_proto_send_text(json);
        cJSON_free(json);
    }
}

int lab_proto_read_line(char *buf, size_t max, TickType_t timeout)
{
    // Pull bytes from the driver's ring buffer in bulk: one uart_read_bytes() per byte is slow
    // enough to let the RX FIFO overflow on long lines (seen under QEMU).
    static uint8_t chunk[256];
    static size_t chunk_len, chunk_pos;
    static bool overflow;
    size_t len = 0;
    TickType_t start = xTaskGetTickCount();
    while (true) {
        if (chunk_pos >= chunk_len) {
            if (timeout != portMAX_DELAY && xTaskGetTickCount() - start >= timeout) {
                return -1;
            }
            int r = uart_read_bytes(LAB_UART, chunk, sizeof(chunk), pdMS_TO_TICKS(20));
            chunk_len = r > 0 ? (size_t)r : 0;
            chunk_pos = 0;
            continue;
        }
        char c = (char)chunk[chunk_pos++];
        if (c == '\n' || c == '\r') {
            if (len == 0) {
                continue;
            }
            if (overflow) {  // drop over-long lines entirely rather than parse a truncated one
                overflow = false;
                len = 0;
                continue;
            }
            buf[len] = 0;
            return (int)len;
        }
        if (len + 1 < max) {
            buf[len++] = c;
        } else {
            overflow = true;
        }
    }
}

void lab_proto_set_baud(int baud)
{
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    fflush(stdout);
    uart_wait_tx_done(LAB_UART, pdMS_TO_TICKS(500));
    uart_set_baudrate(LAB_UART, baud);
    s_baud = baud;
    xSemaphoreGive(s_tx_lock);
}

int lab_proto_get_baud(void)
{
    return s_baud;
}
