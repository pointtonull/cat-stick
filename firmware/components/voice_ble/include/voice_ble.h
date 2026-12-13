#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

#define VOICE_BLE_DEVICE_NAME_PREFIX "VS"
#define VOICE_BLE_PROTOCOL_VERSION 2
#define VOICE_BLE_MAX_CONTROL_MESSAGE_BYTES 1024

/* Protocol v2 frame types */
#define VOICE_BLE_TYPE_NOP           0x00
#define VOICE_BLE_TYPE_AUDIO_IN      0x01
#define VOICE_BLE_TYPE_AUDIO_OUT     0x02
#define VOICE_BLE_TYPE_IMU           0x03
#define VOICE_BLE_TYPE_INPUT         0x04
#define VOICE_BLE_TYPE_STORE_DATA    0x05 /* fork: a stored message read by store.read */
#define VOICE_BLE_TYPE_CONTROL_JSON  0x10
#define VOICE_BLE_TYPE_CONTROL_CHUNK 0x1F

/* Audio stream flags */
#define VOICE_BLE_FLAG_START 0x01
#define VOICE_BLE_FLAG_END   0x02
#define VOICE_BLE_FLAG_FLUSH 0x04

/* OTA v1 frame types (unchanged for upgrade compatibility) */
#define VOICE_BLE_OTA_TYPE_BEGIN 0x20
#define VOICE_BLE_OTA_TYPE_DATA  0x21
#define VOICE_BLE_OTA_TYPE_END   0x22
#define VOICE_BLE_OTA_TYPE_ABORT 0x23
#define VOICE_BLE_OTA_TYPE_STATE 0x30

typedef void (*voice_ble_connection_cb_t)(bool connected);
typedef void (*voice_ble_pairing_cb_t)(bool open);
typedef void (*voice_ble_control_cb_t)(const char *json);
typedef void (*voice_ble_stream_rx_cb_t)(const uint8_t *data, size_t len);

typedef enum {
    VOICE_BLE_OTA_EVENT_BEGIN,
    VOICE_BLE_OTA_EVENT_PROGRESS,
    VOICE_BLE_OTA_EVENT_DONE,
    VOICE_BLE_OTA_EVENT_ERROR,
    VOICE_BLE_OTA_EVENT_ABORT,
} voice_ble_ota_event_t;

typedef void (*voice_ble_ota_cb_t)(voice_ble_ota_event_t event,
                                   uint32_t written,
                                   uint32_t size);

esp_err_t voice_ble_init(void);
void voice_ble_set_connection_callback(voice_ble_connection_cb_t callback);
void voice_ble_set_pairing_callback(voice_ble_pairing_cb_t callback);
void voice_ble_open_pairing(void);
void voice_ble_set_control_callback(voice_ble_control_cb_t callback);
void voice_ble_set_stream_rx_callback(voice_ble_stream_rx_cb_t callback);
void voice_ble_set_ota_callback(voice_ble_ota_cb_t callback);

const char *voice_ble_device_id(void);
const char *voice_ble_device_name(void);
const char *voice_ble_device_uuid(void);

/* Whether a stored message waits for the host (VoiceStick ADR-031). The advert carries it as manufacturer data
 * (company 0xFFFF, one byte: 1 queued, 0 none), so a host that keeps scanning knows to connect at once. Starts
 * the advert on air again when the value changes. */
void voice_ble_set_queued(bool queued);

bool voice_ble_is_connected(void);
/* A host owns this stick (it paired, and the pairing is kept): the screen says what to do with no link by it. */
bool voice_ble_has_owner(void);
bool voice_ble_has_active_link(void);
bool voice_ble_control_ready(void);
unsigned voice_ble_stream_unsubscriptions(void);
bool voice_ble_is_ready(void);
bool voice_ble_ota_is_active(void);

/* Control plane (JSON-RPC responses and events on control_tx, auto-chunked via 0x1F) */
esp_err_t voice_ble_send_control_json(const char *json);
esp_err_t voice_ble_send_event(const char *event_name, uint64_t timestamp_ms, const char *data_json);

/* Stream plane (binary frames on stream_tx) */
esp_err_t voice_ble_send_audio(uint16_t stream_id, uint32_t seq, uint32_t timestamp_ms,
                               uint8_t flags, const uint8_t *payload, size_t len);
esp_err_t voice_ble_send_imu(uint16_t stream_id, uint16_t seq, uint32_t timestamp_ms,
                             const uint8_t *samples, size_t sample_bytes);
esp_err_t voice_ble_send_input(uint16_t stream_id, uint16_t seq, uint32_t timestamp_ms,
                               uint32_t buttons_mask);
esp_err_t voice_ble_send_nop(void);
/* One slice of a stored message (store.read, VoiceStick ADR-006): 20-byte header
 * (stream id, flags START/END, message id, offset, length), then the bytes.
 * ESP_ERR_NO_MEM when the link is congested: send the same slice again later. */
esp_err_t voice_ble_send_store_data(uint16_t stream_id, uint8_t flags, uint32_t message_id, uint32_t offset,
                                    const uint8_t *payload, size_t len);
/* The most bytes one store_data frame carries on this link, 0 when not connected. */
size_t voice_ble_store_payload_max(void);
uint32_t voice_ble_last_tx_ms(void);

/* BLE link parameter management */
esp_err_t voice_ble_request_fast_interval(void);
esp_err_t voice_ble_request_slow_interval(void);
void voice_ble_check_fast_interval(void);
/* Slave latency of the normal link (0-30): Kconfig's value at boot; a change, kept in RAM until reboot, applies from
 * the next normal-interval request, which every new link makes 3 s after it connects. */
unsigned voice_ble_slave_latency(void);
void voice_ble_set_slave_latency(unsigned latency);
/* What the stick asks for 3 s after a link comes up (test knob, kept in RAM until reboot, ADR-020): the build's Kconfig
 * range (25-37 units, 31.25-46.25 ms, on the StickS3), nothing at all, or 30-45 ms. A change applies from the next link's
 * request. */
#define VOICE_BLE_NORMAL_LINK_DEFAULT 0
#define VOICE_BLE_NORMAL_LINK_SKIP 1
#define VOICE_BLE_NORMAL_LINK_WIDE 2
unsigned voice_ble_normal_link(void);
void voice_ble_set_normal_link(unsigned mode);
/* What the stick asks for while a store.read runs (RAM until reboot, VoiceStick ADR-031), in 1.25 ms units: 0 the
 * original 12-24 (15-30 ms), 1 12-12 (15 ms), 2 12-18 (15-22.5 ms), 3 6-12 (7.5-15 ms), 4 (the default) as 3, except
 * that a link no request has touched yet, and that already runs at 15 ms or faster (the Mac starts every link at
 * 10 ms), is left as it is. The Mac picks the top of a range and honours one that breaks Apple's "max >= min + 15 ms"
 * rule. A change applies from the next fast request. */
#define VOICE_BLE_FAST_LINK_KEEP 4
#define VOICE_BLE_FAST_LINK_MAX 4
#define VOICE_BLE_FAST_LINK_DEFAULT VOICE_BLE_FAST_LINK_KEEP
unsigned voice_ble_fast_link(void);
void voice_ble_set_fast_link(unsigned mode);
/* Link journal (ADR-031): `voice_ble_journal_note` adds an event of the current link (tag letters in voice_ble.c, plus
 * the app's S and E for a store.read's start and end), `voice_ble_journal_format` prints the last 16 as
 * "<ms after link-up><tag><a>,<b>,<c>;...", and `voice_ble_link_info` reads what the link runs at now (interval and
 * timeout in 1.25 ms and 10 ms units, PHY 1 = 1M, 2 = 2M, 3 = coded, 0xFF unknown). */
typedef struct {
    bool connected;
    uint16_t itvl, latency, timeout, mtu;
    uint8_t tx_phy, rx_phy;
    uint32_t up_ms;
} voice_ble_link_info_t;
void voice_ble_journal_note(char tag, uint16_t a, uint16_t b, uint16_t c);
void voice_ble_journal_format(char *out, size_t size);
void voice_ble_link_info(voice_ble_link_info_t *info);
/* The controller's modem sleep between radio events: on at boot; a change is kept in RAM until reboot (ADR-020). */
bool voice_ble_modem_sleep(void);
esp_err_t voice_ble_set_modem_sleep(bool enable);
