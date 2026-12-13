#!/usr/bin/env python3
"""game_audio over fake I2C/I2S/codec: configuration is applied and refused while active, the
crystal-divisible rate rule, the submit size limit and the bounded queue."""
from host_build import run

CODE = r'''
#include <assert.h>
#include <string.h>
#include "game_audio.h"
#include "fake_audio_hw.h"
#include "host_fakes.h"

static int16_t samples[GAME_AUDIO_BLOCK_SAMPLES + 1] = {1, 2, 3};

static void start(void) { host_fakes_reset(); fake_audio_hw_reset(); }
static void play(void) { game_audio_set_enabled(true); game_audio_set_playing(true); }

static void defaults(void)
{
    start();
    assert(game_audio_init(31250) == ESP_OK);
    assert(host_trace_has("gpio_config(mask=440000000000,mode=2"));
    const int amp_off = host_trace_position("gpio_set_level(46,0)"), rail_off = host_trace_position("gpio_set_level(42,1)");
    assert(amp_off >= 0 && amp_off < rail_off && rail_off < host_trace_position("gpio_config")); /* Levels before outputs. */
    assert(host_trace_has("gpio_set_level(42,0)") && host_gpio_level[42] == 1 && host_gpio_level[46] == 0);
    assert(fake_audio_bus.i2c_port == 0 && fake_audio_bus.sda_io_num == 47 && fake_audio_bus.scl_io_num == 48);
    assert(fake_audio_std.gpio_cfg.mclk == 14 && fake_audio_std.gpio_cfg.bclk == 15 && fake_audio_std.gpio_cfg.ws == 38 &&
           fake_audio_std.gpio_cfg.dout == 45 && fake_audio_std.clk_cfg.clk_src == I2S_CLK_SRC_XTAL);
    assert(fake_audio_channel.dma_desc_num == 6 && fake_audio_channel.dma_frame_num == 256 && fake_audio_channel.auto_clear);
    assert(fake_audio_queue_length == 4 && fake_audio_codec_db == -12.0f);
    assert(host_task_last_create.stack == 4096 && host_task_last_create.priority == 3 &&
           host_task_last_create.core == tskNO_AFFINITY && host_task_find("game_audio"));
    assert(host_log_count("Audio rail enabled: GPIO 42 = 0 (active low)") == 1);
    game_audio_shutdown();
}

static void configured(void)
{
    start();
    game_audio_config_t config = GAME_AUDIO_CONFIG_DEFAULT;
    config.mclk = 1; config.bclk = 2; config.ws = 3; config.dout = 4; config.i2c_port = 1; config.sda = 7; config.scl = 8;
    config.rail = 21; config.rail_active_low = false; config.amp = 33; config.task_core = 1; config.task_priority = 9;
    config.task_stack = 3072; config.queue_blocks = 2; config.dma_desc_count = 8; config.dma_frame_count = 256;
    config.volume_db = -3.0f;
    assert(game_audio_configure(&config) == ESP_OK);
    assert(game_audio_init(31250) == ESP_OK);
    assert(host_trace_has("gpio_config(mask=200200000,mode=2") && !host_trace_has("(42,") && !host_trace_has("(46,"));
    assert(host_trace_has("gpio_set_level(21,1)") && host_gpio_level[21] == 0); /* Active high: off is low. */
    assert(host_log_count("Audio rail enabled: GPIO 21 = 1 (active high)") == 1);
    assert(fake_audio_bus.i2c_port == 1 && fake_audio_bus.sda_io_num == 7 && fake_audio_bus.scl_io_num == 8);
    assert(fake_audio_std.gpio_cfg.mclk == 1 && fake_audio_std.gpio_cfg.bclk == 2 && fake_audio_std.gpio_cfg.ws == 3 &&
           fake_audio_std.gpio_cfg.dout == 4);
    assert(fake_audio_channel.dma_desc_num == 8 && fake_audio_queue_length == 2 && fake_audio_codec_db == -3.0f);
    assert(host_task_last_create.stack == 3072 && host_task_last_create.priority == 9 && host_task_last_create.core == 1);

    assert(game_audio_configure(NULL) == ESP_ERR_INVALID_STATE && game_audio_configure(&config) == ESP_ERR_INVALID_STATE);
    assert(game_audio_init(31250) == ESP_ERR_INVALID_STATE);
    /* An 8 x 256 ring is larger than the silence buffer, so it is cleared in two preloads. */
    play();
    host_task_run(host_task_find("game_audio"));
    assert(fake_audio_preload_count == 2 && fake_audio_preloads[0] == 6144 && fake_audio_preloads[1] == 2048);
    assert(host_gpio_level[21] == 1 && host_gpio_level[33] == 1);
    game_audio_shutdown();
    assert(host_gpio_level[21] == 0 && host_gpio_level[33] == 0);

    assert(game_audio_configure(NULL) == ESP_OK);
    fake_audio_hw_reset(); host_trace_clear();
    assert(game_audio_init(31250) == ESP_OK);
    assert(fake_audio_queue_length == 4 && fake_audio_bus.sda_io_num == 47 && host_task_last_create.core == tskNO_AFFINITY);
    game_audio_shutdown();
}

static void rejected(void)
{
    start();
    game_audio_config_t config = GAME_AUDIO_CONFIG_DEFAULT;
    config.queue_blocks = 0; assert(game_audio_configure(&config) == ESP_ERR_INVALID_ARG);
    config.queue_blocks = 4; config.dma_desc_count = 1; assert(game_audio_configure(&config) == ESP_ERR_INVALID_ARG);
    config.dma_desc_count = 6; config.dma_frame_count = 0; assert(game_audio_configure(&config) == ESP_ERR_INVALID_ARG);
    config.dma_frame_count = 256; config.task_stack = 0; assert(game_audio_configure(&config) == ESP_ERR_INVALID_ARG);
    assert(game_audio_init(31250) == ESP_OK && fake_audio_queue_length == 4 && host_task_last_create.stack == 4096);
    game_audio_shutdown();
}

static void no_switches(void)
{
    start();
    game_audio_config_t config = GAME_AUDIO_CONFIG_DEFAULT;
    config.rail = -1; config.amp = -1;
    assert(game_audio_configure(&config) == ESP_OK && game_audio_init(31250) == ESP_OK);
    assert(!host_trace_has("gpio_config") && !host_trace_has("gpio_set_level") && !host_trace_has("gpio_hold_dis"));
    assert(host_log_count("Audio rail enabled") == 0 && host_log_count("hardware ready") == 1);
    game_audio_shutdown();
}

static void rates(void)
{
    start();
    /* 40 MHz / 256 = 156250 Hz, so only its integer divisions inside 8-48 kHz are exact. */
    static const unsigned bad[] = {0, 6250, 8000, 22050, 32000, 44100, 48000, 78125};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) assert(game_audio_init(bad[i]) == ESP_ERR_INVALID_ARG);
    assert(host_tasks_created == 0 && fake_audio_queue_length == 0);
    assert(game_audio_init(15625) == ESP_OK && fake_audio_std.clk_cfg.sample_rate_hz == 15625);
    game_audio_shutdown();
    assert(game_audio_init(31250) == ESP_OK && fake_audio_std.clk_cfg.sample_rate_hz == 31250);
    game_audio_shutdown();
}

static void submit(void)
{
    start();
    assert(game_audio_init(31250) == ESP_OK);
    game_audio_submit(samples, 100);
    assert(fake_audio_queued == 0); /* Not playing. */
    play();
    game_audio_submit(samples, GAME_AUDIO_BLOCK_SAMPLES + 1);
    game_audio_submit(samples, 0);
    game_audio_submit(NULL, 10);
    assert(fake_audio_queued == 0);
    game_audio_submit(samples, GAME_AUDIO_BLOCK_SAMPLES);
    assert(fake_audio_queued == 1);
    for (unsigned i = 0; i < 6; ++i) game_audio_submit(samples, 523);
    assert(fake_audio_queued == 4);
    game_audio_shutdown();
    assert(fake_audio_queue_length == 4);
}

int main(int argc, char **argv)
{
    (void)argc;
    static const struct { const char *name; void (*run)(void); } cases[] = {
        {"defaults", defaults}, {"configured", configured}, {"rejected", rejected}, {"no_switches", no_switches},
        {"rates", rates}, {"submit", submit}};
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i)
        if (!strcmp(argv[1], cases[i].name)) { cases[i].run(); return 0; }
    return 1;
}
'''

run(CODE, modules=['game_audio.c', 'game_audio_i2s_pm.c'], fakes=['fake_audio_hw.c'],
    scenarios=[[x] for x in ['defaults', 'configured', 'rejected', 'no_switches', 'rates', 'submit']])
