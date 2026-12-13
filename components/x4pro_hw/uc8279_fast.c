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

#define UC_SPI_HZ       20000000
#define UC_GATE_OFFSET  120
#define UC_CTRL_W       800
#define UC_CTRL_H       600
#define UC_FULL_ROW_B   (UC_CTRL_W / 8)        /* 100 bytes/gate */
#define UC_BOT_ROW_B    (X4_KB_H / 8)          /* 50 bytes/gate for bottom 480x400 */
#define UC_BOT_PLANE_B  (X4_KB_W * UC_BOT_ROW_B) /* 24,000 bytes */
#define UC_LUT_BYTES    49                     /* 42 active + 7 zero pad */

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
    uint8_t target[4];       /* target darkness level for shades 0=W, 1=L, 2=D, 3=K */
    uint8_t turn_white_extra;/* extra white clearing pulses when dark->white clears */
} profile_cfg_t;

static const profile_cfg_t s_profiles[UC8279_PROFILE_COUNT] = {
    [UC8279_PROFILE_BALANCED] = {
        .name = "2F-4G",
        .frames_black = 2,
        .frames_white = 2,
        .target = {0, 1, 2, 4},
        .turn_white_extra = 2,
    },
    [UC8279_PROFILE_ULTRAFAST] = {
        .name = "1F-MAX",
        .frames_black = 1,
        .frames_white = 1,
        .target = {0, 1, 3, 6},
        .turn_white_extra = 2,
    },
    [UC8279_PROFILE_CRISP] = {
        .name = "4F-HI",
        .frames_black = 4,
        .frames_white = 4,
        .target = {0, 1, 2, 3},
        .turn_white_extra = 1,
    },
};

/* Per-pixel optical state for bottom half (480x400 = 192,000 bytes, controller scan order):
 * bits 0..3: cur darkness position (0 = white .. max_pos = black)
 * bits 4..5: target shade (0..3)
 * bit  6:    extra white clearing pulse pending (0 or 1 -> up to 1 extra clear pulse, or 2 via cur)
 * bit  7:    ACTIVE flag (1 if pixel needs a pulse on next scan, 0 if settled -> 8px fast-skip!) */
#define ST_CUR(v)    ((uint8_t)((v) & 0x0Fu))
#define ST_DST(v)    ((uint8_t)(((v) >> 4) & 0x03u))
#define ST_OVR(v)    ((uint8_t)(((v) >> 6) & 0x01u))
#define ST_ACTIVE    0x80u
#define ST_PACK(cur, dst, ovr, act) \
    ((uint8_t)(((cur) & 0x0Fu) | (((dst) & 0x03u) << 4) | (((ovr) & 0x01u) << 6) | ((act) ? ST_ACTIVE : 0u)))

static spi_device_handle_t s_spi;
static SemaphoreHandle_t s_busy_sem;
static bool s_powered;
static bool s_fast_entered;
static uc8279_profile_t s_profile = UC8279_PROFILE_BALANCED;

/* Buffers: target 2bpp bottom-half FB (48 KB), per-pixel state (192 KB), DMA plane buffers (48 KB). */
static uint8_t *s_target_fb;   /* 480x400 2bpp, 48,000 bytes */
static uint8_t *s_px_state;    /* 480x400 1B/px, 192,000 bytes */
static uint8_t *s_old_plane;   /* DMA buffer up to 24,000 bytes */
static uint8_t *s_new_plane;   /* DMA buffer up to 24,000 bytes */

/* Active/dirty bounding box in local bottom-half coordinates (x: 0..479, ly: 0..399). */
static bool s_has_active;
static int s_act_x0, s_act_x1, s_act_ly0, s_act_ly1;
/* Previous scan's driven controller window (so newly settled pixels get cleared to OLD=0,NEW=0). */
static bool s_prev_dirty;
static int s_prev_x0, s_prev_x1;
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

    /* Chunk to <= 24000 bytes per DMA transaction. */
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

static void uc_build_lut(const profile_cfg_t *p, unsigned index, uint8_t lut[UC_LUT_BYTES])
{
    const uint8_t fb = p->frames_black;
    const uint8_t fw = p->frames_white;
    const uint8_t total = fb > fw ? fb : fw;
    /* UC8279 LUT banks: 0=VCOM, 1=WW(1->1), 2=KW(0->1 white), 3=WK(1->0 black), 4=KK(0->0). */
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

    static const uint8_t pwr[5] = {0x17, 0x00, 0x78, 0x78, 0x14};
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
 * Top half (y=0..399): shade>=2 -> black (0), else white (1).
 * Bottom half (y=400..799): shade==3 -> black (0), else white (1), so gray shades settle smoothly
 * right after the clean OTP refresh. */
static esp_err_t uc_write_full_plane(uint8_t cmd, const uint8_t *top_fb, const uint8_t *bot_fb, bool invert)
{
    esp_err_t err = spi_send_bytes(false, &cmd, 1);
    if (err != ESP_OK) return err;

    /* Reuse s_old_plane (24 KB) as staging strip: 240 gates * 100 bytes = 24,000 bytes! */
    const unsigned strip_gates = 240;

    /* Gates 0..119 precede the active glass: keep white (0xFF). */
    memset(s_old_plane, 0xFF, UC_GATE_OFFSET * UC_FULL_ROW_B);
    err = spi_send_bytes(true, s_old_plane, UC_GATE_OFFSET * UC_FULL_ROW_B);
    if (err != ESP_OK) return err;

    /* Active glass gates 0..479 (portrait x = 0..479). */
    for (unsigned g0 = 0; g0 < X4_PANEL_W; g0 += strip_gates) {
        unsigned cnt = X4_PANEL_W - g0;
        if (cnt > strip_gates) cnt = strip_gates;
        for (unsigned i = 0; i < cnt; ++i) {
            unsigned x = g0 + i;
            uint8_t *row = s_old_plane + i * UC_FULL_ROW_B;
            /* cb = 0..49 -> cx = 0..399 -> portrait y = 799..400 (bottom half ly = 399..0). */
            for (unsigned cb = 0; cb < 50; ++cb) {
                uint8_t b = 0;
                for (unsigned bit = 0; bit < 8; ++bit) {
                    unsigned cx = cb * 8 + bit;
                    unsigned ly = 399u - cx;
                    uint8_t sh = bot_fb ? read_2bpp(bot_fb, (int)x, (int)ly) : 0;
                    uint8_t is_white = (sh == 3u) ? 0u : 1u;
                    if (invert) is_white ^= 1u;
                    b = (uint8_t)((b << 1) | is_white);
                }
                row[cb] = b;
            }
            /* cb = 50..99 -> cx = 400..799 -> portrait y = 399..0 (top half). */
            for (unsigned cb = 50; cb < 100; ++cb) {
                uint8_t b = 0;
                for (unsigned bit = 0; bit < 8; ++bit) {
                    unsigned cx = cb * 8 + bit;
                    unsigned ty = 799u - cx; /* 399..0 */
                    uint8_t sh = top_fb ? read_2bpp(top_fb, (int)x, (int)ty) : 0;
                    uint8_t is_white = (sh >= 2u) ? 0u : 1u;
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
    /* Drive power latch (GPIO 1) HIGH first so board peripheral rails stay up. */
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

    /* Allocate DMA plane buffers (48 KB) and 192 KB pixel state in fast internal DRAM first! */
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

    /* Hardware reset */
    gpio_set_level(PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(15));
    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(35));

    /* Verified UC8279 (0x68) init sequence */
    static const uint8_t psr[2]  = {0x37, 0x4D};
    static const uint8_t tres[4] = {0x03, 0x20, 0x02, 0x58}; /* 800 x 600 */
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
    ESP_LOGI(TAG, "UC8279_INIT,ok,spi_hz,%d,busy_level,%d", UC_SPI_HZ, gpio_get_level(PIN_BUSY));
    return err;
}

esp_err_t uc8279_fast_full_clean(const uint8_t *top_fb_2bpp, const uint8_t *bot_fb_2bpp)
{
    int64_t t0 = esp_timer_get_time();
    s_fast_entered = false;

    /* Write inverted target to OLD (0x10) and target to NEW (0x13) for full OTP clean swing. */
    esp_err_t err = uc_write_full_plane(UC_DTM1_OLD, top_fb_2bpp, bot_fb_2bpp, true);
    if (err == ESP_OK) err = uc_write_full_plane(UC_DTM2_NEW, top_fb_2bpp, bot_fb_2bpp, false);
    if (err == ESP_OK) err = uc_cmd1(UC_CDI, 0x97);
    if (err == ESP_OK) err = uc_cmd1(UC_CCSET, 0x02);
    if (err == ESP_OK) err = uc_cmd1(UC_TSSET, 0x1E); /* Stock full-clean temperature index */
    if (err == ESP_OK && !s_powered) {
        err = uc_cmd(UC_PON, NULL, 0);
        if (err == ESP_OK) err = uc_wait_idle(false, 3000);
        if (err == ESP_OK) s_powered = true;
    }
    static const uint8_t psr_otp[2] = {0x17, 0x4D};
    if (err == ESP_OK) err = uc_cmd(UC_PSR, psr_otp, sizeof(psr_otp));
    if (err == ESP_OK) err = uc_cmd(UC_DRF, NULL, 0);
    if (err == ESP_OK) err = uc_wait_idle(true, 6000);

    /* Sync OLD plane to NEW so future partial scans start from clean baseline. */
    if (err == ESP_OK) err = uc_write_full_plane(UC_DTM1_OLD, top_fb_2bpp, bot_fb_2bpp, false);

    /* Seed bottom-half optical state from what OTP just put on glass (black=max, else=0),
     * and schedule gray pixels (shades 1 & 2) to step in cleanly on the next fast scans! */
    const profile_cfg_t *p = &s_profiles[s_profile];
    const uint8_t max_pos = p->target[3];
    if (bot_fb_2bpp) {
        memcpy(s_target_fb, bot_fb_2bpp, X4_KB_FB_BYTES);
    } else {
        memset(s_target_fb, 0, X4_KB_FB_BYTES);
    }
    bool any_gray = false;
    int gx0 = X4_KB_W, gx1 = -1, gy0 = X4_KB_H, gy1 = -1;
    /* s_px_state is stored in controller scan order [x * X4_KB_H + cx] where cx = 399 - ly,
     * so uc8279_fast_step() walks it 100% sequentially with zero PSRAM cache thrashing! */
    for (int x = 0; x < X4_KB_W; ++x) {
        uint8_t *st_col = s_px_state + x * X4_KB_H;
        for (int cx = 0; cx < X4_KB_H; ++cx) {
            int ly = 399 - cx;
            uint8_t sh = read_2bpp(s_target_fb, x, ly);
            uint8_t cur = (sh == 3u) ? max_pos : 0u;
            bool act = (cur != p->target[sh]);
            st_col[cx] = ST_PACK(cur, sh, 0, act);
            if (act) {
                any_gray = true;
                if (x < gx0) gx0 = x;
                if (x > gx1) gx1 = x;
                if (ly < gy0) gy0 = ly;
                if (ly > gy1) gy1 = ly;
            }
        }
    }
    s_has_active = any_gray;
    s_act_x0 = gx0;
    s_act_x1 = gx1;
    s_act_ly0 = gy0;
    s_act_ly1 = gy1;
    s_prev_dirty = false;

    int64_t dt_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "UC8279_FULL_CLEAN,ms,%lld,gray_pending,%d", (long long)dt_ms, (int)any_gray);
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

    /* Copy updated rows into s_target_fb (only dirty y range) and update reversal overdrive
     * in controller-scan-order s_px_state[x * X4_KB_H + cx] (cx = 399 - ly). */
    const int b0 = x0 >> 2;
    const int b1 = x1 >> 2;
    const int row_stride = X4_KB_W / 4;
    for (int ly = ly0; ly <= ly1; ++ly) {
        const uint8_t *src = bot_fb_2bpp + ly * row_stride;
        uint8_t *dst = s_target_fb + ly * row_stride;
        memcpy(dst + b0, src + b0, (size_t)(b1 - b0 + 1));
    }
    const int cx0 = 399 - ly1;
    const int cx1 = 399 - ly0;
    for (int x = x0; x <= x1; ++x) {
        uint8_t *st_col = s_px_state + x * X4_KB_H;
        const int x_byte = x >> 2;
        const unsigned x_shift = (unsigned)(x & 3) * 2;
        for (int cx = cx0; cx <= cx1; ++cx) {
            int ly = 399 - cx;
            uint8_t sh = (s_target_fb[ly * row_stride + x_byte] >> x_shift) & 3u;
            uint8_t st = st_col[cx];
            uint8_t cur = ST_CUR(st);
            uint8_t ovr = ST_OVR(st);
            uint8_t prev_dst = ST_DST(st);
            if (sh != prev_dst) {
                /* Going dark -> white? Queue extra white clearing pulse to kill ghost trails. */
                if (sh == 0u && cur >= p->target[2]) {
                    ovr = p->turn_white_extra > 0 ? 1u : 0u;
                } else if (sh > 0u) {
                    ovr = 0;
                }
                bool act = (cur != p->target[sh] || ovr > 0);
                st_col[cx] = ST_PACK(cur, sh, ovr, act);
                if (act) {
                    if (!s_has_active) {
                        s_has_active = true;
                        s_act_x0 = s_act_x1 = x;
                        s_act_ly0 = s_act_ly1 = ly;
                    } else {
                        if (x < s_act_x0) s_act_x0 = x;
                        if (x > s_act_x1) s_act_x1 = x;
                        if (ly < s_act_ly0) s_act_ly0 = ly;
                        if (ly > s_act_ly1) s_act_ly1 = ly;
                    }
                }
            } else if (st & ST_ACTIVE) {
                if (!s_has_active) {
                    s_has_active = true;
                    s_act_x0 = s_act_x1 = x;
                    s_act_ly0 = s_act_ly1 = ly;
                } else {
                    if (x < s_act_x0) s_act_x0 = x;
                    if (x > s_act_x1) s_act_x1 = x;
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

    /* Clamp dirty window strictly inside bottom 480x400 half (ly: 0..399 -> cx: 0..399).
     * Union with previous scan's driven window so any pixel that settled on the previous scan
     * is explicitly cleared to OLD=0, NEW=0 (HOLD) in UC8279 RAM before DRF fires. */
    int x0 = s_act_x0 < 0 ? 0 : s_act_x0;
    int x1 = s_act_x1 >= X4_KB_W ? X4_KB_W - 1 : s_act_x1;
    int ly0 = s_act_ly0 < 0 ? 0 : s_act_ly0;
    int ly1 = s_act_ly1 >= X4_KB_H ? X4_KB_H - 1 : s_act_ly1;

    uint16_t cx_b0 = (uint16_t)((399 - ly1) >> 3); /* 0..49 */
    uint16_t cx_b1 = (uint16_t)((399 - ly0) >> 3); /* 0..49 */
    if (cx_b1 > 49) cx_b1 = 49;

    if (s_prev_dirty) {
        if (s_prev_x0 < x0) x0 = s_prev_x0;
        if (s_prev_x1 > x1) x1 = s_prev_x1;
        if (s_prev_cxb0 < cx_b0) cx_b0 = s_prev_cxb0;
        if (s_prev_cxb1 > cx_b1) cx_b1 = s_prev_cxb1;
    }
    uint16_t row_bytes = (uint16_t)(cx_b1 - cx_b0 + 1);
    uint16_t gates = (uint16_t)(x1 - x0 + 1);

    /* Pack OLD (black pulse = 1) and NEW (white pulse = 1) planes for ONLY this dirty box,
     * while advancing per-pixel optical position and computing the next active bounding box. */
    uint32_t active_now = 0;
    bool next_any = false;
    int nx0 = X4_KB_W, nx1 = -1, nly0 = X4_KB_H, nly1 = -1;
    int drv_x0 = X4_KB_W, drv_x1 = -1;
    uint16_t drv_cxb0 = 50, drv_cxb1 = 0;

    for (int gi = 0; gi < gates; ++gi) {
        int x = x0 + gi;
        uint8_t *old_row = s_old_plane + (size_t)gi * row_bytes;
        uint8_t *new_row = s_new_plane + (size_t)gi * row_bytes;
        uint8_t *stp = &s_px_state[x * X4_KB_H + cx_b0 * 8u];
        for (uint16_t bi = 0; bi < row_bytes; ++bi) {
            uint16_t cb = cx_b0 + bi;
            /* Fast 8-pixel skip: if none of the 8 pixels have ST_ACTIVE (bit 7), output 0,0 in 2 cycles! */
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
                uint8_t ovr = ST_OVR(st);
                uint8_t tgt = p->target[dst];

                if (cur < tgt) {
                    ob |= 1u;
                    cur++;
                    active_now++;
                } else if (cur > tgt) {
                    nb |= 1u;
                    cur--;
                    active_now++;
                } else if (ovr > 0) {
                    nb |= 1u;
                    ovr = 0;
                    active_now++;
                }

                bool still = (cur != tgt || ovr > 0);
                *stp = ST_PACK(cur, dst, ovr, still);
                if (x < drv_x0) drv_x0 = x;
                if (x > drv_x1) drv_x1 = x;
                if (cb < drv_cxb0) drv_cxb0 = cb;
                if (cb > drv_cxb1) drv_cxb1 = cb;
                if (still) {
                    int ly = 399 - (int)(cb * 8u + bit);
                    next_any = true;
                    if (x < nx0) nx0 = x;
                    if (x > nx1) nx1 = x;
                    if (ly < nly0) nly0 = ly;
                    if (ly > nly1) nly1 = ly;
                }
            }
            old_row[bi] = ob;
            new_row[bi] = nb;
        }
    }

    s_has_active = next_any;
    s_act_x0 = nx0;
    s_act_x1 = nx1;
    s_act_ly0 = nly0;
    s_act_ly1 = nly1;

    if (active_now == 0) {
        return ESP_OK;
    }

    esp_err_t err = uc_enter_fast_mode();
    if (err != ESP_OK) return err;

    /* Upload OLD (0x10) and NEW (0x13) strictly for the dirty partial window inside y=400..799. */
    const size_t plane_bytes = (size_t)gates * row_bytes;
    err = uc_partial_window(cx_b0, cx_b1, (uint16_t)x0, (uint16_t)x1);
    if (err == ESP_OK) err = uc_cmd(UC_DTM1_OLD, s_old_plane, plane_bytes);
    if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);

    if (err == ESP_OK) err = uc_partial_window(cx_b0, cx_b1, (uint16_t)x0, (uint16_t)x1);
    if (err == ESP_OK) err = uc_cmd(UC_DTM2_NEW, s_new_plane, plane_bytes);
    if (err == ESP_OK) err = uc_cmd(UC_PTOUT, NULL, 0);

    /* Track which pixels now have non-zero OLD/NEW in controller RAM. */
    s_prev_dirty = (drv_x0 <= drv_x1);
    s_prev_x0 = drv_x0;
    s_prev_x1 = drv_x1;
    s_prev_cxb0 = drv_cxb0;
    s_prev_cxb1 = drv_cxb1;

    /* Configure fast register LUT + VCOM + fast scan clock (PLL=0x0F) and trigger DRF on window. */
    if (err == ESP_OK) err = uc_partial_window(cx_b0, cx_b1, (uint16_t)x0, (uint16_t)x1);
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

    /* Restore idle PLL and leave partial mode cleanly. */
    (void)uc_cmd1(UC_PLL, 0x0E);
    (void)uc_cmd(UC_PTOUT, NULL, 0);

    /* If that was the last scan of this burst, clear driven controller RAM to (0,0) right now
     * (<1 ms SPI, no DRF) so the next burst starts with a 100% clean HOLD RAM everywhere. */
    if (err == ESP_OK && !s_has_active && s_prev_dirty) {
        uint16_t clr_rb = (uint16_t)(s_prev_cxb1 - s_prev_cxb0 + 1);
        uint16_t clr_g = (uint16_t)(s_prev_x1 - s_prev_x0 + 1);
        size_t clr_bytes = (size_t)clr_g * clr_rb;
        memset(s_old_plane, 0, clr_bytes);
        if (uc_partial_window(s_prev_cxb0, s_prev_cxb1, (uint16_t)s_prev_x0, (uint16_t)s_prev_x1) == ESP_OK) {
            (void)uc_cmd(UC_DTM1_OLD, s_old_plane, clr_bytes);
            (void)uc_cmd(UC_PTOUT, NULL, 0);
        }
        if (uc_partial_window(s_prev_cxb0, s_prev_cxb1, (uint16_t)s_prev_x0, (uint16_t)s_prev_x1) == ESP_OK) {
            (void)uc_cmd(UC_DTM2_NEW, s_old_plane, clr_bytes);
            (void)uc_cmd(UC_PTOUT, NULL, 0);
        }
        s_prev_dirty = false;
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
    /* Rescale existing pixel darkness positions proportionally to the new profile range. */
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
