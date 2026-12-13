#include "ios_keyboard_x4pro.h"
#include "gt911_touch.h"
#include "uc8279_fast.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "x4pro_main";

/* Xteink X4 Pro verified physical buttons (active-LOW with pull-up). */
#define X4_BTN_BACK 0
#define X4_BTN_DOWN 7
#define X4_BTN_UP   3

static bool usb_read_exact(uint8_t *dst, size_t len, TickType_t timeout_ticks)
{
    size_t got = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ticks * 1000LL;
    while (got < len) {
        int64_t rem_ms = (deadline - esp_timer_get_time()) / 1000LL;
        if (rem_ms <= 0) return false;
        int n = usb_serial_jtag_read_bytes(dst + got, len - got, pdMS_TO_TICKS((uint32_t)rem_ms));
        if (n > 0) got += (size_t)n;
    }
    return true;
}

/* Runs pinned to Core 1 so USB key/touch packets are ingested with <1 ms latency even while
 * Core 0 is executing UC8279 display scans.
 * Protocols:
 *   0xA7 <type> <code>                                       -> keyboard/control event
 *   0xA8 <count> [<id> <x_lo> <x_hi> <y_lo> <y_hi>]*count    -> simulated real GT911 touch frame!
 *   0xA8 0xFF                                                -> dump current text/chat state log */
static void x4_usb_keyboard_task(void *unused)
{
    (void)unused;
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 1024;
    cfg.tx_buffer_size = 1024;
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "USB-JTAG RX install failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "X4_USB_KB,ready,1,touch_inject,1");
    for (;;) {
        uint8_t header = 0;
        int n = usb_serial_jtag_read_bytes(&header, 1, pdMS_TO_TICKS(50));
        if (n <= 0) continue;
        if (header == 0xA7) {
            uint8_t pair[2] = {0, 0};
            if (usb_read_exact(pair, 2, pdMS_TO_TICKS(50))) {
                x4_keyboard_push_event(pair[0], pair[1]);
            }
        } else if (header == 0xA8) {
            uint8_t count = 0;
            if (!usb_read_exact(&count, 1, pdMS_TO_TICKS(50))) continue;
            if (count == 0xFF) {
                x4_keyboard_push_event(X4_KB_EVT_CONTROL, X4_KB_CTL_DUMP_STATE);
                continue;
            }
            if (count > GT911_MAX_POINTS) continue;
            gt911_frame_t tf;
            memset(&tf, 0, sizeof(tf));
            tf.ts_us = esp_timer_get_time();
            tf.count = count;
            bool ok = true;
            for (uint8_t i = 0; i < count; ++i) {
                uint8_t raw[5];
                if (!usb_read_exact(raw, sizeof(raw), pdMS_TO_TICKS(50))) {
                    ok = false;
                    break;
                }
                tf.pts[i].id = raw[0];
                tf.pts[i].x = (uint16_t)(raw[1] | ((uint16_t)raw[2] << 8));
                tf.pts[i].y = (uint16_t)(raw[3] | ((uint16_t)raw[4] << 8));
            }
            if (ok) {
                (void)gt911_touch_inject(&tf);
            }
        }
    }
}

static void x4_buttons_task(void *unused)
{
    (void)unused;
    const gpio_config_t btns = {
        .pin_bit_mask = (1ULL << X4_BTN_BACK) | (1ULL << X4_BTN_DOWN) | (1ULL << X4_BTN_UP),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&btns);

    bool prev_back = false, prev_down = false, prev_up = false;
    for (;;) {
        bool back = gpio_get_level(X4_BTN_BACK) == 0;
        bool down = gpio_get_level(X4_BTN_DOWN) == 0;
        bool up   = gpio_get_level(X4_BTN_UP) == 0;
        if (back && !prev_back) x4_keyboard_push_event(X4_KB_EVT_CONTROL, X4_KB_CTL_CLEAN);
        if (down && !prev_down) x4_keyboard_push_event(X4_KB_EVT_CONTROL, X4_KB_CTL_CLEAR);
        if (up   && !prev_up)   x4_keyboard_push_event(X4_KB_EVT_CONTROL, X4_KB_CTL_CYCLE_PROFILE);
        prev_back = back;
        prev_down = down;
        prev_up = up;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

void app_main(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
        reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT ||
        reason == ESP_RST_BROWNOUT) {
        ESP_LOGE(TAG, "Reset reason %d: refusing auto-start after fault", reason);
        return;
    }

    ESP_LOGI(TAG, "X4PRO_BOOT,dram,%u,psram,%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    esp_err_t err = uc8279_fast_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UC8279 init failed: %s", esp_err_to_name(err));
        return;
    }

    err = gt911_touch_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GT911 init warning: %s (continuing with USB input)", esp_err_to_name(err));
    }

    xTaskCreatePinnedToCore(x4_usb_keyboard_task, "x4_usb_kb", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(x4_buttons_task, "x4_btns", 2048, NULL, 2, NULL, 1);
    x4_keyboard_run();
}
