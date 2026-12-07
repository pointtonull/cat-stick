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

const char *store_result_name(store_result_t r);
