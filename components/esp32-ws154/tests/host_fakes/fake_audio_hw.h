#pragma once
#include <stddef.h>
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"

/* What game_audio.c last handed the I2C, I2S, queue and codec stand-ins. */
extern i2c_master_bus_config_t fake_audio_bus;
extern i2s_chan_config_t fake_audio_channel;
extern i2s_std_config_t fake_audio_std;
extern unsigned fake_audio_queue_length, fake_audio_queued;
extern float fake_audio_codec_db;
extern size_t fake_audio_preloads[8];
extern unsigned fake_audio_preload_count;
void fake_audio_hw_reset(void);
