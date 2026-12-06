#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* Event tones on the board speaker (VoiceStick ADR-004). Playback runs on its
 * own task: sound_play() only queues. */
typedef enum {
    SOUND_DICTATION_STARTED,
    SOUND_DICTATION_FINISHED,
    SOUND_DICTATION_FAILED,
    SOUND_SYNC_STARTED,
    SOUND_SYNC_COMPLETE,
    SOUND_SYNC_FAILED,
    SOUND_COUNT,
} sound_id_t;

/* Percent of the codec's output volume. M5Stack advises staying low on
 * battery, hence the ceiling. 0 is silent. */
#define SOUND_VOLUME_DEFAULT 60
#define SOUND_VOLUME_MAX 75

esp_err_t sound_init(void);
bool sound_available(void);
/* Clamped to 0..SOUND_VOLUME_MAX; returns the value kept. */
int sound_set_volume(int percent);
int sound_volume(void);
/* ESP_ERR_NOT_SUPPORTED without a speaker, ESP_ERR_TIMEOUT when the queue is full. */
esp_err_t sound_play(sound_id_t id);
const char *sound_name(sound_id_t id);
bool sound_from_name(const char *name, sound_id_t *out);
