#include "store_core.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Temp files salvaged per boot; normally there is at most one. */
#define SALVAGE_MAX 8

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | ((uint32_t)get16(p + 2) << 16);
}

static bool write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool read_at(int fd, uint64_t offset, void *buf, size_t len)
{
    if (lseek(fd, (off_t)offset, SEEK_SET) != (off_t)offset) {
        return false;
    }
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

void store_header_encode(const store_header_t *h, uint8_t out[STORE_HEADER_LEN])
{
    memset(out, 0, STORE_HEADER_LEN);
    memcpy(out, STORE_MAGIC, 4);
    out[4] = STORE_FORMAT_VERSION;
    out[5] = STORE_HEADER_LEN;
    put32(out + 8, h->id);
    put16(out + 12, h->stream_id);
    out[14] = h->codec;
    out[15] = h->channels;
    put32(out + 16, h->sample_rate);
    put16(out + 20, h->frame_ms);
    put32(out + 24, h->started_ms);
}

bool store_header_decode(const uint8_t in[STORE_HEADER_LEN], store_header_t *h)
{
    if (memcmp(in, STORE_MAGIC, 4) != 0 || in[4] != STORE_FORMAT_VERSION || in[5] != STORE_HEADER_LEN) {
        return false;
    }
    h->id = get32(in + 8);
    h->stream_id = get16(in + 12);
    h->codec = in[14];
    h->channels = in[15];
    h->sample_rate = get32(in + 16);
    h->frame_ms = get16(in + 20);
    h->started_ms = get32(in + 24);
    return true;
}

void store_trailer_encode(const store_trailer_t *t, uint8_t out[STORE_TRAILER_LEN])
{
    memset(out, 0, STORE_TRAILER_LEN);
    put16(out + 2, STORE_TRAILER_BODY_LEN);
    put16(out + 4, t->flags);
    out[6] = t->gesture;
    put32(out + 8, t->frames);
}

bool store_path(char *out, size_t size, const char *dir, uint32_t id, const char *ext)
{
    if (id == 0 || id > STORE_MAX_ID) {
        return false;
    }
    int n = snprintf(out, size, "%s/%08lu%s", dir, (unsigned long)id, ext);
    return n > 0 && (size_t)n < size;
}

uint32_t store_parse_name(const char *name, const char *ext)
{
    const size_t ext_len = strlen(ext);
    if (strlen(name) != 8 + ext_len || strcmp(name + 8, ext) != 0) {
        return 0;
    }
    uint32_t id = 0;
    for (int i = 0; i < 8; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return 0;
        }
        id = id * 10 + (uint32_t)(name[i] - '0');
    }
    return id;
}

bool store_writer_is_open(const store_writer_t *w)
{
    return w && w->fd >= 0;
}

store_result_t store_writer_open(store_writer_t *w, const char *dir, const store_header_t *h,
                                 uint64_t budget, uint32_t sync_every)
{
    if (!w || !dir || !h) {
        return STORE_BAD_ARG;
    }
    memset(w, 0, sizeof(*w));
    w->fd = -1;
    char temp[STORE_PATH_MAX];
    char done[STORE_PATH_MAX];
    if (!store_path(temp, sizeof(temp), dir, h->id, STORE_EXT_TEMP) ||
        !store_path(done, sizeof(done), dir, h->id, STORE_EXT_DONE)) {
        return STORE_BAD_ARG;
    }
    if (budget < STORE_HEADER_LEN + STORE_RECORD_HEADER_LEN + 1 + STORE_TRAILER_LEN) {
        return STORE_FULL;
    }
    struct stat st;
    if (stat(done, &st) == 0) {
        return STORE_EXISTS;
    }
    int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        return errno == EEXIST ? STORE_EXISTS : STORE_IO;
    }
    uint8_t header[STORE_HEADER_LEN];
    store_header_encode(h, header);
    if (!write_all(fd, header, sizeof(header))) {
        const int saved = errno;
        close(fd);
        unlink(temp);
        errno = saved;
        return STORE_IO;
    }
    w->fd = fd;
    w->dir = dir;
    w->id = h->id;
    w->length = STORE_HEADER_LEN;
    w->budget = budget;
    w->sync_every = sync_every;
    return STORE_OK;
}

store_result_t store_writer_append(store_writer_t *w, uint16_t seq, const uint8_t *data, uint16_t len)
{
    if (!store_writer_is_open(w)) {
        return STORE_NOT_READY;
    }
    if (w->flags & STORE_FLAG_FULL) {
        return STORE_FULL;
    }
    if (w->failed) {
        return STORE_IO;
    }
    if (!data || len == 0 || len > STORE_MAX_PAYLOAD) {
        return STORE_BAD_ARG;
    }
    const uint64_t record = STORE_RECORD_HEADER_LEN + (uint64_t)len;
    if (w->length + record + STORE_TRAILER_LEN > w->budget) {
        w->flags |= STORE_FLAG_FULL;
        return STORE_FULL;
    }
    uint8_t head[STORE_RECORD_HEADER_LEN];
    put16(head, len);
    put16(head + 2, seq);
    if (!write_all(w->fd, head, sizeof(head)) || !write_all(w->fd, data, len)) {
        w->failed = true;
        w->flags |= STORE_FLAG_WRITE_ERROR;
        return STORE_IO;
    }
    w->length += record;
    w->records++;
    if (w->sync_every && w->records % w->sync_every == 0 && fsync(w->fd) != 0) {
        w->failed = true;
        w->flags |= STORE_FLAG_WRITE_ERROR;
        return STORE_IO;
    }
    return STORE_OK;
}

static void close_writer(store_writer_t *w)
{
    if (w->fd >= 0) {
        close(w->fd);
        w->fd = -1;
    }
}

store_result_t store_writer_commit(store_writer_t *w)
{
    if (!store_writer_is_open(w)) {
        return STORE_NOT_READY;
    }
    char temp[STORE_PATH_MAX];
    char done[STORE_PATH_MAX];
    (void)store_path(temp, sizeof(temp), w->dir, w->id, STORE_EXT_TEMP);
    (void)store_path(done, sizeof(done), w->dir, w->id, STORE_EXT_DONE);
    if (w->records == 0) {
        close_writer(w);
        unlink(temp);
        return STORE_EMPTY;
    }
    if (w->failed) {
        /* A failed write may have left part of a record. */
        if (ftruncate(w->fd, (off_t)w->length) != 0 ||
            lseek(w->fd, (off_t)w->length, SEEK_SET) != (off_t)w->length) {
            close_writer(w);
            return STORE_IO;
        }
    }
    const store_trailer_t trailer = {.flags = w->flags, .gesture = w->gesture, .frames = w->records};
    uint8_t buf[STORE_TRAILER_LEN];
    store_trailer_encode(&trailer, buf);
    const bool synced = write_all(w->fd, buf, sizeof(buf)) && fsync(w->fd) == 0;
    const int saved = errno;
    if (close(w->fd) != 0 || !synced) {
        w->fd = -1;
        errno = saved;
        return STORE_IO;
    }
    w->fd = -1;
    struct stat st;
    if (stat(done, &st) == 0) {
        return STORE_EXISTS;
    }
    return rename(temp, done) == 0 ? STORE_OK : STORE_IO;
}

void store_writer_discard(store_writer_t *w)
{
    if (!store_writer_is_open(w)) {
        return;
    }
    char temp[STORE_PATH_MAX];
    (void)store_path(temp, sizeof(temp), w->dir, w->id, STORE_EXT_TEMP);
    close_writer(w);
    unlink(temp);
}

/* Walks the records from the header on: `good` ends at the last whole record,
 * `trailer` says whether a well-formed trailer follows it and ends the file. */
static bool walk_records(int fd, uint64_t size, uint64_t *good, uint32_t *records, bool *trailer)
{
    uint64_t pos = STORE_HEADER_LEN;
    uint32_t count = 0;
    *trailer = false;
    while (pos + STORE_RECORD_HEADER_LEN <= size) {
        uint8_t head[STORE_RECORD_HEADER_LEN];
        if (!read_at(fd, pos, head, sizeof(head))) {
            return false;
        }
        const uint16_t len = get16(head);
        if (len == 0) {
            if (get16(head + 2) == STORE_TRAILER_BODY_LEN && pos + STORE_TRAILER_LEN == size) {
                uint8_t body[STORE_TRAILER_BODY_LEN];
                if (!read_at(fd, pos + STORE_RECORD_HEADER_LEN, body, sizeof(body))) {
                    return false;
                }
                *trailer = get32(body + 4) == count;
            }
            break;
        }
        if (len > STORE_MAX_PAYLOAD || pos + STORE_RECORD_HEADER_LEN + len > size) {
            break;
        }
        pos += STORE_RECORD_HEADER_LEN + len;
        count++;
    }
    *good = pos;
    *records = count;
    return true;
}

/* Commits one temp file found at boot; see store_scan. */
static void salvage(const char *dir, uint32_t id, store_scan_t *out)
{
    char temp[STORE_PATH_MAX];
    char done[STORE_PATH_MAX];
    (void)store_path(temp, sizeof(temp), dir, id, STORE_EXT_TEMP);
    int fd = open(temp, O_RDWR);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        out->failed++;
        return;
    }
    uint8_t raw[STORE_HEADER_LEN];
    store_header_t header;
    uint64_t good = 0;
    uint32_t records = 0;
    bool has_trailer = false;
    if ((uint64_t)st.st_size < STORE_HEADER_LEN || !read_at(fd, 0, raw, sizeof(raw)) ||
        !store_header_decode(raw, &header) ||
        !walk_records(fd, (uint64_t)st.st_size, &good, &records, &has_trailer) || records == 0) {
        close(fd);
        if (unlink(temp) == 0) {
            out->removed++;
        } else {
            out->failed++;
        }
        return;
    }
    uint64_t size = (uint64_t)st.st_size;
    bool ok = true;
    if (!has_trailer) {
        const store_trailer_t trailer = {.flags = STORE_FLAG_RECOVERED, .frames = records};
        uint8_t buf[STORE_TRAILER_LEN];
        store_trailer_encode(&trailer, buf);
        ok = ftruncate(fd, (off_t)good) == 0 && lseek(fd, (off_t)good, SEEK_SET) == (off_t)good &&
             write_all(fd, buf, sizeof(buf)) && fsync(fd) == 0;
        size = good + STORE_TRAILER_LEN;
    }
    ok = close(fd) == 0 && ok;
    /* The header keeps the id it was recorded under; only the name moves. */
    uint32_t target = id;
    bool named = false;
    struct stat taken;
    while (ok && store_path(done, sizeof(done), dir, target, STORE_EXT_DONE)) {
        if (stat(done, &taken) != 0) {
            named = true;
            break;
        }
        target = ++out->max_id;
    }
    if (!named || rename(temp, done) != 0) {
        out->failed++;
        return;
    }
    out->salvaged++;
    out->messages++;
    out->message_bytes += size;
}

store_result_t store_scan(const char *dir, store_scan_t *out)
{
    memset(out, 0, sizeof(*out));
    DIR *d = opendir(dir);
    if (!d) {
        return STORE_IO;
    }
    uint32_t temps[SALVAGE_MAX];
    size_t temp_count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        uint32_t id = store_parse_name(e->d_name, STORE_EXT_DONE);
        if (id) {
            char path[STORE_PATH_MAX];
            struct stat st;
            out->messages++;
            if (store_path(path, sizeof(path), dir, id, STORE_EXT_DONE) && stat(path, &st) == 0) {
                out->message_bytes += (uint64_t)st.st_size;
            }
        } else if ((id = store_parse_name(e->d_name, STORE_EXT_TEMP)) != 0) {
            if (temp_count < SALVAGE_MAX) {
                temps[temp_count++] = id;
            } else {
                out->failed++;
            }
        } else {
            out->other++;
        }
        if (id > out->max_id) {
            out->max_id = id;
        }
    }
    closedir(d);
    /* Renames only after the listing: no directory changes under readdir. */
    for (size_t i = 0; i < temp_count; ++i) {
        salvage(dir, temps[i], out);
    }
    return STORE_OK;
}

store_result_t store_message_info(const char *dir, uint32_t id, store_info_t *out)
{
    if (!dir || !out) {
        return STORE_BAD_ARG;
    }
    memset(out, 0, sizeof(*out));
    char path[STORE_PATH_MAX];
    if (!store_path(path, sizeof(path), dir, id, STORE_EXT_DONE)) {
        return STORE_BAD_ARG;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return errno == ENOENT ? STORE_NOT_FOUND : STORE_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return STORE_IO;
    }
    out->id = id;
    out->bytes = (uint64_t)st.st_size;
    uint8_t raw[STORE_HEADER_LEN];
    uint8_t tail[STORE_TRAILER_LEN];
    store_header_t h;
    if (out->bytes >= STORE_HEADER_LEN + STORE_TRAILER_LEN && read_at(fd, 0, raw, sizeof(raw)) &&
        store_header_decode(raw, &h) && read_at(fd, out->bytes - STORE_TRAILER_LEN, tail, sizeof(tail)) &&
        get16(tail) == 0 && get16(tail + 2) == STORE_TRAILER_BODY_LEN) {
        out->valid = true;
        out->flags = get16(tail + 4);
        out->gesture = tail[6];
        out->frames = get32(tail + 8);
        out->started_ms = h.started_ms;
    }
    close(fd);
    return STORE_OK;
}

store_result_t store_list_ids(const char *dir, uint32_t after_id, uint32_t *ids, size_t max, size_t *count,
                              bool *more)
{
    if (!dir || !count || !more || (max && !ids)) {
        return STORE_BAD_ARG;
    }
    *count = 0;
    *more = false;
    DIR *d = opendir(dir);
    if (!d) {
        return STORE_IO;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const uint32_t id = store_parse_name(e->d_name, STORE_EXT_DONE);
        if (id == 0 || id <= after_id) {
            continue;
        }
        /* Keeps the `max` lowest ids in order; when full, the highest makes room. */
        size_t n = *count;
        if (n == max) {
            *more = true;
            if (max == 0 || id > ids[n - 1]) {
                continue;
            }
            n--;
        }
        size_t i = n;
        while (i > 0 && ids[i - 1] > id) {
            ids[i] = ids[i - 1];
            i--;
        }
        ids[i] = id;
        *count = n + 1;
    }
    closedir(d);
    return STORE_OK;
}

store_result_t store_delete_checked(const char *dir, uint32_t id, uint64_t bytes,
                                    const uint8_t digest[STORE_SHA256_LEN], const store_hasher_t *hasher,
                                    uint8_t *buf, size_t buf_len)
{
    if (!dir || !digest || !hasher || !hasher->update || !hasher->finish || !buf || buf_len == 0) {
        return STORE_BAD_ARG;
    }
    char path[STORE_PATH_MAX];
    if (!store_path(path, sizeof(path), dir, id, STORE_EXT_DONE)) {
        return STORE_BAD_ARG;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return errno == ENOENT ? STORE_NOT_FOUND : STORE_IO;
    }
    struct stat st;
    store_result_t r = STORE_OK;
    if (fstat(fd, &st) != 0) {
        r = STORE_IO;
    } else if ((uint64_t)st.st_size != bytes) {
        r = STORE_MISMATCH;
    }
    uint64_t left = bytes;
    while (r == STORE_OK && left > 0) {
        const size_t want = left < buf_len ? (size_t)left : buf_len;
        const ssize_t n = read(fd, buf, want);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0 || !hasher->update(hasher->ctx, buf, (size_t)n)) {
            r = STORE_IO;
            break;
        }
        left -= (uint64_t)n;
    }
    uint8_t actual[STORE_SHA256_LEN];
    if (r == STORE_OK && !hasher->finish(hasher->ctx, actual)) {
        r = STORE_IO;
    }
    close(fd);
    if (r == STORE_OK && memcmp(actual, digest, STORE_SHA256_LEN) != 0) {
        r = STORE_MISMATCH;
    }
    if (r == STORE_OK && unlink(path) != 0) {
        r = STORE_IO;
    }
    return r;
}
