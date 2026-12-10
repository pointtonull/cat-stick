#include "store.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "sdkconfig.h"

#define STORE_PARTITION_LABEL "storage"
#define STORE_NVS_NAMESPACE "vs_store"
#define STORE_NVS_NEXT_ID "next"
#define STORE_FS_BLOCK 4096
/* A message starts only with this much room (about 27 s of audio) and stops
 * this far before the end, which LittleFS keeps for its own metadata. */
#define STORE_START_MIN_FREE (64u * 1024u)
#define STORE_STOP_RESERVE (32u * 1024u)
/* fsync every 32 frames: a reset loses at most about 1.9 s of audio. */
#define STORE_SYNC_EVERY 32
#define STORE_LOCK_MS 2000
/* The read buffer for the hash before a delete: one LittleFS block. */
#define STORE_HASH_BUF STORE_FS_BLOCK

static const char *TAG = "store";

static SemaphoreHandle_t s_lock;
static bool s_mounted;
static store_writer_t s_writer = {.fd = -1};
static uint32_t s_next_id = 1;
static uint32_t s_messages;
static uint64_t s_message_bytes;

const char *store_result_name(store_result_t r)
{
    switch (r) {
    case STORE_OK: return "ok";
    case STORE_FULL: return "full";
    case STORE_IO: return "io";
    case STORE_EXISTS: return "exists";
    case STORE_EMPTY: return "empty";
    case STORE_NOT_READY: return "not_ready";
    case STORE_BAD_ARG: return "bad_arg";
    case STORE_NOT_FOUND: return "not_found";
    case STORE_MISMATCH: return "mismatch";
    }
    return "?";
}

static bool lock(void)
{
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(STORE_LOCK_MS)) == pdTRUE) {
        return true;
    }
    ESP_LOGE(TAG, "lock timeout");
    return false;
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

/* The bytes the store may use: the partition, or less for a test build. */
static uint64_t capacity(size_t total)
{
    const uint64_t limit = (uint64_t)CONFIG_VOICE_STICK_STORE_LIMIT_KB * 1024u;
    return limit && limit < total ? limit : total;
}

/* True when either superblock block names LittleFS, or when it cannot be read:
 * only a partition that clearly holds no LittleFS may be formatted. */
static bool partition_may_hold_littlefs(const esp_partition_t *part)
{
    static const char magic[] = "littlefs";
    uint8_t buf[256];
    for (size_t block = 0; block < 2; ++block) {
        if (esp_partition_read(part, block * STORE_FS_BLOCK, buf, sizeof(buf)) != ESP_OK) {
            return true;
        }
        for (size_t i = 0; i + sizeof(magic) - 1 <= sizeof(buf); ++i) {
            if (memcmp(buf + i, magic, sizeof(magic) - 1) == 0) {
                return true;
            }
        }
    }
    return false;
}

static esp_err_t mount(void)
{
    const esp_vfs_littlefs_conf_t conf = {
        .base_path = STORE_BASE_PATH,
        .partition_label = STORE_PARTITION_LABEL,
        .format_if_mount_failed = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_FAIL) {
        return err; /* ESP_OK, or no partition / no memory: formatting would not help */
    }
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                                           STORE_PARTITION_LABEL);
    if (!part || partition_may_hold_littlefs(part)) {
        ESP_LOGE(TAG, "mount failed and the partition holds a LittleFS: not formatting it");
        return ESP_FAIL;
    }
    ESP_LOGW(TAG, "no LittleFS on \"%s\" (%" PRIu32 " KB): formatting", STORE_PARTITION_LABEL, part->size / 1024);
    err = esp_littlefs_format(STORE_PARTITION_LABEL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "format failed: %s", esp_err_to_name(err));
        return err;
    }
    return esp_vfs_littlefs_register(&conf);
}

static uint32_t load_next_id(void)
{
    nvs_handle_t nvs;
    uint32_t next = 1;
    if (nvs_open(STORE_NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        (void)nvs_get_u32(nvs, STORE_NVS_NEXT_ID, &next);
        nvs_close(nvs);
    }
    return next ? next : 1;
}

static void save_next_id(uint32_t next)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(STORE_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, STORE_NVS_NEXT_ID, next);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        /* The scan at boot still keeps ids above every file on flash. */
        ESP_LOGW(TAG, "saving next id %" PRIu32 " failed: %s", next, esp_err_to_name(err));
    }
}

/* Commits the open message; the caller holds the lock. */
static store_result_t commit_locked(store_message_t *out, const char *why)
{
    if (!store_writer_is_open(&s_writer)) {
        return STORE_NOT_READY;
    }
    const store_message_t msg = {
        .id = s_writer.id,
        .flags = s_writer.flags,
        .frames = s_writer.records,
        .bytes = s_writer.length + STORE_TRAILER_LEN,
    };
    const int64_t started_us = esp_timer_get_time();
    const store_result_t r = store_writer_commit(&s_writer);
    const int err = errno;
    const int64_t ms = (esp_timer_get_time() - started_us) / 1000;
    if (r == STORE_OK) {
        s_messages++;
        s_message_bytes += msg.bytes;
        ESP_LOGI(TAG, "message %08" PRIu32 " committed (%s): frames=%" PRIu32 " bytes=%" PRIu64
                 " flags=0x%x commit=%lldms",
                 msg.id, why, msg.frames, msg.bytes, msg.flags, (long long)ms);
    } else if (r == STORE_EMPTY) {
        ESP_LOGI(TAG, "message %08" PRIu32 " had no frame: removed (%s)", msg.id, why);
    } else {
        ESP_LOGE(TAG, "message %08" PRIu32 " commit failed (%s): %s errno=%d; the next boot salvages it",
                 msg.id, why, store_result_name(r), err);
    }
    if (out) {
        *out = msg;
    }
    return r;
}

/* Runs on esp_restart() (the reboot after an OTA): no message stays open. */
static void shutdown_handler(void)
{
    store_close_open();
}

esp_err_t store_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    /* IDF starts PSA Crypto at boot; a second call only says so. */
    const psa_status_t psa = psa_crypto_init();
    if (psa != PSA_SUCCESS) {
        ESP_LOGW(TAG, "psa_crypto_init: %d (store.delete will fail)", (int)psa);
    }
    const int64_t started_us = esp_timer_get_time();
    esp_err_t err = mount();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no store: %s", esp_err_to_name(err));
        return err;
    }
    store_scan_t scan;
    if (store_scan(STORE_BASE_PATH, &scan) != STORE_OK) {
        ESP_LOGE(TAG, "no store: cannot read %s (errno %d)", STORE_BASE_PATH, errno);
        return ESP_FAIL;
    }
    const uint32_t saved = load_next_id();
    s_next_id = saved > scan.max_id ? saved : scan.max_id + 1;
    s_messages = scan.messages;
    s_message_bytes = scan.message_bytes;
    size_t total = 0;
    size_t used = 0;
    (void)esp_littlefs_info(STORE_PARTITION_LABEL, &total, &used);
    s_mounted = true;
    ESP_LOGI(TAG, "mounted in %lldms: messages=%" PRIu32 " (%" PRIu64 " bytes) salvaged=%" PRIu32
             " removed=%" PRIu32 " failed=%" PRIu32 " other=%" PRIu32 " used=%u of %" PRIu64
             " next_id=%" PRIu32,
             (long long)((esp_timer_get_time() - started_us) / 1000), scan.messages, scan.message_bytes,
             scan.salvaged, scan.removed, scan.failed, scan.other, (unsigned)used, capacity(total), s_next_id);
    err = esp_register_shutdown_handler(shutdown_handler);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "shutdown handler: %s", esp_err_to_name(err));
    }
    return ESP_OK;
}

bool store_ready(void)
{
    return s_mounted;
}

store_result_t store_status(store_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mounted) {
        return STORE_NOT_READY;
    }
    size_t total = 0;
    size_t used = 0;
    if (esp_littlefs_info(STORE_PARTITION_LABEL, &total, &used) != ESP_OK) {
        return STORE_IO;
    }
    out->mounted = true;
    out->messages = s_messages;
    out->message_bytes = s_message_bytes;
    out->capacity = capacity(total);
    out->used = used;
    out->next_id = s_next_id;
    out->full = out->used + STORE_START_MIN_FREE > out->capacity;
    return STORE_OK;
}

store_result_t store_begin(uint16_t stream_id, uint32_t *id_out)
{
    if (!s_mounted) {
        return STORE_NOT_READY;
    }
    if (!lock()) {
        return STORE_IO;
    }
    if (store_writer_is_open(&s_writer)) {
        (void)commit_locked(NULL, "left open");
    }
    store_result_t r;
    size_t total = 0;
    size_t used = 0;
    if (esp_littlefs_info(STORE_PARTITION_LABEL, &total, &used) != ESP_OK) {
        r = STORE_IO;
        goto out;
    }
    const uint64_t cap = capacity(total);
    const uint64_t room = used < cap ? cap - used : 0;
    if (room < STORE_START_MIN_FREE) {
        ESP_LOGW(TAG, "full: used=%u of %" PRIu64 ", %" PRIu32 " messages", (unsigned)used, cap, s_messages);
        r = STORE_FULL;
        goto out;
    }
    const store_header_t header = {
        .id = s_next_id,
        .stream_id = stream_id,
        .codec = STORE_CODEC_OPUS,
        .channels = 1,
        .sample_rate = 16000,
        .frame_ms = 60,
        .started_ms = (uint32_t)(esp_timer_get_time() / 1000),
    };
    /* The id is spent before its file exists, so it is never reused. */
    s_next_id++;
    save_next_id(s_next_id);
    r = store_writer_open(&s_writer, STORE_BASE_PATH, &header, room - STORE_STOP_RESERVE, STORE_SYNC_EVERY);
    if (r == STORE_OK) {
        ESP_LOGI(TAG, "message %08" PRIu32 " open: room=%" PRIu64 " budget=%" PRIu64, header.id, room,
                 s_writer.budget);
        if (id_out) {
            *id_out = header.id;
        }
    } else {
        ESP_LOGE(TAG, "message %08" PRIu32 " open failed: %s errno=%d", header.id, store_result_name(r), errno);
    }
out:
    unlock();
    return r;
}

store_result_t store_append(uint32_t seq, const uint8_t *data, uint16_t len)
{
    if (!lock()) {
        return STORE_IO;
    }
    const uint16_t before = s_writer.flags;
    const store_result_t r = store_writer_append(&s_writer, (uint16_t)seq, data, len);
    const int err = errno;
    const uint16_t now = s_writer.flags;
    const uint32_t id = s_writer.id;
    const uint32_t frames = s_writer.records;
    unlock();
    if (now != before) {
        if (r == STORE_FULL) {
            ESP_LOGW(TAG, "message %08" PRIu32 " cut: store full after %" PRIu32 " frames", id, frames);
        } else {
            ESP_LOGE(TAG, "message %08" PRIu32 " cut: write failed after %" PRIu32 " frames, errno=%d", id, frames,
                     err);
        }
    }
    return r;
}

void store_set_gesture(uint8_t gesture)
{
    if (!lock()) {
        return;
    }
    if (store_writer_is_open(&s_writer)) {
        s_writer.gesture = gesture;
    }
    unlock();
}

store_result_t store_finish(store_message_t *out)
{
    if (!lock()) {
        return STORE_IO;
    }
    const store_result_t r = commit_locked(out, "end");
    unlock();
    return r;
}

void store_discard(void)
{
    if (!lock()) {
        return;
    }
    if (store_writer_is_open(&s_writer)) {
        ESP_LOGI(TAG, "message %08" PRIu32 " discarded", s_writer.id);
        store_writer_discard(&s_writer);
    }
    unlock();
}

void store_close_open(void)
{
    if (!s_lock || !store_writer_is_open(&s_writer) || !lock()) {
        return;
    }
    (void)commit_locked(NULL, "closed early");
    unlock();
}

store_result_t store_list(uint32_t after_id, store_info_t *out, size_t max, size_t *count, bool *more)
{
    *count = 0;
    *more = false;
    if (!s_mounted) {
        return STORE_NOT_READY;
    }
    uint32_t ids[STORE_LIST_MAX];
    size_t found = 0;
    store_result_t r = store_list_ids(STORE_BASE_PATH, after_id, ids, max < STORE_LIST_MAX ? max : STORE_LIST_MAX,
                                      &found, more);
    for (size_t i = 0; r == STORE_OK && i < found; ++i) {
        r = store_message_info(STORE_BASE_PATH, ids[i], &out[*count]);
        if (r == STORE_NOT_FOUND) {
            r = STORE_OK; /* gone since the directory was read */
        } else if (r == STORE_OK) {
            ++*count;
        }
    }
    return r;
}

store_result_t store_info(uint32_t id, store_info_t *out)
{
    if (!s_mounted) {
        memset(out, 0, sizeof(*out));
        return STORE_NOT_READY;
    }
    return store_message_info(STORE_BASE_PATH, id, out);
}

int store_open_message(uint32_t id, uint64_t *size)
{
    char path[STORE_PATH_MAX];
    if (!s_mounted || !store_path(path, sizeof(path), STORE_BASE_PATH, id, STORE_EXT_DONE)) {
        errno = ENOENT;
        return -1;
    }
    const int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    if (fd >= 0 && size) {
        *size = (uint64_t)st.st_size;
    }
    return fd;
}

static bool sha_update(void *ctx, const uint8_t *data, size_t len)
{
    return psa_hash_update(ctx, data, len) == PSA_SUCCESS;
}

static bool sha_finish(void *ctx, uint8_t digest[STORE_SHA256_LEN])
{
    size_t len = 0;
    return psa_hash_finish(ctx, digest, STORE_SHA256_LEN, &len) == PSA_SUCCESS && len == STORE_SHA256_LEN;
}

store_result_t store_delete(uint32_t id, uint64_t bytes, const uint8_t sha256[STORE_SHA256_LEN])
{
    if (!s_mounted) {
        return STORE_NOT_READY;
    }
    uint8_t *buf = malloc(STORE_HASH_BUF);
    if (!buf) {
        return STORE_IO;
    }
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    store_result_t r = STORE_IO;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "message %08" PRIu32 " not deleted: no SHA-256", id);
        goto out;
    }
    const store_hasher_t hasher = {.ctx = &op, .update = sha_update, .finish = sha_finish};
    if (!lock()) {
        goto out;
    }
    const int64_t started_us = esp_timer_get_time();
    r = store_delete_checked(STORE_BASE_PATH, id, bytes, sha256, &hasher, buf, STORE_HASH_BUF);
    const int err = errno;
    const long long ms = (long long)((esp_timer_get_time() - started_us) / 1000);
    if (r == STORE_OK) {
        s_messages = s_messages ? s_messages - 1 : 0;
        s_message_bytes = s_message_bytes > bytes ? s_message_bytes - bytes : 0;
    }
    unlock();
    if (r == STORE_OK) {
        ESP_LOGI(TAG, "message %08" PRIu32 " deleted after sync: bytes=%" PRIu64 " check=%lldms", id, bytes, ms);
    } else if (r == STORE_IO) {
        ESP_LOGE(TAG, "message %08" PRIu32 " not deleted: io errno=%d", id, err);
    } else {
        ESP_LOGW(TAG, "message %08" PRIu32 " not deleted: %s (check=%lldms)", id, store_result_name(r), ms);
    }
out:
    psa_hash_abort(&op);
    free(buf);
    return r;
}
