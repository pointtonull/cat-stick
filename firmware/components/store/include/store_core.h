#pragma once

/* The message files of the flash store and the logic that writes, commits and
 * salvages them (VoiceStick ADR-005). Plain POSIX and no ESP-IDF header, so the
 * same code builds and runs on the host: scripts/test_store_core.py.
 *
 * A message is one file in the store directory:
 *   NNNNNNNN.tmp  while it records (the sync never reads it)
 *   NNNNNNNN.vsm  once committed, by a rename that never replaces a file
 * NNNNNNNN is the message id, eight decimal digits, never reused.
 *
 * File layout, little-endian. Nothing is ever rewritten in place (LittleFS
 * would copy the whole file from that point on), so what is known only at the
 * end goes into a trailer:
 *   header, STORE_HEADER_LEN bytes:
 *     0  "VSM1"   4  u8 version (1)   5  u8 header length (32)   6  u16 0
 *     8  u32 id   12 u16 stream id    14 u8 codec (1 = Opus)     15 u8 channels
 *     16 u32 sample rate              20 u16 frame ms            22 u16 0
 *     24 u32 uptime ms at start       28 u32 0
 *   one record per Opus frame: u16 payload length (1..1275), u16 frame seq (low
 *   16 bits; a gap means lost frames), the payload;
 *   trailer, last: u16 0, u16 body length (8), then the body:
 *     u16 flags (STORE_FLAG_*), u8 gesture (0 = none), u8 0, u32 frames.
 * A committed file always ends with its trailer, and `frames` counts its records. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STORE_MAGIC "VSM1"
#define STORE_FORMAT_VERSION 1
#define STORE_HEADER_LEN 32
#define STORE_RECORD_HEADER_LEN 4
#define STORE_TRAILER_BODY_LEN 8
#define STORE_TRAILER_LEN (STORE_RECORD_HEADER_LEN + STORE_TRAILER_BODY_LEN)
#define STORE_MAX_PAYLOAD 1275 /* the largest Opus packet */
#define STORE_MAX_ID 99999999u
#define STORE_EXT_DONE ".vsm"
#define STORE_EXT_TEMP ".tmp"
#define STORE_PATH_MAX 96

#define STORE_FLAG_RECOVERED 0x0001u   /* never closed (reset, power loss): committed at the next boot */
#define STORE_FLAG_FULL 0x0002u        /* cut short: the store ran out of room */
#define STORE_FLAG_WRITE_ERROR 0x0004u /* cut short: a write failed */

#define STORE_CODEC_OPUS 1

typedef enum {
    STORE_OK = 0,
    STORE_FULL,      /* no room: the record was not written, the message keeps what it has */
    STORE_IO,        /* a file operation failed (errno says which) */
    STORE_EXISTS,    /* the name is taken: nothing was replaced */
    STORE_EMPTY,     /* nothing was recorded: the temp file is gone, no message */
    STORE_NOT_READY, /* no store (not mounted, or no message open) */
    STORE_BAD_ARG,
    STORE_NOT_FOUND, /* no committed message with that id */
    STORE_MISMATCH,  /* the host's length or hash is not the file's: nothing was deleted */
} store_result_t;

typedef struct {
    uint32_t id;
    uint16_t stream_id;
    uint8_t codec;
    uint8_t channels;
    uint32_t sample_rate;
    uint16_t frame_ms;
    uint32_t started_ms;
} store_header_t;

typedef struct {
    uint16_t flags;
    uint8_t gesture;
    uint32_t frames;
} store_trailer_t;

void store_header_encode(const store_header_t *h, uint8_t out[STORE_HEADER_LEN]);
bool store_header_decode(const uint8_t in[STORE_HEADER_LEN], store_header_t *h);
void store_trailer_encode(const store_trailer_t *t, uint8_t out[STORE_TRAILER_LEN]);

/* "<dir>/<id as 8 digits><ext>"; false when it does not fit or the id is out of range. */
bool store_path(char *out, size_t size, const char *dir, uint32_t id, const char *ext);
/* The id of a name "NNNNNNNN<ext>", 0 when the name is anything else. */
uint32_t store_parse_name(const char *name, const char *ext);

typedef struct {
    int fd;              /* -1 when closed */
    const char *dir;     /* caller-owned, lives as long as the writer */
    uint32_t id;
    uint32_t records;
    uint64_t length;     /* header plus whole records */
    uint64_t budget;     /* the most bytes the file may hold, trailer included */
    uint32_t sync_every; /* records between fsyncs; 0 = only at commit */
    uint16_t flags;      /* STORE_FLAG_* for the trailer */
    uint8_t gesture;     /* for the trailer (the gestures task sets it) */
    bool failed;         /* a write failed: nothing more is appended */
} store_writer_t;

/* Creates <id>.tmp (never an existing one) and writes the header. STORE_EXISTS
 * when the temp or the committed name is taken, STORE_FULL when the budget
 * cannot hold the header, one record and the trailer. */
store_result_t store_writer_open(store_writer_t *w, const char *dir, const store_header_t *h,
                                 uint64_t budget, uint32_t sync_every);
/* Appends one frame. STORE_FULL leaves the file as it was and sets
 * STORE_FLAG_FULL; STORE_IO sets STORE_FLAG_WRITE_ERROR; after either nothing
 * more is appended. */
store_result_t store_writer_append(store_writer_t *w, uint16_t seq, const uint8_t *data, uint16_t len);
/* Ends the message and always closes the file: cuts a failed write back to the
 * last whole record, appends the trailer, fsyncs, then renames <id>.tmp to
 * <id>.vsm unless that name exists (STORE_EXISTS: the temp stays for the boot
 * salvage). No record: the temp is removed (STORE_EMPTY). */
store_result_t store_writer_commit(store_writer_t *w);
/* Closes and removes the temp file: the recording never started. */
void store_writer_discard(store_writer_t *w);
bool store_writer_is_open(const store_writer_t *w);

typedef struct {
    uint32_t messages;      /* committed files, salvaged ones included */
    uint64_t message_bytes; /* their size */
    uint32_t max_id;        /* the highest id in any of our names, 0 = none */
    uint32_t salvaged;      /* temp files committed */
    uint32_t removed;       /* temp files with no whole record or no valid header, deleted */
    uint32_t failed;        /* temp files left as they were (an error, or past the per-boot limit) */
    uint32_t other;         /* names that are not ours, left alone */
} store_scan_t;

/* --- Sync: list, read and delete committed messages (VoiceStick ADR-006) --- */

#define STORE_SHA256_LEN 32

typedef struct {
    uint32_t id;
    uint64_t bytes;      /* the file size */
    bool valid;          /* header and trailer parsed; the fields below are set only then */
    uint16_t flags;      /* STORE_FLAG_* */
    uint8_t gesture;
    uint32_t frames;
    uint32_t started_ms; /* uptime at the start: tells apart two messages with one id */
} store_info_t;

/* What a committed message's header and trailer say. STORE_NOT_FOUND when no
 * committed file has that id (a .tmp is never one). A file whose header or
 * trailer does not parse is STORE_OK with `valid` false: it can still be synced. */
store_result_t store_message_info(const char *dir, uint32_t id, store_info_t *out);

/* The ids of the committed messages above `after_id`, lowest first, at most
 * `max` of them; `more` is true when others above them were left out. */
store_result_t store_list_ids(const char *dir, uint32_t after_id, uint32_t *ids, size_t max, size_t *count,
                              bool *more);

/* A running hash; store.c backs it with SHA-256, the host test with a fake. */
typedef struct {
    void *ctx;
    bool (*update)(void *ctx, const uint8_t *data, size_t len);
    bool (*finish)(void *ctx, uint8_t digest[STORE_SHA256_LEN]);
} store_hasher_t;

/* Deletes committed message `id` only when the file is `bytes` long and the
 * hasher's digest of all of it is `digest`; otherwise STORE_MISMATCH and the
 * file stays. `buf` (any size) is the read buffer. */
store_result_t store_delete_checked(const char *dir, uint32_t id, uint64_t bytes,
                                    const uint8_t digest[STORE_SHA256_LEN], const store_hasher_t *hasher,
                                    uint8_t *buf, size_t buf_len);

/* Runs once at boot, before any writer: commits each temp file (cut to its last
 * whole record, trailer flag STORE_FLAG_RECOVERED unless it already had a
 * trailer; a fresh id when its committed name is taken), removes the ones with
 * no record or no valid header, and counts the committed messages. STORE_IO
 * when the directory cannot be read. */
store_result_t store_scan(const char *dir, store_scan_t *out);
