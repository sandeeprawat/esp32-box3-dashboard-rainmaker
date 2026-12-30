#include "sdkconfig.h"
#ifdef CONFIG_VOICE_ENABLED
#include "bsp/esp-box-3.h"
#include "driver/i2s_tdm.h"
#include "esp_codec_dev_defaults.h"
#include "internal.h"

static const audio_codec_ctrl_if_t *codec_control(uint8_t address)
{
    audio_codec_i2c_cfg_t bus = {
        .port = BSP_I2C_NUM, .addr = address, .bus_handle = bsp_i2c_get_handle(),
    };
    return audio_codec_new_i2c_ctrl(&bus);
}

bool voice_open_audio(esp_codec_dev_handle_t *input, esp_codec_dev_handle_t *output)
{
    // The BSP's mono RX drops the reference. Share clocks between standard TX and four-slot TDM RX.
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t port = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    port.auto_clear = true;
    if (!bsp_i2c_get_handle() || i2s_new_channel(&port, &tx, &rx) != ESP_OK) return false;
    i2s_std_config_t dac = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(24000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.din = I2S_GPIO_UNUSED, .dout = BSP_I2S_DOUT, .ws = BSP_I2S_LCLK,
                     .bclk = BSP_I2S_SCLK, .mclk = BSP_I2S_MCLK},
    };
    i2s_tdm_config_t adc = {
        .clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(24000),
        .slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
                    I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
        .gpio_cfg = {.din = BSP_I2S_DSIN, .dout = I2S_GPIO_UNUSED, .ws = BSP_I2S_LCLK,
                     .bclk = BSP_I2S_SCLK, .mclk = BSP_I2S_MCLK},
    };
    // The ES7210 driver requires a 12.288 MHz master clock at 24 kHz.
    dac.clk_cfg.mclk_multiple = adc.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_512;
    if (i2s_channel_init_std_mode(tx, &dac) != ESP_OK || i2s_channel_init_tdm_mode(rx, &adc) != ESP_OK ||
        i2s_channel_enable(tx) != ESP_OK || i2s_channel_enable(rx) != ESP_OK) return false;

    audio_codec_i2s_cfg_t bus = {.port = CONFIG_BSP_I2S_NUM, .rx_handle = rx, .tx_handle = tx};
    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&bus);
    es7210_codec_cfg_t mic = {
        .ctrl_if = codec_control(ES7210_CODEC_DEFAULT_ADDR), .mclk_div = 512,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4,
    };
    es8311_codec_cfg_t speaker = {
        .ctrl_if = codec_control(ES8311_CODEC_DEFAULT_ADDR), .gpio_if = audio_codec_new_gpio(),
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC, .pa_pin = BSP_POWER_AMP_IO,
        .use_mclk = true, .mclk_div = 512, .hw_gain = {.pa_voltage = 5.0, .codec_dac_voltage = 3.3},
    };
    if (!data || !mic.ctrl_if || !speaker.ctrl_if || !speaker.gpio_if) return false;
    esp_codec_dev_cfg_t in = {.dev_type = ESP_CODEC_DEV_TYPE_IN, .data_if = data, .codec_if = es7210_codec_new(&mic)};
    esp_codec_dev_cfg_t out = {.dev_type = ESP_CODEC_DEV_TYPE_OUT, .data_if = data, .codec_if = es8311_codec_new(&speaker)};
    if (!in.codec_if || !out.codec_if) return false;
    *input = esp_codec_dev_new(&in);
    *output = esp_codec_dev_new(&out);
    // The codec driver packs selected slots as [microphone, speaker reference].
    esp_codec_dev_sample_info_t capture = {
        .sample_rate = 24000, .bits_per_sample = 16, .mclk_multiple = 512, .channel = 4,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1),
    };
    esp_codec_dev_sample_info_t playback = {
        .sample_rate = 24000, .bits_per_sample = 16, .mclk_multiple = 512, .channel = 1,
    };
    return *input && *output && esp_codec_dev_open(*input, &capture) == ESP_OK &&
           esp_codec_dev_set_in_channel_gain(*input, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), 27) == ESP_OK &&
           esp_codec_dev_open(*output, &playback) == ESP_OK &&
           esp_codec_dev_set_out_vol(*output, CONFIG_VOICE_VOLUME) == ESP_OK;
}
#endif
