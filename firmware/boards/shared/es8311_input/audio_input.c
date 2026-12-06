#include "audio_input.h"
#include "audio_output.h"

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "es8311_input_board.h"

/* One ES8311 serves the microphone and, on boards with a speaker, the
 * speaker. With a speaker the codec runs duplex (one I2S port, TX and RX
 * channels, one IN_OUT codec device, as xiaozhi-esp32 drives the StickS3),
 * so a tone can play while a recording runs. The codec opens for the first
 * user and closes when neither direction is open. */

static const char *TAG = "audio_input";

static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;
static portMUX_TYPE s_lock_init_mux = portMUX_INITIALIZER_UNLOCKED;

static es8311_input_board_t s_config;
static bool s_duplex;
static bool s_input_open;
static bool s_output_open;
static bool s_amp_on;

static i2s_chan_handle_t s_rx_handle;
static i2s_chan_handle_t s_tx_handle;
static esp_codec_dev_handle_t s_codec;
static const audio_codec_ctrl_if_t *s_ctrl_if;
static const audio_codec_data_if_t *s_data_if;
static const audio_codec_gpio_if_t *s_gpio_if;
static const audio_codec_if_t *s_codec_if;

static void lock(void)
{
    if (!s_lock) {
        taskENTER_CRITICAL(&s_lock_init_mux);
        if (!s_lock) {
            s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
        }
        taskEXIT_CRITICAL(&s_lock_init_mux);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static bool board_has_speaker(const es8311_input_board_t *config)
{
    return config->speaker_enable != NULL && config->pins.dout != I2S_GPIO_UNUSED;
}

static esp_err_t init_i2s(const es8311_input_board_t *config)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(config->i2s_port, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, s_duplex ? &s_tx_handle : NULL, &s_rx_handle),
                        TAG, "create i2s channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_INPUT_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_MONO),
        .gpio_cfg = config->pins,
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    if (s_tx_handle) {
        ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_handle, &std_cfg),
                            TAG, "init i2s tx");
    }
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_handle, &std_cfg),
                        TAG, "init i2s rx");
    if (s_tx_handle) {
        ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_handle), TAG, "enable i2s tx");
    }
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_handle), TAG, "enable i2s rx");
    return ESP_OK;
}

static esp_err_t init_codec(const es8311_input_board_t *config)
{
    ESP_RETURN_ON_FALSE(config->bus != NULL, ESP_ERR_INVALID_STATE, TAG, "i2c bus unavailable");

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = config->i2c_port,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = config->bus,
    };
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(s_ctrl_if != NULL, ESP_ERR_NO_MEM, TAG, "create codec i2c ctrl");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = config->i2s_port,
        .rx_handle = s_rx_handle,
        .tx_handle = s_tx_handle,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    ESP_RETURN_ON_FALSE(s_data_if != NULL, ESP_ERR_NO_MEM, TAG, "create codec i2s data");

    s_gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(s_gpio_if != NULL, ESP_ERR_NO_MEM, TAG, "create codec gpio");

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = s_ctrl_if,
        .gpio_if = s_gpio_if,
        .codec_mode = s_duplex ? ESP_CODEC_DEV_WORK_MODE_BOTH : ESP_CODEC_DEV_WORK_MODE_ADC,
        /* The board switches its amplifier itself (speaker_enable). */
        .pa_pin = -1,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = {
            .pa_voltage = 5.0,
            .codec_dac_voltage = 3.3,
        },
    };
    s_codec_if = es8311_codec_new(&es8311_cfg);
    ESP_RETURN_ON_FALSE(s_codec_if != NULL, ESP_ERR_NO_MEM, TAG, "create es8311");

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = s_duplex ? ESP_CODEC_DEV_TYPE_IN_OUT : ESP_CODEC_DEV_TYPE_IN,
        .codec_if = s_codec_if,
        .data_if = s_data_if,
    };
    s_codec = esp_codec_dev_new(&dev_cfg);
    ESP_RETURN_ON_FALSE(s_codec != NULL, ESP_ERR_NO_MEM, TAG, "create codec dev");

    esp_codec_dev_sample_info_t sample_cfg = {
        .bits_per_sample = I2S_DATA_BIT_WIDTH_16BIT,
        .channel = 1,
        .channel_mask = I2S_STD_SLOT_LEFT,
        .sample_rate = AUDIO_INPUT_SAMPLE_RATE,
        .mclk_multiple = 0,
    };
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_codec, &sample_cfg) == ESP_CODEC_DEV_OK,
                        ESP_FAIL, TAG, "open codec");
    return ESP_OK;
}

static void deinit_codec(void)
{
    if (s_codec) {
        esp_codec_dev_close(s_codec);
        esp_codec_dev_delete(s_codec);
        s_codec = NULL;
    }
    if (s_codec_if) {
        audio_codec_delete_codec_if(s_codec_if);
        s_codec_if = NULL;
    }
    if (s_data_if) {
        audio_codec_delete_data_if(s_data_if);
        s_data_if = NULL;
    }
    if (s_gpio_if) {
        audio_codec_delete_gpio_if(s_gpio_if);
        s_gpio_if = NULL;
    }
    if (s_ctrl_if) {
        audio_codec_delete_ctrl_if(s_ctrl_if);
        s_ctrl_if = NULL;
    }
}

static void disable_and_delete(i2s_chan_handle_t *handle)
{
    if (*handle) {
        i2s_chan_info_t info;
        if (i2s_channel_get_info(*handle, &info) == ESP_OK && info.is_enabled) {
            i2s_channel_disable(*handle);
        }
        i2s_del_channel(*handle);
        *handle = NULL;
    }
}

static void deinit_i2s(void)
{
    disable_and_delete(&s_tx_handle);
    disable_and_delete(&s_rx_handle);
}

/* Caller holds the lock. */
static esp_err_t codec_open(void)
{
    if (s_codec) {
        return ESP_OK;
    }
    s_config = board_es8311_input_config();
    s_duplex = board_has_speaker(&s_config);
    esp_err_t err = init_i2s(&s_config);
    if (err == ESP_OK) {
        err = init_codec(&s_config);
    }
    if (err != ESP_OK) {
        deinit_codec();
        deinit_i2s();
        ESP_LOGE(TAG, "open codec: %s", esp_err_to_name(err));
    }
    return err;
}

/* Caller holds the lock. */
static void codec_close_if_unused(void)
{
    if (!s_input_open && !s_output_open) {
        deinit_codec();
        deinit_i2s();
    }
}

esp_err_t audio_input_open(void)
{
    lock();
    esp_err_t err = codec_open();
    if (err == ESP_OK &&
        esp_codec_dev_set_in_gain(s_codec, s_config.gain_db) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "set mic gain");
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        s_input_open = true;
    } else {
        codec_close_if_unused();
        ESP_LOGE(TAG, "open microphone: %s", esp_err_to_name(err));
    }
    unlock();
    return err;
}

esp_err_t audio_input_read(int16_t *samples, size_t count)
{
    return esp_codec_dev_read(s_codec, samples, count * sizeof(samples[0])) == ESP_CODEC_DEV_OK
               ? ESP_OK : ESP_FAIL;
}

void audio_input_close(void)
{
    lock();
    s_input_open = false;
    codec_close_if_unused();
    unlock();
}

bool audio_output_available(void)
{
    const es8311_input_board_t config = board_es8311_input_config();
    return board_has_speaker(&config);
}

esp_err_t audio_output_open(int volume_percent)
{
    if (!audio_output_available()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    lock();
    esp_err_t err = s_output_open ? ESP_ERR_INVALID_STATE : codec_open();
    if (err == ESP_OK &&
        esp_codec_dev_set_out_vol(s_codec, volume_percent) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "set speaker volume");
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        s_output_open = true;
    } else if (!s_output_open) {
        codec_close_if_unused();
    }
    unlock();
    return err;
}

esp_err_t audio_output_set_amp(bool on)
{
    lock();
    esp_err_t err = ESP_OK;
    if (!s_output_open) {
        err = on ? ESP_ERR_INVALID_STATE : ESP_OK;
    } else if (on != s_amp_on) {
        err = s_config.speaker_enable(on);
        if (err == ESP_OK) {
            s_amp_on = on;
        }
    }
    unlock();
    return err;
}

esp_err_t audio_output_write(const int16_t *samples, size_t count)
{
    if (!s_output_open) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_codec_dev_write(s_codec, (void *)samples, count * sizeof(samples[0])) == ESP_CODEC_DEV_OK
               ? ESP_OK : ESP_FAIL;
}

void audio_output_close(void)
{
    lock();
    if (s_output_open) {
        if (s_amp_on) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(s_config.speaker_enable(false));
            s_amp_on = false;
        }
        s_output_open = false;
        codec_close_if_unused();
    }
    unlock();
}
