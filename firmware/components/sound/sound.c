#include "sound.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "audio_output.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "sound";

#define SAMPLE_RATE AUDIO_OUTPUT_SAMPLE_RATE
#define SAMPLES_PER_MS (SAMPLE_RATE / 1000)
#define CHUNK_SAMPLES 256
#define FADE_MS 5
/* Amplifier settle time before the first note. */
#define AMP_SETTLE_MS 10
/* Silence written after the last note so the ~90 ms of I2S DMA buffering
 * reaches the speaker before the amplifier switches off. */
#define TAIL_MS 150
#define GAP_BETWEEN_TONES_MS 60
#define AMPLITUDE 0.6f
#define QUEUE_LENGTH 4
#define TASK_STACK 4096
#define TASK_PRIORITY 5

typedef struct {
    uint16_t freq_hz; /* 0 = silence */
    uint16_t ms;
} note_t;

typedef struct {
    const char *name;
    const note_t *notes;
    size_t count;
} tone_t;

/* Rising for a start, falling for a finish, low and repeated for a failure;
 * the sync family sits higher than the dictation family. */
static const note_t k_dictation_started[] = {{784, 90}, {0, 30}, {1175, 90}};
static const note_t k_dictation_finished[] = {{1175, 90}, {0, 30}, {784, 90}};
static const note_t k_dictation_failed[] = {{392, 150}, {0, 60}, {392, 150}, {0, 60}, {392, 150}};
static const note_t k_sync_started[] = {{1047, 60}, {0, 40}, {1047, 60}};
static const note_t k_sync_complete[] = {{1047, 80}, {1319, 80}, {1568, 140}};
static const note_t k_sync_failed[] = {{523, 200}, {0, 40}, {392, 300}};

#define TONE(id, table) [id] = {#table + 2, table, sizeof(table) / sizeof(table[0])}
static const tone_t k_tones[SOUND_COUNT] = {
    TONE(SOUND_DICTATION_STARTED, k_dictation_started),
    TONE(SOUND_DICTATION_FINISHED, k_dictation_finished),
    TONE(SOUND_DICTATION_FAILED, k_dictation_failed),
    TONE(SOUND_SYNC_STARTED, k_sync_started),
    TONE(SOUND_SYNC_COMPLETE, k_sync_complete),
    TONE(SOUND_SYNC_FAILED, k_sync_failed),
};

static QueueHandle_t s_queue;
static atomic_int s_volume = SOUND_VOLUME_DEFAULT;
static int16_t s_chunk[CHUNK_SAMPLES];

static esp_err_t write_note(uint16_t freq_hz, uint16_t ms, size_t *written)
{
    const size_t total = (size_t)ms * SAMPLES_PER_MS;
    size_t fade = (size_t)FADE_MS * SAMPLES_PER_MS;
    if (fade > total / 2) {
        fade = total / 2;
    }
    const float step = 2.0f * (float)M_PI * (float)freq_hz / (float)SAMPLE_RATE;
    float phase = 0.0f;
    size_t i = 0;
    while (i < total) {
        size_t n = total - i < CHUNK_SAMPLES ? total - i : CHUNK_SAMPLES;
        for (size_t k = 0; k < n; ++k, ++i) {
            if (freq_hz == 0) {
                s_chunk[k] = 0;
                continue;
            }
            float env = 1.0f;
            if (i < fade) {
                env = (float)i / (float)fade;
            } else if (i >= total - fade) {
                env = (float)(total - 1 - i) / (float)fade;
            }
            s_chunk[k] = (int16_t)(AMPLITUDE * 32767.0f * env * sinf(phase));
            phase += step;
            if (phase > 2.0f * (float)M_PI) {
                phase -= 2.0f * (float)M_PI;
            }
        }
        esp_err_t err = audio_output_write(s_chunk, n);
        if (err != ESP_OK) {
            return err;
        }
        *written += n;
    }
    return ESP_OK;
}

static esp_err_t play_tone(const tone_t *tone, size_t *written, uint32_t *expected_ms)
{
    for (size_t i = 0; i < tone->count; ++i) {
        esp_err_t err = write_note(tone->notes[i].freq_hz, tone->notes[i].ms, written);
        if (err != ESP_OK) {
            return err;
        }
        *expected_ms += tone->notes[i].ms;
    }
    return ESP_OK;
}

static void sound_task(void *arg)
{
    (void)arg;
    sound_id_t id;
    for (;;) {
        if (xQueueReceive(s_queue, &id, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        const int volume = atomic_load(&s_volume);
        if (volume <= 0) {
            ESP_LOGI(TAG, "%s skipped: volume 0", k_tones[id].name);
            continue;
        }
        esp_err_t err = audio_output_open(volume);
        if (err == ESP_OK) {
            err = audio_output_set_amp(true);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "speaker unavailable: %s", esp_err_to_name(err));
            audio_output_close();
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(AMP_SETTLE_MS));

        /* Play this tone and any queued behind it in one amplifier session. */
        bool more = true;
        while (more && err == ESP_OK) {
            size_t written = 0;
            uint32_t expected_ms = 0;
            const int64_t start_us = esp_timer_get_time();
            err = play_tone(&k_tones[id], &written, &expected_ms);
            const int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000;
            /* The first ~90 ms fill the DMA without blocking, so elapsed runs
             * that much short of expected; about half of expected would mean
             * the samples go out at twice the rate (wrong slot setup). */
            ESP_LOGI(TAG, "%s: %u samples, wrote in %lld ms, sound %lu ms, volume %d%s",
                     k_tones[id].name, (unsigned)written, (long long)elapsed_ms,
                     (unsigned long)expected_ms, volume, err == ESP_OK ? "" : " (write failed)");
            more = xQueueReceive(s_queue, &id, 0) == pdTRUE;
            if (more && err == ESP_OK) {
                size_t gap = 0;
                err = write_note(0, GAP_BETWEEN_TONES_MS, &gap);
            }
        }
        if (err == ESP_OK) {
            size_t tail = 0;
            write_note(0, TAIL_MS, &tail);
        }
        audio_output_close();
    }
}

esp_err_t sound_init(void)
{
    if (s_queue) {
        return ESP_OK;
    }
    if (!audio_output_available()) {
        ESP_LOGI(TAG, "board has no speaker");
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_queue = xQueueCreate(QUEUE_LENGTH, sizeof(sound_id_t));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(sound_task, "sound", TASK_STACK, NULL, TASK_PRIORITY, NULL) != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool sound_available(void)
{
    return s_queue != NULL;
}

int sound_set_volume(int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > SOUND_VOLUME_MAX) {
        percent = SOUND_VOLUME_MAX;
    }
    atomic_store(&s_volume, percent);
    return percent;
}

int sound_volume(void)
{
    return atomic_load(&s_volume);
}

esp_err_t sound_play(sound_id_t id)
{
    if ((unsigned)id >= SOUND_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_queue) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return xQueueSend(s_queue, &id, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

const char *sound_name(sound_id_t id)
{
    return (unsigned)id < SOUND_COUNT ? k_tones[id].name : NULL;
}

bool sound_from_name(const char *name, sound_id_t *out)
{
    if (!name) {
        return false;
    }
    for (int i = 0; i < SOUND_COUNT; ++i) {
        if (strcmp(k_tones[i].name, name) == 0) {
            *out = (sound_id_t)i;
            return true;
        }
    }
    return false;
}
