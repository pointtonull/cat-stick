#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "button_gpio.h"
#include "cJSON.h"
#include "../common/rgb_effect_params.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "iot_button.h"

#include "audio_pipeline.h"
#include "board.h"
#include "find_policy.h"
#include "settings.h"
#include "sound.h"
#include "store.h"
#include "ui_status.h"
#include "voice_ble.h"
#include "wifi_link.h"

static const char *TAG = "voice_stick";

#define BATTERY_REFRESH_FALLBACK_US (60 * 1000000ULL)
#define ACTIVE_WINDOW_TIMEOUT_MS (30 * 1000)
#define ACTIVE_WINDOW_TIMEOUT_US (ACTIVE_WINDOW_TIMEOUT_MS * 1000ULL)
#define HANDSHAKE_WINDOW_TIMEOUT_US (3 * 1000000ULL)
#define FAST_DOWNLINK_WINDOW_US (1500 * 1000LL)
#define FAST_DOWNLINK_NOP_INTERVAL_MS 180
#define FAST_DOWNLINK_NOP_INTERVAL_US (FAST_DOWNLINK_NOP_INTERVAL_MS * 1000LL)
#define DISPLAY_ACTIVE_BRIGHTNESS 128
#define DISPLAY_DIM_BRIGHTNESS 32
#define DEEP_SLEEP_TIMEOUT_US (CONFIG_VOICE_STICK_DEEP_SLEEP_TIMEOUT_S * 1000000ULL)
#define DISCONNECTED_SLEEP_TIMEOUT_US (CONFIG_VOICE_STICK_DISCONNECTED_SLEEP_TIMEOUT_S * 1000000ULL)
#define MAX_BUTTONS 4
#define IMU_MIN_LEASE_MS 500
#define IMU_MAX_LEASE_MS 5000
/* Holding secondary this long with no BLE link opens the pairing window
 * (the primary press records locally instead, VoiceStick ADR-004). */
#define PAIRING_HOLD_MS 3000
/* The drain from stop to the done event takes one Opus frame; far less than this. */
#define LOCAL_FINISH_TIMEOUT_US (5 * 1000000LL)
/* While a message is queued the stick wakes from deep sleep to advertise for
 * the host, then sleeps again (VoiceStick ADR-011). */
#define SYNC_WAKE_INTERVAL_US ((uint64_t)CONFIG_VOICE_STICK_SYNC_WAKE_INTERVAL_S * 1000000ULL)
#define SYNC_WAKE_ADVERTISE_US ((uint64_t)CONFIG_VOICE_STICK_SYNC_WAKE_ADVERTISE_S * 1000000ULL)
/* Find my stick (VoiceStick ADR-034): a call every FIND_PERIOD_US, awake or asleep, until a button is pressed or
 * the host turns it off. A deep sleep between two calls lasts what is left of the period, never under 5 s. */
#define FIND_PERIOD_US ((uint64_t)CONFIG_VOICE_STICK_FIND_PERIOD_S * 1000000ULL)
#define FIND_WAKE_AWAKE_US ((uint64_t)CONFIG_VOICE_STICK_FIND_WAKE_AWAKE_S * 1000000ULL)
#define FIND_SLEEP_MIN_US (5 * 1000000ULL)
#define FIND_STATE_MAGIC 0x46494e44u /* "FIND" */

typedef enum {
    AUDIO_TRIGGER_IMMEDIATE,
    AUDIO_TRIGGER_BUTTON_HOLD,
    AUDIO_TRIGGER_BUTTON_TOGGLE,
} audio_trigger_mode_t;

typedef enum {
    DISPLAY_SCENE_IDLE,
    DISPLAY_SCENE_RECORDING,
    DISPLAY_SCENE_BUSY,
    DISPLAY_SCENE_ERROR,
    DISPLAY_DIRECT,
} display_scene_t;

typedef enum {
    APP_EVENT_BUTTON_DOWN,
    APP_EVENT_BUTTON_UP,
    APP_EVENT_BUTTON_LONG, /* held CONFIG_VOICE_STICK_HOLD_MS, sent only for primary */
    APP_EVENT_CONTROL_RPC,
    APP_EVENT_BLE_CONNECTED,
    APP_EVENT_BLE_DISCONNECTED,
    APP_EVENT_PAIRING_OPENED,
    APP_EVENT_PAIRING_CLOSED,
    APP_EVENT_POWER_IRQ,
    APP_EVENT_BATTERY_REFRESH,
    APP_EVENT_INACTIVITY_TIMEOUT,
    APP_EVENT_HANDSHAKE_TIMEOUT,
    APP_EVENT_ENTER_DEEP_SLEEP,
    APP_EVENT_OTA_BEGIN,
    APP_EVENT_OTA_PROGRESS,
    APP_EVENT_OTA_DONE,
    APP_EVENT_OTA_END,
    APP_EVENT_LOCAL_CAPTURE_DONE,
    APP_EVENT_LOCAL_CAPTURE_CUT,
    APP_EVENT_WAKE_PRESS,
    APP_EVENT_OPTIONS_TIMEOUT,
    APP_EVENT_FIND_CALL,
} app_event_type_t;

typedef struct {
    app_event_type_t type;
    uint32_t button;
    uint32_t timestamp_ms;
    uint32_t written;
    uint32_t size;
    char *json;
    audio_pipeline_stats_t stats;
} app_event_t;

/* Owned by app_event_task. */
static const board_button_t *s_buttons;
static size_t s_button_count;
static button_handle_t s_button_handles[MAX_BUTTONS];
static uint32_t s_buttons_mask;
static const board_imu_t *s_imu;

static uint16_t s_next_stream_id = 1;

static struct {
    bool active;
    uint16_t stream_id;
    uint16_t seq;
} s_input_stream;

static struct {
    bool active;
    uint16_t stream_id;
    uint32_t seq;
    bool capturing;
    audio_trigger_mode_t trigger_mode;
    int trigger_button_idx;
    bool local_display_feedback;
} s_audio_stream;

/* A recording started on the stick itself, with no host stream armed
 * (VoiceStick ADR-004). It excludes a host capture: one microphone, one
 * pipeline. "finishing" covers the drain between stop and the done event. */
static struct {
    bool capturing;
    bool finishing;
    uint16_t stream_id;
    local_trigger_t trigger; /* the mode it started with */
    int64_t finishing_since_us;
} s_local_capture;

/* The stored message of a local capture (VoiceStick ADR-005). The audio_tx
 * task writes it from the sink; the app task reads it in the done handler,
 * which the tx task queues after its last sink call, and resets it before the
 * next start, when no tx task runs. */
static struct {
    uint32_t id;
    store_result_t cut;      /* STORE_OK, or why frames stopped being stored */
    bool cut_queued;         /* APP_EVENT_LOCAL_CAPTURE_CUT is on its way */
    bool finished;           /* the END packet reached the sink */
    store_result_t finish;   /* what store_finish answered */
    store_message_t message;
} s_local_store;

/* store.read (VoiceStick ADR-006): one stored message sent as store_data frames
 * by the app task, a few per pass of its loop. A slice stays in `buf` until its
 * notification goes out, so a congested link never skips bytes. */
#define STORE_READ_FRAMES_PER_PASS 8
#define STORE_READ_RETRY_MS 5
#define STORE_LIST_PAGE 8
static struct {
    bool active;
    bool started;        /* the START frame went out */
    bool pending;        /* buf holds the slice at `offset`, not sent yet */
    int fd;
    uint16_t stream_id;
    uint32_t id;
    uint32_t size;
    uint32_t offset;     /* the first byte not sent yet */
    uint16_t pending_len;
    uint32_t frames;
    int64_t started_us;
    uint8_t buf[244];
} s_store_read = {.fd = -1};

static settings_t s_settings;
static int64_t s_secondary_down_ms = -1;

static struct {
    bool active;
    uint16_t stream_id;
    uint16_t seq;
    bool include_gyro;
    uint16_t rate_hz;
    uint32_t lease_ms;
    int64_t sample_period_us;
    int64_t lease_until_us;
    int64_t next_sample_us;
} s_imu_stream;

static display_scene_t s_display_scene = DISPLAY_SCENE_IDLE;
static char s_display_text[96];
static char s_output_title[32], s_output_icon[12];
static uint32_t s_output_rgb, s_output_period_ms;
static bool s_output_low_battery_hint;
static bool s_display_dimmed;
/* Woken by the sync timer, not by a person (ADR-011): the screen stays dark
 * and the stick sleeps again soon without a host. A button event ends it. */
static bool s_sync_wake;
/* The front button woke the stick from deep sleep (ADR-011). */
static bool s_woken_by_primary;
/* The side button woke it (ADR-030). */
static bool s_woken_by_secondary;
/* Which RTC pins woke it, as a bit mask of GPIO numbers (device.get_boot). */
static uint64_t s_wake_ext1_status;
/* Set by the button driver once primary went down after boot. */
static volatile bool s_primary_down_seen;
/* The same for secondary. */
static volatile bool s_secondary_down_seen;
/* local_trigger hold (VoiceStick ADR-028): primary is down and was neither released
 * nor held CONFIG_VOICE_STICK_HOLD_MS yet, so it is still a click or a recording. */
static bool s_primary_pending;
/* That press found the screen dimmed (resting) and lit it: if it is a click, the click woke the device. */
static bool s_primary_woke_screen;
/* The same for secondary (ADR-030), and when its press began, for telling a click from the pairing hold. */
static bool s_secondary_woke_screen;
static int64_t s_secondary_press_ms = -1;
/* The options list a side click steps through and a main click picks from (ADR-030). */
typedef enum {
    OPTION_SYNC,
    OPTION_STATUS,
    OPTION_VOLUME,
    OPTION_PAIRING,
    OPTION_COUNT,
} option_t;
static bool s_options_open;
static option_t s_option;
static esp_timer_handle_t s_options_timer;
static bool s_handshake_window_open;
static bool s_app_controls_nop;
static unsigned s_nop_subscription_epoch;
static uint32_t s_nop_interval_ms = FAST_DOWNLINK_NOP_INTERVAL_MS;
static int64_t s_fast_downlink_until_us;
static int64_t s_fast_downlink_next_nop_us;
static bool s_ota_updating;
static bool s_pairing_open;
static bool s_recording_pm_locked;
static bool s_ota_pm_locked;

static bool s_battery_valid;
static int s_battery_percent;
static bool s_battery_charging;
static bool s_usb_powered;
static bool s_battery_reported;
static int s_last_reported_percent;
static bool s_last_reported_charging;
static bool s_last_reported_usb;

static esp_pm_lock_handle_t s_cpu_freq_lock;
#if CONFIG_IDF_TARGET_ESP32C3
static esp_pm_lock_handle_t s_button_no_light_sleep;
/* Each held button owns one reference to the same PM lock. */
static bool s_button_pm_locked[MAX_BUTTONS];
#endif
/* How the previous run ended, kept in RTC memory through deep sleep and soft resets (a power loss clears it), so a
 * host can tell after a dropped link whether the stick reset or slept: `device.get_boot` (VoiceStick ADR-020). */
#define BOOT_TRACE_MAGIC 0x43415431u /* "CAT1" */
typedef struct {
    uint32_t magic;
    uint32_t boots;          /* since the record was last cleared */
    int32_t last_reset;      /* the last esp_reset_reason() that was not a wake from deep sleep */
    uint32_t slept_uptime_s; /* the last deep sleep: how long the stick had run before it */
    uint8_t slept_connected; /* ... whether a host link was up */
    uint8_t slept_low_battery;
} boot_trace_t;
static RTC_NOINIT_ATTR boot_trace_t s_boot_trace;
/* Whether find my stick is on, kept in RTC memory like the boot trace so that a sleeping stick keeps calling: the
 * flag is read before NVS is up, and a power loss or a power-on reset clears it (app_main). */
typedef struct {
    uint32_t magic;
    uint32_t on;
} find_state_t;
static RTC_NOINIT_ATTR find_state_t s_find;
static esp_timer_handle_t s_find_timer; /* the calls while awake; a deep sleep stops it, the wake timer takes over */
static int64_t s_find_last_call_us;     /* esp_timer time of the last call, this boot */
static esp_reset_reason_t s_reset_reason;
static uint32_t s_wake_causes;
/* Whether automatic light sleep is on: app_main turns it on, `debug.set` can turn it off until reboot. */
static bool s_light_sleep;

static esp_timer_handle_t s_inactivity_timer;
static esp_timer_handle_t s_handshake_timer;
static esp_timer_handle_t s_deep_sleep_timer;
static esp_timer_handle_t s_battery_refresh_timer;
static QueueHandle_t s_app_event_queue;
static TaskHandle_t s_app_event_task;

static void update_battery_status(void);
static void update_ble_link_speed(void);
static void render_display_state(void);
static void end_options(void);
static void render_option(void);
static void find_begin(void);
static void find_stop(const char *why);

static bool find_is_on(void)
{
    return s_find.magic == FIND_STATE_MAGIC && s_find.on == 1;
}

static uint64_t now_timestamp_ms(void)
{
    return (uint64_t)esp_timer_get_time() / 1000ULL;
}

static bool is_external_powered(void)
{
    return s_battery_charging || s_usb_powered;
}

static uint16_t alloc_stream_id(void)
{
    for (int attempt = 0; attempt < 65535; ++attempt) {
        uint16_t id = s_next_stream_id++;
        if (s_next_stream_id == 0) {
            s_next_stream_id = 1;
        }
        if (id == 0) {
            continue;
        }
        if ((s_input_stream.active && s_input_stream.stream_id == id) ||
            (s_audio_stream.active && s_audio_stream.stream_id == id) ||
            (s_imu_stream.active && s_imu_stream.stream_id == id) ||
            ((s_local_capture.capturing || s_local_capture.finishing) &&
             s_local_capture.stream_id == id) ||
            (s_store_read.active && s_store_read.stream_id == id)) {
            continue;
        }
        return id;
    }
    return 1;
}

static esp_err_t init_power_management(void)
{
    const esp_pm_config_t pm_config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = CONFIG_XTAL_FREQ,
        .light_sleep_enable = false,
    };
    esp_err_t err = esp_pm_configure(&pm_config);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "recording_cpu", &s_cpu_freq_lock);
    if (err != ESP_OK) {
        return err;
    }
#if CONFIG_IDF_TARGET_ESP32C3
    return esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "button_held", &s_button_no_light_sleep);
#else
    return ESP_OK;
#endif
}

static esp_err_t acquire_recording_pm_locks(void)
{
    if (s_recording_pm_locked) {
        return ESP_OK;
    }
    esp_err_t err = esp_pm_lock_acquire(s_cpu_freq_lock);
    if (err != ESP_OK) {
        return err;
    }
    s_recording_pm_locked = true;
    return ESP_OK;
}

static void release_recording_pm_locks(void)
{
    if (!s_recording_pm_locked) {
        return;
    }
    (void)esp_pm_lock_release(s_cpu_freq_lock);
    s_recording_pm_locked = false;
}

static esp_err_t acquire_ota_pm_locks(void)
{
    if (s_ota_pm_locked) {
        return ESP_OK;
    }
    esp_err_t err = esp_pm_lock_acquire(s_cpu_freq_lock);
    if (err != ESP_OK) {
        return err;
    }
    s_ota_pm_locked = true;
    return ESP_OK;
}

static void release_ota_pm_locks(void)
{
    if (!s_ota_pm_locked) {
        return;
    }
    (void)esp_pm_lock_release(s_cpu_freq_lock);
    s_ota_pm_locked = false;
}

static bool local_capture_busy(void)
{
    /* A lost done event must not keep the stick awake for good. */
    if (s_local_capture.finishing &&
        esp_timer_get_time() - s_local_capture.finishing_since_us > LOCAL_FINISH_TIMEOUT_US) {
        ESP_LOGW(TAG, "local capture id=%u: no done event, give up waiting", s_local_capture.stream_id);
        s_local_capture.finishing = false;
    }
    return s_local_capture.capturing || s_local_capture.finishing;
}

static void restart_inactivity_timer(void)
{
    if (!s_inactivity_timer) {
        return;
    }
    (void)esp_timer_stop(s_inactivity_timer);
    if (!s_audio_stream.capturing && !s_local_capture.capturing && !s_imu_stream.active && !s_ota_updating &&
        !s_store_read.active) {
        esp_err_t err = esp_timer_start_once(s_inactivity_timer, ACTIVE_WINDOW_TIMEOUT_US);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "start inactivity timer failed: %s", esp_err_to_name(err));
        }
    }
}

static void restart_deep_sleep_timer(void)
{
    if (!s_deep_sleep_timer) {
        return;
    }
    (void)esp_timer_stop(s_deep_sleep_timer);
    if (!s_imu_stream.active && !s_audio_stream.capturing && !s_local_capture.capturing &&
        !s_ota_updating && !s_store_read.active && !is_external_powered()) {
        uint64_t timeout_us = DEEP_SLEEP_TIMEOUT_US;
        if (!voice_ble_is_connected()) {
            const uint64_t wake_us = find_is_on() ? FIND_WAKE_AWAKE_US : SYNC_WAKE_ADVERTISE_US;
            const uint64_t alone_us = s_sync_wake ? wake_us : DISCONNECTED_SLEEP_TIMEOUT_US;
            if (alone_us < timeout_us) {
                timeout_us = alone_us;
            }
        }
        esp_err_t err = esp_timer_start_once(s_deep_sleep_timer, timeout_us);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "start deep sleep timer failed: %s", esp_err_to_name(err));
        }
    }
}

static void start_fast_downlink_window(void)
{
    if (s_app_controls_nop || !board_has_display() || !voice_ble_is_connected() || s_handshake_window_open ||
        s_ota_updating || voice_ble_ota_is_active()) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    s_nop_interval_ms = FAST_DOWNLINK_NOP_INTERVAL_MS;
    s_fast_downlink_until_us = now + FAST_DOWNLINK_WINDOW_US;
    s_fast_downlink_next_nop_us = now + FAST_DOWNLINK_NOP_INTERVAL_US;
}

static void stop_fast_downlink_window(void)
{
    s_fast_downlink_until_us = 0;
    s_fast_downlink_next_nop_us = 0;
}

static void update_ble_link_speed(void)
{
    if (!voice_ble_is_connected()) {
        return;
    }
    if (s_ota_updating || voice_ble_ota_is_active() || s_store_read.active) {
        (void)voice_ble_request_fast_interval();
    } else if (!s_handshake_window_open) {
        (void)voice_ble_request_slow_interval();
    }
}

static void note_activity(void)
{
    if (s_display_dimmed && !s_sync_wake) {
        esp_err_t err = ui_status_set_brightness(DISPLAY_ACTIVE_BRIGHTNESS);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "restore brightness failed: %s", esp_err_to_name(err));
        } else {
            s_display_dimmed = false;
            ui_status_set_idle_dimmed(false);
        }
    }
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
}

static bool local_trigger_armed(void);

/* What a main press does while the stick records for itself, as the screen's hint; NULL with the trigger off. */
static const char *local_record_hint(void)
{
    switch (s_settings.local_trigger) {
    case LOCAL_TRIGGER_HOLD:
        return "Hold main to record";
    case LOCAL_TRIGGER_TOGGLE:
        return "Press main to record";
    default:
        return NULL;
    }
}

/* The screen with no host linked, most of the stick's day: what a press does with no link (VoiceStick ADR-032).
 * With the local trigger on, a paired stick is ready and says how to record, and one nobody owns says how to
 * pair (a 3 s side hold; the options list has it too). With it off, a main press opens the pairing window. */
static void show_unlinked_screen(void)
{
    const char *record = local_record_hint();
    const bool paired = voice_ble_has_owner();
    ui_status_set_advertising(record && paired,
                              !record ? "Press main to pair" : !paired ? "Hold side to pair" : record);
}

static void render_display_state(void)
{
    if (s_ota_updating || s_pairing_open) {
        return;
    }
    if (s_local_capture.capturing) {
        end_options();
        ui_status_set_recording(s_local_capture.stream_id);
        return;
    }
    if (s_options_open) {
        render_option();
        return;
    }
    if (!voice_ble_is_connected()) {
        show_unlinked_screen();
        return;
    }
    if (s_audio_stream.capturing && s_audio_stream.local_display_feedback && s_display_scene != DISPLAY_DIRECT) {
        ui_status_set_recording(s_audio_stream.stream_id);
        return;
    }
    switch (s_display_scene) {
    case DISPLAY_SCENE_IDLE: {
        /* The host's own line, else what a main press does when the stick records for itself: the ready screen
         * with a Mac linked differs from the one with none by the dot alone (ADR-032). */
        const char *record = local_trigger_armed() ? local_record_hint() : NULL;
        ui_status_set_idle_hint(s_display_text[0] || !record ? s_display_text : record);
        ui_status_set_idle();
        break;
    }
    case DISPLAY_SCENE_RECORDING:
        ui_status_set_recording(0);
        break;
    case DISPLAY_DIRECT:
        ui_status_set_output(s_output_rgb, s_output_period_ms, s_output_low_battery_hint, s_output_title, s_display_text, s_output_icon);
        break;
    case DISPLAY_SCENE_BUSY:
        ui_status_set_partial_text(s_display_text);
        break;
    case DISPLAY_SCENE_ERROR:
        ui_status_set_error(s_display_text[0] ? s_display_text : "Error");
        break;
    }
}

static void emit_stream_closed(uint16_t stream_id, const char *reason)
{
    char data[96];
    snprintf(data, sizeof(data), "{\"stream_id\":%u,\"reason\":\"%s\"}", stream_id, reason);
    (void)voice_ble_send_event("stream.closed", now_timestamp_ms(), data);
}

/* How long the purr outlasts a message that was sent in full, so it carries on across the next one (ADR-023). */
#define STORE_READ_PURR_GRACE_MS 1500

/* The sound for the end of a store.read: the chirp for a message sent in full, and the purr stops. A read
 * that gives way to another one ("replaced") leaves the purr going; a cut one stops it, and a transfer the
 * link or the flash cut says so. */
static void store_read_sound(const char *reason)
{
    if (reason == NULL) {
        (void)sound_play(SOUND_SYNC_COMPLETE);
        sound_loop_stop(STORE_READ_PURR_GRACE_MS);
    } else if (strcmp(reason, "replaced") != 0) {
        sound_loop_stop(0);
        if (strcmp(reason, "link_lost") == 0 || strcmp(reason, "read_error") == 0 ||
            strcmp(reason, "reset") == 0) {
            (void)sound_play(SOUND_SYNC_FAILED);
        }
    }
}

/* Ends a store.read, sent in full or not; `reason` set: a stream.closed event says why. */
static void end_store_read(bool emit_closed, const char *reason)
{
    if (!s_store_read.active) {
        return;
    }
    store_read_sound(reason);
    const uint16_t sid = s_store_read.stream_id;
    const long long ms = (long long)((esp_timer_get_time() - s_store_read.started_us) / 1000);
    if (reason) {
        ESP_LOGW(TAG, "store.read %08" PRIu32 " stream=%u stopped at %" PRIu32 " of %" PRIu32 " bytes: %s",
                 s_store_read.id, sid, s_store_read.offset, s_store_read.size, reason);
    } else {
        ESP_LOGI(TAG, "store.read %08" PRIu32 " stream=%u sent: %" PRIu32 " bytes in %" PRIu32 " frames, %lldms",
                 s_store_read.id, sid, s_store_read.size, s_store_read.frames, ms);
    }
    close(s_store_read.fd);
    s_store_read.fd = -1;
    s_store_read.active = false;
    s_store_read.pending = false;
    voice_ble_journal_note('E', (uint16_t)s_store_read.frames, reason ? 1 : 0, 0);
    if (emit_closed && reason) {
        emit_stream_closed(sid, reason);
    }
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
}

/* Sends the next slices of the message being read. Returns how long the app
 * task may block before it is called again. */
static TickType_t pump_store_read(void)
{
    if (!s_store_read.active) {
        return portMAX_DELAY;
    }
    for (int sent = 0; sent < STORE_READ_FRAMES_PER_PASS; ++sent) {
        if (!s_store_read.pending) {
            size_t want = voice_ble_store_payload_max();
            if (want > sizeof(s_store_read.buf)) {
                want = sizeof(s_store_read.buf);
            }
            const uint32_t left = s_store_read.size - s_store_read.offset;
            if (want > left) {
                want = left;
            }
            if (want == 0 && left > 0) {
                end_store_read(voice_ble_control_ready(), "link_lost"); /* disconnected, or no room for a byte */
                return portMAX_DELAY;
            }
            ssize_t got = 0;
            if (want > 0) {
                do {
                    got = read(s_store_read.fd, s_store_read.buf, want);
                } while (got < 0 && errno == EINTR);
            }
            if (got < 0 || (size_t)got != want) {
                ESP_LOGE(TAG, "store.read %08" PRIu32 ": read at %" PRIu32 " failed (errno %d)", s_store_read.id,
                         s_store_read.offset, errno);
                end_store_read(true, "read_error");
                return portMAX_DELAY;
            }
            s_store_read.pending = true;
            s_store_read.pending_len = (uint16_t)want;
        }
        const bool last = s_store_read.offset + s_store_read.pending_len == s_store_read.size;
        const uint8_t flags = (s_store_read.started ? 0 : VOICE_BLE_FLAG_START) | (last ? VOICE_BLE_FLAG_END : 0);
        const esp_err_t err = voice_ble_send_store_data(s_store_read.stream_id, flags, s_store_read.id,
                                                        s_store_read.offset, s_store_read.buf,
                                                        s_store_read.pending_len);
        if (err == ESP_ERR_NO_MEM) {
            return pdMS_TO_TICKS(STORE_READ_RETRY_MS) ? pdMS_TO_TICKS(STORE_READ_RETRY_MS) : 1;
        }
        if (err != ESP_OK) {
            /* Unsubscribed, disconnected or pairing: nobody is listening. */
            end_store_read(voice_ble_control_ready(), "link_lost");
            return portMAX_DELAY;
        }
        s_store_read.started = true;
        s_store_read.pending = false;
        s_store_read.offset += s_store_read.pending_len;
        s_store_read.frames++;
        if (last) {
            end_store_read(false, NULL);
            return portMAX_DELAY;
        }
    }
    return 1; /* more to send: let the queue and the other tasks in first */
}

static bool start_audio_capture(void)
{
    if (!s_audio_stream.active || s_audio_stream.capturing || local_capture_busy() ||
        s_ota_updating || voice_ble_ota_is_active() || !voice_ble_is_connected()) {
        return false;
    }
    end_store_read(true, "recording"); /* a recording never waits for a sync */
    sound_loop_stop(0); /* nor does it hear the purr's grace period after a message sent in full */
    esp_err_t err = acquire_recording_pm_locks();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "acquire recording pm lock failed: %s", esp_err_to_name(err));
        return false;
    }
    err = audio_pipeline_start(s_audio_stream.stream_id, s_audio_stream.seq);
    if (err != ESP_OK) {
        release_recording_pm_locks();
        ESP_LOGE(TAG, "audio pipeline start failed: %s", esp_err_to_name(err));
        return false;
    }
    s_audio_stream.capturing = true;
    if (!s_app_controls_nop) stop_fast_downlink_window();
    note_activity();
    if (s_audio_stream.local_display_feedback) {
        ui_status_set_recording(s_audio_stream.stream_id);
    }
    return true;
}

static void stop_audio_capture(bool wait_for_exit)
{
    if (!s_audio_stream.capturing) {
        return;
    }
    s_audio_stream.capturing = false;
    (void)audio_pipeline_stop(wait_for_exit);
    s_audio_stream.seq = audio_pipeline_next_seq();
    release_recording_pm_locks();
    start_fast_downlink_window();
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
    if (s_audio_stream.local_display_feedback) {
        render_display_state();
    }
}

/* Runs on the pipeline's audio_tx task: every Opus frame goes to the open
 * message, the END packet commits it. When the store fills or a write fails,
 * the message keeps what it has and the app task stops the capture. */
static esp_err_t local_capture_sink(const audio_pipeline_packet_t *packet, void *ctx)
{
    (void)ctx;
    if (packet->len == 0) {
        if (packet->flags == VOICE_BLE_FLAG_END) {
            s_local_store.finish = store_finish(&s_local_store.message);
            s_local_store.finished = true;
        }
        return ESP_OK;
    }
    if (s_local_store.cut == STORE_OK) {
        const store_result_t r = store_append(packet->seq, packet->data, packet->len);
        if (r == STORE_OK) {
            return ESP_OK;
        }
        s_local_store.cut = r;
    }
    if (!s_local_store.cut_queued && s_app_event_queue) {
        /* Retried on the next frame when the queue is full. */
        const app_event_t event = {.type = APP_EVENT_LOCAL_CAPTURE_CUT};
        s_local_store.cut_queued = xQueueSend(s_app_event_queue, &event, 0) == pdTRUE;
    }
    return ESP_FAIL;
}

static const char *store_problem_text(store_result_t r)
{
    /* One short word: the error scene shows it in a big font (ui_status.c); a long text stays small. */
    return r == STORE_FULL ? "FULL" : "Storage error";
}

/* A full store has its own sound (the cat's refusal); any other store problem is a failed recording. */
static sound_id_t store_problem_sound(store_result_t r)
{
    return r == STORE_FULL ? SOUND_REFUSAL : SOUND_DICTATION_FAILED;
}

/* Runs on the pipeline's audio_tx task once the last packet left the sink. */
static void local_capture_done(const audio_pipeline_stats_t *stats, void *ctx)
{
    (void)ctx;
    if (s_app_event_queue) {
        app_event_t event = {.type = APP_EVENT_LOCAL_CAPTURE_DONE, .stats = *stats};
        if (xQueueSend(s_app_event_queue, &event, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGW(TAG, "local capture done event lost");
        }
    }
}

/* The local trigger answers primary only while no host stream is armed: an
 * audio_in stream records the press for the host, an input stream makes it
 * a host gesture (confirm, pause). */
static bool local_trigger_armed(void)
{
    return s_settings.local_trigger != LOCAL_TRIGGER_OFF && !s_audio_stream.active &&
           !s_input_stream.active && !s_ota_updating && !voice_ble_ota_is_active();
}

static void start_local_capture(void)
{
    if (local_capture_busy() || s_audio_stream.capturing) {
        return;
    }
    end_store_read(true, "recording"); /* a recording never waits for a sync */
    sound_loop_stop(0); /* nor does it hear the purr's grace period after a message sent in full */
    const uint16_t id = alloc_stream_id();
    /* No room for a message, no recording: a stored message is never overwritten. */
    memset(&s_local_store, 0, sizeof(s_local_store));
    const store_result_t opened = store_begin(id, &s_local_store.id);
    if (opened != STORE_OK) {
        ESP_LOGW(TAG, "local capture refused: store %s", store_result_name(opened));
        (void)sound_play(store_problem_sound(opened));
        ui_status_set_error(store_problem_text(opened));
        note_activity();
        return;
    }
    if (s_settings.local_trigger == LOCAL_TRIGGER_HOLD) {
        store_set_gesture(STORE_GESTURE_HOLD); /* the client reads it from the trailer (ADR-008) */
    }
    esp_err_t err = acquire_recording_pm_locks();
    if (err == ESP_OK) {
        err = audio_pipeline_start_local(id, local_capture_sink, local_capture_done, NULL);
        if (err != ESP_OK) {
            release_recording_pm_locks();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "local capture start failed: %s", esp_err_to_name(err));
        store_discard();
        (void)sound_play(SOUND_DICTATION_FAILED);
        return;
    }
    s_local_capture.capturing = true;
    s_local_capture.stream_id = id;
    s_local_capture.trigger = s_settings.local_trigger;
    ESP_LOGI(TAG, "local capture start id=%u message=%08" PRIu32 " trigger=%s", id, s_local_store.id,
             settings_trigger_name(s_local_capture.trigger));
    /* The tone plays while the microphone already runs, so it opens the recording. */
    (void)sound_play(SOUND_DICTATION_STARTED);
    note_activity();
    render_display_state();
}

static void stop_local_capture(bool wait_for_exit)
{
    if (!s_local_capture.capturing) {
        return;
    }
    s_local_capture.capturing = false;
    s_local_capture.finishing = true;
    s_local_capture.finishing_since_us = esp_timer_get_time();
    (void)audio_pipeline_stop(wait_for_exit);
    if (wait_for_exit) {
        /* Forced stop (OTA, low battery): the done event only logs, no tone. */
        s_local_capture.finishing = false;
    }
    release_recording_pm_locks();
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    render_display_state();
}

/* The advert says whether a stored message waits (VoiceStick ADR-031), so the host can connect the moment the
 * queue goes from 0 to 1 instead of at its next cooldown or the hourly wake. Call it after every change of the
 * store's message count. */
static void refresh_queued_flag(void)
{
    store_status_t st;
    if (store_status(&st) == STORE_OK) {
        voice_ble_set_queued(st.messages > 0);
    }
}

static void handle_local_capture_done(const audio_pipeline_stats_t *stats)
{
    refresh_queued_flag(); /* the sink committed the message before this event */
    ESP_LOGI(TAG, "local capture done id=%u: packets=%" PRIu32 " bytes=%" PRIu32
             " duration=%" PRIu32 "ms peak=%" PRIu32 " dropped=%" PRIu32
             " errors read=%" PRIu32 " encode=%" PRIu32 " sink=%" PRIu32,
             s_local_capture.stream_id, stats->packets, stats->bytes, stats->duration_ms,
             stats->peak, stats->dropped, stats->read_errors, stats->encode_errors,
             stats->sink_errors);
    const store_message_t *msg = &s_local_store.message;
    ESP_LOGI(TAG, "local capture message=%08" PRIu32 " %s: frames=%" PRIu32 " bytes=%" PRIu64
             " flags=0x%x cut=%s audio=%" PRIu32 "ms",
             s_local_store.id, s_local_store.finished ? store_result_name(s_local_store.finish) : "not_finished",
             msg->frames, msg->bytes, msg->flags, store_result_name(s_local_store.cut), stats->packets * 60);
    if (!local_capture_busy()) {
        return; /* forced stop, or the leftover of a start that failed */
    }
    /* A message cut by a full store is kept, but the recording did not end
     * where the user ended it: that is signalled like a failure. */
    const bool store_failed = s_local_store.cut != STORE_OK || !s_local_store.finished ||
                              (s_local_store.finish != STORE_OK && s_local_store.finish != STORE_EMPTY);
    const bool failed = stats->read_errors || stats->dropped || store_failed;
    s_local_capture.capturing = false; /* the pipeline may end on its own */
    s_local_capture.finishing = false;
    release_recording_pm_locks();
    sound_id_t outcome = SOUND_DICTATION_FINISHED;
    if (store_failed) {
        outcome = store_problem_sound(s_local_store.cut != STORE_OK ? s_local_store.cut : s_local_store.finish);
    } else if (failed) {
        outcome = SOUND_DICTATION_FAILED;
    }
    (void)sound_play(outcome);
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    render_display_state();
    if (store_failed) {
        ui_status_set_error(store_problem_text(s_local_store.cut != STORE_OK ? s_local_store.cut
                                                                              : s_local_store.finish));
    }
}

/* The options list (VoiceStick ADR-030): Sync now, Status, Volume, Pairing. A side click on a lit screen opens
 * it and steps on; a main click picks the shown one; it closes by itself after OPTIONS_TIMEOUT_US. */
#define OPTIONS_TIMEOUT_US (10 * 1000 * 1000)

/* Volume as a word: the levels the main click steps through, in tone volume percent (SOUND_VOLUME_MAX is 75). */
static const int s_volume_levels[] = {0, 25, 50, 75};
static const char *const s_volume_names[] = {"OFF", "LOW", "MED", "HIGH"};
#define VOLUME_LEVELS (sizeof(s_volume_levels) / sizeof(s_volume_levels[0]))

static const char *const s_option_names[OPTION_COUNT] = {"Sync now", "Status", "Volume", "Pairing"};

/* The level nearest to the saved volume, which an app may have set to any value. */
static size_t volume_level_index(int volume)
{
    size_t best = 0;
    for (size_t i = 1; i < VOLUME_LEVELS; i++) {
        if (abs(s_volume_levels[i] - volume) < abs(s_volume_levels[best] - volume)) {
            best = i;
        }
    }
    return best;
}

static void restart_options_timer(void)
{
    if (s_options_timer) {
        (void)esp_timer_stop(s_options_timer);
        (void)esp_timer_start_once(s_options_timer, OPTIONS_TIMEOUT_US);
    }
}

/* The list is over: no redraw, the caller draws what comes next. */
static void end_options(void)
{
    s_options_open = false;
    if (s_options_timer) {
        (void)esp_timer_stop(s_options_timer);
    }
}

static void render_option(void)
{
    char big[8];
    char detail[40];
    const char *hint = "Main: choose";
    const bool linked = voice_ble_has_active_link();
    switch (s_option) {
    case OPTION_SYNC:
        snprintf(big, sizeof(big), "SYNC");
        snprintf(detail, sizeof(detail), "%s", linked ? "Mac is linked" : "find your Mac");
        break;
    case OPTION_STATUS: {
        store_status_t status;
        const bool known = store_status(&status) == STORE_OK;
        if (s_battery_valid) {
            snprintf(big, sizeof(big), "%d%%", s_battery_percent);
        } else {
            snprintf(big, sizeof(big), "--%%");
        }
        if (!known) {
            snprintf(detail, sizeof(detail), "messages unknown");
        } else if (status.messages == 0) {
            snprintf(detail, sizeof(detail), "no messages");
        } else {
            snprintf(detail, sizeof(detail), "%" PRIu32 " waiting", status.messages);
        }
        hint = "Main: back";
        break;
    }
    case OPTION_VOLUME:
        snprintf(big, sizeof(big), "%s", s_volume_names[volume_level_index(s_settings.volume)]);
        snprintf(detail, sizeof(detail), "off / low / med / high");
        hint = "Main: change";
        break;
    case OPTION_PAIRING:
    default:
        snprintf(big, sizeof(big), "PAIR");
        snprintf(detail, sizeof(detail), "%s", linked ? "unlink the Mac first" : "open for a new Mac");
        hint = "Main: open";
        break;
    }
    const ui_status_option_t option = {
        .index = (int)s_option,
        .count = OPTION_COUNT,
        .names = s_option_names,
        .big = big,
        .detail = detail,
        .hint = hint,
    };
    ui_status_set_option(&option);
}

/* A side click on a lit screen: open the list at its first option, or step to the next (after Pairing, Sync
 * now again). Only with the local trigger on: off hands both buttons to the host. */
static void step_option(void)
{
    if (s_settings.local_trigger == LOCAL_TRIGGER_OFF) {
        return;
    }
    s_option = s_options_open ? (option_t)((s_option + 1) % OPTION_COUNT) : OPTION_SYNC;
    s_options_open = true;
    ESP_LOGI(TAG, "options: %s", s_option_names[s_option]);
    restart_options_timer();
    render_option();
}

/* A main click while the list is open: do the shown option. */
static void select_option(void)
{
    ESP_LOGI(TAG, "options: picked %s", s_option_names[s_option]);
    switch (s_option) {
    case OPTION_SYNC:
        /* The stick advertises whenever it is awake and has no host, and the press restarted the sleep timers:
         * the Mac, which syncs each time it sees the stick advertise, has the next minute to do it. */
        end_options();
        (void)sound_play(SOUND_SETTING);
        render_display_state();
        break;
    case OPTION_STATUS:
        end_options();
        render_display_state();
        break;
    case OPTION_VOLUME: {
        const size_t next = (volume_level_index(s_settings.volume) + 1) % VOLUME_LEVELS;
        settings_t updated = s_settings;
        updated.volume = s_volume_levels[next];
        if (settings_save(&updated) != ESP_OK) {
            ESP_LOGE(TAG, "options: volume not saved");
            (void)sound_play(SOUND_REFUSAL);
            break;
        }
        s_settings = updated;
        (void)sound_set_volume(s_settings.volume);
        (void)sound_play(SOUND_SETTING); /* at the new level, so it also shows it */
        restart_options_timer();
        render_option();
        break;
    }
    case OPTION_PAIRING:
    default:
        if (voice_ble_has_active_link()) {
            (void)sound_play(SOUND_REFUSAL); /* a window opens only with no host linked */
            break;
        }
        end_options();
        voice_ble_open_pairing();
        break;
    }
}

/* A press of primary released before CONFIG_VOICE_STICK_HOLD_MS: a click, which records nothing (ADR-028).
 * It wakes the device: note_activity() lit a dimmed screen on the press, and the cat's waking up says
 * so, as it does for the click that wakes the stick from deep sleep. With the options list open it picks
 * the shown option; with no list there is nothing to pick. */
static void handle_primary_click(void)
{
    if (s_primary_woke_screen) {
        ESP_LOGI(TAG, "primary click: woke the screen");
        (void)sound_play(SOUND_WAKE);
    } else if (s_options_open) {
        select_option();
    } else {
        ESP_LOGI(TAG, "primary click: nothing to select");
    }
}

/* A click on the side button (VoiceStick ADR-030). Its press lit a resting screen (note_activity), and the
 * cat's waking up says so, as for primary's click. On a lit screen it steps through the options list. */
static void handle_secondary_click(void)
{
    if (local_capture_busy() || s_audio_stream.capturing || s_ota_updating || s_pairing_open) {
        return; /* a recording or an update is under way: the side button has nothing to say */
    }
    if (s_secondary_woke_screen) {
        ESP_LOGI(TAG, "secondary click: woke the screen");
        (void)sound_play(SOUND_WAKE);
        return;
    }
    step_option();
}

/* Returns true when the primary event belongs to the local trigger. */
static bool handle_local_primary(bool down)
{
    if (s_local_capture.capturing) {
        const bool stop = s_local_capture.trigger == LOCAL_TRIGGER_HOLD ? !down : down;
        if (stop) {
            stop_local_capture(false);
        }
        return true;
    }
    if (s_local_capture.finishing) {
        return true; /* the release of the stopping press, or a press during the drain */
    }
    if (s_settings.local_trigger == LOCAL_TRIGGER_HOLD && local_trigger_armed()) {
        /* A press is a click or a recording: only CONFIG_VOICE_STICK_HOLD_MS tells (ADR-028).
         * The button driver's long-press event starts the recording, a release before it is a click. */
        if (down) {
            s_primary_pending = true;
            return true;
        }
        if (s_primary_pending) {
            s_primary_pending = false;
            handle_primary_click();
            return true;
        }
        return false;
    }
    s_primary_pending = false;
    if (!down || !local_trigger_armed()) {
        return false;
    }
    if (s_options_open) {
        select_option(); /* toggle mode: a press cannot tell a pick from a recording, the open list wins */
        return true;
    }
    start_local_capture();
    return true;
}

/* primary was held CONFIG_VOICE_STICK_HOLD_MS with local_trigger hold: record until it is released. */
static void handle_primary_long(void)
{
    if (!s_primary_pending) {
        return; /* released already, or not the hold trigger */
    }
    s_primary_pending = false;
    if (s_settings.local_trigger != LOCAL_TRIGGER_HOLD || !local_trigger_armed() || (s_buttons_mask & 1u) == 0) {
        return;
    }
    start_local_capture();
}

/* The click that wakes the stick from deep sleep is over before the button
 * driver starts, about 1.3 s after reset, so the driver reports no press
 * (ADR-011). In toggle mode it starts the recording once the app is up; the
 * start tone says when to speak. A press still held when the driver started
 * is reported by the driver, so it is never replayed here. */
static void handle_wake_press(uint32_t button)
{
    if (button == 1) {
        /* The side button never records (ADR-030): its waking click only says the stick heard it. */
        if (s_secondary_down_seen || gpio_get_level(s_buttons[1].gpio) == 0) {
            ESP_LOGI(TAG, "side wake press: the button driver reports it");
            return;
        }
        ESP_LOGI(TAG, "side wake press: the cat wakes up");
        (void)sound_play(SOUND_WAKE);
        return;
    }
    if (s_primary_down_seen || gpio_get_level(s_buttons[0].gpio) == 0) {
        ESP_LOGI(TAG, "wake press: the button driver reports it");
        return;
    }
    if (s_settings.local_trigger != LOCAL_TRIGGER_TOGGLE || !local_trigger_armed()) {
        ESP_LOGI(TAG, "wake press not replayed: local_trigger=%s",
                 settings_trigger_name(s_settings.local_trigger));
        /* Nothing starts a recording, so the cat's waking up says the stick heard the press. */
        (void)sound_play(SOUND_WAKE);
        return;
    }
    ESP_LOGI(TAG, "wake press: start the recording the waking click asked for");
    (void)handle_local_primary(true);
}

static void close_imu_stream(bool emit_closed, const char *reason)
{
    if (!s_imu_stream.active) {
        return;
    }
    const uint16_t closed_id = s_imu_stream.stream_id;
    s_imu_stream.active = false;
    s_imu_stream.lease_until_us = 0;
    if (s_imu) {
        (void)s_imu->set_enabled(false, false, 0);
    }
    if (emit_closed && reason) {
        emit_stream_closed(closed_id, reason);
    }
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
}

static void close_all_streams(bool emit_closed, const char *reason)
{
    if (s_audio_stream.active) {
        const uint16_t id = s_audio_stream.stream_id;
        stop_audio_capture(true);
        s_audio_stream.active = false;
        if (emit_closed && reason) {
            emit_stream_closed(id, reason);
        }
    }
    if (s_imu_stream.active) {
        close_imu_stream(emit_closed, reason);
    }
    if (s_input_stream.active) {
        const uint16_t id = s_input_stream.stream_id;
        s_input_stream.active = false;
        if (emit_closed && reason) {
            emit_stream_closed(id, reason);
        }
    }
    end_store_read(emit_closed, reason ? reason : "reset");
}

static void reset_runtime_state(bool emit_closed, const char *reason)
{
    close_all_streams(emit_closed, reason);
    s_app_controls_nop = false;
    stop_fast_downlink_window();
    s_next_stream_id = 1;
    s_display_scene = DISPLAY_SCENE_IDLE;
    s_display_text[0] = '\0';
    render_display_state();
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
}

static void send_rpc_json(cJSON *root)
{
    char *printed = cJSON_PrintUnformatted(root);
    if (printed) {
        (void)voice_ble_send_control_json(printed);
        cJSON_free(printed);
    }
}

static void send_rpc_result(bool has_id, double id_num, cJSON *result)
{
    if (!has_id) {
        cJSON_Delete(result);
        return;
    }
    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(result);
        return;
    }
    cJSON_AddNumberToObject(resp, "id", id_num);
    cJSON_AddItemToObject(resp, "result", result ? result : cJSON_CreateObject());
    send_rpc_json(resp);
    cJSON_Delete(resp);
}

static void send_rpc_error(bool has_id, double id_num, const char *code, const char *message)
{
    if (!has_id) {
        return;
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON *err = cJSON_CreateObject();
    if (!resp || !err) {
        cJSON_Delete(resp);
        cJSON_Delete(err);
        return;
    }
    cJSON_AddNumberToObject(resp, "id", id_num);
    cJSON_AddStringToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", message);
    cJSON_AddItemToObject(resp, "error", err);
    send_rpc_json(resp);
    cJSON_Delete(resp);
}

static bool json_exact_uint(const cJSON *item, uint64_t *out)
{
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    const double v = item->valuedouble;
    if (!(v >= 0.0 && v <= 9007199254740991.0) || floor(v) != v) {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static int find_button_index(const char *name)
{
    if (!name) {
        return -1;
    }
    for (size_t i = 0; i < s_button_count; ++i) {
        if (strcmp(s_buttons[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void handle_rpc_device_get_boot(bool has_id, double id_num)
{
    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "reset_reason", s_reset_reason);
    cJSON_AddNumberToObject(res, "wakeup_causes", s_wake_causes);
    cJSON_AddNumberToObject(res, "wakeup_ext1", (double)s_wake_ext1_status);
    cJSON_AddNumberToObject(res, "uptime_ms", (double)(esp_timer_get_time() / 1000));
    cJSON_AddNumberToObject(res, "boots", s_boot_trace.boots);
    cJSON_AddNumberToObject(res, "last_reset", s_boot_trace.last_reset);
    cJSON_AddBoolToObject(res, "find", find_is_on());
    cJSON *sleep = cJSON_AddObjectToObject(res, "last_sleep");
    cJSON_AddBoolToObject(sleep, "connected", s_boot_trace.slept_connected);
    cJSON_AddBoolToObject(sleep, "low_battery", s_boot_trace.slept_low_battery);
    cJSON_AddNumberToObject(sleep, "uptime_s", s_boot_trace.slept_uptime_s);
    send_rpc_result(has_id, id_num, res);
}

/* Test knobs, RAM only until reboot (VoiceStick ADR-020): `latency` (0-30) is the slave latency of the normal link
 * from its next normal-interval request on, `light_sleep` turns automatic light sleep on or off, `modem_sleep` the
 * controller's sleep between radio events, `normal_link` (0-2) what the stick asks for 3 s after a link comes up:
 * 0 the build's Kconfig range, 1 nothing, 2 30-45 ms; `fast_link` (0-4) the range asked for while a store.read runs
 * (voice_ble.h, VoiceStick ADR-031). No params reads them. */
static void handle_rpc_debug_set(bool has_id, double id_num, const cJSON *params)
{
    const cJSON *latency_item = params ? cJSON_GetObjectItemCaseSensitive(params, "latency") : NULL;
    const cJSON *sleep_item = params ? cJSON_GetObjectItemCaseSensitive(params, "light_sleep") : NULL;
    const cJSON *modem_item = params ? cJSON_GetObjectItemCaseSensitive(params, "modem_sleep") : NULL;
    const cJSON *link_item = params ? cJSON_GetObjectItemCaseSensitive(params, "normal_link") : NULL;
    const cJSON *fast_item = params ? cJSON_GetObjectItemCaseSensitive(params, "fast_link") : NULL;
    uint64_t latency = 0;
    uint64_t normal_link = 0;
    uint64_t fast_link = 0;
    if ((latency_item && (!json_exact_uint(latency_item, &latency) || latency > 30)) ||
        (link_item && (!json_exact_uint(link_item, &normal_link) || normal_link > VOICE_BLE_NORMAL_LINK_WIDE)) ||
        (fast_item && (!json_exact_uint(fast_item, &fast_link) || fast_link > VOICE_BLE_FAST_LINK_MAX)) ||
        (sleep_item && !cJSON_IsBool(sleep_item)) || (modem_item && !cJSON_IsBool(modem_item))) {
        send_rpc_error(has_id, id_num, "invalid_params",
                       "latency is an integer 0-30, normal_link 0-2, fast_link 0-4, light_sleep and modem_sleep "
                       "are booleans");
        return;
    }
    if (link_item) {
        voice_ble_set_normal_link((unsigned)normal_link);
    }
    if (fast_item) {
        voice_ble_set_fast_link((unsigned)fast_link);
    }
    if (modem_item) {
        const esp_err_t err = voice_ble_set_modem_sleep(cJSON_IsTrue(modem_item));
        if (err != ESP_OK) {
            send_rpc_error(has_id, id_num, "internal", esp_err_to_name(err));
            return;
        }
    }
    if (sleep_item) {
        const esp_pm_config_t pm_config = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = CONFIG_XTAL_FREQ,
            .light_sleep_enable = cJSON_IsTrue(sleep_item),
        };
        const esp_err_t err = esp_pm_configure(&pm_config);
        if (err != ESP_OK) {
            send_rpc_error(has_id, id_num, "internal", esp_err_to_name(err));
            return;
        }
        s_light_sleep = cJSON_IsTrue(sleep_item);
    }
    if (latency_item) {
        voice_ble_set_slave_latency((unsigned)latency);
    }
    if (sleep_item || latency_item || modem_item || link_item || fast_item) {
        ESP_LOGI(TAG, "debug.set latency=%u light_sleep=%d modem_sleep=%d normal_link=%u fast_link=%u",
                 voice_ble_slave_latency(), s_light_sleep, voice_ble_modem_sleep(), voice_ble_normal_link(),
                 voice_ble_fast_link());
    }
    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "latency", voice_ble_slave_latency());
    cJSON_AddNumberToObject(res, "latency_default", CONFIG_VOICE_STICK_BLE_SLAVE_LATENCY);
    cJSON_AddBoolToObject(res, "light_sleep", s_light_sleep);
    cJSON_AddBoolToObject(res, "modem_sleep", voice_ble_modem_sleep());
    cJSON_AddNumberToObject(res, "normal_link", voice_ble_normal_link());
    cJSON_AddNumberToObject(res, "fast_link", voice_ble_fast_link());
    voice_ble_link_info_t link;
    voice_ble_link_info(&link);
    cJSON *link_json = cJSON_AddObjectToObject(res, "link");
    cJSON_AddNumberToObject(link_json, "itvl", link.itvl);  /* 1.25 ms units */
    cJSON_AddNumberToObject(link_json, "latency", link.latency);
    cJSON_AddNumberToObject(link_json, "timeout", link.timeout);  /* 10 ms units */
    cJSON_AddNumberToObject(link_json, "mtu", link.mtu);
    cJSON_AddNumberToObject(link_json, "tx_phy", link.tx_phy);
    cJSON_AddNumberToObject(link_json, "rx_phy", link.rx_phy);
    cJSON_AddNumberToObject(link_json, "up_ms", link.up_ms);
    char journal[400];
    voice_ble_journal_format(journal, sizeof(journal));
    cJSON_AddStringToObject(res, "journal", journal);
    send_rpc_result(has_id, id_num, res);
}

static void handle_rpc_device_get_info(bool has_id, double id_num)
{
    const esp_app_desc_t *app_desc = esp_app_get_description();
    const char *version = app_desc ? app_desc->version : "unknown";
    const char *uuid = voice_ble_device_uuid();

    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "protocol_version", VOICE_BLE_PROTOCOL_VERSION);
    cJSON_AddStringToObject(res, "hardware", board_hardware_name());
    cJSON_AddStringToObject(res, "firmware_version", version);
    if (uuid && uuid[0] != '\0') {
        cJSON_AddStringToObject(res, "device_uuid", uuid);
    }
    cJSON_AddNumberToObject(res, "max_message_bytes", VOICE_BLE_MAX_CONTROL_MESSAGE_BYTES);

    cJSON *window = cJSON_AddObjectToObject(res, "nop_window");
    cJSON_AddNumberToObject(window, "min_interval_ms", 100);
    cJSON_AddNumberToObject(window, "max_interval_ms", 1000);
    cJSON_AddNumberToObject(window, "max_lease_ms", 10000);
    cJSON *buttons = cJSON_AddArrayToObject(res, "buttons");
    for (size_t i = 0; i < s_button_count; ++i) {
        cJSON_AddItemToArray(buttons, cJSON_CreateString(s_buttons[i].name));
    }

    cJSON *streams = cJSON_AddObjectToObject(res, "streams");
    cJSON_AddObjectToObject(streams, "input");

    cJSON *audio_in = cJSON_AddObjectToObject(streams, "audio_in");
    cJSON *codecs = cJSON_AddArrayToObject(audio_in, "codecs");
    cJSON_AddItemToArray(codecs, cJSON_CreateString("opus"));
    cJSON *rates = cJSON_AddArrayToObject(audio_in, "sample_rates");
    cJSON_AddItemToArray(rates, cJSON_CreateNumber(16000));
    cJSON *channels = cJSON_AddArrayToObject(audio_in, "channels");
    cJSON_AddItemToArray(channels, cJSON_CreateNumber(1));
    cJSON *frames = cJSON_AddArrayToObject(audio_in, "frame_ms");
    cJSON_AddItemToArray(frames, cJSON_CreateNumber(60));
    cJSON *triggers = cJSON_AddArrayToObject(audio_in, "triggers");
    cJSON_AddItemToArray(triggers, cJSON_CreateString("button_hold"));
    cJSON_AddItemToArray(triggers, cJSON_CreateString("button_toggle"));
    cJSON_AddItemToArray(triggers, cJSON_CreateString("immediate"));

    if (s_imu) {
        cJSON *imu = cJSON_AddObjectToObject(streams, "imu");
        cJSON *imu_ch = cJSON_AddArrayToObject(imu, "channels");
        cJSON_AddItemToArray(imu_ch, cJSON_CreateString("accel"));
        if (s_imu->has_gyro) {
            cJSON_AddItemToArray(imu_ch, cJSON_CreateString("gyro"));
        }
        cJSON *imu_rates = cJSON_AddArrayToObject(imu, "rates_hz");
        cJSON_AddItemToArray(imu_rates, cJSON_CreateNumber(50));
        if (s_imu->max_rate_hz >= 100) {
            cJSON_AddItemToArray(imu_rates, cJSON_CreateNumber(100));
        }
        cJSON_AddNumberToObject(imu, "accel_lsb_per_g", s_imu->accel_lsb_per_g);
        if (s_imu->has_gyro) {
            cJSON_AddNumberToObject(imu, "gyro_lsb_per_dps", s_imu->gyro_lsb_per_dps);
        }
        cJSON_AddNumberToObject(imu, "max_lease_ms", IMU_MAX_LEASE_MS);
    }

    if (board_has_display()) {
        cJSON *display = cJSON_AddObjectToObject(res, "display");
        cJSON_AddStringToObject(display, "output", ui_status_output_kind());
        if (!strcmp(ui_status_output_kind(), "rgb")) {
            cJSON *effects = cJSON_AddArrayToObject(display, "effects");
            cJSON_AddItemToArray(effects, cJSON_CreateString("breathe"));
        }
        cJSON *scenes = cJSON_AddArrayToObject(display, "scenes");
        cJSON_AddItemToArray(scenes, cJSON_CreateString("idle"));
        cJSON_AddItemToArray(scenes, cJSON_CreateString("recording"));
        cJSON_AddItemToArray(scenes, cJSON_CreateString("busy"));
        cJSON_AddItemToArray(scenes, cJSON_CreateString("error"));
    } else {
        cJSON_AddNullToObject(res, "display");
    }

    if (s_battery_valid) {
        cJSON *bat = cJSON_AddObjectToObject(res, "battery");
        cJSON_AddNumberToObject(bat, "percent", s_battery_percent);
        cJSON_AddBoolToObject(bat, "charging", s_battery_charging);
        cJSON_AddBoolToObject(bat, "usb_powered", s_usb_powered);
        s_battery_reported = true;
        s_last_reported_percent = s_battery_percent;
        s_last_reported_charging = s_battery_charging;
        s_last_reported_usb = s_usb_powered;
    } else {
        cJSON_AddNullToObject(res, "battery");
    }

    if (sound_available()) {
        cJSON *outputs = cJSON_AddObjectToObject(res, "outputs");
        cJSON *tone = cJSON_AddObjectToObject(outputs, "tone");
        cJSON *names = cJSON_AddArrayToObject(tone, "names");
        for (int i = 0; i < SOUND_COUNT; ++i) {
            cJSON_AddItemToArray(names, cJSON_CreateString(sound_name((sound_id_t)i)));
        }
    }

    /* Fork (ADR-006): its presence says the store.* methods are there. */
    store_status_t st;
    if (store_status(&st) == STORE_OK) {
        cJSON *store = cJSON_AddObjectToObject(res, "store");
        cJSON_AddNumberToObject(store, "messages", st.messages);
        cJSON_AddNumberToObject(store, "used", (double)st.used);
        cJSON_AddNumberToObject(store, "capacity", (double)st.capacity);
        cJSON_AddBoolToObject(store, "full", st.full);
    }

    send_rpc_result(has_id, id_num, res);
}

static cJSON *settings_json(void)
{
    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "local_trigger", settings_trigger_name(s_settings.local_trigger));
    cJSON_AddNumberToObject(res, "volume", s_settings.volume);
    return res;
}

/* settings.set takes any of the keys settings.get returns and saves them in NVS. */
static void handle_rpc_settings_set(bool has_id, double id_num, const cJSON *params)
{
    if (!cJSON_IsObject(params)) {
        send_rpc_error(has_id, id_num, "invalid_params", "params object required");
        return;
    }
    settings_t next = s_settings;
    const cJSON *trigger = cJSON_GetObjectItemCaseSensitive(params, "local_trigger");
    const cJSON *volume = cJSON_GetObjectItemCaseSensitive(params, "volume");
    uint64_t volume_value = 0;
    if (!trigger && !volume) {
        send_rpc_error(has_id, id_num, "invalid_params", "local_trigger or volume required");
        return;
    }
    if (trigger && !settings_trigger_from_name(cJSON_GetStringValue(trigger), &next.local_trigger)) {
        send_rpc_error(has_id, id_num, "invalid_params", "local_trigger must be off, toggle or hold");
        return;
    }
    if (volume) {
        if (!json_exact_uint(volume, &volume_value) || volume_value > SOUND_VOLUME_MAX) {
            send_rpc_error(has_id, id_num, "invalid_params", "volume must be an integer 0..75");
            return;
        }
        next.volume = (int)volume_value;
    }
    esp_err_t err = settings_save(&next);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "settings save failed: %s", esp_err_to_name(err));
        send_rpc_error(has_id, id_num, "internal", "settings not saved");
        return;
    }
    const bool changed = next.local_trigger != s_settings.local_trigger || next.volume != s_settings.volume;
    s_settings = next;
    (void)sound_set_volume(s_settings.volume);
    ESP_LOGI(TAG, "settings.set local_trigger=%s volume=%d%s",
             settings_trigger_name(s_settings.local_trigger), s_settings.volume, changed ? "" : " (unchanged)");
    if (changed && !local_capture_busy()) { /* the microphone would record it */
        (void)sound_play(SOUND_SETTING); /* at the new volume, so it also shows the level */
    }
    send_rpc_result(has_id, id_num, settings_json());
}

/* wifi.get: the proof that Wi-Fi works (protocol section 12, VoiceStick ADR-035). Names only, never a password. */
static cJSON *wifi_json(void)
{
    wifi_link_status_t st;
    wifi_link_status(&st);
    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "state", wifi_link_state_name(st.state));
    if (st.ssid[0]) {
        cJSON_AddStringToObject(res, "ssid", st.ssid);
    }
    if (st.state == WIFI_LINK_CONNECTED) {
        cJSON_AddNumberToObject(res, "rssi", st.rssi);
        cJSON_AddStringToObject(res, "ip", st.ip);
    }
    if (st.state == WIFI_LINK_FAILED) {
        cJSON_AddStringToObject(res, "reason", st.reason);
        cJSON_AddNumberToObject(res, "disconnect_reason", st.disconnect_reason);
    }
    cJSON_AddNumberToObject(res, "internal_free", st.heap_now);
    cJSON_AddNumberToObject(res, "internal_free_before", st.heap_before);
    cJSON_AddNumberToObject(res, "max_networks", WIFI_MAX_NETWORKS);
    char names[WIFI_MAX_NETWORKS][WIFI_SSID_MAX + 1];
    const size_t n = wifi_link_network_names(names, WIFI_MAX_NETWORKS);
    cJSON *list = cJSON_AddArrayToObject(res, "networks");
    for (size_t i = 0; i < n; ++i) {
        cJSON_AddItemToArray(list, cJSON_CreateString(names[i]));
    }
    return res;
}

/* wifi.set {"networks": [{"ssid", "password"}, ...]} replaces the stored list; [] clears it. */
static void handle_rpc_wifi_set(bool has_id, double id_num, const cJSON *params)
{
    const cJSON *networks = cJSON_IsObject(params) ? cJSON_GetObjectItemCaseSensitive(params, "networks") : NULL;
    if (!cJSON_IsArray(networks) || cJSON_GetArraySize(networks) > WIFI_MAX_NETWORKS) {
        send_rpc_error(has_id, id_num, "invalid_params", "networks array of at most 4 required");
        return;
    }
    wifi_network_t list[WIFI_MAX_NETWORKS] = {0};
    size_t n = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, networks)
    {
        const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "ssid"));
        const cJSON *pass_item = cJSON_GetObjectItemCaseSensitive(item, "password");
        const char *pass = pass_item ? cJSON_GetStringValue(pass_item) : "";
        if (!ssid || !pass || !wifi_credentials_valid(ssid, pass)) {
            memset(list, 0, sizeof(list));
            send_rpc_error(has_id, id_num, "invalid_params",
                           "each network needs an ssid of 1-32 bytes and a password of 8-63 characters or none");
            return;
        }
        snprintf(list[n].ssid, sizeof(list[n].ssid), "%s", ssid);
        snprintf(list[n].password, sizeof(list[n].password), "%s", pass);
        ++n;
    }
    esp_err_t err = wifi_link_set_networks(list, n);
    memset(list, 0, sizeof(list));
    if (err == ESP_ERR_INVALID_ARG) {
        send_rpc_error(has_id, id_num, "invalid_params", "network names must be unique");
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi.set failed: %s", esp_err_to_name(err));
        send_rpc_error(has_id, id_num, "internal", "networks not saved");
        return;
    }
    ESP_LOGI(TAG, "wifi.set %u network(s)", (unsigned)n);
    send_rpc_result(has_id, id_num, wifi_json());
}

static void handle_rpc_wifi_connect(bool has_id, double id_num)
{
    esp_err_t err = wifi_link_connect();
    if (err == ESP_ERR_NOT_FOUND) {
        send_rpc_error(has_id, id_num, "invalid_params", "no network stored: wifi.set first");
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi.connect failed: %s", esp_err_to_name(err));
        send_rpc_error(has_id, id_num, "internal", "wifi did not start");
    } else {
        send_rpc_result(has_id, id_num, wifi_json());
    }
}

static void handle_rpc_output_tone(double id_num, const cJSON *params)
{
    sound_id_t id;
    if (!sound_available()) {
        send_rpc_error(true, id_num, "unsupported", "board has no speaker");
    } else if (!sound_from_name(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "name")), &id)) {
        send_rpc_error(true, id_num, "invalid_params", "unknown tone name");
    } else if (sound_play(id) != ESP_OK) {
        send_rpc_error(true, id_num, "busy", "tone queue full");
    } else {
        send_rpc_result(true, id_num, cJSON_CreateObject());
    }
}

/* find.set {on: bool} turns find my stick on or off (VoiceStick ADR-034); no params reads it. The result is {on}.
 * On, the stick plays the call at once and every CONFIG_VOICE_STICK_FIND_PERIOD_S after, awake or in deep sleep,
 * until a button is pressed or find.set turns it off. */
static void handle_rpc_find_set(bool has_id, double id_num, const cJSON *params)
{
    const cJSON *on_item = params ? cJSON_GetObjectItemCaseSensitive(params, "on") : NULL;
    if (on_item && !cJSON_IsBool(on_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "on must be a boolean");
        return;
    }
    if (cJSON_IsTrue(on_item) && !sound_available()) {
        send_rpc_error(has_id, id_num, "unsupported", "board has no speaker");
        return;
    }
    if (cJSON_IsTrue(on_item)) {
        find_begin();
    } else if (cJSON_IsFalse(on_item)) {
        find_stop("host");
    }
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "on", find_is_on());
    send_rpc_result(has_id, id_num, res);
}

static void handle_rpc_stream_start(bool has_id, double id_num, const cJSON *params)
{
    if (s_ota_updating || voice_ble_ota_is_active()) {
        send_rpc_error(has_id, id_num, "busy", "ota active");
        return;
    }
    if (!cJSON_IsObject(params)) {
        send_rpc_error(has_id, id_num, "invalid_params", "params object required");
        return;
    }
    const cJSON *kind_item = cJSON_GetObjectItemCaseSensitive(params, "kind");
    if (!cJSON_IsString(kind_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "kind string required");
        return;
    }
    const char *kind = kind_item->valuestring;

    if (strcmp(kind, "input") == 0) {
        if (s_input_stream.active) {
            send_rpc_error(has_id, id_num, "busy", "input stream already active");
            return;
        }
        const uint16_t id = alloc_stream_id();
        s_input_stream.active = true;
        s_input_stream.stream_id = id;
        s_input_stream.seq = 0;

        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "stream_id", id);
        cJSON_AddNumberToObject(res, "buttons_mask", s_buttons_mask);
        send_rpc_result(has_id, id_num, res);
        ESP_LOGI(TAG, "stream.start input id=%u mask=0x%" PRIx32, id, s_buttons_mask);
        return;
    }

    if (strcmp(kind, "audio_in") == 0) {
        const bool reuse = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "reuse_matching"));
        if (s_audio_stream.active && !reuse) {
            send_rpc_error(has_id, id_num, "busy", "audio_in stream already active");
            return;
        }
        const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(params, "format");
        if (fmt != NULL) {
            if (!cJSON_IsObject(fmt)) {
                send_rpc_error(has_id, id_num, "invalid_params", "format must be an object");
                return;
            }
            const cJSON *codec = cJSON_GetObjectItemCaseSensitive(fmt, "codec");
            if (codec && (!cJSON_IsString(codec) || strcmp(codec->valuestring, "opus") != 0)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported audio codec");
                return;
            }
            uint64_t val = 0;
            const cJSON *sr = cJSON_GetObjectItemCaseSensitive(fmt, "sample_rate");
            if (sr && (!json_exact_uint(sr, &val) || val != 16000)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported sample_rate");
                return;
            }
            const cJSON *ch = cJSON_GetObjectItemCaseSensitive(fmt, "channels");
            if (ch && (!json_exact_uint(ch, &val) || val != 1)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported channels");
                return;
            }
            const cJSON *fm = cJSON_GetObjectItemCaseSensitive(fmt, "frame_ms");
            if (fm && (!json_exact_uint(fm, &val) || val != 60)) {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported frame_ms");
                return;
            }
        }

        audio_trigger_mode_t trig_mode = AUDIO_TRIGGER_IMMEDIATE;
        int trig_btn = -1;
        const cJSON *trig = cJSON_GetObjectItemCaseSensitive(params, "trigger");
        if (trig != NULL && !cJSON_IsNull(trig)) {
            if (!cJSON_IsObject(trig)) {
                send_rpc_error(has_id, id_num, "invalid_params", "trigger must be an object");
                return;
            }
            const cJSON *mode = cJSON_GetObjectItemCaseSensitive(trig, "mode");
            if (!cJSON_IsString(mode)) {
                send_rpc_error(has_id, id_num, "invalid_params", "trigger.mode required");
                return;
            }
            if (strcmp(mode->valuestring, "immediate") == 0) {
                trig_mode = AUDIO_TRIGGER_IMMEDIATE;
            } else if (strcmp(mode->valuestring, "button_hold") == 0 ||
                       strcmp(mode->valuestring, "button_toggle") == 0) {
                trig_mode = strcmp(mode->valuestring, "button_hold") == 0
                    ? AUDIO_TRIGGER_BUTTON_HOLD : AUDIO_TRIGGER_BUTTON_TOGGLE;
                const cJSON *btn = cJSON_GetObjectItemCaseSensitive(trig, "button");
                if (!cJSON_IsString(btn)) {
                    send_rpc_error(has_id, id_num, "invalid_params", "trigger.button required");
                    return;
                }
                trig_btn = find_button_index(btn->valuestring);
                if (trig_btn < 0) {
                    send_rpc_error(has_id, id_num, "invalid_params", "unknown trigger button");
                    return;
                }
            } else {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported trigger mode");
                return;
            }
        }

        bool local_feedback = false;
        const cJSON *fb = cJSON_GetObjectItemCaseSensitive(params, "local_display_feedback");
        if (fb != NULL) {
            if (!cJSON_IsBool(fb)) {
                send_rpc_error(has_id, id_num, "invalid_params", "local_display_feedback must be bool");
                return;
            }
            local_feedback = cJSON_IsTrue(fb);
        }

        if (s_audio_stream.active) {
            if (s_audio_stream.trigger_mode != trig_mode || s_audio_stream.trigger_button_idx != trig_btn ||
                s_audio_stream.local_display_feedback != local_feedback) {
                send_rpc_error(has_id, id_num, "busy", "audio_in stream already active");
                return;
            }
            cJSON *res = cJSON_CreateObject();
            cJSON_AddNumberToObject(res, "stream_id", s_audio_stream.stream_id);
            send_rpc_result(has_id, id_num, res);
            ESP_LOGI(TAG, "reused audio_in stream id=%u", s_audio_stream.stream_id);
            return;
        }

        const uint16_t id = alloc_stream_id();
        s_audio_stream.active = true;
        s_audio_stream.stream_id = id;
        s_audio_stream.seq = 0;
        s_audio_stream.capturing = false;
        s_audio_stream.trigger_mode = trig_mode;
        s_audio_stream.trigger_button_idx = trig_btn;
        s_audio_stream.local_display_feedback = local_feedback;

        const bool resume_held = trig_mode == AUDIO_TRIGGER_BUTTON_HOLD &&
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "start_if_held")) &&
            (s_buttons_mask & (1u << trig_btn)) != 0;
        if ((trig_mode == AUDIO_TRIGGER_IMMEDIATE || resume_held) && !start_audio_capture()) {
            s_audio_stream.active = false;
            send_rpc_error(has_id, id_num, "internal", "failed to start audio capture");
            return;
        }

        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "stream_id", id);
        send_rpc_result(has_id, id_num, res);
        ESP_LOGI(TAG, "stream.start audio_in id=%u trigger=%d btn=%d", id, trig_mode, trig_btn);
        return;
    }

    if (strcmp(kind, "imu") == 0) {
        if (!s_imu) {
            send_rpc_error(has_id, id_num, "unsupported", "board has no imu");
            return;
        }
        if (s_imu_stream.active) {
            send_rpc_error(has_id, id_num, "busy", "imu stream already active");
            return;
        }

        const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(params, "format");
        if (!cJSON_IsObject(fmt)) {
            send_rpc_error(has_id, id_num, "invalid_params", "imu format object required");
            return;
        }
        const cJSON *ch_arr = cJSON_GetObjectItemCaseSensitive(fmt, "channels");
        if (!cJSON_IsArray(ch_arr) || cJSON_GetArraySize(ch_arr) == 0) {
            send_rpc_error(has_id, id_num, "invalid_params", "format.channels array required");
            return;
        }
        bool want_accel = false;
        bool want_gyro = false;
        const int ch_count = cJSON_GetArraySize(ch_arr);
        for (int i = 0; i < ch_count; ++i) {
            const cJSON *item = cJSON_GetArrayItem(ch_arr, i);
            if (!cJSON_IsString(item)) {
                send_rpc_error(has_id, id_num, "invalid_params", "channel must be string");
                return;
            }
            if (strcmp(item->valuestring, "accel") == 0) {
                want_accel = true;
            } else if (strcmp(item->valuestring, "gyro") == 0) {
                want_gyro = true;
            } else {
                send_rpc_error(has_id, id_num, "unsupported", "unsupported imu channel");
                return;
            }
        }
        if (!want_accel) {
            send_rpc_error(has_id, id_num, "unsupported", "accel channel required");
            return;
        }
        if (want_gyro && !s_imu->has_gyro) {
            send_rpc_error(has_id, id_num, "unsupported", "board imu has no gyro");
            return;
        }

        uint64_t rate_hz = 0;
        if (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(fmt, "rate_hz"), &rate_hz) ||
            (rate_hz != 50 && rate_hz != 100) || rate_hz > s_imu->max_rate_hz) {
            send_rpc_error(has_id, id_num, "unsupported", "unsupported imu rate_hz");
            return;
        }

        uint64_t lease_ms = 0;
        if (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "lease_ms"), &lease_ms) ||
            lease_ms < IMU_MIN_LEASE_MS || lease_ms > IMU_MAX_LEASE_MS) {
            send_rpc_error(has_id, id_num, "invalid_params", "lease_ms must be 500..5000");
            return;
        }

        if (!s_imu->set_enabled(true, want_gyro, (uint16_t)rate_hz)) {
            (void)s_imu->set_enabled(false, false, 0);
            send_rpc_error(has_id, id_num, "internal", "failed to enable imu");
            return;
        }

        const uint16_t id = alloc_stream_id();
        const int64_t now = esp_timer_get_time();
        s_imu_stream.active = true;
        s_imu_stream.stream_id = id;
        s_imu_stream.seq = 0;
        s_imu_stream.include_gyro = want_gyro;
        s_imu_stream.rate_hz = (uint16_t)rate_hz;
        s_imu_stream.lease_ms = (uint32_t)lease_ms;
        s_imu_stream.sample_period_us = 1000000LL / (int64_t)rate_hz;
        s_imu_stream.lease_until_us = now + (int64_t)lease_ms * 1000LL;
        s_imu_stream.next_sample_us = now + (want_gyro ? 80000LL : 20000LL);
        if (!s_app_controls_nop) stop_fast_downlink_window();

        note_activity();
        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "stream_id", id);
        send_rpc_result(has_id, id_num, res);
        ESP_LOGI(TAG, "stream.start imu id=%u gyro=%d rate=%u lease=%" PRIu32,
                 id, want_gyro, (unsigned)rate_hz, s_imu_stream.lease_ms);
        return;
    }

    send_rpc_error(has_id, id_num, "unsupported", "unsupported stream kind");
}

static void handle_rpc_stream_renew(bool has_id, double id_num, const cJSON *params)
{
    uint64_t sid = 0;
    if (!cJSON_IsObject(params) ||
        !json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "stream_id"), &sid) ||
        sid == 0 || sid > UINT16_MAX) {
        send_rpc_error(has_id, id_num, "invalid_params", "valid stream_id required");
        return;
    }
    if (s_imu_stream.active && s_imu_stream.stream_id == (uint16_t)sid) {
        const int64_t now = esp_timer_get_time();
        s_imu_stream.lease_until_us = now + (int64_t)s_imu_stream.lease_ms * 1000LL;
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    send_rpc_error(has_id, id_num, "not_found", "stream not found or not leased");
}

static void handle_rpc_stream_stop(bool has_id, double id_num, const cJSON *params)
{
    uint64_t sid = 0;
    if (!cJSON_IsObject(params) ||
        !json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "stream_id"), &sid) ||
        sid == 0 || sid > UINT16_MAX) {
        send_rpc_error(has_id, id_num, "invalid_params", "valid stream_id required");
        return;
    }
    const uint16_t id = (uint16_t)sid;
    if (s_input_stream.active && s_input_stream.stream_id == id) {
        s_input_stream.active = false;
        ESP_LOGI(TAG, "stream.stop input id=%u", id);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    if (s_audio_stream.active && s_audio_stream.stream_id == id) {
        stop_audio_capture(true);
        s_audio_stream.active = false;
        ESP_LOGI(TAG, "stream.stop audio_in id=%u", id);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    if (s_imu_stream.active && s_imu_stream.stream_id == id) {
        close_imu_stream(false, NULL);
        ESP_LOGI(TAG, "stream.stop imu id=%u", id);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    if (s_store_read.active && s_store_read.stream_id == id) {
        end_store_read(false, "stopped");
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        return;
    }
    send_rpc_error(has_id, id_num, "not_found", "stream not found");
}

static void handle_rpc_display_set(bool has_id, double id_num, const cJSON *params)
{
    if (!board_has_display()) {
        send_rpc_error(has_id, id_num, "unsupported", "board has no display");
        return;
    }
    if (!cJSON_IsObject(params)) {
        send_rpc_error(has_id, id_num, "invalid_params", "params object required");
        return;
    }
    const cJSON *scene_item = cJSON_GetObjectItemCaseSensitive(params, "scene");
    if (!cJSON_IsString(scene_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "scene string required");
        return;
    }
    display_scene_t scene;
    if (strcmp(scene_item->valuestring, "idle") == 0) {
        scene = DISPLAY_SCENE_IDLE;
    } else if (strcmp(scene_item->valuestring, "recording") == 0) {
        scene = DISPLAY_SCENE_RECORDING;
    } else if (strcmp(scene_item->valuestring, "busy") == 0) {
        scene = DISPLAY_SCENE_BUSY;
    } else if (strcmp(scene_item->valuestring, "error") == 0) {
        scene = DISPLAY_SCENE_ERROR;
    } else {
        send_rpc_error(has_id, id_num, "invalid_params", "unknown display scene");
        return;
    }

    const cJSON *text_item = cJSON_GetObjectItemCaseSensitive(params, "text");
    if (text_item != NULL && !cJSON_IsString(text_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "text must be string");
        return;
    }

    s_display_scene = scene;
    strlcpy(s_display_text, text_item ? text_item->valuestring : "", sizeof(s_display_text));
    if (scene == DISPLAY_SCENE_IDLE || scene == DISPLAY_SCENE_ERROR) {
        if (!s_app_controls_nop) stop_fast_downlink_window();
    }
    note_activity();
    render_display_state();
    send_rpc_result(has_id, id_num, cJSON_CreateObject());
}

/* --- store.* (fork, VoiceStick ADR-006): sync the stored messages --- */

/* A message id from params[key]: 1..STORE_MAX_ID. */
static bool store_id_param(const cJSON *params, const char *key, uint32_t *out)
{
    uint64_t v = 0;
    if (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, key), &v) || v == 0 || v > STORE_MAX_ID) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* True, after answering the RPC, when the store cannot be used now. */
static bool store_rpc_refused(bool has_id, double id_num, bool writes)
{
    if (!store_ready()) {
        send_rpc_error(has_id, id_num, "unsupported", "no message store");
        return true;
    }
    if (writes && (s_audio_stream.capturing || local_capture_busy() || s_ota_updating || voice_ble_ota_is_active())) {
        send_rpc_error(has_id, id_num, "busy", "recording or updating");
        return true;
    }
    return false;
}

static void handle_rpc_store_list(bool has_id, double id_num, const cJSON *params)
{
    uint64_t after = 0;
    const cJSON *after_item = cJSON_IsObject(params) ? cJSON_GetObjectItemCaseSensitive(params, "after_id") : NULL;
    if ((params && !cJSON_IsObject(params)) ||
        (after_item && (!json_exact_uint(after_item, &after) || after > STORE_MAX_ID))) {
        send_rpc_error(has_id, id_num, "invalid_params", "after_id must be a message id");
        return;
    }
    if (store_rpc_refused(has_id, id_num, false)) {
        return;
    }
    store_info_t *infos = calloc(STORE_LIST_PAGE, sizeof(*infos));
    if (!infos) {
        send_rpc_error(has_id, id_num, "internal", "no memory");
        return;
    }
    size_t count = 0;
    bool more = false;
    store_status_t st;
    const store_result_t r = store_list((uint32_t)after, infos, STORE_LIST_PAGE, &count, &more);
    if (r != STORE_OK || store_status(&st) != STORE_OK) {
        free(infos);
        send_rpc_error(has_id, id_num, "internal", "store unreadable");
        return;
    }
    cJSON *res = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(res, "messages");
    for (size_t i = 0; i < count; ++i) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddNumberToObject(m, "id", infos[i].id);
        cJSON_AddNumberToObject(m, "bytes", (double)infos[i].bytes);
        if (infos[i].valid) {
            cJSON_AddNumberToObject(m, "started_ms", infos[i].started_ms);
            cJSON_AddNumberToObject(m, "frames", infos[i].frames);
            cJSON_AddNumberToObject(m, "flags", infos[i].flags);
            cJSON_AddNumberToObject(m, "gesture", infos[i].gesture);
        } else {
            cJSON_AddBoolToObject(m, "damaged", true);
        }
        cJSON_AddItemToArray(list, m);
    }
    free(infos);
    cJSON_AddNumberToObject(res, "total", st.messages);
    cJSON_AddNumberToObject(res, "used", (double)st.used);
    cJSON_AddNumberToObject(res, "capacity", (double)st.capacity);
    cJSON_AddBoolToObject(res, "full", st.full);
    /* The reply must fit one control message: drop entries from the end until it does. */
    for (;;) {
        char *printed = cJSON_PrintUnformatted(res);
        const size_t len = printed ? strlen(printed) : 0;
        cJSON_free(printed);
        if (len + 48 <= VOICE_BLE_MAX_CONTROL_MESSAGE_BYTES || cJSON_GetArraySize(list) <= 1) {
            break;
        }
        cJSON_DeleteItemFromArray(list, cJSON_GetArraySize(list) - 1);
        more = true;
    }
    cJSON_AddBoolToObject(res, "more", more);
    send_rpc_result(has_id, id_num, res);
}

static void handle_rpc_store_read(bool has_id, double id_num, const cJSON *params)
{
    uint32_t id = 0;
    uint64_t offset = 0;
    const cJSON *offset_item = cJSON_IsObject(params) ? cJSON_GetObjectItemCaseSensitive(params, "offset") : NULL;
    if (!cJSON_IsObject(params) || !store_id_param(params, "id", &id) ||
        (offset_item && !json_exact_uint(offset_item, &offset))) {
        send_rpc_error(has_id, id_num, "invalid_params", "id required, offset optional");
        return;
    }
    if (store_rpc_refused(has_id, id_num, true)) {
        return;
    }
    if (!voice_ble_is_ready()) {
        send_rpc_error(has_id, id_num, "busy", "subscribe to stream_tx first");
        return;
    }
    if (voice_ble_store_payload_max() == 0) {
        send_rpc_error(has_id, id_num, "busy", "exchange a larger MTU first");
        return;
    }
    uint64_t size = 0;
    const int fd = store_open_message(id, &size);
    if (fd < 0) {
        const bool missing = errno == ENOENT;
        send_rpc_error(has_id, id_num, missing ? "not_found" : "internal",
                       missing ? "no stored message with that id" : "cannot open the message");
        return;
    }
    if (offset > size || size > UINT32_MAX) {
        close(fd);
        send_rpc_error(has_id, id_num, "invalid_params", "offset past the end");
        return;
    }
    if (offset && lseek(fd, (off_t)offset, SEEK_SET) != (off_t)offset) {
        close(fd);
        send_rpc_error(has_id, id_num, "internal", "cannot seek");
        return;
    }
    end_store_read(true, "replaced");
    s_store_read.fd = fd;
    s_store_read.id = id;
    s_store_read.size = (uint32_t)size;
    s_store_read.offset = (uint32_t)offset;
    s_store_read.started = false;
    s_store_read.pending = false;
    s_store_read.frames = 0;
    s_store_read.started_us = esp_timer_get_time();
    s_store_read.stream_id = alloc_stream_id();
    s_store_read.active = true;
    voice_ble_journal_note('S', (uint16_t)s_store_read.offset, (uint16_t)(s_store_read.size / 1024), 0);
    ESP_LOGI(TAG, "store.read %08" PRIu32 " stream=%u from %" PRIu32 " of %" PRIu32 " bytes", id,
             s_store_read.stream_id, s_store_read.offset, s_store_read.size);
    /* The first read of a sync announces it; the purr then runs until the last one ends (ADR-023). */
    if (!sound_loop_active()) {
        (void)sound_play(SOUND_SYNC_STARTED);
    }
    (void)sound_loop_start(SOUND_TRANSFER_RUNS);

    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "stream_id", s_store_read.stream_id);
    cJSON_AddNumberToObject(res, "id", id);
    cJSON_AddNumberToObject(res, "bytes", (double)size);
    cJSON_AddNumberToObject(res, "offset", (double)offset);
    send_rpc_result(has_id, id_num, res);
    /* The frames follow the reply, from the app task loop. */
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    update_ble_link_speed();
}

static bool parse_sha256_hex(const char *hex, uint8_t out[STORE_SHA256_LEN])
{
    if (!hex || strlen(hex) != 2 * STORE_SHA256_LEN) {
        return false;
    }
    for (size_t i = 0; i < 2 * STORE_SHA256_LEN; ++i) {
        const char c = hex[i];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                    : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) {
            return false;
        }
        out[i / 2] = (uint8_t)(i % 2 ? (out[i / 2] << 4) | v : v);
    }
    return true;
}

static void handle_rpc_store_delete(bool has_id, double id_num, const cJSON *params)
{
    uint32_t id = 0;
    uint64_t bytes = 0;
    uint8_t digest[STORE_SHA256_LEN];
    if (!cJSON_IsObject(params) || !store_id_param(params, "id", &id) ||
        !json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "bytes"), &bytes) ||
        !parse_sha256_hex(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "sha256")), digest)) {
        send_rpc_error(has_id, id_num, "invalid_params", "id, bytes and sha256 (64 hex digits) required");
        return;
    }
    if (store_rpc_refused(has_id, id_num, true)) {
        return;
    }
    if (s_store_read.active && s_store_read.id == id) {
        send_rpc_error(has_id, id_num, "busy", "the message is being read");
        return;
    }
    const store_result_t r = store_delete(id, bytes, digest);
    if (r == STORE_OK) {
        refresh_queued_flag();
    }
    store_status_t st;
    if (r == STORE_OK && store_status(&st) == STORE_OK) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddNumberToObject(res, "id", id);
        cJSON_AddNumberToObject(res, "total", st.messages);
        cJSON_AddBoolToObject(res, "full", st.full);
        send_rpc_result(has_id, id_num, res);
    } else if (r == STORE_OK) {
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
    } else if (r == STORE_NOT_FOUND) {
        send_rpc_error(has_id, id_num, "not_found", "no stored message with that id");
    } else if (r == STORE_MISMATCH) {
        send_rpc_error(has_id, id_num, "mismatch", "bytes or sha256 differ from the stored message: kept");
    } else {
        send_rpc_error(has_id, id_num, "internal", store_result_name(r));
    }
}

static void handle_control_rpc(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }

    bool has_id = false;
    double id_num = 0;
    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    uint64_t parsed_id = 0;
    if (id_item != NULL) {
        if (!json_exact_uint(id_item, &parsed_id) || parsed_id == 0) {
            cJSON_Delete(root);
            return;
        }
        has_id = true;
        id_num = (double)parsed_id;
    }

    const cJSON *method_item = cJSON_GetObjectItemCaseSensitive(root, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(root, "params");
    if (!cJSON_IsString(method_item)) {
        send_rpc_error(has_id, id_num, "invalid_params", "method string required");
        cJSON_Delete(root);
        return;
    }
    const char *method = method_item->valuestring;

    /* Renewals keep IMU alive without waking the display if already dimmed. */
    if (strcmp(method, "stream.renew") != 0 && strcmp(method, "link.set_nop_window") != 0) {
        note_activity();
    }

    if (strcmp(method, "device.get_info") == 0) {
        handle_rpc_device_get_info(has_id, id_num);
    } else if (strcmp(method, "device.get_boot") == 0) {
        handle_rpc_device_get_boot(has_id, id_num);
    } else if (strcmp(method, "debug.set") == 0) {
        handle_rpc_debug_set(has_id, id_num, params);
    } else if (strcmp(method, "link.set_nop_window") == 0) {
        uint64_t interval = 0, lease = 0;
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(params, "interval_ms");
        if (!has_id) {
            cJSON_Delete(root);
            return;
        }
        unsigned epoch = voice_ble_stream_unsubscriptions();
        if (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "lease_ms"), &lease) ||
                   lease > 10000 || (lease == 0 ? item != NULL :
                   (!json_exact_uint(item, &interval) || interval < 100 || interval > 1000))) {
            send_rpc_error(has_id, id_num, "invalid_params", "invalid NOP interval or lease");
        } else if (lease && (!voice_ble_is_ready() || s_ota_updating || voice_ble_ota_is_active())) {
            send_rpc_error(has_id, id_num, "busy", "link unavailable");
        } else {
            int64_t now = esp_timer_get_time();
            s_nop_subscription_epoch = epoch;
            s_app_controls_nop = true;
            s_nop_interval_ms = interval;
            s_fast_downlink_until_us = lease ? now + lease * 1000 : 0;
            s_fast_downlink_next_nop_us = now + interval * 1000;
            send_rpc_result(has_id, id_num, cJSON_CreateObject());
        }
    } else if (strcmp(method, "device.reset") == 0) {
        reset_runtime_state(false, NULL);
        send_rpc_result(has_id, id_num, cJSON_CreateObject());
        ESP_LOGI(TAG, "device.reset completed");
    } else if (strcmp(method, "stream.start") == 0) {
        handle_rpc_stream_start(has_id, id_num, params);
    } else if (strcmp(method, "stream.renew") == 0) {
        handle_rpc_stream_renew(has_id, id_num, params);
    } else if (strcmp(method, "stream.stop") == 0) {
        handle_rpc_stream_stop(has_id, id_num, params);
    } else if (strcmp(method, "output.set") == 0 && has_id) {
        const char *kind = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "kind"));
        const char *title = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "title"));
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "text"));
        const char *icon = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "icon"));
        const cJSON *hint = cJSON_GetObjectItemCaseSensitive(params, "low_battery_hint");
        uint64_t rgb = 0;
        uint32_t period_ms = 0;
        if (kind && !strcmp(kind, "tone")) {
            handle_rpc_output_tone(id_num, params);
        } else if (!board_has_display() || !kind || strcmp(kind, ui_status_output_kind())) {
            send_rpc_error(has_id, id_num, "unsupported", "output unavailable");
        } else if (!strcmp(kind, "rgb") && (!json_exact_uint(cJSON_GetObjectItemCaseSensitive(params, "rgb"), &rgb) || rgb > 0xffffff ||
                   (hint && !cJSON_IsBool(hint)) || !rgb_effect_period(params, &period_ms))) {
            send_rpc_error(has_id, id_num, "invalid_params", "invalid RGB color or effect");
        } else if (!strcmp(kind, "lcd") && (!title || !text || !icon ||
                   (strcmp(icon, "none") && strcmp(icon, "ready") && strcmp(icon, "mic") &&
                    strcmp(icon, "thinking") && strcmp(icon, "error")) ||
                   strlen(title) >= sizeof(s_output_title) || strlen(text) >= sizeof(s_display_text))) {
            send_rpc_error(has_id, id_num, "invalid_params", "invalid LCD content");
        } else {
            s_display_scene = DISPLAY_DIRECT;
            s_output_rgb = rgb;
            s_output_period_ms = period_ms;
            s_output_low_battery_hint = cJSON_IsTrue(hint);
            strlcpy(s_display_text, text ? text : "", sizeof(s_display_text));
            strlcpy(s_output_title, title ? title : "", sizeof(s_output_title));
            strlcpy(s_output_icon, icon ? icon : "", sizeof(s_output_icon));
            render_display_state();
            send_rpc_result(true, id_num, cJSON_CreateObject());
        }
    } else if (strcmp(method, "display.set") == 0) {
        handle_rpc_display_set(has_id, id_num, params);
    } else if (strcmp(method, "find.set") == 0) {
        handle_rpc_find_set(has_id, id_num, params);
    } else if (strcmp(method, "settings.get") == 0) {
        send_rpc_result(has_id, id_num, settings_json());
    } else if (strcmp(method, "settings.set") == 0) {
        handle_rpc_settings_set(has_id, id_num, params);
    } else if (strcmp(method, "wifi.get") == 0) {
        send_rpc_result(has_id, id_num, wifi_json());
    } else if (strcmp(method, "wifi.set") == 0) {
        handle_rpc_wifi_set(has_id, id_num, params);
    } else if (strcmp(method, "wifi.connect") == 0) {
        handle_rpc_wifi_connect(has_id, id_num);
    } else if (strcmp(method, "wifi.disconnect") == 0) {
        wifi_link_disconnect();
        send_rpc_result(has_id, id_num, wifi_json());
    } else if (strcmp(method, "store.list") == 0) {
        handle_rpc_store_list(has_id, id_num, params);
    } else if (strcmp(method, "store.read") == 0) {
        handle_rpc_store_read(has_id, id_num, params);
    } else if (strcmp(method, "store.delete") == 0) {
        handle_rpc_store_delete(has_id, id_num, params);
    } else {
        send_rpc_error(has_id, id_num, "unsupported", "unknown method");
    }

    cJSON_Delete(root);
}

static void handle_button_event(const app_event_t *event)
{
    const uint32_t idx = event->button;
    if (idx >= s_button_count) {
        return;
    }
    const bool down = event->type == APP_EVENT_BUTTON_DOWN;
    const uint32_t bit = 1u << idx;
    if (down && find_is_on()) {
        find_stop("button"); /* the stick was found */
    }
    if (idx == 0 && down) {
        /* note_activity() below lights the screen, so remember now whether this press found it resting. */
        s_primary_woke_screen = s_display_dimmed || s_sync_wake;
    }
    bool secondary_click = false;
    if (idx == 1) {
        /* A side press shorter than the pairing hold is a click (ADR-030); it records nothing. */
        if (down) {
            s_secondary_woke_screen = s_display_dimmed || s_sync_wake;
            s_secondary_press_ms = event->timestamp_ms;
        } else {
            secondary_click = s_secondary_press_ms >= 0 &&
                (int64_t)event->timestamp_ms - s_secondary_press_ms < PAIRING_HOLD_MS;
            s_secondary_press_ms = -1;
        }
    }
    if (s_sync_wake) {
        /* A person is here: light the screen and use the normal timeouts. */
        s_sync_wake = false;
        ESP_LOGI(TAG, "sync wake ended by a button");
    }
    if (down) {
        s_buttons_mask |= bit;
    } else {
        s_buttons_mask &= ~bit;
    }

    ESP_LOGI(TAG, "button %s %s mask=0x%" PRIx32,
             s_buttons[idx].name, down ? "down" : "up", s_buttons_mask);
    note_activity();

    if (idx == 0 && handle_local_primary(down)) {
        return;
    }
    if (secondary_click) {
        handle_secondary_click();
    }

    if (!voice_ble_has_active_link()) {
        if (strcmp(s_buttons[idx].name, "secondary") == 0) {
            if (down) {
                s_secondary_down_ms = event->timestamp_ms;
            } else {
                const bool held = s_secondary_down_ms >= 0 &&
                    (int64_t)event->timestamp_ms - s_secondary_down_ms >= PAIRING_HOLD_MS;
                s_secondary_down_ms = -1;
                if (held && !local_capture_busy() && !s_audio_stream.capturing && !s_ota_updating) {
                    ESP_LOGI(TAG, "secondary held, open pairing");
                    voice_ble_open_pairing();
                }
            }
        } else if (idx == 0 && down && !s_audio_stream.capturing && !s_ota_updating) {
            /* Only reached with the local trigger off: upstream's pairing press. */
            voice_ble_open_pairing();
        }
        return;
    }
    s_secondary_down_ms = -1;

    /* Send HID input snapshot first so it strictly precedes any audio START/END on stream_tx. */
    if (s_input_stream.active) {
        (void)voice_ble_send_input(s_input_stream.stream_id, s_input_stream.seq++,
                                   event->timestamp_ms, s_buttons_mask);
    }

    bool started_audio = false;
    if (s_audio_stream.active && !s_ota_updating &&
        s_audio_stream.trigger_button_idx == (int)idx) {
        if (s_audio_stream.trigger_mode == AUDIO_TRIGGER_BUTTON_HOLD) {
            if (down && !s_audio_stream.capturing) {
                started_audio = start_audio_capture();
            } else if (!down && s_audio_stream.capturing) {
                stop_audio_capture(false);
            }
        } else if (s_audio_stream.trigger_mode == AUDIO_TRIGGER_BUTTON_TOGGLE && down) {
            if (s_audio_stream.capturing) {
                stop_audio_capture(false);
            } else {
                started_audio = start_audio_capture();
            }
        }
    }
    if (!started_audio && !s_audio_stream.capturing) {
        start_fast_downlink_window();
    }
}

/* One call of find my stick: the loud call.wav, CONFIG_VOICE_STICK_FIND_CALL_REPEATS times, at full volume
 * whatever the volume setting says (sound.c). Nothing plays while the microphone records. */
static void find_call(void)
{
    s_find_last_call_us = esp_timer_get_time();
    if (s_audio_stream.capturing || local_capture_busy()) {
        ESP_LOGI(TAG, "find: call skipped, recording");
        return;
    }
    int queued = 0;
    for (int i = 0; i < CONFIG_VOICE_STICK_FIND_CALL_REPEATS; ++i) {
        if (sound_play(SOUND_CALL) == ESP_OK) {
            queued++;
        }
    }
    ESP_LOGI(TAG, "find: call x%d queued, battery %d%%", queued, s_battery_valid ? s_battery_percent : -1);
}

/* Turns find on, or carries it on after a wake: the first call now, the next ones every period while awake. A
 * second call while it runs changes nothing. */
static void find_begin(void)
{
    s_find.magic = FIND_STATE_MAGIC;
    s_find.on = 1;
    if (!s_find_timer || esp_timer_is_active(s_find_timer)) {
        return;
    }
    const esp_err_t err = esp_timer_start_periodic(s_find_timer, FIND_PERIOD_US);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "find timer not started: %s", esp_err_to_name(err));
    }
    find_call();
}

static void find_stop(const char *why)
{
    if (!find_is_on()) {
        return;
    }
    s_find.on = 0;
    if (s_find_timer) {
        (void)esp_timer_stop(s_find_timer);
    }
    ESP_LOGI(TAG, "find: off (%s)", why);
}

/* The one timer that wakes the stick from deep sleep: the sync wake while the store holds a message (ADR-011),
 * the next call while find is on (ADR-034), whichever is sooner. The buttons wake it as before. Either wake
 * advertises for the host with a dark screen (s_sync_wake); a find wake also calls. */
static void arm_timer_wake(void)
{
    uint64_t wake_us = 0; /* 0: no timer */
    /* A plain if, not #if: an option missing from sdkconfig fails the build. */
    if (CONFIG_VOICE_STICK_SYNC_WAKE_INTERVAL_S != 0) {
        store_status_t status;
        if (store_status(&status) == STORE_OK && status.messages > 0) {
            wake_us = SYNC_WAKE_INTERVAL_US;
            ESP_LOGI(TAG, "sync wake due in %d s: %" PRIu32 " messages queued",
                     CONFIG_VOICE_STICK_SYNC_WAKE_INTERVAL_S, status.messages);
        } else {
            ESP_LOGI(TAG, "no sync wake: no message queued");
        }
    }
    if (find_is_on()) {
        const uint64_t find_us =
            find_sleep_us(esp_timer_get_time(), s_find_last_call_us, FIND_PERIOD_US, FIND_SLEEP_MIN_US);
        if (wake_us == 0 || find_us < wake_us) {
            wake_us = find_us;
        }
    }
    if (wake_us == 0) {
        return;
    }
    const esp_err_t err = esp_sleep_enable_timer_wakeup(wake_us);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "timer wake not armed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "timer wake in %" PRIu64 " ms (find %s)", wake_us / 1000, find_is_on() ? "on" : "off");
}

static void enter_deep_sleep(bool low_battery)
{
    if (s_ota_updating || voice_ble_ota_is_active() ||
        ((s_imu_stream.active || s_pairing_open || s_store_read.active) && !low_battery)) {
        restart_deep_sleep_timer();
        return;
    }
    if ((s_audio_stream.capturing || local_capture_busy()) && !low_battery) {
        restart_deep_sleep_timer();
        return;
    }
    if (low_battery) {
        close_all_streams(true, "low_battery");
        stop_local_capture(true);
        /* No call can follow this sleep (no timer is armed), and the USB wake that ends it would find the flag
         * still set and start calling on the charger: whoever plugs the stick in has found it (ADR-034). */
        find_stop("critical battery");
    }

    if (is_external_powered()) {
        ESP_LOGI(TAG, "skip deep sleep while charging or USB powered");
        restart_deep_sleep_timer();
        return;
    }

    bool charging = false;
    bool usb_powered = false;
    esp_err_t power_err = board_battery_charging(&charging);
    if (power_err == ESP_OK) {
        power_err = board_usb_powered(&usb_powered);
    }
    if (power_err == ESP_OK && (charging || usb_powered)) {
        s_battery_charging = charging;
        s_usb_powered = usb_powered;
        ESP_LOGI(TAG, "skip deep sleep after fresh power check charging=%d usb=%d",
                 charging, usb_powered);
        restart_deep_sleep_timer();
        return;
    }

    if (!low_battery && gpio_get_level(s_buttons[0].gpio) == 0) {
        ESP_LOGI(TAG, "skip deep sleep: talk button is pressed");
        restart_deep_sleep_timer();
        return;
    }

    const bool connected = voice_ble_is_connected();
    ESP_LOGI(TAG, "entering deep sleep low_battery=%d connected=%d", low_battery, connected);
    release_recording_pm_locks();
    ESP_ERROR_CHECK_WITHOUT_ABORT(ui_status_set_brightness(0));
    ui_status_prepare_deep_sleep();
    esp_err_t err = board_prepare_deep_sleep(low_battery);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "deep sleep aborted: %s", esp_err_to_name(err));
        restart_deep_sleep_timer();
        return;
    }

    wifi_link_shutdown(); /* the radio is not left on across deep sleep (ADR-035) */
    store_close_open(); /* a low-battery stop already committed it; this is the safety net */
    if (!low_battery) {
        /* After board_prepare_deep_sleep, which clears every wake source, and
         * after the commit above, which can add a message. */
        arm_timer_wake();
    }
    s_boot_trace.slept_connected = connected;
    s_boot_trace.slept_low_battery = low_battery;
    s_boot_trace.slept_uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    ESP_LOGI(TAG, "deep sleep go");
    esp_deep_sleep_start();
}

static void queue_app_event(app_event_type_t type)
{
    if (s_app_event_queue) {
        app_event_t event = {.type = type};
        (void)xQueueSend(s_app_event_queue, &event, 0);
    }
}

static void queue_app_event_with_ota(app_event_type_t type, uint32_t written, uint32_t size)
{
    if (s_app_event_queue) {
        app_event_t event = {.type = type, .written = written, .size = size};
        (void)xQueueSend(s_app_event_queue, &event, 0);
    }
}

static void queue_app_event_from_isr(app_event_type_t type, BaseType_t *high_task_woken)
{
    if (s_app_event_queue) {
        app_event_t event = {.type = type};
        (void)xQueueSendFromISR(s_app_event_queue, &event, high_task_woken);
    }
}

static void queue_button_event(app_event_type_t type, uint32_t button)
{
    if (s_app_event_queue) {
        app_event_t event = {
            .type = type,
            .button = button,
            .timestamp_ms = (uint32_t)now_timestamp_ms(),
        };
        (void)xQueueSend(s_app_event_queue, &event, 0);
    }
}

static void button_down_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    const uint32_t button = (uint32_t)(uintptr_t)usr_data;
    if (button == 0) {
        s_primary_down_seen = true;
    } else if (button == 1) {
        s_secondary_down_seen = true;
    }
#if CONFIG_IDF_TARGET_ESP32C3
    if (!s_button_pm_locked[button]) {
        esp_err_t err = esp_pm_lock_acquire(s_button_no_light_sleep);
        s_button_pm_locked[button] = err == ESP_OK;
    }
#endif
    queue_button_event(APP_EVENT_BUTTON_DOWN, button);
}

static void button_up_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    const uint32_t button = (uint32_t)(uintptr_t)usr_data;
#if CONFIG_IDF_TARGET_ESP32C3
    if (s_button_pm_locked[button]) {
        esp_err_t err = esp_pm_lock_release(s_button_no_light_sleep);
        s_button_pm_locked[button] = err != ESP_OK;
    }
#endif
    queue_button_event(APP_EVENT_BUTTON_UP, button);
}

/* primary reached CONFIG_VOICE_STICK_HOLD_MS while still down (registered for button 0 only). */
static void button_long_cb(void *button_handle, void *usr_data)
{
    (void)button_handle;
    queue_button_event(APP_EVENT_BUTTON_LONG, (uint32_t)(uintptr_t)usr_data);
}

static void ble_connection_cb(bool connected)
{
    queue_app_event(connected ? APP_EVENT_BLE_CONNECTED : APP_EVENT_BLE_DISCONNECTED);
}

static void ble_pairing_cb(bool open)
{
    queue_app_event(open ? APP_EVENT_PAIRING_OPENED : APP_EVENT_PAIRING_CLOSED);
}

static void ble_control_cb(const char *json)
{
    if (!s_app_event_queue || !json) {
        return;
    }
    char *copy = strdup(json);
    if (!copy) {
        ESP_LOGW(TAG, "drop control rpc: out of memory");
        return;
    }
    app_event_t event = {
        .type = APP_EVENT_CONTROL_RPC,
        .json = copy,
    };
    if (xQueueSend(s_app_event_queue, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "drop control rpc: event queue full");
        free(copy);
    }
}

static void ble_ota_cb(voice_ble_ota_event_t event, uint32_t written, uint32_t size)
{
    switch (event) {
    case VOICE_BLE_OTA_EVENT_BEGIN:
        queue_app_event_with_ota(APP_EVENT_OTA_BEGIN, written, size);
        break;
    case VOICE_BLE_OTA_EVENT_PROGRESS:
        queue_app_event_with_ota(APP_EVENT_OTA_PROGRESS, written, size);
        break;
    case VOICE_BLE_OTA_EVENT_DONE:
        queue_app_event_with_ota(APP_EVENT_OTA_DONE, written, size);
        break;
    case VOICE_BLE_OTA_EVENT_ERROR:
    case VOICE_BLE_OTA_EVENT_ABORT:
        queue_app_event(APP_EVENT_OTA_END);
        break;
    }
}

static void app_event_task(void *arg)
{
    (void)arg;
    app_event_t event;
    /* Events queue up until app_main is done: a press handled earlier would
     * meet default settings (trigger off) and no store or audio pipeline. */
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    while (true) {
        TickType_t wait = portMAX_DELAY;
        if (s_imu_stream.active) {
            const int64_t now = esp_timer_get_time();
            if (now >= s_imu_stream.lease_until_us || !voice_ble_is_connected()) {
                ESP_LOGI(TAG, "imu stream id=%u lease expired", s_imu_stream.stream_id);
                close_imu_stream(voice_ble_is_connected(), "lease_expired");
            } else {
                if (now >= s_imu_stream.next_sample_us) {
                    uint8_t samples[12];
                    const size_t sample_bytes = s_imu_stream.include_gyro ? 12 : 6;
                    if (s_imu->read_samples(s_imu_stream.include_gyro, samples)) {
                        (void)voice_ble_send_imu(s_imu_stream.stream_id, s_imu_stream.seq++,
                                                 (uint32_t)((uint64_t)now / 1000ULL),
                                                 samples, sample_bytes);
                    }
                    s_imu_stream.next_sample_us = now + s_imu_stream.sample_period_us;
                }
                const int64_t remaining = s_imu_stream.next_sample_us - esp_timer_get_time();
                wait = remaining > 0 ? pdMS_TO_TICKS((remaining + 999) / 1000) : 0;
            }
        }
        if (s_fast_downlink_until_us > 0) {
            const int64_t now = esp_timer_get_time();
            if (now >= s_fast_downlink_until_us || !voice_ble_is_connected() ||
                (!s_app_controls_nop && (s_audio_stream.capturing || s_imu_stream.active)) ||
                (s_app_controls_nop && (!voice_ble_is_ready() ||
                 voice_ble_stream_unsubscriptions() != s_nop_subscription_epoch)) || s_ota_updating || voice_ble_ota_is_active()) {
                stop_fast_downlink_window();
            } else {
                if (now >= s_fast_downlink_next_nop_us) {
                    const uint32_t now_ms = (uint32_t)((uint64_t)now / 1000ULL);
                    const uint32_t since_tx_ms = now_ms - voice_ble_last_tx_ms();
                    if (since_tx_ms >= s_nop_interval_ms) {
                        (void)voice_ble_send_nop();
                        s_fast_downlink_next_nop_us = now + s_nop_interval_ms * 1000LL;
                    } else {
                        const int64_t defer_us =
                            (int64_t)(s_nop_interval_ms - since_tx_ms) * 1000LL;
                        s_fast_downlink_next_nop_us = now + defer_us;
                    }
                }
                const int64_t remaining = s_fast_downlink_next_nop_us - esp_timer_get_time();
                TickType_t nop_wait = remaining > 0 ? pdMS_TO_TICKS((remaining + 999) / 1000) : 0;
                if (nop_wait == 0 && remaining > 0) {
                    nop_wait = 1;
                }
                if (nop_wait < wait) {
                    wait = nop_wait;
                }
            }
        }
        if (s_store_read.active) {
            const TickType_t read_wait = pump_store_read();
            if (read_wait < wait) {
                wait = read_wait;
            }
        }

        if (xQueueReceive(s_app_event_queue, &event, wait) != pdTRUE) {
            continue;
        }

        switch (event.type) {
        case APP_EVENT_BUTTON_DOWN:
        case APP_EVENT_BUTTON_UP:
            handle_button_event(&event);
            break;
        case APP_EVENT_BUTTON_LONG:
            handle_primary_long();
            break;
        case APP_EVENT_CONTROL_RPC:
            handle_control_rpc(event.json);
            free(event.json);
            break;
        case APP_EVENT_BLE_CONNECTED:
            ui_status_set_link(voice_ble_is_connected());
            s_battery_reported = false;
            s_handshake_window_open = true;
            if (s_handshake_timer) {
                (void)esp_timer_stop(s_handshake_timer);
                (void)esp_timer_start_once(s_handshake_timer, HANDSHAKE_WINDOW_TIMEOUT_US);
            }
            reset_runtime_state(false, NULL);
            note_activity();
            if (voice_ble_is_connected()) {
                ui_status_flash_connected();
                if (!local_capture_busy()) { /* the microphone would record it */
                    (void)sound_play(SOUND_LINK);
                }
            }
            break;
        case APP_EVENT_BLE_DISCONNECTED:
            ui_status_set_link(voice_ble_is_connected());
            s_ota_updating = false;
            s_battery_reported = false;
            s_handshake_window_open = false;
            if (s_handshake_timer) {
                (void)esp_timer_stop(s_handshake_timer);
            }
            release_ota_pm_locks();
            /* A transfer cut by the drop already says so (transfer_aborted); the link chirp is for a quiet one. */
            const bool was_reading = s_store_read.active;
            reset_runtime_state(false, NULL);
            sound_loop_stop(0); /* also the purr's grace period after the last message */
            if (!was_reading && !local_capture_busy()) { /* the microphone would record it */
                (void)sound_play(SOUND_LINK);
            }
            /* Advertising, or the recording screen of a local capture. */
            render_display_state();
            break;
        case APP_EVENT_PAIRING_OPENED:
            end_options();
            s_pairing_open = true;
            reset_runtime_state(false, NULL);
            note_activity();
            ui_status_set_pairing(voice_ble_device_name());
            break;
        case APP_EVENT_PAIRING_CLOSED:
            s_pairing_open = false;
            render_display_state();
            break;
        case APP_EVENT_POWER_IRQ:
            board_power_events_rearm();
            /* fall through */
        case APP_EVENT_BATTERY_REFRESH:
            update_battery_status();
            break;
        case APP_EVENT_INACTIVITY_TIMEOUT:
            if (!s_audio_stream.capturing && !local_capture_busy() && !s_imu_stream.active &&
                !s_ota_updating) {
                if (!s_display_dimmed) {
                    esp_err_t err = ui_status_set_brightness(DISPLAY_DIM_BRIGHTNESS);
                    if (err == ESP_OK) {
                        s_display_dimmed = true;
                        ui_status_set_idle_dimmed(true);
                        ESP_LOGI(TAG, "display dimmed after inactivity");
                    }
                }
            }
            break;
        case APP_EVENT_HANDSHAKE_TIMEOUT:
            s_handshake_window_open = false;
            update_ble_link_speed();
            break;
        case APP_EVENT_ENTER_DEEP_SLEEP:
            enter_deep_sleep(false);
            break;
        case APP_EVENT_OTA_BEGIN:
            end_options();
            s_ota_updating = true;
            close_all_streams(true, "ota");
            stop_local_capture(true);
            store_close_open(); /* the reboot after the update must find no open message */
            stop_fast_downlink_window();
            if (acquire_ota_pm_locks() != ESP_OK) {
                ESP_LOGW(TAG, "acquire OTA pm lock failed");
            }
            note_activity();
            ui_status_set_ota_progress(event.written, event.size);
            break;
        case APP_EVENT_OTA_PROGRESS:
            s_ota_updating = true;
            ui_status_set_ota_progress(event.written, event.size);
            break;
        case APP_EVENT_OTA_DONE:
            ui_status_set_ota_rebooting();
            break;
        case APP_EVENT_OTA_END:
            s_ota_updating = false;
            release_ota_pm_locks();
            s_display_scene = DISPLAY_SCENE_IDLE;
            s_display_text[0] = '\0';
            note_activity();
            render_display_state();
            break;
        case APP_EVENT_LOCAL_CAPTURE_DONE:
            handle_local_capture_done(&event.stats);
            break;
        case APP_EVENT_LOCAL_CAPTURE_CUT:
            /* The store took its last frame: end the recording here. */
            if (s_local_capture.capturing) {
                ESP_LOGW(TAG, "local capture id=%u cut: store %s", s_local_capture.stream_id,
                         store_result_name(s_local_store.cut));
                stop_local_capture(false);
            }
            break;
        case APP_EVENT_WAKE_PRESS:
            handle_wake_press(event.button);
            break;
        case APP_EVENT_FIND_CALL:
            if (find_is_on()) {
                find_call();
            }
            break;
        case APP_EVENT_OPTIONS_TIMEOUT:
            if (s_options_open) {
                ESP_LOGI(TAG, "options: closed after the timeout");
                end_options();
                render_display_state();
            }
            break;
        }
    }
}

static esp_err_t init_gpio_button(gpio_num_t gpio_num, button_handle_t *button)
{
    const button_config_t button_config = {0};
    const button_gpio_config_t gpio_config = {
        .gpio_num = gpio_num,
        .active_level = 0,
        .enable_power_save = true,
    };
    return iot_button_new_gpio_device(&button_config, &gpio_config, button);
}

static esp_err_t init_buttons(void)
{
    s_app_event_queue = xQueueCreate(16, sizeof(app_event_t));
    if (!s_app_event_queue) {
        return ESP_ERR_NO_MEM;
    }

    s_button_count = board_buttons(&s_buttons);
    if (s_button_count == 0 || s_button_count > MAX_BUTTONS) {
        return ESP_ERR_INVALID_SIZE;
    }

    s_buttons_mask = 0;
    for (size_t i = 0; i < s_button_count; ++i) {
        esp_err_t err = init_gpio_button(s_buttons[i].gpio, &s_button_handles[i]);
        if (err != ESP_OK) {
            return err;
        }
        if (gpio_get_level(s_buttons[i].gpio) == 0) {
            s_buttons_mask |= (1u << i);
        }
        void *index = (void *)(uintptr_t)i;
        err = iot_button_register_cb(s_button_handles[i], BUTTON_PRESS_DOWN, NULL,
                                     button_down_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        err = iot_button_register_cb(s_button_handles[i], BUTTON_PRESS_UP, NULL,
                                     button_up_cb, index);
        if (err != ESP_OK) {
            return err;
        }
        if (i == 0) {
            /* The hold that starts a local recording (local_trigger hold, ADR-028). */
            button_event_args_t hold = {.long_press = {.press_time = CONFIG_VOICE_STICK_HOLD_MS}};
            err = iot_button_register_cb(s_button_handles[i], BUTTON_LONG_PRESS_START, &hold,
                                         button_long_cb, index);
            if (err != ESP_OK) {
                return err;
            }
        }
    }

    BaseType_t ok = xTaskCreate(app_event_task, "app_event_task", 5120,
                                NULL, 6, &s_app_event_task);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

static void inactivity_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_INACTIVITY_TIMEOUT);
}

static esp_err_t init_inactivity_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = inactivity_timer_cb,
        .name = "inactivity",
    };
    return esp_timer_create(&timer_args, &s_inactivity_timer);
}

static void handshake_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_HANDSHAKE_TIMEOUT);
}

static esp_err_t init_handshake_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = handshake_timer_cb,
        .name = "handshake",
    };
    return esp_timer_create(&timer_args, &s_handshake_timer);
}

static void deep_sleep_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_ENTER_DEEP_SLEEP);
}

static esp_err_t init_deep_sleep_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = deep_sleep_timer_cb,
        .name = "deep_sleep",
    };
    return esp_timer_create(&timer_args, &s_deep_sleep_timer);
}

static void options_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_OPTIONS_TIMEOUT);
}

static esp_err_t init_options_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = options_timer_cb,
        .name = "options",
    };
    return esp_timer_create(&timer_args, &s_options_timer);
}

static void find_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_FIND_CALL);
}

/* Created, not started: find_begin starts it. */
static esp_err_t init_find_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = find_timer_cb,
        .name = "find",
        .skip_unhandled_events = true,
    };
    return esp_timer_create(&timer_args, &s_find_timer);
}

static void battery_refresh_timer_cb(void *arg)
{
    (void)arg;
    queue_app_event(APP_EVENT_BATTERY_REFRESH);
}

static esp_err_t init_battery_refresh_timer(void)
{
    const esp_timer_create_args_t timer_args = {
        .callback = battery_refresh_timer_cb,
        .name = "battery_refresh",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_battery_refresh_timer);
    if (err != ESP_OK) {
        return err;
    }
    return esp_timer_start_periodic(s_battery_refresh_timer, BATTERY_REFRESH_FALLBACK_US);
}

static void IRAM_ATTR power_event_cb(void)
{
    if (!xPortInIsrContext()) {
        queue_app_event(APP_EVENT_POWER_IRQ);
        return;
    }
    BaseType_t high_task_woken = pdFALSE;
    queue_app_event_from_isr(APP_EVENT_POWER_IRQ, &high_task_woken);
    if (high_task_woken) {
        portYIELD_FROM_ISR();
    }
}

static void update_battery_status(void)
{
    int level = 0;
    bool charging = false;
    bool usb_powered = false;
    esp_err_t err = board_battery_level(&level);
    if (err == ESP_OK) {
        err = board_battery_charging(&charging);
    }
    if (err == ESP_OK) {
        err = board_usb_powered(&usb_powered);
    }
    if (err == ESP_OK) {
        if (level < 0) {
            level = 0;
        } else if (level > 100) {
            level = 100;
        }
        const bool external_power_changed = !s_battery_valid ||
                                            (charging != s_battery_charging) ||
                                            (usb_powered != s_usb_powered);
        s_battery_valid = true;
        s_battery_percent = level;
        s_battery_charging = charging;
        s_usb_powered = usb_powered;
        ui_status_set_battery(level, charging, usb_powered);

        if (voice_ble_control_ready() &&
            (!s_battery_reported || level != s_last_reported_percent ||
             charging != s_last_reported_charging || usb_powered != s_last_reported_usb)) {
            char data[96];
            snprintf(data, sizeof(data),
                     "{\"percent\":%d,\"charging\":%s,\"usb_powered\":%s}",
                     level, charging ? "true" : "false", usb_powered ? "true" : "false");
            if (voice_ble_send_event("battery.changed", now_timestamp_ms(), data) == ESP_OK) {
                s_battery_reported = true;
                s_last_reported_percent = level;
                s_last_reported_charging = charging;
                s_last_reported_usb = usb_powered;
            }
        }

        if (external_power_changed) {
            ESP_LOGI(TAG, "power source changed charging=%d usb=%d", charging, usb_powered);
            restart_deep_sleep_timer();
        }
    } else {
        ESP_LOGW(TAG, "battery read failed: %s", esp_err_to_name(err));
    }

    if (!is_external_powered() && board_battery_critical()) {
        ESP_LOGW(TAG, "battery critical, sleeping until USB is connected");
        ui_status_set_error("Battery low");
        enter_deep_sleep(true);
    }
}

void app_main(void)
{
    const uint32_t wake_causes = esp_sleep_get_wakeup_causes();
    s_reset_reason = esp_reset_reason();
    s_wake_causes = wake_causes;
    if (s_boot_trace.magic != BOOT_TRACE_MAGIC) {
        memset(&s_boot_trace, 0, sizeof(s_boot_trace));
        s_boot_trace.magic = BOOT_TRACE_MAGIC;
    }
    s_boot_trace.boots++;
    if (s_reset_reason != ESP_RST_DEEPSLEEP) {
        s_boot_trace.last_reset = s_reset_reason;
    }
    ESP_LOGI(TAG, "boot reset_reason=%d wakeup_causes=0x%" PRIx32 " boots=%" PRIu32 " last_reset=%" PRId32
             " last sleep: connected=%u low_battery=%u after %" PRIu32 " s",
             s_reset_reason, wake_causes, s_boot_trace.boots, s_boot_trace.last_reset,
             s_boot_trace.slept_connected, s_boot_trace.slept_low_battery, s_boot_trace.slept_uptime_s);
    /* Find my stick (ADR-034): RTC memory is garbage after a power loss, and a power-on reset (the stick was switched
     * on by hand) or a button wake means the stick was found. */
    if (s_find.magic != FIND_STATE_MAGIC || s_find.on > 1 || s_reset_reason == ESP_RST_POWERON) {
        s_find.magic = FIND_STATE_MAGIC;
        s_find.on = 0;
    }
    if (find_is_on() && (wake_causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) != 0) {
        s_find.on = 0;
        ESP_LOGI(TAG, "find: off (a button woke the stick)");
    }
    /* A button wins over the timer when both fired. */
    s_sync_wake = (wake_causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) != 0 &&
                  (wake_causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) == 0;

    ESP_ERROR_CHECK(init_power_management());
    ESP_ERROR_CHECK(board_init());
    s_imu = board_imu();
    ESP_ERROR_CHECK(ui_status_init());
    if (s_sync_wake) {
        /* Nobody is looking: no backlight until a button says otherwise. */
        if (ui_status_set_brightness(0) == ESP_OK) {
            s_display_dimmed = true;
        }
        ESP_LOGI(TAG, "%s wake: screen dark, advertising for %d s without a host",
                 find_is_on() ? "find" : "sync",
                 find_is_on() ? CONFIG_VOICE_STICK_FIND_WAKE_AWAKE_S : CONFIG_VOICE_STICK_SYNC_WAKE_ADVERTISE_S);
    }
    ESP_ERROR_CHECK(init_inactivity_timer());
    ESP_ERROR_CHECK(init_handshake_timer());
    ESP_ERROR_CHECK(init_deep_sleep_timer());
    ESP_ERROR_CHECK(init_options_timer());
    ESP_ERROR_CHECK(init_find_timer());
    note_activity();
    voice_ble_set_connection_callback(ble_connection_cb);
    voice_ble_set_pairing_callback(ble_pairing_cb);
    voice_ble_set_control_callback(ble_control_cb);
    voice_ble_set_ota_callback(ble_ota_cb);
    ESP_ERROR_CHECK(init_buttons());
#if SOC_PM_SUPPORT_EXT1_WAKEUP
    if ((wake_causes & BIT(ESP_SLEEP_WAKEUP_EXT1)) != 0) {
        s_wake_ext1_status = esp_sleep_get_ext1_wakeup_status();
    }
    s_woken_by_primary = (s_wake_ext1_status & (1ULL << s_buttons[0].gpio)) != 0;
    s_woken_by_secondary = s_button_count > 1 && (s_wake_ext1_status & (1ULL << s_buttons[1].gpio)) != 0;
#endif

    esp_err_t err = voice_ble_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BLE init failed: %s", esp_err_to_name(err));
        ui_status_set_error("BLE init failed");
    } else {
        ui_status_set_device_name(voice_ble_device_name());
    }

    /* After voice_ble_init, which initialises NVS; defaults when it failed. */
    (void)settings_load(&s_settings);
    /* Also needs NVS (the message id counter). Without a store the stick runs
     * on and refuses local recordings. */
    if (store_init() != ESP_OK) {
        ui_status_set_error("Storage error");
    } else {
        refresh_queued_flag(); /* messages kept across a reboot or a deep sleep */
    }
    ESP_LOGI(TAG, "after store init: main stack free=%u, internal heap free=%u largest=%u",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    esp_err_t sound_err = sound_init();
    if (sound_err == ESP_OK) {
        (void)sound_set_volume(s_settings.volume);
    } else if (sound_err != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGE(TAG, "sound init failed: %s", esp_err_to_name(sound_err));
    }

    esp_err_t audio_err = audio_pipeline_init();
    if (audio_err != ESP_OK) {
        ESP_LOGE(TAG, "audio init failed: %s", esp_err_to_name(audio_err));
        ui_status_set_error("Audio init failed");
    }

    if (err == ESP_OK && !s_pairing_open) {
        show_unlinked_screen();
    }
    ESP_LOGI(TAG, "Voice Stick booted (Protocol v%d)", VOICE_BLE_PROTOCOL_VERSION);

    update_battery_status();
    if (find_is_on()) {
        /* The screen was left dark above (a find wake) or is lit as on any boot; it lights only on a find wake
         * with a battery that is known and at or above the limit. Below it, or unread, it stays dark. */
        const bool dark = find_screen_dark(s_battery_valid, s_battery_percent,
                                           CONFIG_VOICE_STICK_FIND_SCREEN_MIN_PERCENT);
        if (s_sync_wake && !dark && ui_status_set_brightness(DISPLAY_ACTIVE_BRIGHTNESS) == ESP_OK) {
            s_display_dimmed = false;
            ui_status_set_idle_dimmed(false);
        } else if (!s_sync_wake && dark && !is_external_powered() && ui_status_set_brightness(0) == ESP_OK) {
            s_display_dimmed = true; /* a reset in the middle of a find, on a low battery */
        }
        ESP_LOGI(TAG, "find: on at boot, battery %d%%, screen %s", s_battery_valid ? s_battery_percent : -1,
                 s_display_dimmed ? "dark" : "lit");
        find_begin();
    }
    ESP_ERROR_CHECK(init_battery_refresh_timer());
    ESP_ERROR_CHECK(board_power_events_init(power_event_cb));

#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
    const esp_pm_config_t pm_config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = CONFIG_XTAL_FREQ,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_config));
    s_light_sleep = true;
#endif

    if (s_woken_by_primary) {
        /* Queued behind any press the driver reported during boot. */
        queue_button_event(APP_EVENT_WAKE_PRESS, 0);
    } else if (s_woken_by_secondary) {
        queue_button_event(APP_EVENT_WAKE_PRESS, 1);
    }
    ESP_LOGI(TAG, "app ready: handling events");
    xTaskNotifyGive(s_app_event_task);
}
