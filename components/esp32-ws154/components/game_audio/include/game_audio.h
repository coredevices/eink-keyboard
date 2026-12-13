#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "ws154_pins.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One game frame at 31.25 kHz contains 523 or 524 samples. */
#define GAME_AUDIO_BLOCK_SAMPLES 524

typedef struct {
    int mclk, bclk, ws, dout; /* I2S */
    int i2c_port, sda, scl; /* ES8311 control */
    int rail; /* codec supply switch, -1 if none */
    bool rail_active_low;
    int amp; /* amplifier enable, active high; -1 if none */
    int task_core; /* -1: not pinned */
    unsigned task_priority;
    uint32_t task_stack;
    unsigned queue_blocks; /* of up to GAME_AUDIO_BLOCK_SAMPLES samples */
    unsigned dma_desc_count, dma_frame_count;
    float volume_db; /* replaces any earlier game_audio_set_volume */
} game_audio_config_t;

/* The Waveshare ESP32-S3-ePaper-1.54 V2 board (ws154_pins.h). */
#define GAME_AUDIO_CONFIG_DEFAULT                                                                     \
    {.mclk = WS154_I2S_MCLK, .bclk = WS154_I2S_BCLK, .ws = WS154_I2S_LRCLK, .dout = WS154_I2S_DOUT,   \
     .i2c_port = 0, .sda = WS154_I2C_SDA, .scl = WS154_I2C_SCL,                                      \
     .rail = WS154_CODEC_RAIL, .rail_active_low = true, .amp = WS154_AMP_ENABLE,                     \
     .task_core = -1, .task_priority = 3, .task_stack = 4096,                                        \
     .queue_blocks = 4, .dma_desc_count = 6, .dma_frame_count = 256, .volume_db = -12.0f}

/* Optional, before game_audio_init; NULL restores the default. ESP_ERR_INVALID_STATE between
 * init and shutdown. */
esp_err_t game_audio_configure(const game_audio_config_t *config);

/* Initializes ES8311 output at sample_rate, which must give an integer MCLK divider from the
 * crystal (31250 Hz on a 40 MHz crystal). Audio input is signed 16-bit mono. */
esp_err_t game_audio_init(unsigned sample_rate);

/* Disable output or pause playback. Both operations flush queued stale audio. */
void game_audio_set_enabled(bool enabled);
void game_audio_set_playing(bool playing);

/* Codec DAC level in dB (0 is unity). Stored now, applied when playback next starts. */
void game_audio_set_volume(float db);

/* Nonblocking bounded submission of at most GAME_AUDIO_BLOCK_SAMPLES samples. Larger blocks are
 * dropped; queued blocks may also be dropped when the bounded queue is full. */
void game_audio_submit(const int16_t *mono, size_t sample_count);

/* Stops the worker and leaves the codec/amplifier powered down. */
void game_audio_shutdown(void);

#ifdef __cplusplus
}
#endif
