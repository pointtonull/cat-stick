#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* Event sounds on the board speaker (VoiceStick ADR-004, ADR-023): Kali's own
 * recordings, 16 kHz mono WAVs embedded from clips/. The first six ids keep the
 * names the Mac may call them by; only what they play changed. Playback runs on
 * its own task: sound_play() only queues. */
typedef enum {
    SOUND_DICTATION_STARTED,  /* listening.wav: recording started, speak now */
    SOUND_DICTATION_FINISHED, /* recorded.wav */
    SOUND_DICTATION_FAILED,   /* recording_failed.wav */
    SOUND_SYNC_STARTED,       /* transfer_starts.wav: the first store.read of a sync */
    SOUND_SYNC_COMPLETE,      /* chirp.wav: one message transferred */
    SOUND_SYNC_FAILED,        /* transfer_aborted.wav: the link or the flash cut a transfer */
    SOUND_WAKE,               /* wake.wav: a button woke the stick and no recording starts from it */
    SOUND_REFUSAL,            /* refusal.wav: the store is full */
    SOUND_SETTING,            /* double_purr.wav: a setting changed */
    SOUND_CALL,               /* call.wav: find my stick */
    SOUND_LINK,               /* chirp.wav: the Mac connected or the link was lost */
    SOUND_TRANSFER_RUNS,      /* transfer_runs.wav: the purr that loops while a transfer runs */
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

/* Background loop: `id` plays again and again, behind anything queued, until
 * sound_loop_stop() or SOUND_LOOP_MAX_MS. Starting the loop that already plays
 * only cancels a stop planned by sound_loop_stop(after_ms). */
#define SOUND_LOOP_MAX_MS (120 * 1000)
esp_err_t sound_loop_start(sound_id_t id);
/* after_ms 0: now, fading out within 16 ms; otherwise after that long, unless started again. */
void sound_loop_stop(uint32_t after_ms);
bool sound_loop_active(void);

const char *sound_name(sound_id_t id);
bool sound_from_name(const char *name, sound_id_t *out);
