// See lab_panel.h.
#include "lab_panel.h"

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "lab_hw.h"
#include "sensecap-watcher.h"

typedef struct {
    void (*done)(void *arg);
    void *arg;
} pend_t;

static QueueHandle_t s_inflight;  // our queued regions, in send order
static SemaphoreHandle_t s_idle;  // given when the last of them has been sent
static esp_lcd_panel_handle_t s_panel;

// Replaces esp_lvgl_port's "color transfer done" callback for good. Transfers complete in order and never
// interleave (callers hold the LVGL lock while theirs are in flight), so: ours if we have one queued,
// otherwise it was LVGL's flush, and LVGL is told exactly as the port would have.
static bool IRAM_ATTR panel_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *user)
{
    pend_t p;
    BaseType_t hp = pdFALSE;
    if (xQueueReceiveFromISR(s_inflight, &p, &hp) == pdTRUE) {
        if (p.done) p.done(p.arg);
        if (uxQueueMessagesWaitingFromISR(s_inflight) == 0) xSemaphoreGiveFromISR(s_idle, &hp);
    } else {
        lv_disp_flush_ready((lv_disp_drv_t *)user);
    }
    return hp == pdTRUE;
}

bool lab_panel_init(void)
{
    if (s_panel) return true;
    esp_lcd_panel_io_handle_t io = bsp_lcd_get_panel_io();
    lv_disp_t *disp = lab_hw_disp();
    if (!io || !disp || !bsp_lcd_get_panel_handle()) return false;
    s_inflight = xQueueCreate(64, sizeof(pend_t));
    s_idle = xSemaphoreCreateBinary();
    const esp_lcd_panel_io_callbacks_t cbs = {.on_color_trans_done = panel_done};
    lvgl_port_lock(0);  // no LVGL flush in flight while the callback is swapped
    esp_lcd_panel_io_register_event_callbacks(io, &cbs, disp->driver);
    lvgl_port_unlock();
    s_panel = bsp_lcd_get_panel_handle();
    return true;
}

void lab_panel_lock(void)
{
    lvgl_port_lock(0);
    // LVGL can return (and release its lock) with its last flush still on the bus; its completion must reach
    // LVGL before ours are queued, or the callback would hand it to us. Wait for that flush to finish.
    lv_disp_t *d = lab_hw_disp();
    while (d && d->driver->draw_buf->flushing) vTaskDelay(1);
    xSemaphoreTake(s_idle, 0);  // clear a stale "idle"
}

void lab_panel_draw(int x0, int y0, int x1, int y1, const void *buf, void (*done)(void *arg), void *arg)
{
    pend_t p = {.done = done, .arg = arg};
    xQueueSend(s_inflight, &p, portMAX_DELAY);
    esp_lcd_panel_draw_bitmap(s_panel, x0, y0, x1, y1, buf);
}

void lab_panel_unlock(void)
{
    while (uxQueueMessagesWaiting(s_inflight)) xSemaphoreTake(s_idle, pdMS_TO_TICKS(50));
    lvgl_port_unlock();
}
