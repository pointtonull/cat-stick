#include "audio_output.h"

/* The Voice Stick C3 has no speaker. */

bool audio_output_available(void)
{
    return false;
}

esp_err_t audio_output_open(int volume_percent)
{
    (void)volume_percent;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t audio_output_set_amp(bool on)
{
    (void)on;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t audio_output_write(const int16_t *samples, size_t count)
{
    (void)samples;
    (void)count;
    return ESP_ERR_NOT_SUPPORTED;
}

void audio_output_close(void)
{
}
