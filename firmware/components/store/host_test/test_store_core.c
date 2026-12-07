/* Host tests for store_core.c. Built and run by scripts/test_store_core.py:
 *   test_store_core <empty scratch dir>
 * Each test works in its own subdirectory. Exit 0 = all passed. */

#include "store_core.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int s_failures;
static char s_dir[STORE_PATH_MAX];

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "%s:%d: %s: CHECK(%s)\n", __FILE__, __LINE__, __func__, #cond); \
            s_failures++;                                                          \
        }                                                                          \
    } while (0)

static void fresh_dir(const char *root, const char *name)
{
    snprintf(s_dir, sizeof(s_dir), "%s/%s", root, name);
    if (mkdir(s_dir, 0755) != 0) {
        perror(s_dir);
        exit(2);
    }
}

static bool exists(uint32_t id, const char *ext)
{
    char path[STORE_PATH_MAX];
    struct stat st;
    return store_path(path, sizeof(path), s_dir, id, ext) && stat(path, &st) == 0;
}

/* Reads a whole file into a static buffer; returns its size, -1 if missing. */
static long slurp(uint32_t id, const char *ext, uint8_t *buf, size_t size)
{
    char path[STORE_PATH_MAX];
    if (!store_path(path, sizeof(path), s_dir, id, ext)) {
        return -1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    long n = (long)fread(buf, 1, size, f);
    fclose(f);
    return n;
}

static void spit(uint32_t id, const char *ext, const uint8_t *buf, size_t len)
{
    char path[STORE_PATH_MAX];
    store_path(path, sizeof(path), s_dir, id, ext);
    FILE *f = fopen(path, "wb");
    fwrite(buf, 1, len, f);
    fclose(f);
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | ((uint32_t)le16(p + 2) << 16);
}

static store_header_t header(uint32_t id)
{
    return (store_header_t){
        .id = id,
        .stream_id = 7,
        .codec = STORE_CODEC_OPUS,
        .channels = 1,
        .sample_rate = 16000,
        .frame_ms = 60,
        .started_ms = 123456,
    };
}

static uint8_t s_frame[STORE_MAX_PAYLOAD];

/* Opens id and appends n frames of `len` bytes; frame i is filled with i. */
static store_writer_t record(uint32_t id, int n, uint16_t len, uint64_t budget)
{
    store_writer_t w;
    const store_header_t h = header(id);
    CHECK(store_writer_open(&w, s_dir, &h, budget, 4) == STORE_OK);
    for (int i = 0; i < n; ++i) {
        memset(s_frame, i, len);
        CHECK(store_writer_append(&w, (uint16_t)i, s_frame, len) == STORE_OK);
    }
    return w;
}

/* Checks a committed file: header id, n records of len bytes, trailer flags. */
static void check_message(uint32_t name_id, uint32_t header_id, uint32_t n, uint16_t len, uint16_t flags)
{
    static uint8_t buf[1 << 16];
    const long size = slurp(name_id, STORE_EXT_DONE, buf, sizeof(buf));
    CHECK(size == (long)(STORE_HEADER_LEN + n * (STORE_RECORD_HEADER_LEN + len) + STORE_TRAILER_LEN));
    if (size < STORE_HEADER_LEN + STORE_TRAILER_LEN) {
        return;
    }
    store_header_t h;
    CHECK(store_header_decode(buf, &h));
    CHECK(h.id == header_id);
    CHECK(h.stream_id == 7 && h.sample_rate == 16000 && h.frame_ms == 60 && h.started_ms == 123456);
    long pos = STORE_HEADER_LEN;
    for (uint32_t i = 0; i < n && pos + STORE_RECORD_HEADER_LEN <= size; ++i) {
        CHECK(le16(buf + pos) == len);
        CHECK(le16(buf + pos + 2) == (uint16_t)i);
        CHECK(buf[pos + STORE_RECORD_HEADER_LEN] == (uint8_t)i);
        pos += STORE_RECORD_HEADER_LEN + len;
    }
    const uint8_t *t = buf + size - STORE_TRAILER_LEN;
    CHECK(le16(t) == 0);
    CHECK(le16(t + 2) == STORE_TRAILER_BODY_LEN);
    CHECK(le16(t + 4) == flags);
    CHECK(le32(t + 8) == n);
}

static void test_names(void)
{
    char path[STORE_PATH_MAX];
    CHECK(store_path(path, sizeof(path), "/store", 42, STORE_EXT_DONE));
    CHECK(strcmp(path, "/store/00000042.vsm") == 0);
    CHECK(!store_path(path, sizeof(path), "/store", 0, STORE_EXT_DONE));
    CHECK(!store_path(path, sizeof(path), "/store", STORE_MAX_ID + 1, STORE_EXT_DONE));
    CHECK(!store_path(path, 10, "/store", 1, STORE_EXT_DONE));
    CHECK(store_parse_name("00000042.vsm", STORE_EXT_DONE) == 42);
    CHECK(store_parse_name("00000042.tmp", STORE_EXT_TEMP) == 42);
    CHECK(store_parse_name("00000042.tmp", STORE_EXT_DONE) == 0);
    CHECK(store_parse_name("0000042.vsm", STORE_EXT_DONE) == 0);
    CHECK(store_parse_name("0000004x.vsm", STORE_EXT_DONE) == 0);
    CHECK(store_parse_name("00000042.vsm.bak", STORE_EXT_DONE) == 0);
}

static void test_header_round_trip(void)
{
    uint8_t raw[STORE_HEADER_LEN];
    const store_header_t in = header(99999999u);
    store_header_encode(&in, raw);
    CHECK(memcmp(raw, "VSM1", 4) == 0 && raw[4] == 1 && raw[5] == STORE_HEADER_LEN);
    store_header_t out;
    CHECK(store_header_decode(raw, &out));
    CHECK(out.id == in.id && out.stream_id == in.stream_id && out.codec == in.codec &&
          out.channels == in.channels && out.sample_rate == in.sample_rate &&
          out.frame_ms == in.frame_ms && out.started_ms == in.started_ms);
    raw[4] = 2;
    CHECK(!store_header_decode(raw, &out));
}

static void test_commit(const char *root)
{
    fresh_dir(root, "commit");
    store_writer_t w = record(1, 10, 150, 1 << 20);
    CHECK(exists(1, STORE_EXT_TEMP));
    CHECK(!exists(1, STORE_EXT_DONE));
    CHECK(store_writer_commit(&w) == STORE_OK);
    CHECK(!store_writer_is_open(&w));
    CHECK(!exists(1, STORE_EXT_TEMP));
    check_message(1, 1, 10, 150, 0);
    CHECK(store_writer_append(&w, 0, s_frame, 1) == STORE_NOT_READY);
    CHECK(store_writer_commit(&w) == STORE_NOT_READY);
}

static void test_empty_message_leaves_nothing(const char *root)
{
    fresh_dir(root, "empty");
    store_writer_t w = record(3, 0, 150, 1 << 20);
    CHECK(store_writer_commit(&w) == STORE_EMPTY);
    CHECK(!exists(3, STORE_EXT_TEMP) && !exists(3, STORE_EXT_DONE));
}

static void test_discard(const char *root)
{
    fresh_dir(root, "discard");
    store_writer_t w = record(4, 2, 150, 1 << 20);
    store_writer_discard(&w);
    CHECK(!store_writer_is_open(&w));
    CHECK(!exists(4, STORE_EXT_TEMP) && !exists(4, STORE_EXT_DONE));
}

static void test_bad_frames(const char *root)
{
    fresh_dir(root, "bad");
    store_writer_t w = record(5, 1, 150, 1 << 20);
    CHECK(store_writer_append(&w, 1, s_frame, 0) == STORE_BAD_ARG);
    CHECK(store_writer_append(&w, 1, s_frame, STORE_MAX_PAYLOAD + 1) == STORE_BAD_ARG);
    CHECK(store_writer_append(&w, 1, NULL, 10) == STORE_BAD_ARG);
    CHECK(store_writer_commit(&w) == STORE_OK);
    check_message(5, 5, 1, 150, 0);
}

/* The budget holds the header, three 150-byte frames and the trailer: the
 * fourth frame is refused, nothing of it is written, the file says FULL. */
static void test_full_refuses_and_keeps_what_it_has(const char *root)
{
    fresh_dir(root, "full");
    const uint64_t budget = STORE_HEADER_LEN + 3 * (STORE_RECORD_HEADER_LEN + 150) + STORE_TRAILER_LEN;
    store_writer_t w = record(6, 3, 150, budget);
    CHECK(store_writer_append(&w, 3, s_frame, 150) == STORE_FULL);
    CHECK(store_writer_append(&w, 4, s_frame, 1) == STORE_FULL);
    CHECK(w.flags & STORE_FLAG_FULL);
    CHECK(store_writer_commit(&w) == STORE_OK);
    check_message(6, 6, 3, 150, STORE_FLAG_FULL);

    /* One byte short of room for the trailer: the third frame is refused. */
    fresh_dir(root, "full-trailer");
    store_writer_t t = record(12, 2, 150, budget - 1);
    CHECK(store_writer_append(&t, 2, s_frame, 150) == STORE_FULL);
    CHECK(store_writer_commit(&t) == STORE_OK);
    check_message(12, 12, 2, 150, STORE_FLAG_FULL);

    store_writer_t tiny;
    const store_header_t h = header(7);
    CHECK(store_writer_open(&tiny, s_dir, &h, STORE_HEADER_LEN + STORE_TRAILER_LEN, 0) == STORE_FULL);
    CHECK(!exists(7, STORE_EXT_TEMP));
}

/* A committed message is never touched: not by open, not by commit. */
static void test_never_overwrites(const char *root)
{
    fresh_dir(root, "overwrite");
    store_writer_t w = record(8, 2, 150, 1 << 20);
    CHECK(store_writer_commit(&w) == STORE_OK);
    uint8_t before[4096];
    const long before_len = slurp(8, STORE_EXT_DONE, before, sizeof(before));

    store_writer_t again;
    const store_header_t h = header(8);
    CHECK(store_writer_open(&again, s_dir, &h, 1 << 20, 0) == STORE_EXISTS);
    CHECK(!exists(8, STORE_EXT_TEMP));

    /* A temp of the same id appears (a stale one): open refuses it too. */
    spit(9, STORE_EXT_TEMP, (const uint8_t *)"stale", 5);
    const store_header_t h9 = header(9);
    CHECK(store_writer_open(&again, s_dir, &h9, 1 << 20, 0) == STORE_EXISTS);
    uint8_t stale[16];
    CHECK(slurp(9, STORE_EXT_TEMP, stale, sizeof(stale)) == 5);

    /* The committed name is taken while recording: commit keeps both files. */
    store_writer_t late = record(10, 2, 150, 1 << 20);
    spit(10, STORE_EXT_DONE, before, (size_t)before_len);
    CHECK(store_writer_commit(&late) == STORE_EXISTS);
    CHECK(exists(10, STORE_EXT_TEMP));
    uint8_t after[4096];
    CHECK(slurp(10, STORE_EXT_DONE, after, sizeof(after)) == before_len);
    CHECK(memcmp(before, after, (size_t)before_len) == 0);
    CHECK(slurp(8, STORE_EXT_DONE, after, sizeof(after)) == before_len);
    CHECK(memcmp(before, after, (size_t)before_len) == 0);
}

/* A failed write may leave part of a record: commit cuts it off. */
static void test_write_error_is_cut_back(const char *root)
{
    fresh_dir(root, "write-error");
    store_writer_t w = record(11, 3, 150, 1 << 20);
    memset(s_frame, 0xAB, 40);
    CHECK(write(w.fd, "\x96\x00\x03\x00", 4) == 4 && write(w.fd, s_frame, 40) == 40);
    w.failed = true;
    w.flags |= STORE_FLAG_WRITE_ERROR;
    CHECK(store_writer_append(&w, 3, s_frame, 150) == STORE_IO);
    CHECK(store_writer_commit(&w) == STORE_OK);
    check_message(11, 11, 3, 150, STORE_FLAG_WRITE_ERROR);
}

/* What a reset leaves: the temp with whole records, maybe a cut one at the end. */
static void test_scan_salvages_temp_files(const char *root)
{
    fresh_dir(root, "salvage");
    store_writer_t a = record(20, 2, 150, 1 << 20);
    CHECK(store_writer_commit(&a) == STORE_OK);

    store_writer_t b = record(21, 5, 150, 1 << 20);
    memset(s_frame, 0xAB, 40);
    CHECK(write(b.fd, "\x96\x00\x05\x00", 4) == 4 && write(b.fd, s_frame, 40) == 40);
    close(b.fd); /* reset: never committed */

    store_writer_t c = record(22, 0, 150, 1 << 20); /* header only */
    close(c.fd);

    spit(23, STORE_EXT_TEMP, (const uint8_t *)"garbage that is not a header at all", 35);
    char notes[STORE_PATH_MAX];
    snprintf(notes, sizeof(notes), "%s/notes.txt", s_dir);
    FILE *f = fopen(notes, "w");
    fputs("not ours", f);
    fclose(f);

    store_scan_t scan;
    CHECK(store_scan(s_dir, &scan) == STORE_OK);
    CHECK(scan.salvaged == 1);
    CHECK(scan.removed == 2);
    CHECK(scan.failed == 0);
    CHECK(scan.other == 1);
    CHECK(scan.messages == 2);
    CHECK(scan.max_id == 23);
    check_message(20, 20, 2, 150, 0);
    check_message(21, 21, 5, 150, STORE_FLAG_RECOVERED);
    CHECK(!exists(21, STORE_EXT_TEMP) && !exists(22, STORE_EXT_TEMP) && !exists(23, STORE_EXT_TEMP));
    CHECK(!exists(22, STORE_EXT_DONE) && !exists(23, STORE_EXT_DONE));
    const uint64_t one = STORE_HEADER_LEN + STORE_TRAILER_LEN;
    CHECK(scan.message_bytes == one + 2 * 154 + one + 5 * 154);

    /* A second scan finds nothing left to do. */
    CHECK(store_scan(s_dir, &scan) == STORE_OK);
    CHECK(scan.salvaged == 0 && scan.removed == 0 && scan.messages == 2);
}

/* A temp whose committed name is taken moves to a fresh id; the file that has
 * the name stays as it was, and a temp that was committed but not renamed
 * keeps its own trailer. */
static void test_scan_never_overwrites(const char *root)
{
    fresh_dir(root, "salvage-taken");
    store_writer_t a = record(30, 1, 150, 1 << 20);
    CHECK(store_writer_commit(&a) == STORE_OK);
    store_writer_t b = record(31, 1, 150, 1 << 20);
    CHECK(store_writer_commit(&b) == STORE_OK);

    store_header_t h = header(30);
    store_writer_t t;
    /* Build temp 30 by hand: open refuses it while 30.vsm exists. */
    char path[STORE_PATH_MAX];
    store_path(path, sizeof(path), s_dir, 30, STORE_EXT_TEMP);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    uint8_t raw[STORE_HEADER_LEN];
    store_header_encode(&h, raw);
    CHECK(write(fd, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
    memset(s_frame, 0, 150);
    CHECK(write(fd, "\x96\x00\x00\x00", 4) == 4 && write(fd, s_frame, 150) == 150);
    close(fd);

    /* Temp 32: full trailer written, rename lost (the STORE_EXISTS case). */
    t = record(32, 2, 150, 1 << 20);
    t.flags |= STORE_FLAG_FULL;
    spit(32, STORE_EXT_DONE, (const uint8_t *)"x", 1);
    CHECK(store_writer_commit(&t) == STORE_EXISTS);

    uint8_t before[512];
    const long before_len = slurp(30, STORE_EXT_DONE, before, sizeof(before));

    store_scan_t scan;
    CHECK(store_scan(s_dir, &scan) == STORE_OK);
    CHECK(scan.salvaged == 2 && scan.failed == 0);
    CHECK(scan.messages == 5);
    CHECK(scan.max_id == 34);
    uint8_t after[512];
    CHECK(slurp(30, STORE_EXT_DONE, after, sizeof(after)) == before_len);
    CHECK(memcmp(before, after, (size_t)before_len) == 0);
    CHECK(slurp(32, STORE_EXT_DONE, after, sizeof(after)) == 1);
    CHECK(!exists(30, STORE_EXT_TEMP) && !exists(32, STORE_EXT_TEMP));
    /* The order of readdir decides which temp gets 33 and which 34. */
    uint8_t buf[1024];
    const long s33 = slurp(33, STORE_EXT_DONE, buf, sizeof(buf));
    if (s33 == (long)(STORE_HEADER_LEN + 154 + STORE_TRAILER_LEN)) {
        check_message(33, 30, 1, 150, STORE_FLAG_RECOVERED);
        check_message(34, 32, 2, 150, STORE_FLAG_FULL);
    } else {
        check_message(33, 32, 2, 150, STORE_FLAG_FULL);
        check_message(34, 30, 1, 150, STORE_FLAG_RECOVERED);
    }
}

static void commit_one(uint32_t id, int n, uint16_t len, uint16_t flags)
{
    store_writer_t w = record(id, n, len, 1 << 20);
    w.flags |= flags;
    w.gesture = 2;
    CHECK(store_writer_commit(&w) == STORE_OK);
}

static void test_message_info(const char *root)
{
    fresh_dir(root, "info");
    commit_one(3, 5, 100, STORE_FLAG_FULL);
    store_info_t info;
    CHECK(store_message_info(s_dir, 3, &info) == STORE_OK);
    CHECK(info.valid && info.id == 3);
    CHECK(info.bytes == STORE_HEADER_LEN + 5 * (STORE_RECORD_HEADER_LEN + 100) + STORE_TRAILER_LEN);
    CHECK(info.frames == 5 && info.flags == STORE_FLAG_FULL && info.gesture == 2);
    CHECK(info.started_ms == 123456);

    CHECK(store_message_info(s_dir, 4, &info) == STORE_NOT_FOUND);
    store_writer_t open = record(5, 1, 10, 1 << 20);
    CHECK(store_message_info(s_dir, 5, &info) == STORE_NOT_FOUND); /* a .tmp is not a message */
    store_writer_discard(&open);

    spit(6, STORE_EXT_DONE, (const uint8_t *)"not a message", 13);
    CHECK(store_message_info(s_dir, 6, &info) == STORE_OK);
    CHECK(!info.valid && info.bytes == 13 && info.frames == 0);
    CHECK(store_message_info(s_dir, 0, &info) == STORE_BAD_ARG);
}

static void test_list_ids(const char *root)
{
    fresh_dir(root, "list");
    const uint32_t made[] = {9, 2, 7, 5};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); ++i) {
        commit_one(made[i], 1, 10, 0);
    }
    store_writer_t open = record(11, 1, 10, 1 << 20); /* recording: not listed */
    spit(1, ".bak", (const uint8_t *)"x", 1);

    uint32_t ids[8];
    size_t count = 99;
    bool more = false;
    CHECK(store_list_ids(s_dir, 0, ids, 2, &count, &more) == STORE_OK);
    CHECK(count == 2 && ids[0] == 2 && ids[1] == 5 && more);
    CHECK(store_list_ids(s_dir, 5, ids, 2, &count, &more) == STORE_OK);
    CHECK(count == 2 && ids[0] == 7 && ids[1] == 9 && !more);
    CHECK(store_list_ids(s_dir, 9, ids, 2, &count, &more) == STORE_OK);
    CHECK(count == 0 && !more);
    CHECK(store_list_ids(s_dir, 0, ids, 8, &count, &more) == STORE_OK);
    CHECK(count == 4 && ids[0] == 2 && ids[1] == 5 && ids[2] == 7 && ids[3] == 9 && !more);
    CHECK(store_list_ids(s_dir, 0, NULL, 0, &count, &more) == STORE_OK);
    CHECK(count == 0 && more);
    store_writer_discard(&open);
}

/* Not SHA-256: any digest that changes with every byte will do for the logic. */
typedef struct {
    uint8_t d[STORE_SHA256_LEN];
    size_t n;
    bool fail;
} fake_hash_t;

static bool fake_update(void *ctx, const uint8_t *data, size_t len)
{
    fake_hash_t *h = ctx;
    for (size_t i = 0; i < len; ++i, ++h->n) {
        h->d[h->n % STORE_SHA256_LEN] = (uint8_t)(h->d[h->n % STORE_SHA256_LEN] * 31 + data[i] + h->n);
    }
    return !h->fail;
}

static bool fake_finish(void *ctx, uint8_t digest[STORE_SHA256_LEN])
{
    memcpy(digest, ((fake_hash_t *)ctx)->d, STORE_SHA256_LEN);
    return true;
}

static void fake_digest(const uint8_t *data, size_t len, uint8_t out[STORE_SHA256_LEN])
{
    fake_hash_t h = {0};
    fake_update(&h, data, len);
    fake_finish(&h, out);
}

static store_result_t delete_with(uint32_t id, uint64_t bytes, const uint8_t digest[STORE_SHA256_LEN],
                                  bool fail_update, size_t buf_len)
{
    fake_hash_t h = {.fail = fail_update};
    const store_hasher_t hasher = {.ctx = &h, .update = fake_update, .finish = fake_finish};
    uint8_t buf[64];
    return store_delete_checked(s_dir, id, bytes, digest, &hasher, buf, buf_len);
}

static void test_delete_checked(const char *root)
{
    fresh_dir(root, "delete");
    commit_one(8, 7, 200, 0);
    static uint8_t file[1 << 12];
    const long size = slurp(8, STORE_EXT_DONE, file, sizeof(file));
    CHECK(size > 0);
    uint8_t good[STORE_SHA256_LEN];
    fake_digest(file, (size_t)size, good);
    uint8_t bad[STORE_SHA256_LEN];
    memcpy(bad, good, sizeof(bad));
    bad[31] ^= 1;

    CHECK(delete_with(8, (uint64_t)size - 1, good, false, 64) == STORE_MISMATCH);
    CHECK(delete_with(8, (uint64_t)size + 1, good, false, 64) == STORE_MISMATCH);
    CHECK(delete_with(8, (uint64_t)size, bad, false, 64) == STORE_MISMATCH);
    CHECK(delete_with(8, (uint64_t)size, good, true, 64) == STORE_IO);
    CHECK(exists(8, STORE_EXT_DONE));
    CHECK(delete_with(8, (uint64_t)size, good, false, 7) == STORE_OK); /* odd chunks, same digest */
    CHECK(!exists(8, STORE_EXT_DONE));
    CHECK(delete_with(8, (uint64_t)size, good, false, 64) == STORE_NOT_FOUND);

    store_writer_t open = record(9, 1, 10, 1 << 20);
    CHECK(delete_with(9, 0, good, false, 64) == STORE_NOT_FOUND); /* never a .tmp */
    CHECK(exists(9, STORE_EXT_TEMP));
    store_writer_discard(&open);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s SCRATCH_DIR\n", argv[0]);
        return 2;
    }
    test_names();
    test_header_round_trip();
    test_commit(argv[1]);
    test_empty_message_leaves_nothing(argv[1]);
    test_discard(argv[1]);
    test_bad_frames(argv[1]);
    test_full_refuses_and_keeps_what_it_has(argv[1]);
    test_never_overwrites(argv[1]);
    test_write_error_is_cut_back(argv[1]);
    test_scan_salvages_temp_files(argv[1]);
    test_scan_never_overwrites(argv[1]);
    test_message_info(argv[1]);
    test_list_ids(argv[1]);
    test_delete_checked(argv[1]);
    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("store_core: all tests passed");
    return 0;
}
