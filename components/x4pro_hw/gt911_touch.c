#include "gt911_touch.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "gt911_touch";

/* Xteink X4 Pro verified GT911 touch pins (boards/xteink_x4_pro/xteink_x4_pro.dts). */
#define PIN_TOUCH_PWR 2  /* Active LOW power rail enable */
#define PIN_TOUCH_RST 4  /* Active LOW reset */
#define PIN_TOUCH_INT 10 /* Address select during reset, then INT */
#define PIN_I2C_SDA   39
#define PIN_I2C_SCL   38

#define GT911_ADDR_PRIMARY   0x5D
#define GT911_ADDR_ALT       0x14
#define GT911_REG_PRODUCT_ID 0x8140
#define GT911_REG_STATUS     0x814E
#define GT911_REG_POINTS     0x814F /* 8 bytes per point: [id, x_lo, x_hi, y_lo, y_hi, sz_lo, sz_hi, rsv] */

#define GT911_PANEL_W 480
#define GT911_PANEL_H 800

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool s_ready;

static esp_err_t gt911_read_reg(uint16_t reg, uint8_t *buf, size_t len)
{
    const uint8_t addr[2] = {(uint8_t)(reg >> 8), (uint8_t)reg};
    return i2c_master_transmit_receive(s_dev, addr, sizeof(addr), buf, len, 50);
}

static esp_err_t gt911_write_u8(uint16_t reg, uint8_t val)
{
    const uint8_t msg[3] = {(uint8_t)(reg >> 8), (uint8_t)reg, val};
    return i2c_master_transmit(s_dev, msg, sizeof(msg), 50);
}

static esp_err_t gt911_probe_addr(uint8_t addr, char id_out[5])
{
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 100000,
    };
    esp_err_t err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) return err;

    uint8_t id[4] = {0};
    err = gt911_read_reg(GT911_REG_PRODUCT_ID, id, sizeof(id));
    if (err == ESP_OK && memcmp(id, "911", 3) == 0) {
        memcpy(id_out, id, 4);
        id_out[4] = '\0';
        return ESP_OK;
    }
    i2c_master_bus_rm_device(s_dev);
    s_dev = NULL;
    return err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
}

esp_err_t gt911_touch_init(void)
{
    /* Enable GT911 power rail (GPIO 2 active LOW) and wait 50 ms startup delay. */
    const gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << PIN_TOUCH_PWR) | (1ULL << PIN_TOUCH_RST) | (1ULL << PIN_TOUCH_INT),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out_cfg);
    gpio_set_level(PIN_TOUCH_PWR, 0);
    gpio_set_level(PIN_TOUCH_RST, 0);
    gpio_set_level(PIN_TOUCH_INT, 0);
    vTaskDelay(pdMS_TO_TICKS(55));

    /* Exact Goodix GT911 0x5D address-select handshake (matches drivers/touch/gt911.c):
     * INT=LOW while RST rises LOW->HIGH selects 0x5D. */
    gpio_set_level(PIN_TOUCH_INT, 0);
    gpio_set_level(PIN_TOUCH_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_TOUCH_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_TOUCH_INT, 0);
    vTaskDelay(pdMS_TO_TICKS(50));

    const gpio_config_t int_in = {
        .pin_bit_mask = (1ULL << PIN_TOUCH_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&int_in);
    vTaskDelay(pdMS_TO_TICKS(50));

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) return err;

    char id[5] = {0};
    uint8_t found_addr = GT911_ADDR_PRIMARY;
    err = gt911_probe_addr(GT911_ADDR_PRIMARY, id);
    if (err != ESP_OK) {
        found_addr = GT911_ADDR_ALT;
        err = gt911_probe_addr(GT911_ADDR_ALT, id);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GT911 not found on 0x5D or 0x14 (%s)", esp_err_to_name(err));
        return err;
    }

    /* Clear any stale ready bit so first touch reads cleanly, and log controller config. */
    (void)gt911_write_u8(GT911_REG_STATUS, 0);
    uint8_t cfg[7] = {0};
    if (gt911_read_reg(0x8047, cfg, sizeof(cfg)) == ESP_OK) {
        uint16_t max_x = (uint16_t)(cfg[1] | ((uint16_t)cfg[2] << 8));
        uint16_t max_y = (uint16_t)(cfg[3] | ((uint16_t)cfg[4] << 8));
        ESP_LOGI(TAG, "GT911_CFG,ver,0x%02x,max_x,%u,max_y,%u,touches,%u,sw1,0x%02x",
                 cfg[0], max_x, max_y, cfg[5] & 0x0Fu, cfg[6]);
    }
    s_ready = true;
    ESP_LOGI(TAG, "GT911_INIT,ok,addr,0x%02x,id,%s", found_addr, id);
    return ESP_OK;
}

bool gt911_touch_poll(gt911_frame_t *out)
{
    if (!s_ready || !out) return false;
    uint8_t status = 0;
    if (gt911_read_reg(GT911_REG_STATUS, &status, 1) != ESP_OK) {
        return false;
    }
    if ((status & 0x80u) == 0) {
        return false;
    }

    uint8_t count = status & 0x0Fu;
    uint8_t raw[GT911_MAX_POINTS * 8];
    esp_err_t err = ESP_OK;
    if (count > 0 && count <= GT911_MAX_POINTS) {
        err = gt911_read_reg(GT911_REG_POINTS, raw, (size_t)count * 8u);
    }
    /* Always ack 0x814E so GT911 arms the next sample. */
    (void)gt911_write_u8(GT911_REG_STATUS, 0);
    if (err != ESP_OK || count > GT911_MAX_POINTS) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->count = count;
    out->home_pressed = (status & 0x10u) != 0;
    for (uint8_t i = 0; i < count; ++i) {
        const uint8_t *p = raw + (size_t)i * 8u;
        uint16_t x = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
        uint16_t y = (uint16_t)(p[3] | ((uint16_t)p[4] << 8));
        if (x >= GT911_PANEL_W) x = GT911_PANEL_W - 1;
        if (y >= GT911_PANEL_H) y = GT911_PANEL_H - 1;
        out->pts[i].id = p[0];
        out->pts[i].x = x;
        out->pts[i].y = y;
    }
    return true;
}
