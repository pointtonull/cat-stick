#include "sound.h"

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "audio_output.h"
#include "clip.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "sound";

#define SAMPLE_RATE AUDIO_OUTPUT_SAMPLE_RATE
#define SAMPLES_PER_MS (SAMPLE_RATE / 1000)
#define CHUNK_SAMPLES 256
/* Amplifier settle time before the first sound. */
#define AMP_SETTLE_MS 10
/* Silence written after the last sound so the ~90 ms of I2S DMA buffering
 * reaches the speaker before the amplifier switches off. */
#define TAIL_MS 150
#define GAP_BETWEEN_SOUNDS_MS 60
/* Every clip plays at this peak, as the sine tones did, whatever level it was
 * recorded at: the volume setting keeps its meaning on the 1 W speaker. */
#define PEAK_LEVEL 0.6f
#define QUEUE_LENGTH 8
#define TASK_STACK 4096
#define TASK_PRIORITY 5
/* What the queue carries to wake the task when a loop starts. */
#define WAKE_MARKER ((sound_id_t)SOUND_COUNT)

/* The clips are embedded from clips/ by the component's CMakeLists.txt. */
#define EMBEDDED_WAV(file)                                                      \
    extern const uint8_t file##_wav_start[] asm("_binary_" #file "_wav_start"); \
    extern const uint8_t file##_wav_end[] asm("_binary_" #file "_wav_end")

EMBEDDED_WAV(listening);
EMBEDDED_WAV(recorded);
EMBEDDED_WAV(recording_failed);
EMBEDDED_WAV(transfer_starts);
EMBEDDED_WAV(chirp);
EMBEDDED_WAV(transfer_aborted);
EMBEDDED_WAV(wake);
EMBEDDED_WAV(refusal);
EMBEDDED_WAV(double_purr);
EMBEDDED_WAV(call);
EMBEDDED_WAV(transfer_runs);

typedef struct {
    const char *name;
    const uint8_t *start;
    const uint8_t *end;
} sound_def_t;

#define SOUND(id, label, file) [id] = {label, file##_wav_start, file##_wav_end}
static const sound_def_t k_sounds[SOUND_COUNT] = {
    SOUND(SOUND_DICTATION_STARTED, "dictation_started", listening),
    SOUND(SOUND_DICTATION_FINISHED, "dictation_finished", recorded),
    SOUND(SOUND_DICTATION_FAILED, "dictation_failed", recording_failed),
    SOUND(SOUND_SYNC_STARTED, "sync_started", transfer_starts),
    SOUND(SOUND_SYNC_COMPLETE, "sync_complete", chirp),
    SOUND(SOUND_SYNC_FAILED, "sync_failed", transfer_aborted),
    SOUND(SOUND_WAKE, "wake", wake),
    SOUND(SOUND_REFUSAL, "refusal", refusal),
    SOUND(SOUND_SETTING, "setting", double_purr),
    SOUND(SOUND_CALL, "call", call),
    SOUND(SOUND_LINK, "link", chirp),
    SOUND(SOUND_TRANSFER_RUNS, "transfer_runs", transfer_runs),
};

static clip_t s_clips[SOUND_COUNT]; /* parsed by sound_init(); samples 0 = unusable */
static QueueHandle_t s_queue;
static atomic_int s_volume = SOUND_VOLUME_DEFAULT;
static int16_t s_chunk[CHUNK_SAMPLES];

/* The loop (sound_loop_start): which sound, when it started, and a planned stop (0: none). */
static atomic_bool s_loop_wanted;
static atomic_int s_loop_id;
static atomic_llong s_loop_started_us;
static atomic_llong s_loop_until_us;

static bool loop_live(void)
{
    if (!atomic_load(&s_loop_wanted)) {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    const int64_t until = atomic_load(&s_loop_until_us);
    if (until != 0 && now >= until) {
        return false;
    }
    return now - atomic_load(&s_loop_started_us) < (int64_t)SOUND_LOOP_MAX_MS * 1000;
}

static bool is_loop_pass(sound_id_t id)
{
    return (int)id == atomic_load(&s_loop_id) && loop_live();
}

/* The call is find my stick (VoiceStick ADR-034): it plays at the loudest volume, even with the setting at 0. */
static int volume_for(sound_id_t id)
{
    return id == SOUND_CALL ? SOUND_VOLUME_MAX : atomic_load(&s_volume);
}

static esp_err_t write_silence(uint32_t ms, size_t *written)
{
    size_t left = (size_t)ms * SAMPLES_PER_MS;
    memset(s_chunk, 0, sizeof(s_chunk));
    while (left > 0) {
        const size_t n = left < CHUNK_SAMPLES ? left : CHUNK_SAMPLES;
        esp_err_t err = audio_output_write(s_chunk, n);
        if (err != ESP_OK) {
            return err;
        }
        *written += n;
        left -= n;
    }
    return ESP_OK;
}

/* Writes the clip at PEAK_LEVEL. A loop pass gives way to a queued sound, or ends with the loop, by fading
 * out within the chunk it is in; `cut` says it did. */
static esp_err_t write_clip(const clip_t *clip, bool loop_pass, size_t *written, bool *cut)
{
    const float gain = PEAK_LEVEL * 32767.0f / (float)clip->peak;
    size_t i = 0;
    while (i < clip->samples) {
        const size_t n = clip->samples - i < CHUNK_SAMPLES ? clip->samples - i : CHUNK_SAMPLES;
        const bool yield = loop_pass && (!loop_live() || uxQueueMessagesWaiting(s_queue) > 0);
        for (size_t k = 0; k < n; ++k) {
            float v = gain * (float)clip_sample(clip, i + k);
            if (yield) {
                v *= 1.0f - (float)k / (float)n;
            }
            s_chunk[k] = (int16_t)v;
        }
        esp_err_t err = audio_output_write(s_chunk, n);
        if (err != ESP_OK) {
            return err;
        }
        *written += n;
        i += n;
        if (yield) {
            *cut = true;
            break;
        }
    }
    return ESP_OK;
}

/* The next sound to play: what is queued, else the loop while it lives. */
static bool next_sound(sound_id_t *id, TickType_t wait)
{
    while (xQueueReceive(s_queue, id, wait) == pdTRUE) {
        if (*id < SOUND_COUNT) {
            return true;
        }
        wait = 0; /* a wake-up marker: look at the loop */
    }
    if (loop_live()) {
        *id = (sound_id_t)atomic_load(&s_loop_id);
        return true;
    }
    return false;
}

static void sound_task(void *arg)
{
    (void)arg;
    sound_id_t carried = WAKE_MARKER; /* a queued sound that needs another volume waits for the next session */
    for (;;) {
        sound_id_t id;
        if (carried != WAKE_MARKER) {
            id = carried;
            carried = WAKE_MARKER;
        } else if (!next_sound(&id, portMAX_DELAY)) {
            continue;
        }
        const int volume = volume_for(id);
        if (volume <= 0) {
            atomic_store(&s_loop_wanted, false);
            ESP_LOGI(TAG, "%s skipped: volume 0", k_sounds[id].name);
            continue;
        }
        esp_err_t err = audio_output_open(volume);
        if (err == ESP_OK) {
            err = audio_output_set_amp(true);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "speaker unavailable: %s", esp_err_to_name(err));
            audio_output_close();
            atomic_store(&s_loop_wanted, false);
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(AMP_SETTLE_MS));

        /* Play this sound and any queued behind it, then the loop, in one amplifier session. */
        sound_id_t previous = WAKE_MARKER;
        while (err == ESP_OK) {
            const bool loop_pass = is_loop_pass(id);
            const bool repeat = loop_pass && id == previous;
            size_t gap = 0;
            size_t written = 0;
            bool cut = false;
            if (previous != WAKE_MARKER && !repeat) {
                err = write_silence(GAP_BETWEEN_SOUNDS_MS, &gap);
            }
            const int64_t start_us = esp_timer_get_time();
            if (err == ESP_OK && s_clips[id].samples > 0) {
                err = write_clip(&s_clips[id], loop_pass, &written, &cut);
            }
            if (!repeat) {
                /* The first ~90 ms fill the DMA without blocking, so elapsed runs that much short of the
                 * sound; about half of it would mean the samples go out at twice the rate. */
                ESP_LOGI(TAG, "%s: %u samples, wrote in %lld ms, sound %u ms, volume %d%s%s%s",
                         k_sounds[id].name, (unsigned)written,
                         (long long)((esp_timer_get_time() - start_us) / 1000), (unsigned)(written / SAMPLES_PER_MS),
                         volume, s_clips[id].samples ? "" : " (no clip)", cut ? " (cut)" : "",
                         err == ESP_OK ? "" : " (write failed)");
            }
            previous = id;
            if (!next_sound(&id, 0)) {
                break;
            }
            if (volume_for(id) != volume) {
                carried = id;
                break;
            }
        }
        if (err == ESP_OK) {
            size_t tail = 0;
            (void)write_silence(TAIL_MS, &tail);
        } else {
            atomic_store(&s_loop_wanted, false); /* a speaker that fails to write is not retried in a loop */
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
    for (int i = 0; i < SOUND_COUNT; ++i) {
        if (!clip_parse(k_sounds[i].start, k_sounds[i].end, SAMPLE_RATE, &s_clips[i])) {
            ESP_LOGE(TAG, "%s: the embedded clip is not 16-bit mono PCM at %d Hz", k_sounds[i].name, SAMPLE_RATE);
        }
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

esp_err_t sound_loop_start(sound_id_t id)
{
    if ((unsigned)id >= SOUND_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_queue) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    atomic_store(&s_loop_until_us, 0);
    if ((int)id == atomic_load(&s_loop_id) && loop_live()) {
        return ESP_OK; /* already going: only a planned stop is cancelled */
    }
    atomic_store(&s_loop_id, (int)id);
    atomic_store(&s_loop_started_us, esp_timer_get_time());
    atomic_store(&s_loop_wanted, true);
    const sound_id_t marker = WAKE_MARKER;
    return xQueueSend(s_queue, &marker, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void sound_loop_stop(uint32_t after_ms)
{
    if (after_ms == 0) {
        atomic_store(&s_loop_wanted, false);
    } else {
        atomic_store(&s_loop_until_us, esp_timer_get_time() + (int64_t)after_ms * 1000);
    }
}

bool sound_loop_active(void)
{
    return loop_live();
}

const char *sound_name(sound_id_t id)
{
    return (unsigned)id < SOUND_COUNT ? k_sounds[id].name : NULL;
}

bool sound_from_name(const char *name, sound_id_t *out)
{
    if (!name) {
        return false;
    }
    for (int i = 0; i < SOUND_COUNT; ++i) {
        if (strcmp(k_sounds[i].name, name) == 0) {
            *out = (sound_id_t)i;
            return true;
        }
    }
    return false;
}
