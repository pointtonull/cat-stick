#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Board speaker: mono PCM16 at AUDIO_OUTPUT_SAMPLE_RATE. On boards whose
 * codec also carries the microphone the two directions share one duplex
 * codec, so playing works while a recording runs. Boards without a speaker
 * return ESP_ERR_NOT_SUPPORTED from every call. */
#define AUDIO_OUTPUT_SAMPLE_RATE 16000

bool audio_output_available(void);
/* Opens the output path (the codec if it was closed) at `volume_percent`
 * (0-100) with the amplifier still off. */
esp_err_t audio_output_open(int volume_percent);
esp_err_t audio_output_set_amp(bool on);
/* Blocks until `count` samples are queued for the DMA (about 90 ms ahead of
 * the speaker). */
esp_err_t audio_output_write(const int16_t *samples, size_t count);
/* Turns the amplifier off and closes the output path. */
void audio_output_close(void);
