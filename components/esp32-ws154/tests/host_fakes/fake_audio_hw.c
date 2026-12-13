#include "fake_audio_hw.h"
#include <stdlib.h>
#include <string.h>
#include "freertos/queue.h"
#include "host_fakes.h"
#include "vendor/esp_codec_dev/device/include/es8311_codec.h"

i2c_master_bus_config_t fake_audio_bus;
i2s_chan_config_t fake_audio_channel;
i2s_std_config_t fake_audio_std;
unsigned fake_audio_queue_length, fake_audio_queued;
float fake_audio_codec_db;
size_t fake_audio_preloads[8];
unsigned fake_audio_preload_count;
static int bus, device, channel;

void fake_audio_hw_reset(void)
{
    fake_audio_bus = (i2c_master_bus_config_t){0};
    fake_audio_channel = (i2s_chan_config_t){0};
    fake_audio_std = (i2s_std_config_t){0};
    fake_audio_queue_length = fake_audio_queued = fake_audio_preload_count = 0;
    fake_audio_codec_db = 0;
}

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *config, i2c_master_bus_handle_t *out)
{
    fake_audio_bus = *config;
    *out = (i2c_master_bus_handle_t)&bus;
    return ESP_OK;
}
esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t b) { (void)b; return ESP_OK; }
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t b, const i2c_device_config_t *c, i2c_master_dev_handle_t *out)
{
    (void)b; (void)c;
    *out = (i2c_master_dev_handle_t)&device;
    return ESP_OK;
}
esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t d) { (void)d; return ESP_OK; }
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t d, const uint8_t *data, size_t size, int timeout)
{
    (void)d; (void)data; (void)size; (void)timeout;
    return ESP_OK;
}
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t d, const uint8_t *w, size_t wn, uint8_t *r, size_t rn, int t)
{
    (void)d; (void)w; (void)wn; (void)t;
    memset(r, 0, rn);
    return ESP_OK;
}

esp_err_t i2s_new_channel(const i2s_chan_config_t *config, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx)
{
    (void)rx;
    fake_audio_channel = *config;
    *tx = (i2s_chan_handle_t)&channel;
    return ESP_OK;
}
esp_err_t i2s_del_channel(i2s_chan_handle_t c) { (void)c; return ESP_OK; }
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t c, const i2s_std_config_t *config) { (void)c; fake_audio_std = *config; return ESP_OK; }
esp_err_t i2s_channel_enable(i2s_chan_handle_t c) { (void)c; return ESP_OK; }
esp_err_t i2s_channel_disable(i2s_chan_handle_t c) { (void)c; return ESP_OK; }
esp_err_t i2s_channel_preload_data(i2s_chan_handle_t c, const void *source, size_t size, size_t *loaded)
{
    (void)c; (void)source;
    if (fake_audio_preload_count < 8) fake_audio_preloads[fake_audio_preload_count++] = size;
    *loaded = size;
    return ESP_OK;
}
esp_err_t i2s_channel_write(i2s_chan_handle_t c, const void *source, size_t size, size_t *written, uint32_t timeout)
{
    (void)c; (void)source; (void)timeout;
    *written = size;
    return ESP_OK;
}

static int codec_ok(const audio_codec_if_t *codec) { (void)codec; return 0; }
static int codec_flag(const audio_codec_if_t *codec, bool on) { (void)codec; (void)on; return 0; }
static int codec_fs(const audio_codec_if_t *codec, esp_codec_dev_sample_info_t *fs) { (void)codec; (void)fs; return 0; }
static int codec_volume(const audio_codec_if_t *codec, float db) { (void)codec; fake_audio_codec_db = db; return 0; }
const audio_codec_if_t *es8311_codec_new(es8311_codec_cfg_t *config)
{
    (void)config;
    audio_codec_if_t *codec = calloc(1, sizeof(*codec));
    codec->enable = codec_flag;
    codec->mute = codec_flag;
    codec->set_fs = codec_fs;
    codec->set_vol = codec_volume;
    codec->close = codec_ok;
    return codec;
}

struct host_queue { unsigned length, size, head; uint8_t *items; };
QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t size)
{
    QueueHandle_t queue = calloc(1, sizeof(*queue));
    queue->length = length;
    queue->size = size;
    queue->items = calloc(length, size);
    fake_audio_queue_length = length;
    fake_audio_queued = 0;
    return queue;
}
void vQueueDelete(QueueHandle_t queue) { free(queue->items); free(queue); }
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait)
{
    (void)wait;
    if (fake_audio_queued == queue->length) return pdFALSE;
    memcpy(queue->items + (queue->head + fake_audio_queued++) % queue->length * queue->size, item, queue->size);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait)
{
    (void)wait;
    if (!fake_audio_queued) return pdFALSE;
    memcpy(item, queue->items + queue->head * queue->size, queue->size);
    queue->head = (queue->head + 1) % queue->length;
    --fake_audio_queued;
    return pdTRUE;
}
