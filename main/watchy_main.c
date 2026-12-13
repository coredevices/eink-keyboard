#include "ios_keyboard.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "watchy_kb";

/* Watchy v1.0 left-side buttons (active HIGH, external pull-downs). */
#define WATCHY_BTN_TOP_LEFT 25
#define WATCHY_BTN_BOT_LEFT 26

static void watch_uart_keyboard(void *unused)
{
    (void)unused;
    esp_err_t err = uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "UART0 install failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "WATCHY_UART_KB,ready,1");
    for (;;) {
        uint8_t header = 0;
        int n = uart_read_bytes(UART_NUM_0, &header, 1, pdMS_TO_TICKS(50));
        if (n <= 0) continue;
        if (header == 0xA7) {
            uint8_t pair[2] = {0, 0};
            if (uart_read_bytes(UART_NUM_0, pair, 2, pdMS_TO_TICKS(50)) == 2) {
                ios_keyboard_push_event(pair[0], pair[1]);
                if (pair[0] == IOS_KB_EVT_KEY_DOWN || pair[0] == IOS_KB_EVT_CONTROL)
                    ESP_LOGI(TAG, "WATCHY_KB_RX,%u,0x%02x", pair[0], pair[1]);
            }
        }
    }
}

static void watch_board_buttons(void *unused)
{
    (void)unused;
    const gpio_config_t btns = {
        .pin_bit_mask = (1ULL << WATCHY_BTN_TOP_LEFT) | (1ULL << WATCHY_BTN_BOT_LEFT),
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    (void)gpio_config(&btns);
    bool prev_top = false, prev_bot = false;
    for (;;) {
        bool top = gpio_get_level(WATCHY_BTN_TOP_LEFT) != 0;
        bool bot = gpio_get_level(WATCHY_BTN_BOT_LEFT) != 0;
        if (top && !prev_top) ios_keyboard_push_event(IOS_KB_EVT_CONTROL, IOS_KB_CTL_CLEAN);
        if (bot && !prev_bot) ios_keyboard_push_event(IOS_KB_EVT_CONTROL, IOS_KB_CTL_CLEAR);
        prev_top = top;
        prev_bot = bot;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

void app_main(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
        reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT ||
        reason == ESP_RST_BROWNOUT) {
        ESP_LOGE(TAG, "Reset reason %d: refusing auto-start after fault; power-cycle to retry", reason);
        return;
    }
    /* Silence per-scan fast_display INFO logs: at 115200 baud UART0 they block ~29 ms/scan. */
    esp_log_level_set("fast_display", ESP_LOG_WARN);
    ESP_LOGI(TAG, "WATCHY_BOOT,free_dram,%u,largest,%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    xTaskCreate(watch_uart_keyboard, "uart_kb", 3072, NULL, 4, NULL);
    xTaskCreate(watch_board_buttons, "watchy_btn", 2048, NULL, 2, NULL);
    ios_keyboard_run();
}
