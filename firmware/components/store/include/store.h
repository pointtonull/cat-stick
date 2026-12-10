#pragma once

/* The flash message store (VoiceStick ADR-005): LittleFS on the `storage`
 * partition, mounted at STORE_BASE_PATH, one file per recorded message. The
 * file format, the commit and the boot salvage are in store_core.h.
 *
 * One message is open at a time. store_begin and store_finish/discard run on
 * the app task, store_append on the audio tx task; a mutex orders them. */

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "store_core.h"

#define STORE_BASE_PATH "/store"

typedef struct {
    bool mounted;
    uint32_t messages;      /* committed message files */
    uint64_t message_bytes; /* their total size */
    uint64_t capacity;      /* bytes the store may use (the partition, or the Kconfig limit) */
    uint64_t used;          /* bytes LittleFS has allocated */
    uint32_t next_id;
    bool full;              /* too little room to start a message: deleting synced ones frees it */
} store_status_t;

typedef struct {
    uint32_t id;
    uint16_t flags;  /* STORE_FLAG_* */
    uint32_t frames;
    uint64_t bytes;  /* the file size, trailer included */
} store_message_t;

/* Mounts the store (formatting a partition that holds no LittleFS at all, never
 * one that does), commits the messages a reset left open, and loads the id
 * counter. Needs NVS. Logs what it found; the app runs on without a store
 * when it fails, and every store_begin then answers STORE_NOT_READY. */
esp_err_t store_init(void);
bool store_ready(void);
store_result_t store_status(store_status_t *out);

/* Opens a new message. STORE_FULL: too little room to start one;
 * STORE_NOT_READY: no store; STORE_IO: the file could not be created. */
store_result_t store_begin(uint16_t stream_id, uint32_t *id_out);
/* The gesture byte of the open message's trailer (protocol.md `gesture`): how the
 * recording was started. 0 is the default, nothing is changed when no message is open. */
#define STORE_GESTURE_NONE 0
#define STORE_GESTURE_HOLD 2
void store_set_gesture(uint8_t gesture);
/* One Opus frame. STORE_FULL / STORE_IO: not written, and nothing more will be
 * (the message keeps what it has); STORE_NOT_READY: no message is open. */
store_result_t store_append(uint32_t seq, const uint8_t *data, uint16_t len);
/* Commits the open message. STORE_EMPTY when it got no frame (no file stays). */
store_result_t store_finish(store_message_t *out);
/* Drops the open message: its recording never started. */
void store_discard(void);
/* Commits whatever message is open; for deep sleep and restart. Safe to call
 * any time, from any task. */
void store_close_open(void);

/* --- Sync (VoiceStick ADR-006); all on the app task, never while recording --- */

#define STORE_LIST_MAX 16

/* The committed messages above `after_id`, lowest id first, at most `max`
 * (capped at STORE_LIST_MAX); `more` when others follow. */
store_result_t store_list(uint32_t after_id, store_info_t *out, size_t max, size_t *count, bool *more);
store_result_t store_info(uint32_t id, store_info_t *out);
/* A read-only fd on committed message `id` and its size; -1 (errno ENOENT for
 * an unknown id) on failure. The caller closes it. */
int store_open_message(uint32_t id, uint64_t *size);
/* Deletes committed message `id` only when it is `bytes` long and its SHA-256
 * is `sha256`. STORE_MISMATCH or STORE_NOT_FOUND leave the store as it was. */
store_result_t store_delete(uint32_t id, uint64_t bytes, const uint8_t sha256[STORE_SHA256_LEN]);

const char *store_result_name(store_result_t r);
