#include "uc8279_fast.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "uc8279_fast";

/* Xteink X4 Pro verified pinout (boards/xteink_x4_pro/xteink_x4_pro.dts). */
#define PIN_POWER_LATCH 1
#define PIN_SPI_SCK     12
#define PIN_SPI_MOSI    11
#define PIN_SPI_CS      13
#define PIN_DC          18
#define PIN_RST         14
#define PIN_BUSY        6  /* Active LOW: 0 = busy, 1 = idle */

#define UC_SPI_HZ       40000000
#define UC_GATE_OFFSET  120
#define UC_CTRL_W       800
#define UC_CTRL_H       600
#define UC_FULL_ROW_B   (UC_CTRL_W / 8)         /* 100 bytes/gate */
#define UC_BOT_ROW_B    (X4_KB_H / 8)           /* 50 bytes/gate for 480x400 half */
#define UC_BOT_PLANE_B  (X4_KB_W * UC_BOT_ROW_B) /* 24,000 bytes */
#define UC_LUT_BYTES    49                      /* 42 active + 7 zero pad */

/* UC8279 command set (verified for panel ID 0x68 on Xteink X4 Pro). */
enum {
    UC_PSR       = 0x00,
    UC_PWR       = 0x01,
    UC_POF       = 0x02,
    UC_PFS       = 0x03,
    UC_PON       = 0x04,
    UC_DTM1_OLD  = 0x10,
    UC_DRF       = 0x12,
    UC_DTM2_NEW  = 0x13,
    UC_LUT_BASE  = 0x20,
    UC_PLL       = 0x30,
    UC_CDI       = 0x50,
    UC_TRES      = 0x61,
    UC_GSST      = 0x65,
    UC_VDCS      = 0x82,
    UC_PTL       = 0x90,
    UC_PTIN      = 0x91,
    UC_PTOUT     = 0x92,
    UC_CCSET     = 0xE0,
    UC_GATE_SCAN = 0xE1,
    UC_TSSET     = 0xE5,
};

#define UC_RAIL_BLACK 1u
#define UC_RAIL_WHITE 2u

typedef struct {
    const char *name;
    uint8_t frames_black;
    uint8_t frames_white;
    uint8_t target[4];   /* target darkness level (0..7) for shades 0=W, 1=L, 2=D, 3=K */
    uint8_t clear_extra; /* extra pure-white clearing scans (0..3) after dark->white or dark->light */
} profile_cfg_t;

/* High-contrast jet-black asymmetric profiles: longer black pulses (2F-4F) reach deep
 * ink blackness matching stock DU, while stronger white pulses + clear_extra erase teardrops cleanly. */
static const profile_cfg_t s_profiles[UC8279_PROFILE_COUNT] = {
    [UC8279_PROFILE_BALANCED] = {
        .name = "BLACK",
        .frames_black = 3,
        .frames_white = 4,
        .target = {0, 1, 2, 4},
        .clear_extra = 2,
    },
    [UC8279_PROFILE_ULTRAFAST] = {
        .name = "FAST",
        .frames_black = 2,
        .frames_white = 3,
        .target = {0, 1, 2, 4},
        .clear_extra = 1,
    },
    [UC8279_PROFILE_CRISP] = {
        .name = "DEEP",
        .frames_black = 4,
        .frames_white = 5,
        .target = {0, 1, 2, 4},
        .clear_extra = 2,
    },
};

/* Per-pixel optical state for bottom half (480x400 = 192,000 bytes, controller scan order):
 * bits 0..2: cur darkness position (0 = pure white .. 7 = jet black)
 * bits 3..4: target shade (0=W, 1=L, 2=D, 3=K)
 * bits 5..6: clear_cnt (0..3): forces white clear ALL THE WAY down to cur==0 + clear_cnt extra
 *            white scans BEFORE stepping up to target (bounces dark->light-gray through white!).
 * bit  7:    ACTIVE flag (1 = needs pulse, 0 = settled -> 8-pixel 0x80808080 fast-skip!) */
#define ST_CUR(v)   ((uint8_t)((v) & 0x07u))
#define ST_DST(v)   ((uint8_t)(((v) >> 3) & 0x03u))
#define ST_CLR(v)   ((uint8_t)(((v) >> 5) & 0x03u))
#define ST_ACTIVE   0x80u
#define ST_PACK(cur, dst, clr, act) \
    ((uint8_t)(((cur) & 0x07u) | (((dst) & 0x03u) << 3) | (((clr) & 0x03u) << 5) | ((act) ? ST_ACTIVE : 0u)))

static spi_device_handle_t s_spi;
static SemaphoreHandle_t s_busy_sem;
static bool s_powered;
static bool s_fast_entered;
static uc8279_profile_t s_profile = UC8279_PROFILE_BALANCED;

static uint8_t *s_target_fb;   /* 480x400 2bpp, 48,000 bytes */
static uint8_t *s_px_state;    /* 480x400 1B/px in internal SRAM, 192,000 bytes */
static uint8_t *s_old_plane;   /* DMA buffer 24,000 bytes */
static uint8_t *s_new_plane;   /* DMA buffer 24,000 bytes */

/* Active/dirty bounding box in controller gate/column space for bottom half (cy=479-x, ly=y-400). */
static bool s_has_active;
static int s_act_cy0, s_act_cy1, s_act_ly0, s_act_ly1;
/* Previous scan's driven controller window (cleared to OLD=0,NEW=0 before/after bursts). */
static bool s_prev_dirty;
static int s_prev_cy0, s_prev_cy1;
static uint16_t s_prev_cxb0, s_prev_cxb1;

static void IRAM_ATTR busy_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    if (gpio_get_level(PIN_BUSY) == 1 && s_busy_sem) {
        xSemaphoreGiveFromISR(s_busy_sem, &woken);
        if (woken) portYIELD_FROM_ISR();
    }
}

static esp_err_t spi_send_bytes(bool is_data, const uint8_t *data, size_t len)
{
    gpio_set_level(PIN_DC, is_data ? 1 : 0);
    if (len == 0) return ESP_OK;

    const size_t chunk_max = UC_BOT_PLANE_B;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > chunk_max) n = chunk_max;
        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = n * 8;
        t.tx_buffer = data + off;
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) return err;
        off += n;
    }
    return ESP_OK;
}

static esp_err_t uc_cmd(uint8_t cmd, const uint8_t *data, size_t len)
{
    esp_err_t err = spi_send_bytes(false, &cmd, 1);
    if (err != ESP_OK || !data || len == 0) return err;
    return spi_send_bytes(true, data, len);
}

static esp_err_t uc_cmd1(uint8_t cmd, uint8_t val)
{
    return uc_cmd(cmd, &val, 1);
}

static esp_err_t uc_wait_idle(bool wait_busy_low_first, uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    if (wait_busy_low_first) {
        int64_t low_deadline = esp_timer_get_time() + 100000LL;
        while (gpio_get_level(PIN_BUSY) == 1) {
            if (esp_timer_get_time() > low_deadline) break;
            esp_rom_delay_us(50);
        }
    } else {
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    while (gpio_get_level(PIN_BUSY) == 0) {
        int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) {
            ESP_LOGW(TAG, "BUSY timeout (%lu ms)", (unsigned long)timeout_ms);
            return ESP_ERR_TIMEOUT;
        }
        uint32_t wait_ticks = pdMS_TO_TICKS((uint32_t)(rem_us / 1000) + 1);
        if (wait_ticks > pdMS_TO_TICKS(50)) wait_ticks = pdMS_TO_TICKS(50);
        if (wait_ticks < 1) wait_ticks = 1;
        (void)xSemaphoreTake(s_busy_sem, wait_ticks);
    }
    return ESP_OK;
}

static esp_err_t uc_partial_window(uint16_t cx_b0, uint16_t cx_b1, uint16_t cy0, uint16_t cy1)
{
    uint16_t x0 = cx_b0 * 8u;
    uint16_t x1 = cx_b1 * 8u + 7u;
    uint16_t y0 = cy0 + UC_GATE_OFFSET;
    uint16_t y1 = cy1 + UC_GATE_OFFSET;
    const uint8_t coords[9] = {
        (uint8_t)(x0 >> 8), (uint8_t)x0,
        (uint8_t)(x1 >> 8), (uint8_t)x1,
        (uint8_t)(y0 >> 8), (uint8_t)y0,
        (uint8_t)(y1 >> 8), (uint8_t)y1,
        1,
    };
    esp_err_t err = uc_cmd(UC_PTIN, NULL, 0);
    if (err == ESP_OK) err = uc_cmd(UC_PTL, coords, sizeof(coords));
    return err;
}

static void uc_clear_prev_ram(void)
{
    if (!s_prev_dirty) return;
    uint16_t clr_rb = (uint16_t)(s_prev_cxb1 - s_prev_cxb0 + 1);
    uint16_t clr_g = (uint16_t)(s_prev_cy1 - s_prev_cy0 + 1);
    size_t clr_bytes = (size_t)clr_g * clr_rb;
    memset(s_old_plane, 0, clr_bytes);
    if (uc_partial_window(s_prev_cxb0, s_prev_cxb1, (uint16_t)s_prev_cy0, (uint16_t)s_prev_cy1) == ESP_OK) {
        (void)uc_cmd(UC_DTM1_OLD, s_old_plane, clr_bytes);
        (void)uc_cmd(UC_PTOUT, NULL, 0);
    }
    if (uc_partial_window(s_prev_cxb0, s_prev_cxb1, (uint16_t)s_prev_cy0, (uint16_t)s_prev_cy1) == ESP_OK) {
        (void)uc_cmd(UC_DTM2_NEW, s_old_plane, clr_bytes);
        (void)uc_cmd(UC_PTOUT, NULL, 0);
    }
    s_prev_dirty = false;
}

static void uc_build_lut(const profile_cfg_t *p, unsigned index, uint8_t lut[UC_LUT_BYTES])
{
    const uint8_t fb = p->frames_black;
    const uint8_t fw = p->frames_white;
    const uint8_t total = fb > fw ? fb : fw;
    /* UC8279 LUT banks: 0=VCOM, 1=WW(1->1 hold), 2=KW(0->1 white), 3=WK(1->0 black), 4=KK(0->0 hold). */
    const uint8_t rail = (index == 2) ? UC_RAIL_WHITE : ((index == 3) ? UC_RAIL_BLACK : 0);
    const uint8_t drive = (index == 2) ? fw : ((index == 3) ? fb : 0);

    memset(lut, 0, UC_LUT_BYTES);
    lut[0] = 1;
    lut[1] = rail ? (uint8_t)((rail << 6) | drive) : total;
    lut[2] = rail ? (uint8_t)(total - drive) : 0;
    lut[5] = 1;
    lut[6] = 1;
}

static esp_err_t uc_enter_fast_mode(void)
{
    if (s_fast_entered && s_powered) return ESP_OK;

    static const uint8_t pwr[5] = {0x17, 0x00, 0x78, 0x78, 0x14}; /* Full +-15 V source rails */
    esp_err_t err = uc_cmd1(UC_CDI, 0xD7);
    if (err == ESP_OK) err = uc_cmd1(UC_CCSET, 0x02);
    if (err == ESP_OK) err = uc_cmd1(UC_TSSET, 0x5A);
    if (err == ESP_OK) err = uc_cmd(UC_PWR, pwr, sizeof(pwr));
    if (err == ESP_OK && !s_powered) {
        err = uc_cmd(UC_PON, NULL, 0);
        if (err == ESP_OK) err = uc_wait_idle(false, 2000);
        if (err == ESP_OK) s_powered = true;
    }
    if (err == ESP_OK) err = uc_cmd1(UC_PFS, 0x20);
    if (err == ESP_OK) err = uc_cmd1(UC_GATE_SCAN, 0x02);
    if (err == ESP_OK) s_fast_entered = true;
    return err;
}

static inline uint8_t read_2bpp(const uint8_t *fb, int x, int y)
{
    return (fb[y * (X4_KB_W / 4) + (x >> 2)] >> ((x & 3) * 2)) & 3u;
}

/* Pack full 480x800 B/W plane (600 gates x 100 bytes; gates 0..119 off-glass white).
 * Xteink X4 Pro is mounted with rotation=270 (quarter=true, flip=true):
 *   controller column cx = y (0..399 = top half, 400..799 = bottom half, MSB first)
 *   controller gate   cy = 479 - x (0..479, hardware gate = cy + 120) */
static esp_err_t uc_write_full_plane(uint8_t cmd, const uint8_t *top_fb, const uint8_t *bot_fb, bool invert)
{
    esp_err_t err = spi_send_bytes(false, &cmd, 1);
    if (err != ESP_OK) return err;

    const unsigned strip_gates = 240;

    memset(s_old_plane, 0xFF, UC_GATE_OFFSET * UC_FULL_ROW_B);
    err = spi_send_bytes(true, s_old_plane, UC_GATE_OFFSET * UC_FULL_ROW_B);
    if (err != ESP_OK) return err;

    for (unsigned g0 = 0; g0 < X4_PANEL_W; g0 += strip_gates) {
        unsigned cnt = X4_PANEL_W - g0;
        if (cnt > strip_gates) cnt = strip_gates;
        for (unsigned i = 0; i < cnt; ++i) {
            unsigned cy = g0 + i;
            unsigned x = (X4_PANEL_W - 1u) - cy;
            uint8_t *row = s_old_plane + i * UC_FULL_ROW_B;
            /* Top half: cb 0..49 -> ty = 0..399 */
            for (unsigned cb = 0; cb < 50; ++cb) {
                uint8_t b = 0;
                for (unsigned bit = 0; bit < 8; ++bit) {
                    unsigned ty = cb * 8 + bit;
                    uint8_t sh = top_fb ? read_2bpp(top_fb, (int)x, (int)ty) : 0;
                    uint8_t is_white = (sh >= 2u) ? 0u : 1u;
                    if (invert) is_white ^= 1u;
                    b = (uint8_t)((b << 1) | is_white);
                }
                row[cb] = b;
            }
            /* Bottom half: cb 50..99 -> ly = 0..399 */
            for (unsigned cb = 50; cb < 100; ++cb) {
                uint8_t b = 0;
                for (unsigned bit = 0; bit < 8; ++bit) {
                    unsigned ly = (cb - 50u) * 8 + bit;
                    uint8_t sh = bot_fb ? read_2bpp(bot_fb, (int)x, (int)ly) : 0;
                    uint8_t is_white = (sh == 3u) ? 0u : 1u;
                    if (invert) is_white ^= 1u;
                    b = (uint8_t)((b << 1) | is_white);
                }
                row[cb] = b;
            }
        }
        err = spi_send_bytes(true, s_old_plane, cnt * UC_FULL_ROW_B);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

esp_err_t uc8279_fast_init(void)
{
    const gpio_config_t latch_cfg = {
        .pin_bit_mask = (1ULL << PIN_POWER_LATCH),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&latch_cfg);
    gpio_set_level(PIN_POWER_LATCH, 1);

    const gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << PIN_DC) | (1ULL << PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out_cfg);
    gpio_set_level(PIN_DC, 0);
    gpio_set_level(PIN_RST, 1);

    const gpio_config_t busy_cfg = {
        .pin_bit_mask = (1ULL << PIN_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_POSEDGE,
    };
    gpio_config(&busy_cfg);

    s_busy_sem = xSemaphoreCreateBinary();
    if (!s_busy_sem) return ESP_ERR_NO_MEM;
    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) return isr_err;
    gpio_isr_handler_add(PIN_BUSY, busy_isr, NULL);

    s_old_plane = heap_caps_malloc(UC_BOT_PLANE_B, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_new_plane = heap_caps_malloc(UC_BOT_PLANE_B, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_px_state = heap_caps_malloc(X4_KB_W * X4_KB_H, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_px_state) s_px_state = heap_caps_malloc(X4_KB_W * X4_KB_H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_target_fb = heap_caps_malloc(X4_KB_FB_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_target_fb) s_target_fb = heap_caps_malloc(X4_KB_FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_old_plane || !s_new_plane || !s_target_fb || !s_px_state) {
        ESP_LOGE(TAG, "Buffer alloc failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "UC8279_MEM,state_internal,%d", esp_ptr_internal(s_px_state) ? 1 : 0);
    memset(s_target_fb, 0, X4_KB_FB_BYTES);
    memset(s_px_state, 0, X4_KB_W * X4_KB_H);

    spi_bus_config_t buscfg = {
        .mosi_io_num = PIN_SPI_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_SPI_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = UC_BOT_PLANE_B + 64,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = UC_SPI_HZ,
        .mode = 0,
        .spics_io_num = PIN_SPI_CS,
        .queue_size = 2,
    };
    err = spi_bus_add_device(SPI2_HOST, &devcfg, &s_spi);
    if (err != ESP_OK) return err;

    gpio_set_level(PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(15));
    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(35));

    static const uint8_t psr[2]  = {0x37, 0x4D};
    static const uint8_t tres[4] = {0x03, 0x20, 0x02, 0x58};
    static const uint8_t gsst[4] = {0x00, 0x00, 0x00, 0x00};
    err = uc_cmd(UC_PSR, psr, sizeof(psr));
    if (err == ESP_OK) err = uc_cmd(UC_TRES, tres, sizeof(tres));
    if (err == ESP_OK) err = uc_cmd(UC_GSST, gsst, sizeof(gsst));
    if (err == ESP_OK) err = uc_cmd1(UC_PFS, 0x20);
    if (err == ESP_OK) err = uc_cmd1(UC_PLL, 0x0E);
    if (err == ESP_OK) err = uc_cmd1(UC_GATE_SCAN, 0x02);

    s_powered = false;
    s_fast_entered = false;
    s_has_active = false;
    s_prev_dirty = false;
    ESP_LOGI(TAG, "UC8279_INIT,ok,spi_hz,%d,busy_level,%d", UC_SPI_HZ, gpio_get_level(PIN_BUSY));
    return err;
}

esp_err_t uc8279_fast_full_clean(const uint8_t *top_fb_2bpp, const uint8_t *bot_fb_2bpp)
{
    int64_t t0 = esp_timer_get_time();
    s_fast_entered = false;

    esp_err_t err = uc_write_full_plane(UC_DTM1_OLD, top_fb_2bpp, bot_fb_2bpp, true);
    if (err == ESP_OK) err = uc_write_full_plane(UC_DTM2_NEW, top_fb_2bpp, bot_fb_2bpp, false);
    if (err == ESP_OK) err = uc_cmd1(UC_CDI, 0x97);
    if (err == ESP_OK) err = uc_cmd1(UC_CCSET, 0x02);
    if (err == ESP_OK) err = uc_cmd1(UC_TSSET, 0x1E);
    if (err == ESP_OK && !s_powered) {
        err = uc_cmd(UC_PON, NULL, 0);
        if (err == ESP_OK) err = uc_wait_idle(false, 3000);
        if (err == ESP_OK) s_powered = true;
    }
    static const uint8_t psr_otp[2] = {0x17, 0x4D};
    if (err == ESP_OK) err = uc_cmd(UC_PSR, psr_otp, sizeof(psr_otp));
    if (err == ESP_OK) err = uc_cmd(UC_DRF, NULL, 0);
    if (err == ESP_OK) err = uc_wait_idle(true, 6000);

    /* Sync OLD plane to NEW, and power-cycle rails so fast mode locks full +-15 V UC_PWR! */
    if (err == ESP_OK) err = uc_write_full_plane(UC_DTM1_OLD, top_fb_2bpp, bot_fb_2bpp, false);
    if (err == ESP_OK && s_powered) {
        (void)uc_cmd(UC_POF, NULL, 0);
        (void)uc_wait_idle(false, 2000);
        s_powered = false;
    }

    const profile_cfg_t *p = &s_profiles[s_profile];
    const uint8_t max_pos = p->target[3];
    if (bot_fb_2bpp) {
        memcpy(s_target_fb, bot_fb_2bpp, X4_KB_FB_BYTES);
    } else {
        memset(s_target_fb, 0, X4_KB_FB_BYTES);
    }
    bool any_gray = false;
    int gcy0 = X4_KB_W, gcy1 = -1, gly0 = X4_KB_H, gly1 = -1;
    for (int cy = 0; cy < X4_KB_W; ++cy) {
        int x = (X4_KB_W - 1) - cy;
        uint8_t *st_col = s_px_state + cy * X4_KB_H;
        for (int ly = 0; ly < X4_KB_H; ++ly) {
            uint8_t sh = read_2bpp(s_target_fb, x, ly);
            uint8_t cur = (sh == 3u) ? max_pos : 0u;
            bool act = (cur != p->target[sh]);
            st_col[ly] = ST_PACK(cur, sh, 0, act);
            if (act) {
                any_gray = true;
                if (cy < gcy0) gcy0 = cy;
                if (cy > gcy1) gcy1 = cy;
                if (ly < gly0) gly0 = ly;
                if (ly > gly1) gly1 = ly;
            }
        }
    }
    s_has_active = any_gray;
    s_act_cy0 = gcy0;
    s_act_cy1 = gcy1;
    s_act_ly0 = gly0;
    s_act_ly1 = gly1;
    s_prev_dirty = false;

    int64_t dt_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "UC8279_FULL_CLEAN,ms,%lld,gray_pending,%d", (long long)dt_ms, (int)any_gray);
    return err;
}

/* Crisp stock differential DU refresh strictly inside top chat band (y = 56..399, cb = 7..49).
 * Leaves OLD == NEW in top half so bottom-half fast scans hold the entire top half at 0 V. */
esp_err_t uc8279_fast_update_top_chat(const uint8_t *prev_top_2bpp, const uint8_t *new_top_2bpp)
{
    if (!new_top_2bpp) return ESP_ERR_INVALID_ARG;
    int64_t t0 = esp_timer_get_time();

    /* Ensure bottom half controller RAM has OLD==NEW (0,0) before triggering a top-half DU DRF. */
    uc_clear_prev_ram();
    s_fast_entered = false;

    const uint16_t cb0 = 7;   /* y = 56 */
    const uint16_t cb1 = 49;  /* y = 399 (strictly < 400!) */
    const uint16_t row_bytes = (uint16_t)(cb1 - cb0 + 1); /* 43 bytes/gate */
    const uint16_t gates = X4_PANEL_W;
    const size_t plane_bytes = (size_t)gates * row_bytes; /* 20,640 bytes (< 24 KB DMA buf!) */

    for (uint16_t cy = 0; cy < gates; ++cy) {
        int x = (X4_PANEL_W - 1) - (int)cy;
        uint8_t *old_row = s_old_plane + (size_t)cy * row_bytes;
        uint8_t *new_row = s_new_plane + (size_t)cy * row_bytes;
        for (uint16_t bi = 0; bi < row_bytes; ++bi) {
            uint16_t cb = cb0 + bi;
            uint8_t ob = 0, nb = 0;
            for (unsigned bit = 0; bit < 8; ++bit) {
                int ty = (int)(cb * 8u + bit);
                uint8_t sh_old = prev_top_2bpp ? read_2bpp(prev_top_2bpp, x, ty) : 0;
                uint8_t sh_new = read_2bpp(new_top_2bpp, x, ty);
                ob = (uint8_t)((ob << 1) | (sh_old >= 2u ? 0u : 1u));
                nb = (uint8_t)((nb << 1) | (sh_new >= 2u ? 0u : 1u));
            }
            old_row[bi] = ob;
            new_row[bi] = nb;
        }
    }

    esp_err_t err = uc_partial_window(cb0, cb1, 0, X4_PANEL_W - 1);
    if (err == ESP_OK) err = uc_cmd(UC_DTM1_OLD, s_old_plane, plane_bytes);
    if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);

    if (err == ESP_OK) err = uc_partial_window(cb0, cb1, 0, X4_PANEL_W - 1);
    if (err == ESP_OK) err = uc_cmd(UC_DTM2_NEW, s_new_plane, plane_bytes);
    if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);

    /* Stock partial DU waveform (verified in drivers/display/uc8279_x4.c prv_drive_du). */
    if (err == ESP_OK) err = uc_cmd1(UC_CDI, 0xD7);
    if (err == ESP_OK) err = uc_cmd1(UC_CCSET, 0x02);
    if (err == ESP_OK) err = uc_cmd1(UC_TSSET, 0x5A);
    if (err == ESP_OK) err = uc_cmd1(UC_PFS, 0x20);
    if (err == ESP_OK) err = uc_cmd1(UC_GATE_SCAN, 0x02);
    if (err == ESP_OK) err = uc_cmd1(UC_PLL, 0x0E);
    if (err == ESP_OK && !s_powered) {
        err = uc_cmd(UC_PON, NULL, 0);
        if (err == ESP_OK) err = uc_wait_idle(false, 2000);
        if (err == ESP_OK) s_powered = true;
    }
    static const uint8_t psr_otp[2] = {0x17, 0x4D};
    if (err == ESP_OK) err = uc_partial_window(cb0, cb1, 0, X4_PANEL_W - 1);
    if (err == ESP_OK) err = uc_cmd(UC_PSR, psr_otp, sizeof(psr_otp));
    if (err == ESP_OK) err = uc_cmd(UC_DRF, NULL, 0);
    if (err == ESP_OK) err = uc_wait_idle(true, 3000);
    (void)uc_cmd(UC_PTOUT, NULL, 0);

    /* Sync OLD = NEW in top chat window so future bottom-half scans hold top pixels at 0 V! */
    if (err == ESP_OK) err = uc_partial_window(cb0, cb1, 0, X4_PANEL_W - 1);
    if (err == ESP_OK) err = uc_cmd(UC_DTM1_OLD, s_new_plane, plane_bytes);
    if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);

    /* Power-cycle rails off so next bottom fast scan enters clean +-15 V UC_PWR! */
    if (err == ESP_OK && s_powered) {
        (void)uc_cmd(UC_POF, NULL, 0);
        (void)uc_wait_idle(false, 2000);
        s_powered = false;
    }

    int64_t dt_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "UC8279_TOP_CHAT,ms,%lld", (long long)dt_ms);
    return err;
}

void uc8279_fast_submit_bottom(const uint8_t *bot_fb_2bpp, int x0, int ly0, int x1, int ly1)
{
    if (!bot_fb_2bpp) return;
    if (x0 < 0) x0 = 0;
    if (ly0 < 0) ly0 = 0;
    if (x1 >= X4_KB_W) x1 = X4_KB_W - 1;
    if (ly1 >= X4_KB_H) ly1 = X4_KB_H - 1;
    if (x0 > x1 || ly0 > ly1) return;

    const profile_cfg_t *p = &s_profiles[s_profile];
    const int b0 = x0 >> 2;
    const int b1 = x1 >> 2;
    const int row_stride = X4_KB_W / 4;
    for (int ly = ly0; ly <= ly1; ++ly) {
        const uint8_t *src = bot_fb_2bpp + ly * row_stride;
        uint8_t *dst = s_target_fb + ly * row_stride;
        memcpy(dst + b0, src + b0, (size_t)(b1 - b0 + 1));
    }

    for (int x = x0; x <= x1; ++x) {
        int cy = (X4_KB_W - 1) - x;
        uint8_t *st_col = s_px_state + cy * X4_KB_H;
        const int x_byte = x >> 2;
        const unsigned x_shift = (unsigned)(x & 3) * 2;
        for (int ly = ly0; ly <= ly1; ++ly) {
            uint8_t sh = (s_target_fb[ly * row_stride + x_byte] >> x_shift) & 3u;
            uint8_t st = st_col[ly];
            uint8_t cur = ST_CUR(st);
            uint8_t clr = ST_CLR(st);
            uint8_t prev_dst = ST_DST(st);
            if (sh != prev_dst) {
                /* Key anti-ghosting rule:
                 * 1) Dark (cur >= target[2]) -> White (0): full white + clear_extra extra white scans!
                 * 2) Dark (cur >= target[2]) -> Light Gray (1): bounce ALL THE WAY to pure white first
                 *    (clear_extra white scans) so black teardrop outlines erase cleanly before stepping
                 *    back up from paper-white to uniform light gray!
                 * 3) Stepping darker (sh > prev_dst): cancel pending white clear immediately. */
                if (sh <= 1u && cur >= p->target[2]) {
                    clr = p->clear_extra;
                } else if (sh > prev_dst) {
                    clr = 0;
                }
                bool act = (cur != p->target[sh] || clr > 0);
                st_col[ly] = ST_PACK(cur, sh, clr, act);
                if (act) {
                    if (!s_has_active) {
                        s_has_active = true;
                        s_act_cy0 = s_act_cy1 = cy;
                        s_act_ly0 = s_act_ly1 = ly;
                    } else {
                        if (cy < s_act_cy0) s_act_cy0 = cy;
                        if (cy > s_act_cy1) s_act_cy1 = cy;
                        if (ly < s_act_ly0) s_act_ly0 = ly;
                        if (ly > s_act_ly1) s_act_ly1 = ly;
                    }
                }
            } else if (st & ST_ACTIVE) {
                if (!s_has_active) {
                    s_has_active = true;
                    s_act_cy0 = s_act_cy1 = cy;
                    s_act_ly0 = s_act_ly1 = ly;
                } else {
                    if (cy < s_act_cy0) s_act_cy0 = cy;
                    if (cy > s_act_cy1) s_act_cy1 = cy;
                    if (ly < s_act_ly0) s_act_ly0 = ly;
                    if (ly > s_act_ly1) s_act_ly1 = ly;
                }
            }
        }
    }
}

bool uc8279_fast_has_work(void)
{
    return s_has_active;
}

esp_err_t uc8279_fast_step(uc8279_scan_stats_t *stats)
{
    if (stats) memset(stats, 0, sizeof(*stats));
    if (!s_has_active) return ESP_OK;

    int64_t t_start = esp_timer_get_time();
    const profile_cfg_t *p = &s_profiles[s_profile];

    /* Strictly constrained to bottom 480x400 half: ly = 0..399 -> cx = 400..799 (cb = 50..99). */
    int cy0 = s_act_cy0 < 0 ? 0 : s_act_cy0;
    int cy1 = s_act_cy1 >= X4_KB_W ? X4_KB_W - 1 : s_act_cy1;
    int ly0 = s_act_ly0 < 0 ? 0 : s_act_ly0;
    int ly1 = s_act_ly1 >= X4_KB_H ? X4_KB_H - 1 : s_act_ly1;

    uint16_t cx_b0 = (uint16_t)(50u + (unsigned)(ly0 >> 3));
    uint16_t cx_b1 = (uint16_t)(50u + (unsigned)(ly1 >> 3));
    if (cx_b1 > 99) cx_b1 = 99;

    if (s_prev_dirty) {
        if (s_prev_cy0 < cy0) cy0 = s_prev_cy0;
        if (s_prev_cy1 > cy1) cy1 = s_prev_cy1;
        if (s_prev_cxb0 < cx_b0) cx_b0 = s_prev_cxb0;
        if (s_prev_cxb1 > cx_b1) cx_b1 = s_prev_cxb1;
    }
    uint16_t row_bytes = (uint16_t)(cx_b1 - cx_b0 + 1);
    uint16_t gates = (uint16_t)(cy1 - cy0 + 1);

    uint32_t active_now = 0;
    bool next_any = false;
    int ncy0 = X4_KB_W, ncy1 = -1, nly0 = X4_KB_H, nly1 = -1;
    int drv_cy0 = X4_KB_W, drv_cy1 = -1;
    uint16_t drv_cxb0 = 100, drv_cxb1 = 50;

    for (int gi = 0; gi < gates; ++gi) {
        int cy = cy0 + gi;
        uint8_t *old_row = s_old_plane + (size_t)gi * row_bytes;
        uint8_t *new_row = s_new_plane + (size_t)gi * row_bytes;
        uint8_t *stp = &s_px_state[cy * X4_KB_H + (cx_b0 - 50u) * 8u];
        for (uint16_t bi = 0; bi < row_bytes; ++bi) {
            uint16_t cb = cx_b0 + bi;
            uint32_t w0, w1;
            memcpy(&w0, stp, 4);
            memcpy(&w1, stp + 4, 4);
            if (((w0 | w1) & 0x80808080u) == 0u) {
                old_row[bi] = 0;
                new_row[bi] = 0;
                stp += 8;
                continue;
            }
            uint8_t ob = 0;
            uint8_t nb = 0;
            for (unsigned bit = 0; bit < 8; ++bit, ++stp) {
                uint8_t st = *stp;
                ob <<= 1;
                nb <<= 1;
                if ((st & ST_ACTIVE) == 0u) continue;
                uint8_t cur = ST_CUR(st);
                uint8_t dst = ST_DST(st);
                uint8_t clr = ST_CLR(st);
                uint8_t tgt = p->target[dst];

                if (clr > 0) {
                    /* Forced pure-white clearing phase (runs all the way to cur==0 + clr extra scans!). */
                    nb |= 1u;
                    active_now++;
                    if (cur > 0) {
                        /* White pulse is stronger (frames_white >= frames_black): step cur down by 2! */
                        uint8_t wstep = (p->frames_white >= p->frames_black * 2u) ? 2u : 1u;
                        cur = (cur > wstep) ? (uint8_t)(cur - wstep) : 0u;
                    } else {
                        clr--;
                    }
                } else if (cur < tgt) {
                    ob |= 1u;
                    cur++;
                    active_now++;
                } else if (cur > tgt) {
                    nb |= 1u;
                    uint8_t wstep = (p->frames_white >= p->frames_black * 2u) ? 2u : 1u;
                    if (cur > tgt + wstep) cur = (uint8_t)(cur - wstep);
                    else cur = tgt;
                    active_now++;
                }

                bool still = (cur != tgt || clr > 0);
                *stp = ST_PACK(cur, dst, clr, still);
                if (cy < drv_cy0) drv_cy0 = cy;
                if (cy > drv_cy1) drv_cy1 = cy;
                if (cb < drv_cxb0) drv_cxb0 = cb;
                if (cb > drv_cxb1) drv_cxb1 = cb;
                if (still) {
                    int ly = (int)((cb - 50u) * 8u + bit);
                    next_any = true;
                    if (cy < ncy0) ncy0 = cy;
                    if (cy > ncy1) ncy1 = cy;
                    if (ly < nly0) nly0 = ly;
                    if (ly > nly1) nly1 = ly;
                }
            }
            old_row[bi] = ob;
            new_row[bi] = nb;
        }
    }

    s_has_active = next_any;
    s_act_cy0 = ncy0;
    s_act_cy1 = ncy1;
    s_act_ly0 = nly0;
    s_act_ly1 = nly1;

    if (active_now == 0) {
        return ESP_OK;
    }

    esp_err_t err = uc_enter_fast_mode();
    if (err != ESP_OK) return err;

    const size_t plane_bytes = (size_t)gates * row_bytes;
    err = uc_partial_window(cx_b0, cx_b1, (uint16_t)cy0, (uint16_t)cy1);
    if (err == ESP_OK) err = uc_cmd(UC_DTM1_OLD, s_old_plane, plane_bytes);
    if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);

    if (err == ESP_OK) err = uc_partial_window(cx_b0, cx_b1, (uint16_t)cy0, (uint16_t)cy1);
    if (err == ESP_OK) err = uc_cmd(UC_DTM2_NEW, s_new_plane, plane_bytes);
    if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);

    s_prev_dirty = (drv_cy0 <= drv_cy1);
    s_prev_cy0 = drv_cy0;
    s_prev_cy1 = drv_cy1;
    s_prev_cxb0 = drv_cxb0;
    s_prev_cxb1 = drv_cxb1;

    /* UC8279 rev 0x68 silicon quirk: active PTL with x0 >= 400 glitches source byte cb=93/94
     * (horizontal white band across y=744..751). Restrict only gates (cy0..cy1) with full x=0..799
     * while top half holds OLD==NEW (0 V) — keeps partial gate speed without the white line. */
    if (err == ESP_OK) err = uc_partial_window(0, 99, (uint16_t)cy0, (uint16_t)cy1);
    static const uint8_t psr_reg[2] = {0x37, 0x4D};
    if (err == ESP_OK) err = uc_cmd(UC_PSR, psr_reg, sizeof(psr_reg));
    if (err == ESP_OK) err = uc_cmd1(UC_VDCS, 0x24);
    if (err == ESP_OK) err = uc_cmd1(UC_PLL, 0x0F);

    uint8_t lut[UC_LUT_BYTES];
    for (unsigned i = 0; i < 5 && err == ESP_OK; ++i) {
        uc_build_lut(p, i, lut);
        err = uc_cmd((uint8_t)(UC_LUT_BASE + i), lut, UC_LUT_BYTES);
    }

    int64_t t_drf = esp_timer_get_time();
    if (err == ESP_OK) err = uc_cmd(UC_DRF, NULL, 0);
    if (err == ESP_OK) err = uc_wait_idle(true, 2000);
    int64_t t_done = esp_timer_get_time();

    (void)uc_cmd1(UC_PLL, 0x0E);
    (void)uc_cmd(UC_PTOUT, NULL, 0);

    if (err == ESP_OK && !s_has_active && s_prev_dirty) {
        uc_clear_prev_ram();
    }

    if (stats) {
        stats->upload_us = (uint32_t)(t_drf - t_start);
        stats->busy_us = (uint32_t)(t_done - t_drf);
        stats->total_us = (uint32_t)(t_done - t_start);
        stats->win_w = gates;
        stats->win_h = (uint16_t)(row_bytes * 8u);
        stats->active_pixels = active_now;
        stats->scanned = (err == ESP_OK);
    }
    return err;
}

esp_err_t uc8279_fast_power_off(void)
{
    if (!s_powered) return ESP_OK;
    esp_err_t err = uc_cmd(UC_POF, NULL, 0);
    if (err == ESP_OK) err = uc_wait_idle(false, 2000);
    s_powered = false;
    s_fast_entered = false;
    ESP_LOGI(TAG, "UC8279_POF,ok");
    return err;
}

void uc8279_fast_set_profile(uc8279_profile_t profile)
{
    if (profile >= UC8279_PROFILE_COUNT) return;
    const profile_cfg_t *old_p = &s_profiles[s_profile];
    const profile_cfg_t *new_p = &s_profiles[profile];
    s_profile = profile;
    uint8_t old_max = old_p->target[3];
    uint8_t new_max = new_p->target[3];
    for (int i = 0; i < X4_KB_W * X4_KB_H; ++i) {
        uint8_t st = s_px_state[i];
        uint8_t cur = ST_CUR(st);
        uint8_t dst = ST_DST(st);
        uint8_t scaled = old_max ? (uint8_t)((cur * new_max + old_max / 2) / old_max) : 0;
        if (scaled > new_max) scaled = new_max;
        bool act = (scaled != new_p->target[dst]);
        s_px_state[i] = ST_PACK(scaled, dst, 0, act);
    }
    ESP_LOGI(TAG, "UC8279_PROFILE,%s,fb,%u,fw,%u", new_p->name, new_p->frames_black, new_p->frames_white);
}

uc8279_profile_t uc8279_fast_get_profile(void)
{
    return s_profile;
}

const char *uc8279_fast_profile_name(uc8279_profile_t profile)
{
    if (profile >= UC8279_PROFILE_COUNT) return "?";
    return s_profiles[profile].name;
}

/* --- Full-Screen 480x800 High-FPS 1bpp Video / Watchface Engine --- */

typedef struct {
    bool dirty;
    int cy0, cy1;
    uint16_t cxb0, cxb1;
} vid_rect_t;

#define VID_BANDS 4

static uint8_t *s_vid_old; /* 48,000 B staging (PSRAM or internal) */
static uint8_t *s_vid_new; /* 48,000 B staging */
static bool s_vid_active;
static bool s_vid_inflight;
static int64_t s_vid_drf_t0;
static uint32_t s_vid_last_busy_us;
static vid_rect_t s_vid_prev[VID_BANDS][2]; /* [band][0=OLD, 1=NEW] */

static inline void vid_rect_add(vid_rect_t *r, int cy, uint16_t cxb0, uint16_t cxb1)
{
    if (!r->dirty) {
        r->dirty = true;
        r->cy0 = r->cy1 = cy;
        r->cxb0 = cxb0;
        r->cxb1 = cxb1;
    } else {
        if (cy < r->cy0) r->cy0 = cy;
        if (cy > r->cy1) r->cy1 = cy;
        if (cxb0 < r->cxb0) r->cxb0 = cxb0;
        if (cxb1 > r->cxb1) r->cxb1 = cxb1;
    }
}

static esp_err_t uc_fill_full_plane(uint8_t cmd, uint8_t byte_val)
{
    esp_err_t err = spi_send_bytes(false, &cmd, 1);
    if (err != ESP_OK) return err;
    memset(s_old_plane, byte_val, UC_BOT_PLANE_B); /* 24,000 B = 240 gates x 100 B */
    /* 600 gates total: 120 + 240 + 240 = 60,000 bytes */
    err = spi_send_bytes(true, s_old_plane, 120u * UC_FULL_ROW_B);
    if (err == ESP_OK) err = spi_send_bytes(true, s_old_plane, 240u * UC_FULL_ROW_B);
    if (err == ESP_OK) err = spi_send_bytes(true, s_old_plane, 240u * UC_FULL_ROW_B);
    return err;
}

static esp_err_t uc_vid_upload_rect(uint8_t cmd, const uint8_t *plane48k,
                                    uint16_t cx_b0, uint16_t cx_b1, int cy0, int cy1)
{
    const uint16_t row_bytes = (uint16_t)(cx_b1 - cx_b0 + 1);
    const int max_gates = (int)(UC_BOT_PLANE_B / row_bytes);
    for (int g = cy0; g <= cy1; g += max_gates) {
        int g1 = g + max_gates - 1;
        if (g1 > cy1) g1 = cy1;
        int cnt = g1 - g + 1;
        size_t bytes = (size_t)cnt * row_bytes;
        if (row_bytes == UC_FULL_ROW_B) {
            memcpy(s_old_plane, plane48k + (size_t)g * UC_FULL_ROW_B, bytes);
        } else {
            for (int i = 0; i < cnt; ++i) {
                memcpy(s_old_plane + (size_t)i * row_bytes,
                       plane48k + (size_t)(g + i) * UC_FULL_ROW_B + cx_b0, row_bytes);
            }
        }
        esp_err_t err = uc_partial_window(cx_b0, cx_b1, (uint16_t)g, (uint16_t)g1);
        if (err == ESP_OK) err = uc_cmd(cmd, s_old_plane, bytes);
        if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t uc_vid_wait_done(uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (gpio_get_level(PIN_BUSY) == 0) {
        int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) {
            ESP_LOGW(TAG, "VID BUSY timeout (%lu ms)", (unsigned long)timeout_ms);
            return ESP_ERR_TIMEOUT;
        }
        uint32_t wait_ticks = pdMS_TO_TICKS((uint32_t)(rem_us / 1000) + 1);
        if (wait_ticks > pdMS_TO_TICKS(20)) wait_ticks = pdMS_TO_TICKS(20);
        if (wait_ticks < 1) wait_ticks = 1;
        (void)xSemaphoreTake(s_busy_sem, wait_ticks);
    }
    return ESP_OK;
}

esp_err_t uc8279_fast_video_begin(bool init_white)
{
    if (!s_vid_old) {
        s_vid_old = heap_caps_malloc(X4_VID_FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_vid_old) s_vid_old = heap_caps_malloc(X4_VID_FB_BYTES, MALLOC_CAP_8BIT);
    }
    if (!s_vid_new) {
        s_vid_new = heap_caps_malloc(X4_VID_FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_vid_new) s_vid_new = heap_caps_malloc(X4_VID_FB_BYTES, MALLOC_CAP_8BIT);
    }
    if (!s_vid_old || !s_vid_new) return ESP_ERR_NO_MEM;

    if (s_vid_inflight) {
        (void)uc_vid_wait_done(1500);
        (void)uc_cmd(UC_PTOUT, NULL, 0);
        s_vid_inflight = false;
    }

    s_fast_entered = false;
    const uint8_t fill_new = init_white ? 0xFF : 0x00;
    const uint8_t fill_old = init_white ? 0x00 : 0xFF;

    /* 1) Stock OTP clean full-screen refresh to solid black or solid white. */
    esp_err_t err = uc_fill_full_plane(UC_DTM1_OLD, fill_old);
    if (err == ESP_OK) err = uc_fill_full_plane(UC_DTM2_NEW, fill_new);
    if (err == ESP_OK) err = uc_cmd1(UC_CDI, 0x97);
    if (err == ESP_OK) err = uc_cmd1(UC_CCSET, 0x02);
    if (err == ESP_OK) err = uc_cmd1(UC_TSSET, 0x1E);
    if (err == ESP_OK && !s_powered) {
        err = uc_cmd(UC_PON, NULL, 0);
        if (err == ESP_OK) err = uc_wait_idle(false, 3000);
        if (err == ESP_OK) s_powered = true;
    }
    static const uint8_t psr_otp[2] = {0x17, 0x4D};
    if (err == ESP_OK) err = uc_cmd(UC_PSR, psr_otp, sizeof(psr_otp));
    if (err == ESP_OK) err = uc_cmd(UC_DRF, NULL, 0);
    if (err == ESP_OK) err = uc_wait_idle(true, 6000);

    /* 2) Zero both RAM planes (0,0 = KK hold everywhere), power-cycle rails to lock +-15 V. */
    if (err == ESP_OK) err = uc_fill_full_plane(UC_DTM1_OLD, 0x00);
    if (err == ESP_OK) err = uc_fill_full_plane(UC_DTM2_NEW, 0x00);
    if (err == ESP_OK && s_powered) {
        (void)uc_cmd(UC_POF, NULL, 0);
        (void)uc_wait_idle(false, 2000);
        s_powered = false;
    }

    /* 3) Enter fast +-15 V register LUT mode and load fastest 127 Hz (PLL 0x1F) + 0x2A=0x80 video LUT. */
    if (err == ESP_OK) err = uc_enter_fast_mode();
    static const uint8_t psr_reg[2] = {0x37, 0x4D};
    static const uint8_t lopt_fast[3] = {0x80, 0x00, 0x00}; /* skips 2 idle LUT frames (-15.7 ms!) */
    if (err == ESP_OK) err = uc_cmd(UC_PSR, psr_reg, sizeof(psr_reg));
    if (err == ESP_OK) err = uc_cmd(0x2A, lopt_fast, sizeof(lopt_fast));
    if (err == ESP_OK) err = uc_cmd1(UC_VDCS, 0x24);
    if (err == ESP_OK) err = uc_cmd1(UC_PLL, 0x1F);

    static const profile_cfg_t vid_prof = {
        .name = "VID1F",
        .frames_black = 1,
        .frames_white = 1,
        .target = {0, 0, 0, 1},
        .clear_extra = 0,
    };
    uint8_t lut[UC_LUT_BYTES];
    for (unsigned i = 0; i < 5 && err == ESP_OK; ++i) {
        uc_build_lut(&vid_prof, i, lut);
        err = uc_cmd((uint8_t)(UC_LUT_BASE + i), lut, UC_LUT_BYTES);
    }

    /* 4) Initialize bit-planar 4x48KB state inside s_px_state (192KB internal SRAM). */
    memset(s_px_state, fill_new, X4_VID_FB_BYTES);                         /* vid_tgt */
    memset(s_px_state + X4_VID_FB_BYTES, 0, 3u * X4_VID_FB_BYTES);         /* c0, c1, c2 */
    memset(s_vid_old, 0, X4_VID_FB_BYTES);
    memset(s_vid_new, 0, X4_VID_FB_BYTES);
    s_vid_active = (err == ESP_OK);
    s_vid_inflight = false;
    memset(s_vid_prev, 0, sizeof(s_vid_prev));
    s_vid_last_busy_us = 0;
    ESP_LOGI(TAG, "UC8279_VID_BEGIN,white,%d,err,%d", (int)init_white, (int)err);
    return err;
}

esp_err_t uc8279_fast_video_present(const uint8_t *fb_1bpp, uc8279_scan_stats_t *stats)
{
    if (stats) memset(stats, 0, sizeof(*stats));
    if (!s_vid_active || !fb_1bpp) return ESP_ERR_INVALID_STATE;

    int64_t t_start = esp_timer_get_time();

    /* Step A (runs in parallel with prior DRF!): 32-pixel bit-planar state update (<0.3 ms!)
     * with 4 vertical bands (Band 0 = top HUD y=0..63) x 2 planes (OLD / NEW) dirty rects. */
    uint32_t *tgt32 = (uint32_t *)(s_px_state + 0u * X4_VID_FB_BYTES);
    uint32_t *c0_32 = (uint32_t *)(s_px_state + 1u * X4_VID_FB_BYTES);
    uint32_t *c1_32 = (uint32_t *)(s_px_state + 2u * X4_VID_FB_BYTES);
    uint32_t *c2_32 = (uint32_t *)(s_px_state + 3u * X4_VID_FB_BYTES);
    const uint32_t *fb32 = (const uint32_t *)fb_1bpp;
    uint32_t *old32 = (uint32_t *)s_vid_old;
    uint32_t *new32 = (uint32_t *)s_vid_new;

    vid_rect_t cur[VID_BANDS][2];
    memset(cur, 0, sizeof(cur));
    int drv_cy0 = X4_PANEL_W, drv_cy1 = -1;
    uint32_t active_words = 0;

    for (int cy = 0; cy < X4_PANEL_W; ++cy) {
        int base = cy * 25; /* 100 bytes / 4 = 25 uint32_t words per gate */
        bool row_hit = false;
        for (int w = 0; w < 25; ++w) {
            int idx = base + w;
            uint32_t nw = fb32[idx];
            uint32_t tw = tgt32[idx];
            uint32_t chg = nw ^ tw;
            uint32_t c0 = c0_32[idx];
            uint32_t c1 = c1_32[idx];
            uint32_t c2 = c2_32[idx];

            if ((chg | c0 | c1 | c2) == 0u) {
                old32[idx] = 0u;
                new32[idx] = 0u;
                continue;
            }
            if (chg) {
                /* 7 x 1F pulses (111b = 55 ms at 127 Hz) for both bright white and jet-black clear. */
                tw = nw;
                c0 |= chg;
                c1 |= chg;
                c2 |= chg;
                tgt32[idx] = tw;
            }
            uint32_t act = c0 | c1 | c2;
            uint32_t ow = act & ~tw; /* OLD=1, NEW=0 -> WK black pulse */
            uint32_t nw_out = act & tw; /* OLD=0, NEW=1 -> KW white pulse */
            old32[idx] = ow;
            new32[idx] = nw_out;

            /* Parallel 3-bit decrement across 32 pixels */
            uint32_t b0 = act & ~c0;
            c0 ^= act;
            uint32_t b1 = b0 & ~c1;
            c1 ^= b0;
            c2 ^= b1;
            c0_32[idx] = c0;
            c1_32[idx] = c1;
            c2_32[idx] = c2;

            int band = (w <= 1) ? 0 : (w <= 8) ? 1 : (w <= 16) ? 2 : 3;
            uint16_t cb0 = (uint16_t)(w * 4);
            uint16_t cb1 = (uint16_t)(cb0 + 3);
            if (cb1 > 99) cb1 = 99;
            if (ow) vid_rect_add(&cur[band][0], cy, cb0, cb1);
            if (nw_out) vid_rect_add(&cur[band][1], cy, cb0, cb1);

            active_words++;
            row_hit = true;
        }
        if (row_hit) {
            if (cy < drv_cy0) drv_cy0 = cy;
            if (cy > drv_cy1) drv_cy1 = cy;
        }
    }

    /* Step B: Wait for prior in-flight DRF to finish before touching controller RAM. */
    if (s_vid_inflight) {
        esp_err_t werr = uc_vid_wait_done(1500);
        int64_t t_idle = esp_timer_get_time();
        s_vid_last_busy_us = (uint32_t)(t_idle - s_vid_drf_t0);
        (void)uc_cmd(UC_PTOUT, NULL, 0);
        s_vid_inflight = false;
        if (werr != ESP_OK) return werr;
    }

    bool any_upload = (active_words > 0);
    if (!any_upload) {
        for (int b = 0; b < VID_BANDS && !any_upload; ++b) {
            if (s_vid_prev[b][0].dirty || s_vid_prev[b][1].dirty) any_upload = true;
        }
    }
    if (!any_upload) {
        return ESP_OK;
    }

    /* Step C: Upload ONLY per-band, per-plane dirty rects (OLD & NEW independently!),
     * keeping top HUD (band 0) isolated from DVD/Vortex and splitting Waterfall fronts! */
    int64_t t_up0 = esp_timer_get_time();
    esp_err_t err = ESP_OK;
    uint32_t up_bytes_total = 0;

    for (int b = 0; b < VID_BANDS && err == ESP_OK; ++b) {
        for (int pl = 0; pl < 2 && err == ESP_OK; ++pl) {
            const vid_rect_t *cr = &cur[b][pl];
            const vid_rect_t *pr = &s_vid_prev[b][pl];
            if (!cr->dirty && !pr->dirty) continue;

            int cy0, cy1;
            uint16_t cxb0, cxb1;
            if (cr->dirty && pr->dirty) {
                cy0 = cr->cy0 < pr->cy0 ? cr->cy0 : pr->cy0;
                cy1 = cr->cy1 > pr->cy1 ? cr->cy1 : pr->cy1;
                cxb0 = cr->cxb0 < pr->cxb0 ? cr->cxb0 : pr->cxb0;
                cxb1 = cr->cxb1 > pr->cxb1 ? cr->cxb1 : pr->cxb1;
            } else if (cr->dirty) {
                cy0 = cr->cy0;
                cy1 = cr->cy1;
                cxb0 = cr->cxb0;
                cxb1 = cr->cxb1;
            } else {
                cy0 = pr->cy0;
                cy1 = pr->cy1;
                cxb0 = pr->cxb0;
                cxb1 = pr->cxb1;
            }

            err = uc_vid_upload_rect(pl ? UC_DTM2_NEW : UC_DTM1_OLD,
                                     pl ? s_vid_new : s_vid_old,
                                     cxb0, cxb1, cy0, cy1);
            up_bytes_total += (uint32_t)(cy1 - cy0 + 1) * (uint32_t)(cxb1 - cxb0 + 1);
            s_vid_prev[b][pl] = *cr;
        }
    }

    if (err == ESP_OK && active_words > 0) {
        /* Gate-only PTL (x=0..799, cy0..cy1) avoids UC8279 0x68 x0>=400 white-line glitch! */
        err = uc_partial_window(0, 99, (uint16_t)drv_cy0, (uint16_t)drv_cy1);
        static const uint8_t psr_reg[2] = {0x37, 0x4D};
        if (err == ESP_OK) err = uc_cmd(UC_PSR, psr_reg, sizeof(psr_reg));
        if (err == ESP_OK) err = uc_cmd1(UC_PLL, 0x1F);
        if (err == ESP_OK) {
            s_vid_drf_t0 = esp_timer_get_time();
            err = uc_cmd(UC_DRF, NULL, 0);
            if (err == ESP_OK) {
                /* Wait briefly (~50-200 us) for BUSY to assert LOW so next frame won't race it. */
                int64_t low_dl = esp_timer_get_time() + 4000LL;
                while (gpio_get_level(PIN_BUSY) == 1 && esp_timer_get_time() < low_dl) {
                    esp_rom_delay_us(20);
                }
                s_vid_inflight = true;
            }
        }
    }

    int64_t t_end = esp_timer_get_time();
    if (stats) {
        uint16_t drv_gates = (drv_cy1 >= drv_cy0) ? (uint16_t)(drv_cy1 - drv_cy0 + 1) : 0;
        stats->upload_us = (uint32_t)(t_end - t_up0);
        stats->busy_us = s_vid_last_busy_us;
        stats->total_us = (uint32_t)(t_end - t_start);
        stats->win_w = drv_gates;
        stats->win_h = (uint16_t)(drv_gates ? ((up_bytes_total * 4u) / drv_gates) : 0);
        stats->active_pixels = active_words * 32u;
        stats->scanned = (err == ESP_OK && active_words > 0);
    }
    return err;
}

esp_err_t uc8279_fast_video_end(void)
{
    if (!s_vid_active) return ESP_OK;
    if (s_vid_inflight) {
        (void)uc_vid_wait_done(1500);
        (void)uc_cmd(UC_PTOUT, NULL, 0);
        s_vid_inflight = false;
    }
    static const uint8_t lopt_norm[3] = {0x00, 0x00, 0x00};
    (void)uc_cmd(0x2A, lopt_norm, sizeof(lopt_norm));
    (void)uc_cmd1(UC_PLL, 0x0E);
    (void)uc_cmd(UC_PTOUT, NULL, 0);
    (void)uc8279_fast_power_off();
    memset(s_px_state, 0, X4_KB_W * X4_KB_H);
    s_has_active = false;
    s_prev_dirty = false;
    s_vid_active = false;
    memset(s_vid_prev, 0, sizeof(s_vid_prev));
    ESP_LOGI(TAG, "UC8279_VID_END,ok");
    return ESP_OK;
}
