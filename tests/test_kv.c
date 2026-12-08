#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kv.h"
#include "segments.h" // get_segment_name / get_segment_id: how segment files are named
#include "test_util.h"

// most tests use the current directory as the store; the directory tests create
// their own
#define STORE_DIR "."

#define PATH_CAP 256
#define MAX_SEGMENTS 256
#define FIRST_SEGMENT 1

// large enough that nothing a test writes fills a segment: the store stays in one
// segment, so the older tests can treat "the log" as a single file
#define BIG_SEG_SIZE (1024 * 1024)

// size of a record header on disk (the record format in kv.c);
// test_record_size_on_disk checks that this still matches
#define HEADER_BYTES 21

static char *data[][2] = {
    {"fruit", "mango"},
    {"vegetable", "potato"},
    {"tree", "banyan"}};

#define N ((int)(sizeof(data) / sizeof(data[0])))

// ---- paths and files ----------------------------------------------------

// builds "<dir>/<name>" in out
static void join_path(char out[PATH_CAP], const char *dir, const char *name)
{
    int n = snprintf(out, PATH_CAP, "%s/%s", dir, name);
    assert(n > 0 && n < PATH_CAP);
}

// a new, empty directory under the current one; the test removes it when done
static void make_temp_dir(char out[PATH_CAP])
{
    strcpy(out, "test_kv_tmp.XXXXXX");
    assert(mkdtemp(out) != NULL);
}

static off_t file_size_of(const char *path)
{
    struct stat st;
    assert(stat(path, &st) != -1);
    return st.st_size;
}

static void assert_missing(const char *path)
{
    errno = 0;
    assert(access(path, F_OK) == -1);
    assert(errno == ENOENT);
}

static void create_file(const char *path, const char *contents)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    assert(fd != -1);
    assert(write(fd, contents, strlen(contents)) == (ssize_t)strlen(contents));
    close(fd);
}

// ---- segment files ------------------------------------------------------

static void segment_path(char out[PATH_CAP], const char *dir, uint32_t id)
{
    char name[32];
    get_segment_name(id, name);

    join_path(out, dir, name);
}

static int compare_ids(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

    return (x > y) - (x < y);
}

// ids of the segment files in dir, ascending; returns how many
static size_t list_segment_ids(const char *dir, uint32_t ids[MAX_SEGMENTS])
{
    DIR *d = opendir(dir);
    assert(d != NULL);

    size_t n = 0;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL)
    {
        uint32_t id;
        if (entry->d_type == DT_REG && get_segment_id(entry->d_name, &id) == 0)
        {
            assert(n < MAX_SEGMENTS);
            ids[n++] = id;
        }
    }

    closedir(d);
    qsort(ids, n, sizeof(ids[0]), compare_ids);

    return n;
}

static size_t segment_count(const char *dir)
{
    uint32_t ids[MAX_SEGMENTS];

    return list_segment_ids(dir, ids);
}

// the newest segment, which is the one being written to
static uint32_t last_segment_id(const char *dir)
{
    uint32_t ids[MAX_SEGMENTS];
    size_t n = list_segment_ids(dir, ids);

    assert(n > 0);
    return ids[n - 1];
}

static off_t segment_size(const char *dir, uint32_t id)
{
    char path[PATH_CAP];
    segment_path(path, dir, id);

    return file_size_of(path);
}

static off_t active_segment_size(const char *dir)
{
    return segment_size(dir, last_segment_id(dir));
}

// everything on disk, across all segments
static off_t total_log_size(const char *dir)
{
    uint32_t ids[MAX_SEGMENTS];
    size_t n = list_segment_ids(dir, ids);

    off_t total = 0;
    for (size_t i = 0; i < n; i++)
        total += segment_size(dir, ids[i]);

    return total;
}

// deletes the segments in dir; no store may be open on it
static void remove_segments(const char *dir)
{
    uint32_t ids[MAX_SEGMENTS];
    size_t n = list_segment_ids(dir, ids);

    for (size_t i = 0; i < n; i++)
    {
        char path[PATH_CAP];
        segment_path(path, dir, ids[i]);
        assert(unlink(path) == 0);
    }
}

// deletes any segments an earlier test left in the current directory
static void remove_store(void)
{
    remove_segments(STORE_DIR);
}

// the LOCK file a store leaves in its directory (there is none before the store has been opened)
static void remove_lock_file(const char *dir)
{
    char path[PATH_CAP];
    join_path(path, dir, "LOCK");

    int rc = unlink(path);
    assert(rc == 0 || errno == ENOENT);
}

// removes a store directory; fails if it holds anything besides segments and the LOCK file
static void remove_store_dir(const char *dir)
{
    remove_segments(dir);
    remove_lock_file(dir);
    assert(rmdir(dir) == 0);
}

// size in bytes of a record on disk
static size_t record_size(const char *key, const char *value)
{
    return HEADER_BYTES + strlen(key) + strlen(value);
}

static size_t data_record_size(int i)
{
    return record_size(data[i][0], data[i][1]);
}

// bytes of key + value in the last record of data
static size_t last_payload_len(void)
{
    return strlen(data[N - 1][0]) + strlen(data[N - 1][1]);
}

// ---- opening and closing ------------------------------------------------

static kv_status_t try_open_with(const char *dir, kv_sync_mode_t mode, int interval_ms,
                                 uint64_t max_seg_size, kv_t **out)
{
    kv_options_t options = {.sync_mode = mode,
                            .interval_ms = interval_ms,
                            .max_seg_size = max_seg_size};

    return kv_open(dir, options, out);
}

static kv_t *open_with(const char *dir, kv_sync_mode_t mode, int interval_ms,
                       uint64_t max_seg_size)
{
    kv_t *kv = NULL;

    assert(try_open_with(dir, mode, interval_ms, max_seg_size, &kv) == KV_OK);
    assert(kv != NULL);

    return kv;
}

static kv_status_t try_open(kv_sync_mode_t mode, int interval_ms, kv_t **out)
{
    return try_open_with(STORE_DIR, mode, interval_ms, BIG_SEG_SIZE, out);
}

static kv_t *open_store_with(kv_sync_mode_t mode, int interval_ms)
{
    return open_with(STORE_DIR, mode, interval_ms, BIG_SEG_SIZE);
}

static kv_t *open_store(void)
{
    return open_store_with(KV_SYNC_ALWAYS, 0);
}

// a store whose segments hold at most max_seg_size bytes
static kv_t *open_store_sized(uint64_t max_seg_size)
{
    return open_with(STORE_DIR, KV_SYNC_ALWAYS, 0, max_seg_size);
}

static kv_t *fresh_store(void)
{
    remove_store();

    return open_store();
}

static kv_t *fresh_store_sized(uint64_t max_seg_size)
{
    remove_store();

    return open_store_sized(max_seg_size);
}

// closes and reopens the store, as a restart would
static void reopen_sized(kv_t **kv, uint64_t max_seg_size)
{
    kv_close(*kv);
    *kv = open_store_sized(max_seg_size);
}

static void reopen(kv_t **kv)
{
    reopen_sized(kv, BIG_SEG_SIZE);
}

// a failed open returns the expected status and leaves the handle NULL
static void assert_open_fails(kv_sync_mode_t mode, int interval_ms, kv_status_t expected)
{
    kv_t *kv = (kv_t *)0x1; // junk, so we can tell that kv_open cleared it

    assert(try_open(mode, interval_ms, &kv) == expected);
    assert(kv == NULL);
}

// ---- checking contents --------------------------------------------------

// asserts the key is present with exactly the expected value; frees it
static void assert_get(kv_t *kv, char *key, char *expected)
{
    char *value = NULL;

    assert(kv_get(kv, key, &value) == KV_OK);
    assert(strcmp(expected, value) == 0);

    free(value);
}

static void assert_absent(kv_t *kv, char *key)
{
    char *value = NULL;

    assert(kv_get(kv, key, &value) == KV_NOT_FOUND);
}

// puts every record of data; returns the size of the newest segment just before
// the last put (in a single-segment store, that is the size of the log)
static off_t put_all(kv_t *kv)
{
    off_t before_last = 0;

    for (int i = 0; i < N; i++)
    {
        if (i == N - 1)
            before_last = active_segment_size(STORE_DIR);

        assert(kv_put(kv, data[i][0], data[i][1]) == KV_OK);
    }

    return before_last;
}

// puts every record of data
static void put_data(kv_t *kv)
{
    for (int i = 0; i < N; i++)
        assert(kv_put(kv, data[i][0], data[i][1]) == KV_OK);
}

// every record of data is readable
static void assert_all_records(kv_t *kv)
{
    for (int i = 0; i < N; i++)
        assert_get(kv, data[i][0], data[i][1]);
}

// all records except the last are readable, the last is gone
static void assert_good_records(kv_t *kv)
{
    for (int i = 0; i < N - 1; i++)
        assert_get(kv, data[i][0], data[i][1]);

    assert_absent(kv, data[N - 1][0]);
}

// the torn record was cut off, and the store accepts writes afterwards
static void assert_recovered_and_writable(kv_t **kv, off_t trunc_size)
{
    assert_good_records(*kv);

    assert(active_segment_size(STORE_DIR) == trunc_size);

    assert(kv_put(*kv, "river", "ganga") == KV_OK);

    reopen(kv);

    assert_good_records(*kv);
    assert_get(*kv, "river", "ganga");
}

// "key<i>" -> "value<i>": many distinct records
static void numbered(int i, char key[16], char value[16])
{
    snprintf(key, 16, "key%d", i);
    snprintf(value, 16, "value%d", i);
}

static void put_numbered(kv_t *kv, int count)
{
    for (int i = 0; i < count; i++)
    {
        char key[16], value[16];
        numbered(i, key, value);

        assert(kv_put(kv, key, value) == KV_OK);
    }
}

static void assert_numbered(kv_t *kv, int count)
{
    for (int i = 0; i < count; i++)
    {
        char key[16], value[16];
        numbered(i, key, value);

        assert_get(kv, key, value);
    }
}

// ---- damaging segments (only while the store is closed) -----------------

static void flip_byte(uint32_t id, off_t offset)
{
    char path[PATH_CAP];
    segment_path(path, STORE_DIR, id);

    int fd = open(path, O_RDWR);
    assert(fd != -1);

    uint8_t byte;

    assert(pread(fd, &byte, 1, offset) == 1);

    byte ^= 1;

    assert(pwrite(fd, &byte, 1, offset) == 1);

    close(fd);
}

static void truncate_segment(uint32_t id, off_t size)
{
    char path[PATH_CAP];
    segment_path(path, STORE_DIR, id);

    assert(truncate(path, size) != -1);
}

// adds n bytes that are not a record to the end of a segment
static void append_junk_in(const char *dir, uint32_t id, size_t n)
{
    char path[PATH_CAP];
    segment_path(path, dir, id);

    int fd = open(path, O_WRONLY | O_APPEND);
    assert(fd != -1);

    char junk[64];
    assert(n <= sizeof(junk));
    memset(junk, 0xEE, n);

    assert(write(fd, junk, n) == (ssize_t)n);

    close(fd);
}

static void append_junk(uint32_t id, size_t n)
{
    append_junk_in(STORE_DIR, id, n);
}

static void delete_segment(uint32_t id)
{
    char path[PATH_CAP];
    segment_path(path, STORE_DIR, id);

    assert(unlink(path) == 0);
}

static void rename_segment(uint32_t from, uint32_t to)
{
    char from_path[PATH_CAP], to_path[PATH_CAP];
    segment_path(from_path, STORE_DIR, from);
    segment_path(to_path, STORE_DIR, to);

    assert(rename(from_path, to_path) == 0);
}

// ---- tests --------------------------------------------------------------

void test_open(void)
{
    kv_t *kv = fresh_store();

    // a new store starts with a single, empty first segment
    assert(segment_count(STORE_DIR) == 1);
    assert(last_segment_id(STORE_DIR) == FIRST_SEGMENT);
    assert(active_segment_size(STORE_DIR) == 0);

    kv_close(kv);

    TEST_PASSED();
}

void test_put_and_get(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    assert_get(kv, "hello", "world");

    kv_close(kv);

    TEST_PASSED();
}

void test_put_close_and_get(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    reopen(&kv);

    assert_get(kv, "hello", "world");

    kv_close(kv);

    TEST_PASSED();
}

void test_put_close_and_get_absent(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    reopen(&kv);

    assert_absent(kv, "hello100");

    kv_close(kv);

    TEST_PASSED();
}

void test_key_override(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    reopen(&kv);

    assert(kv_put(kv, "hello", "darkness") == KV_OK);

    reopen(&kv);

    assert_get(kv, "hello", "darkness");

    kv_close(kv);

    TEST_PASSED();
}

void test_delete(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    assert(kv_delete(kv, "hello") == KV_OK);

    assert_absent(kv, "hello");

    reopen(&kv);

    assert_absent(kv, "hello");

    kv_close(kv);

    TEST_PASSED();
}

void test_torn_tail_payload(void)
{
    kv_t *kv = fresh_store();

    off_t trunc_size = put_all(kv);

    kv_close(kv);

    // cut the last byte of the last record's value
    truncate_segment(FIRST_SEGMENT, active_segment_size(STORE_DIR) - 1);

    kv = open_store();

    assert_recovered_and_writable(&kv, trunc_size);

    kv_close(kv);

    TEST_PASSED();
}

void test_torn_tail_header(void)
{
    kv_t *kv = fresh_store();

    off_t trunc_size = put_all(kv);

    kv_close(kv);

    // leave the last record with one byte short of a full header
    truncate_segment(FIRST_SEGMENT, active_segment_size(STORE_DIR) - last_payload_len() - 1);

    kv = open_store();

    assert_recovered_and_writable(&kv, trunc_size);

    kv_close(kv);

    TEST_PASSED();
}

void test_tail_corruption(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    kv_close(kv);

    // flip the last header byte of the last record; its length is unchanged
    flip_byte(FIRST_SEGMENT, active_segment_size(STORE_DIR) - last_payload_len() - 1);

    kv = open_store();

    assert_good_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

void test_mid_file_corruption(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    kv_close(kv);

    // flip a byte inside the first record
    flip_byte(FIRST_SEGMENT, 1);

    off_t size_before = total_log_size(STORE_DIR);

    assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_CORRUPT);

    // a refused open must not cut anything off the log
    assert(total_log_size(STORE_DIR) == size_before);

    TEST_PASSED();
}

void test_open_io_error(void)
{
    remove_store();

    // a directory where the first segment should be makes open() fail
    char path[PATH_CAP];
    segment_path(path, STORE_DIR, FIRST_SEGMENT);

    assert(mkdir(path, 0755) == 0);

    assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_IO);

    assert(rmdir(path) == 0);

    TEST_PASSED();
}

void test_open_rejects_bad_interval(void)
{
    remove_store();

    assert_open_fails(KV_SYNC_INTERVAL, 0, KV_ERR_INVALID);
    assert_open_fails(KV_SYNC_INTERVAL, -5, KV_ERR_INVALID);

    // a rejected kv_open must not get in the way of a later one
    kv_t *kv = open_store_with(KV_SYNC_NONE, 0);
    put_all(kv);
    assert_all_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

void test_open_rejects_null_out(void)
{
    remove_store();

    assert(try_open(KV_SYNC_ALWAYS, 0, NULL) == KV_ERR_INVALID);

    TEST_PASSED();
}

void test_null_handle(void)
{
    char *value = NULL;

    assert(kv_put(NULL, "hello", "world") == KV_ERR_INVALID);
    assert(kv_get(NULL, "hello", &value) == KV_ERR_INVALID);
    assert(value == NULL);
    assert(kv_exists(NULL, "hello") == KV_ERR_INVALID);
    assert(kv_delete(NULL, "hello") == KV_ERR_INVALID);
    assert(kv_reset(NULL) == KV_ERR_INVALID);

    kv_close(NULL); // harmless

    TEST_PASSED();
}

void test_sync_modes_round_trip(void)
{
    kv_sync_mode_t modes[] = {KV_SYNC_NONE, KV_SYNC_ALWAYS, KV_SYNC_INTERVAL};

    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++)
    {
        int interval = modes[m] == KV_SYNC_INTERVAL ? 50 : 0;

        remove_store();

        kv_t *kv = open_store_with(modes[m], interval);

        put_all(kv);
        assert(kv_delete(kv, data[0][0]) == KV_OK);
        assert_absent(kv, data[0][0]);

        kv_close(kv);

        kv = open_store_with(modes[m], interval);

        assert_absent(kv, data[0][0]);
        for (int i = 1; i < N; i++)
            assert_get(kv, data[i][0], data[i][1]);

        kv_close(kv);
    }

    TEST_PASSED();
}

// writes before and after the interval elapses both work, so the
// fdatasync path in KV_SYNC_INTERVAL mode is exercised, not just skipped
void test_sync_interval_elapses(void)
{
    remove_store();

    kv_t *kv = open_store_with(KV_SYNC_INTERVAL, 20);

    assert(kv_put(kv, data[0][0], data[0][1]) == KV_OK); // within the interval: no sync

    usleep(40 * 1000);

    assert(kv_put(kv, data[1][0], data[1][1]) == KV_OK); // interval elapsed: syncs
    assert(kv_put(kv, data[2][0], data[2][1]) == KV_OK);

    kv_close(kv);

    kv = open_store_with(KV_SYNC_INTERVAL, 20);
    assert_all_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

void test_should_sync(void)
{
    // KV_SYNC_NONE never syncs, whatever the times are
    assert(should_sync(KV_SYNC_NONE, 0, 0, 0) == 0);
    assert(should_sync(KV_SYNC_NONE, 1000000, 0, 10) == 0);

    // KV_SYNC_ALWAYS always syncs, even with no time elapsed
    assert(should_sync(KV_SYNC_ALWAYS, 5, 5, 0) == 1);
    assert(should_sync(KV_SYNC_ALWAYS, 5, 5, 1000) == 1);

    // KV_SYNC_INTERVAL syncs once now - last >= interval
    assert(should_sync(KV_SYNC_INTERVAL, 1000, 1000, 50) == 0); // 0 elapsed
    assert(should_sync(KV_SYNC_INTERVAL, 1049, 1000, 50) == 0); // 49 < 50
    assert(should_sync(KV_SYNC_INTERVAL, 1050, 1000, 50) == 1); // exactly 50
    assert(should_sync(KV_SYNC_INTERVAL, 5000, 1000, 50) == 1); // well past

    // a huge interval (what the sync_interval = timestamp bug produced)
    // must keep it from syncing
    assert(should_sync(KV_SYNC_INTERVAL, 1050, 1000, 1000000) == 0);

    TEST_PASSED();
}

void test_kv_strerror(void)
{
    kv_status_t all[] = {KV_OK, KV_NOT_FOUND, KV_ERR_IO, KV_ERR_CORRUPT,
                         KV_ERR_NOMEM, KV_ERR_SYNC, KV_ERR_INVALID, KV_ERR_OTHER};
    int count = sizeof(all) / sizeof(all[0]);

    for (int i = 0; i < count; i++)
    {
        const char *msg = kv_strerror(all[i]);

        assert(msg != NULL && msg[0] != '\0');

        // every status has its own message
        for (int j = i + 1; j < count; j++)
            assert(strcmp(msg, kv_strerror(all[j])) != 0);
    }

    // an out-of-range value still gets a message
    assert(kv_strerror((kv_status_t)12345)[0] != '\0');

    // errors are negative, non-errors are not
    assert(KV_OK >= 0 && KV_NOT_FOUND >= 0);
    assert(KV_ERR_IO < 0 && KV_ERR_CORRUPT < 0 && KV_ERR_NOMEM < 0);
    assert(KV_ERR_SYNC < 0 && KV_ERR_INVALID < 0 && KV_ERR_OTHER < 0);

    TEST_PASSED();
}

// NULL and empty keys are rejected by every call, and nothing is touched
void test_invalid_keys(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    off_t size_before = total_log_size(STORE_DIR);
    char *bad_keys[] = {NULL, ""};

    for (int i = 0; i < 2; i++)
    {
        char *value = NULL;

        assert(kv_put(kv, bad_keys[i], "v") == KV_ERR_INVALID);
        assert(kv_get(kv, bad_keys[i], &value) == KV_ERR_INVALID);
        assert(value == NULL);
        assert(kv_exists(kv, bad_keys[i]) == KV_ERR_INVALID);
        assert(kv_delete(kv, bad_keys[i]) == KV_ERR_INVALID);
    }

    // the rejected calls wrote nothing and changed nothing
    assert(total_log_size(STORE_DIR) == size_before);
    assert_all_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

void test_null_value(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    off_t size_before = total_log_size(STORE_DIR);

    // put rejects a NULL value
    assert(kv_put(kv, "newkey", NULL) == KV_ERR_INVALID);
    assert(kv_exists(kv, "newkey") == KV_NOT_FOUND);

    // get rejects a NULL out-pointer, even for a key that exists
    assert(kv_get(kv, data[0][0], NULL) == KV_ERR_INVALID);

    assert(total_log_size(STORE_DIR) == size_before);
    assert_all_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

// an empty value is a real value: it round-trips and survives a restart
void test_empty_value(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "blank", "") == KV_OK);
    assert_get(kv, "blank", "");

    // overwriting with an empty value replaces the old one
    assert(kv_put(kv, "fruit", "mango") == KV_OK);
    assert(kv_put(kv, "fruit", "") == KV_OK);
    assert_get(kv, "fruit", "");

    reopen(&kv);

    assert_get(kv, "blank", "");
    assert_get(kv, "fruit", "");

    // an empty value is not a delete
    assert(kv_exists(kv, "blank") == KV_OK);

    kv_close(kv);

    TEST_PASSED();
}

void test_exists(void)
{
    kv_t *kv = fresh_store();

    assert(kv_exists(kv, "hello") == KV_NOT_FOUND);

    assert(kv_put(kv, "hello", "world") == KV_OK);
    assert(kv_exists(kv, "hello") == KV_OK);
    assert(kv_exists(kv, "hello100") == KV_NOT_FOUND);

    // survives a restart
    reopen(&kv);
    assert(kv_exists(kv, "hello") == KV_OK);

    // gone after a delete, including after another restart
    assert(kv_delete(kv, "hello") == KV_OK);
    assert(kv_exists(kv, "hello") == KV_NOT_FOUND);

    reopen(&kv);
    assert(kv_exists(kv, "hello") == KV_NOT_FOUND);

    kv_close(kv);

    TEST_PASSED();
}

// kv_reset empties the store but leaves the handle open and usable
void test_reset(void)
{
    kv_t *kv = fresh_store();

    // resetting an empty store is not an error
    assert(kv_reset(kv) == KV_OK);
    assert(kv_reset(kv) == KV_OK);

    assert(kv_put(kv, "hello", "world") == KV_OK);
    off_t one_record = total_log_size(STORE_DIR);
    put_all(kv);

    uint32_t id_before = last_segment_id(STORE_DIR);

    assert(kv_reset(kv) == KV_OK);

    // what is left is one new, empty segment: ids are not reused
    assert(segment_count(STORE_DIR) == 1);
    assert(last_segment_id(STORE_DIR) > id_before);
    assert(total_log_size(STORE_DIR) == 0);

    assert_absent(kv, "hello");
    for (int i = 0; i < N; i++)
        assert(kv_exists(kv, data[i][0]) == KV_NOT_FOUND);

    // the same handle accepts writes, starting again at the front of the new segment
    assert(kv_put(kv, "hello", "world") == KV_OK);
    assert(total_log_size(STORE_DIR) == one_record);
    assert_get(kv, "hello", "world");

    // after a restart only what was written after the reset is there
    reopen(&kv);

    assert_get(kv, "hello", "world");
    for (int i = 0; i < N; i++)
        assert(kv_exists(kv, data[i][0]) == KV_NOT_FOUND);

    // reset followed directly by close must be safe
    assert(kv_reset(kv) == KV_OK);
    kv_close(kv);

    TEST_PASSED();
}

// ---- directories and multiple stores ------------------------------------

static kv_status_t try_open_dir(const char *dir, kv_t **out)
{
    return try_open_with(dir, KV_SYNC_ALWAYS, 0, BIG_SEG_SIZE, out);
}

static kv_t *open_dir(const char *dir)
{
    return open_with(dir, KV_SYNC_ALWAYS, 0, BIG_SEG_SIZE);
}

static void assert_dir_open_fails(const char *dir, kv_status_t expected)
{
    kv_t *kv = (kv_t *)0x1; // junk, so we can tell that kv_open cleared it

    assert(try_open_dir(dir, &kv) == expected);
    assert(kv == NULL);
}

void test_open_creates_directory(void)
{
    char root[PATH_CAP], dir[PATH_CAP], first[PATH_CAP];

    make_temp_dir(root);
    join_path(dir, root, "store");
    segment_path(first, dir, FIRST_SEGMENT);

    assert(access(dir, F_OK) == -1 && errno == ENOENT);

    kv_t *kv = open_dir(dir);

    struct stat st;
    assert(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));
    assert(segment_count(dir) == 1);
    assert(file_size_of(first) == 0);

    // the record lands in this directory's segment
    assert(kv_put(kv, "hello", "world") == KV_OK);
    assert(file_size_of(first) > 0);

    kv_close(kv);

    // opening a directory that already exists keeps its data
    kv = open_dir(dir);
    assert_get(kv, "hello", "world");
    kv_close(kv);

    remove_store_dir(dir);
    assert(rmdir(root) == 0);

    TEST_PASSED();
}

// two stores open at the same time must not see or disturb each other
void test_two_stores_are_independent(void)
{
    char dir_a[PATH_CAP], dir_b[PATH_CAP];

    make_temp_dir(dir_a);
    make_temp_dir(dir_b);

    kv_t *a = open_dir(dir_a);
    kv_t *b = open_dir(dir_b);

    // the same key holds a different value in each
    assert(kv_put(a, "who", "store-a") == KV_OK);
    assert(kv_put(b, "who", "store-b") == KV_OK);
    assert_get(a, "who", "store-a");
    assert_get(b, "who", "store-b");

    // a key written to one is not visible in the other, and its log is untouched
    off_t b_size = total_log_size(dir_b);

    assert(kv_put(a, "only-a", "1") == KV_OK);
    assert_absent(b, "only-a");
    assert(total_log_size(dir_b) == b_size);

    // deleting in one leaves the other alone
    assert(kv_delete(a, "who") == KV_OK);
    assert_absent(a, "who");
    assert_get(b, "who", "store-b");
    assert(total_log_size(dir_b) == b_size);

    // so does resetting one
    assert(kv_reset(a) == KV_OK);
    assert(kv_exists(a, "only-a") == KV_NOT_FOUND);
    assert_get(b, "who", "store-b");
    assert(total_log_size(dir_b) == b_size);

    // closing one leaves the other usable
    assert(kv_put(a, "last", "from-a") == KV_OK);
    kv_close(a);

    assert(kv_put(b, "after", "close") == KV_OK);
    assert_get(b, "after", "close");
    kv_close(b);

    // after a restart (in the other order) each has only its own data
    b = open_dir(dir_b);
    a = open_dir(dir_a);

    assert_get(a, "last", "from-a");
    assert(kv_exists(a, "who") == KV_NOT_FOUND);
    assert(kv_exists(a, "only-a") == KV_NOT_FOUND);
    assert(kv_exists(a, "after") == KV_NOT_FOUND);

    assert_get(b, "who", "store-b");
    assert_get(b, "after", "close");
    assert(kv_exists(b, "last") == KV_NOT_FOUND);
    assert(kv_exists(b, "only-a") == KV_NOT_FOUND);

    kv_close(a);
    kv_close(b);

    remove_store_dir(dir_a);
    remove_store_dir(dir_b);

    TEST_PASSED();
}

// only the last level of the path is created
void test_open_missing_parent(void)
{
    char root[PATH_CAP], parent[PATH_CAP], dir[PATH_CAP];

    make_temp_dir(root);
    join_path(parent, root, "missing");
    join_path(dir, parent, "store");

    errno = 0;
    assert_dir_open_fails(dir, KV_ERR_IO);
    assert(errno == ENOENT);

    // nothing was created
    assert(access(parent, F_OK) == -1 && errno == ENOENT);

    assert(rmdir(root) == 0);

    TEST_PASSED();
}

void test_open_path_is_a_file(void)
{
    char root[PATH_CAP], file[PATH_CAP];
    const char contents[] = "not a directory";

    make_temp_dir(root);
    join_path(file, root, "plain.log");

    int fd = open(file, O_WRONLY | O_CREAT, 0644);
    assert(fd != -1);
    assert(write(fd, contents, sizeof(contents)) == (ssize_t)sizeof(contents));
    close(fd);

    errno = 0;
    assert_dir_open_fails(file, KV_ERR_IO);
    assert(errno == ENOTDIR);

    // the file is left as it was
    assert(file_size_of(file) == (off_t)sizeof(contents));

    assert(unlink(file) == 0);
    assert(rmdir(root) == 0);

    TEST_PASSED();
}

void test_open_rejects_bad_dir(void)
{
    assert_dir_open_fails(NULL, KV_ERR_INVALID);
    assert_dir_open_fails("", KV_ERR_INVALID);

    TEST_PASSED();
}

// ---- segments -----------------------------------------------------------

// pins the on-disk record layout that HEADER_BYTES and record_size() rely on
void test_record_size_on_disk(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "k", "v") == KV_OK);
    assert(active_segment_size(STORE_DIR) == HEADER_BYTES + 1 + 1);

    // a delete is a record too: header and key, no value
    assert(kv_delete(kv, "k") == KV_OK);
    assert(active_segment_size(STORE_DIR) == (HEADER_BYTES + 1 + 1) + (HEADER_BYTES + 1));

    kv_close(kv);

    TEST_PASSED();
}

// a segment that is exactly full is still one segment; the next record starts another
void test_rolls_when_segment_is_full(void)
{
    // the first two records fit exactly, the third does not
    uint64_t max = data_record_size(0) + data_record_size(1);

    kv_t *kv = fresh_store_sized(max);

    assert(kv_put(kv, data[0][0], data[0][1]) == KV_OK);
    assert(kv_put(kv, data[1][0], data[1][1]) == KV_OK);

    assert(segment_count(STORE_DIR) == 1);
    assert(active_segment_size(STORE_DIR) == (off_t)max);

    assert(kv_put(kv, data[2][0], data[2][1]) == KV_OK);

    assert(segment_count(STORE_DIR) == 2);
    assert(last_segment_id(STORE_DIR) == FIRST_SEGMENT + 1);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT) == (off_t)max);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT + 1) == (off_t)data_record_size(2));

    // reads work across the segments, before and after a restart
    assert_all_records(kv);

    reopen_sized(&kv, max);

    assert(segment_count(STORE_DIR) == 2);
    assert_all_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

void test_many_records_many_segments(void)
{
    const int count = 100;
    const uint64_t max = 200;

    kv_t *kv = fresh_store_sized(max);

    put_numbered(kv, count);

    uint32_t ids[MAX_SEGMENTS];
    size_t n = list_segment_ids(STORE_DIR, ids);

    assert(n > 5);

    for (size_t i = 0; i < n; i++)
    {
        // ids count up from 1 without gaps
        assert(ids[i] == i + 1);

        // a segment is never over the limit, and only the newest may be empty
        assert(segment_size(STORE_DIR, ids[i]) <= (off_t)max);
        if (i + 1 < n)
            assert(segment_size(STORE_DIR, ids[i]) > 0);
    }

    assert_numbered(kv, count);

    reopen_sized(&kv, max);

    assert(segment_count(STORE_DIR) == n);
    assert_numbered(kv, count);

    kv_close(kv);

    TEST_PASSED();
}

// the newest record for a key wins even when the older one sits in a sealed segment
void test_overwrite_and_delete_across_segments(void)
{
    // room for the first two records and a little more, but not a third
    uint64_t max = data_record_size(0) + data_record_size(1) + 3;

    kv_t *kv = fresh_store_sized(max);

    put_all(kv);                                    // segment 1: fruit, vegetable; segment 2: tree
    assert(kv_put(kv, "fruit", "apple") == KV_OK);  // overwrites a key in sealed segment 1
    assert(kv_delete(kv, "vegetable") == KV_OK);    // deletes one from segment 1; rolls to segment 3

    assert(segment_count(STORE_DIR) == 3);

    assert_get(kv, "fruit", "apple");
    assert_absent(kv, "vegetable");
    assert_get(kv, "tree", "banyan");

    reopen_sized(&kv, max);

    assert_get(kv, "fruit", "apple");
    assert_absent(kv, "vegetable");
    assert_get(kv, "tree", "banyan");

    kv_close(kv);

    TEST_PASSED();
}

// a record bigger than a whole segment still gets stored, in a segment of its own
void test_oversized_record_gets_its_own_segment(void)
{
    const uint64_t max = 50;

    char big[101];
    memset(big, 'x', 100);
    big[100] = '\0';

    assert(record_size("big1", big) > max);

    kv_t *kv = fresh_store_sized(max);

    // an empty segment takes it as it is: no roll first, so no empty segment is left behind
    assert(kv_put(kv, "big1", big) == KV_OK);
    assert(segment_count(STORE_DIR) == 1);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT) == (off_t)record_size("big1", big));

    // the segment is over the limit, so whatever comes next goes to a new one
    assert(kv_put(kv, "small", "v") == KV_OK);
    assert(segment_count(STORE_DIR) == 2);

    assert(kv_put(kv, "big2", big) == KV_OK);
    assert(segment_count(STORE_DIR) == 3);

    // only the newest segment may be empty
    for (uint32_t id = FIRST_SEGMENT; id < last_segment_id(STORE_DIR); id++)
        assert(segment_size(STORE_DIR, id) > 0);

    assert_get(kv, "big1", big);
    assert_get(kv, "small", "v");
    assert_get(kv, "big2", big);

    reopen_sized(&kv, max);

    assert_get(kv, "big1", big);
    assert_get(kv, "small", "v");
    assert_get(kv, "big2", big);

    kv_close(kv);

    TEST_PASSED();
}

// after a restart, writes continue in the newest segment instead of starting over
void test_reopen_continues_in_last_segment(void)
{
    uint64_t max = data_record_size(0) + data_record_size(1);

    kv_t *kv = fresh_store_sized(max);

    put_all(kv); // segment 1 is full, segment 2 holds the last record

    off_t sealed_size = segment_size(STORE_DIR, FIRST_SEGMENT);

    reopen_sized(&kv, max);

    assert(kv_put(kv, "river", "ganga") == KV_OK); // fits next to the last record

    assert(segment_count(STORE_DIR) == 2);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT) == sealed_size);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT + 1) ==
           (off_t)(data_record_size(2) + record_size("river", "ganga")));

    reopen_sized(&kv, max);

    assert_all_records(kv);
    assert_get(kv, "river", "ganga");

    kv_close(kv);

    TEST_PASSED();
}

// a torn write in the newest segment is repaired even when sealed segments come before it
void test_torn_tail_in_active_segment_after_roll(void)
{
    uint64_t max = data_record_size(0) + data_record_size(1);

    kv_t *kv = fresh_store_sized(max);

    put_all(kv);
    kv_close(kv);

    // cut the last byte of the last record, which is the only one in segment 2
    truncate_segment(FIRST_SEGMENT + 1, segment_size(STORE_DIR, FIRST_SEGMENT + 1) - 1);

    kv = open_store_sized(max);

    assert_good_records(kv);

    assert(segment_count(STORE_DIR) == 2);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT) == (off_t)max);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT + 1) == 0);

    // and it takes writes again
    assert(kv_put(kv, data[2][0], data[2][1]) == KV_OK);

    reopen_sized(&kv, max);

    assert_all_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

// a sealed segment was complete before the next one existed, so any damage in it is
// real corruption: the store refuses to open, and nothing is cut off
void test_damage_in_sealed_segment_is_corruption(void)
{
    uint64_t max = data_record_size(0) + data_record_size(1);

    for (int damage = 0; damage < 3; damage++)
    {
        kv_t *kv = fresh_store_sized(max);

        put_all(kv);
        kv_close(kv);

        assert(segment_count(STORE_DIR) == 2);

        switch (damage)
        {
        case 0: // a byte inside the first record
            flip_byte(FIRST_SEGMENT, 1);
            break;
        case 1: // a torn write: the last record is cut short
            truncate_segment(FIRST_SEGMENT, max - 1);
            break;
        case 2: // the last byte of the segment, where an active segment would recover
            flip_byte(FIRST_SEGMENT, max - 1);
            break;
        }

        off_t first_before = segment_size(STORE_DIR, FIRST_SEGMENT);
        off_t second_before = segment_size(STORE_DIR, FIRST_SEGMENT + 1);

        assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_CORRUPT);

        assert(segment_size(STORE_DIR, FIRST_SEGMENT) == first_before);
        assert(segment_size(STORE_DIR, FIRST_SEGMENT + 1) == second_before);
    }

    TEST_PASSED();
}

// segment ids only have to increase: gaps (left by compaction later) are fine
void test_segment_ids_with_gaps(void)
{
    const uint64_t max = 40; // one record per segment

    kv_t *kv = fresh_store_sized(max);

    put_all(kv);
    kv_close(kv);

    assert(segment_count(STORE_DIR) == 3);

    rename_segment(2, 5);
    rename_segment(3, 8);

    kv = open_store_sized(max);

    assert_all_records(kv);
    assert(segment_count(STORE_DIR) == 3);
    assert(last_segment_id(STORE_DIR) == 8);

    // a new segment is numbered after the newest one
    assert(kv_put(kv, "river", "ganga") == KV_OK);
    assert(last_segment_id(STORE_DIR) == 9);

    reopen_sized(&kv, max);

    assert_all_records(kv);
    assert_get(kv, "river", "ganga");

    kv_close(kv);

    TEST_PASSED();
}

// only files named exactly like segments count; everything else is left alone
void test_unrelated_files_are_ignored(void)
{
    char dir[PATH_CAP];
    make_temp_dir(dir);

    kv_t *kv = open_dir(dir);
    put_all(kv);
    kv_close(kv);

    const char *junk[] = {
        "notes.txt",
        "0000000001.hint",      // a hint file belongs to a segment but is not one
        "00000001.data",        // too few digits
        "00000000a1.data",      // not all digits
        "9999999999.data",      // does not fit in a 32-bit id
        "0000000002.DATA",      // wrong case
        "0000000003.data.tmp",  // a leftover temporary file
        "LOCK.old",            // close to the store's own LOCK file, but not it
        ".hidden"};
    size_t count = sizeof(junk) / sizeof(junk[0]);

    char path[PATH_CAP];
    for (size_t i = 0; i < count; i++)
    {
        join_path(path, dir, junk[i]);
        create_file(path, "x");
    }

    kv = open_dir(dir);

    assert_all_records(kv);
    assert(segment_count(dir) == 1);

    kv_close(kv);

    for (size_t i = 0; i < count; i++)
    {
        join_path(path, dir, junk[i]);
        assert(file_size_of(path) == 1);
        assert(unlink(path) == 0);
    }

    remove_store_dir(dir);

    TEST_PASSED();
}

// a failed write can leave stray bytes after the last record; they must not end up
// inside a sealed segment, where they would count as corruption
void test_seal_cuts_off_stray_bytes(void)
{
    const uint64_t max = 40;

    kv_t *kv = fresh_store_sized(max);

    assert(kv_put(kv, data[0][0], data[0][1]) == KV_OK);

    append_junk(FIRST_SEGMENT, 10);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT) == (off_t)(data_record_size(0) + 10));

    // does not fit in segment 1, so segment 1 is sealed
    assert(kv_put(kv, data[1][0], data[1][1]) == KV_OK);

    assert(segment_count(STORE_DIR) == 2);
    assert(segment_size(STORE_DIR, FIRST_SEGMENT) == (off_t)data_record_size(0));

    reopen_sized(&kv, max); // would fail with KV_ERR_CORRUPT if the junk had been kept

    assert_get(kv, data[0][0], data[0][1]);
    assert_get(kv, data[1][0], data[1][1]);

    kv_close(kv);

    TEST_PASSED();
}

void test_reset_with_many_segments(void)
{
    const uint64_t max = 40; // one record per segment

    kv_t *kv = fresh_store_sized(max);

    put_all(kv);

    assert(segment_count(STORE_DIR) == 3);
    uint32_t newest_before = last_segment_id(STORE_DIR);

    assert(kv_reset(kv) == KV_OK);

    // every old segment is gone; one new, empty one remains, numbered after them
    assert(segment_count(STORE_DIR) == 1);
    assert(last_segment_id(STORE_DIR) == newest_before + 1);
    assert(total_log_size(STORE_DIR) == 0);

    for (uint32_t id = FIRST_SEGMENT; id <= newest_before; id++)
    {
        char path[PATH_CAP];
        segment_path(path, STORE_DIR, id);
        assert_missing(path);
    }

    for (int i = 0; i < N; i++)
        assert(kv_exists(kv, data[i][0]) == KV_NOT_FOUND);

    // the store is usable, and keeps rolling
    put_all(kv);
    assert_all_records(kv);

    reopen_sized(&kv, max);

    assert_all_records(kv);

    kv_close(kv);

    TEST_PASSED();
}

// segments belong to the store's directory, not to the directory the program runs in:
// that holds for the files made by opening, rolling and resetting
void test_segments_live_in_the_store_directory(void)
{
    const uint64_t max = 40; // one record per segment

    remove_store(); // nothing in the current directory to begin with

    char dir[PATH_CAP];
    make_temp_dir(dir);

    kv_t *kv = open_with(dir, KV_SYNC_ALWAYS, 0, max);

    put_data(kv); // rolls twice
    assert(segment_count(dir) == 3);
    assert(segment_count(STORE_DIR) == 0);

    // a reset removes this directory's segments and starts a new one in it
    uint32_t newest_before = last_segment_id(dir);

    assert(kv_reset(kv) == KV_OK);

    assert(segment_count(dir) == 1);
    assert(last_segment_id(dir) == newest_before + 1);
    assert(segment_count(STORE_DIR) == 0);

    put_data(kv);
    assert(segment_count(STORE_DIR) == 0);

    kv_close(kv);

    // a restart finds everything again, in the same place
    kv = open_with(dir, KV_SYNC_ALWAYS, 0, max);

    assert_all_records(kv);
    assert(segment_count(STORE_DIR) == 0);

    kv_close(kv);

    remove_store_dir(dir);

    TEST_PASSED();
}

// descriptors open in this process (Linux: one entry per descriptor in /proc/self/fd)
static size_t open_fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    assert(d != NULL);

    size_t n = 0;
    while (readdir(d) != NULL)
        n++;

    closedir(d);

    return n;
}

// every segment and the directory are closed again, whether the open worked or not
void test_open_and_close_do_not_leak_descriptors(void)
{
    const uint64_t max = 40; // a segment per record: several descriptors per store

    kv_t *kv = fresh_store_sized(max);

    put_all(kv);
    kv_close(kv);

    assert(segment_count(STORE_DIR) == 3);

    size_t before = open_fd_count();

    for (int i = 0; i < 20; i++)
    {
        kv = open_store_sized(max);
        assert_all_records(kv);
        kv_close(kv);
    }

    assert(open_fd_count() == before);

    // a refused open gives its descriptors back as well
    flip_byte(FIRST_SEGMENT, 1);

    for (int i = 0; i < 20; i++)
    {
        kv_t *failed = (kv_t *)0x1;

        assert(try_open_with(STORE_DIR, KV_SYNC_ALWAYS, 0, max, &failed) == KV_ERR_CORRUPT);
        assert(failed == NULL);
    }

    assert(open_fd_count() == before);

    TEST_PASSED();
}

// kv_reset closes the segments it deletes: every reset gives their descriptors back, and
// kv_close gives back the rest
void test_reset_does_not_leak_descriptors(void)
{
    const uint64_t max = 40; // a segment per record: several descriptors per store

    size_t before = open_fd_count();

    kv_t *kv = fresh_store_sized(max);

    size_t one_segment = open_fd_count(); // the directory and a single, empty segment

    for (int round = 0; round < 5; round++)
    {
        put_numbered(kv, 6);
        assert(segment_count(STORE_DIR) == 6);
        assert(open_fd_count() > one_segment); // one more descriptor per segment

        assert(kv_reset(kv) == KV_OK);

        assert(segment_count(STORE_DIR) == 1);
        assert(open_fd_count() == one_segment);
    }

    kv_close(kv);

    assert(open_fd_count() == before);

    TEST_PASSED();
}

// a reset that fails halfway through deleting must not damage the process, must say that
// the store can no longer be trusted, and must leave something that can be opened again
void test_reset_failing_halfway(void)
{
    const uint64_t max = 40; // one record per segment

    size_t before = open_fd_count();
    int stdin_was_open = fcntl(0, F_GETFD) != -1;

    kv_t *kv = fresh_store_sized(max);

    put_numbered(kv, 4); // key0..key3 in segments 1..4
    assert(segment_count(STORE_DIR) == 4);

    // swap segment 2's file for a directory: deleting segment 1 works, deleting segment 2
    // does not. The store keeps its descriptor for the file, which now has another name.
    char seg2[PATH_CAP], moved[PATH_CAP];
    segment_path(seg2, STORE_DIR, 2);
    join_path(moved, STORE_DIR, "moved.tmp");

    assert(rename(seg2, moved) == 0);
    assert(mkdir(seg2, 0755) == 0);

    assert(kv_reset(kv) < 0);

    // part of the data is gone and part is not: the store must refuse to carry on
    assert(kv_put(kv, "fruit", "mango") == KV_ERR_SYNC);
    assert(kv_delete(kv, "key3") == KV_ERR_SYNC);
    assert(kv_reset(kv) == KV_ERR_SYNC);

    kv_close(kv);

    // closing gives back the store's descriptors and nobody else's: stdin is descriptor 0,
    // which is what a segment entry that was zeroed instead of marked closed would point at
    if (stdin_was_open)
        assert(fcntl(0, F_GETFD) != -1);

    assert(open_fd_count() == before);

    // what is left on disk is valid, so the store opens again, without segment 1
    // and with the records in the segments that were not deleted
    kv = open_store_sized(max);

    assert_absent(kv, "key0");
    assert_get(kv, "key2", "value2");
    assert_get(kv, "key3", "value3");

    assert(kv_put(kv, "fruit", "mango") == KV_OK);
    assert_get(kv, "fruit", "mango");

    kv_close(kv);

    assert(rmdir(seg2) == 0);
    assert(unlink(moved) == 0);

    TEST_PASSED();
}

// a tombstone whose put is no longer there is harmless. That is what is left when a reset
// is interrupted after deleting its oldest segments, and what compaction will produce
void test_tombstone_without_its_put(void)
{
    const uint64_t max = 40; // one record per segment

    kv_t *kv = fresh_store_sized(max);

    assert(kv_put(kv, "fruit", "mango") == KV_OK);      // segment 1
    assert(kv_put(kv, "vegetable", "potato") == KV_OK); // segment 2
    assert(kv_delete(kv, "fruit") == KV_OK);            // segment 3: a tombstone for segment 1's put
    assert(kv_put(kv, "tree", "banyan") == KV_OK);      // segment 4: a key that is never deleted
    assert(kv_delete(kv, "vegetable") == KV_OK);        // segment 5: a tombstone for segment 2's put

    assert(segment_count(STORE_DIR) == 5);

    kv_close(kv);

    // delete the oldest segments one at a time, as an interrupted reset would, and check
    // that the store still opens each time
    for (uint32_t id = 1; id <= 3; id++)
    {
        delete_segment(id);

        kv = open_store_sized(max);

        assert_absent(kv, "fruit");
        assert_absent(kv, "vegetable");
        assert_get(kv, "tree", "banyan");

        kv_close(kv);
    }

    // only "tree" and a tombstone for "vegetable" are left; the store carries on as normal,
    // and a key written again after its orphaned tombstone stays
    kv = open_store_sized(max);

    assert(kv_put(kv, "vegetable", "carrot") == KV_OK);

    reopen_sized(&kv, max);

    assert_get(kv, "vegetable", "carrot");
    assert_get(kv, "tree", "banyan");

    kv_close(kv);

    TEST_PASSED();
}

// an orphaned tombstone only removes what came before it: a later put of the same key survives
void test_put_after_orphaned_tombstone(void)
{
    const uint64_t max = 40; // one record per segment

    kv_t *kv = fresh_store_sized(max);

    assert(kv_put(kv, "fruit", "mango") == KV_OK); // segment 1
    assert(kv_delete(kv, "fruit") == KV_OK);       // segment 2
    assert(kv_put(kv, "fruit", "apple") == KV_OK); // segment 3

    assert(segment_count(STORE_DIR) == 3);

    kv_close(kv);

    delete_segment(1); // the tombstone no longer has a put to remove

    kv = open_store_sized(max);

    assert_get(kv, "fruit", "apple");

    kv_close(kv);

    TEST_PASSED();
}

// an orphaned tombstone does not stop the segment it is in from being replayed: the
// records after it still count
void test_orphaned_tombstone_does_not_hide_what_follows(void)
{
    const uint64_t max = 100;

    char filler[41];
    memset(filler, 'x', 40);
    filler[40] = '\0';

    kv_t *kv = fresh_store_sized(max);

    assert(kv_put(kv, "fruit", "mango") == KV_OK); // segment 1 ...
    assert(kv_put(kv, "pad", filler) == KV_OK);    // ... which this fills

    assert(kv_delete(kv, "fruit") == KV_OK);            // segment 2: the tombstone,
    assert(kv_put(kv, "tree", "banyan") == KV_OK);      // and records after it
    assert(kv_put(kv, "vegetable", "potato") == KV_OK); // in the same segment

    assert(segment_count(STORE_DIR) == 2);

    kv_close(kv);

    delete_segment(1); // the tombstone's put goes with it

    kv = open_store_sized(max);

    assert(segment_count(STORE_DIR) == 1);

    assert_absent(kv, "fruit");
    assert_absent(kv, "pad");
    assert_get(kv, "tree", "banyan");
    assert_get(kv, "vegetable", "potato");

    kv_close(kv);

    TEST_PASSED();
}

// a segment that exists but cannot be opened must stop the open: carrying on without
// it would silently hand back a store that is missing part of its data
void test_unreadable_segment_fails_open(void)
{
    if (geteuid() == 0)
    {
        printf("%s: skipped (running as root, which can open anything)\n", __func__);
        return;
    }

    const uint64_t max = 40; // one record per segment

    kv_t *kv = fresh_store_sized(max);

    put_all(kv);
    kv_close(kv);

    char path[PATH_CAP];
    segment_path(path, STORE_DIR, FIRST_SEGMENT + 1);

    assert(chmod(path, 0000) == 0);

    errno = 0;
    assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_IO);
    assert(errno == EACCES);

    // with the file readable again, nothing was lost
    assert(chmod(path, 0644) == 0);

    kv = open_store_sized(max);
    assert_all_records(kv);
    kv_close(kv);

    TEST_PASSED();
}

// max_seg_size 0 means "use the default", which has to be big enough to be useful
void test_default_segment_size_is_not_tiny(void)
{
    const int count = 20; // about 600 bytes in all

    remove_store();

    kv_t *kv = open_with(STORE_DIR, KV_SYNC_ALWAYS, 0, 0);

    put_numbered(kv, count);

    assert(segment_count(STORE_DIR) == 1);
    assert_numbered(kv, count);

    kv_close(kv);

    TEST_PASSED();
}

// ---- LOCK ---------------------------------------------------------------

// An open that waits for the lock instead of failing would hang the run. SIGALRM kills the
// program after this many seconds, which is reported as a failure, so a hang cannot go unnoticed.
#define LOCK_TEST_TIMEOUT_SECONDS 10

// refused as busy: the status says I/O, errno says why, and no handle comes back
static void assert_open_is_refused_as_busy(const char *dir)
{
    kv_t *other = (kv_t *)0x1; // junk, so we can tell that kv_open cleared it

    errno = 0;
    assert(try_open_dir(dir, &other) == KV_ERR_IO);
    assert(errno == EWOULDBLOCK || errno == EAGAIN);
    assert(other == NULL);
}

// a store directory can be open once at a time. A second open is refused, and a refused open
// changes nothing: not the files (it never gets as far as recovery) and not the descriptors
void test_second_open_of_a_directory_is_refused(void)
{
    alarm(LOCK_TEST_TIMEOUT_SECONDS);

    char dir[PATH_CAP];
    make_temp_dir(dir);

    size_t fds_before = open_fd_count();

    kv_t *kv = open_dir(dir);

    assert(kv_put(kv, "hello", "world") == KV_OK);

    size_t fds_open = open_fd_count();

    // bytes that are not a record: an opener that got as far as recovery would cut them off
    append_junk_in(dir, FIRST_SEGMENT, 10);

    off_t size_with_junk = total_log_size(dir);

    for (int i = 0; i < 20; i++)
        assert_open_is_refused_as_busy(dir);

    assert(total_log_size(dir) == size_with_junk);
    assert(segment_count(dir) == 1);
    assert(open_fd_count() == fds_open);

    // the store that holds the lock carries on
    assert_get(kv, "hello", "world");
    assert(kv_put(kv, "tree", "banyan") == KV_OK);
    assert_get(kv, "tree", "banyan");

    kv_close(kv);

    assert(open_fd_count() == fds_before);

    // closing hands the lock back
    kv = open_dir(dir);

    assert_get(kv, "hello", "world");
    assert_get(kv, "tree", "banyan");

    kv_close(kv);

    remove_store_dir(dir);

    alarm(0);

    TEST_PASSED();
}

// the lock belongs to one directory: other stores are not affected
void test_lock_is_per_directory(void)
{
    alarm(LOCK_TEST_TIMEOUT_SECONDS);

    char dir_a[PATH_CAP], dir_b[PATH_CAP];

    make_temp_dir(dir_a);
    make_temp_dir(dir_b);

    kv_t *a = open_dir(dir_a);
    kv_t *b = open_dir(dir_b); // a different directory: no conflict

    assert_open_is_refused_as_busy(dir_a);
    assert_open_is_refused_as_busy(dir_b);

    kv_close(a);

    kv_t *a_again = open_dir(dir_a); // a's directory is free again ...
    assert_open_is_refused_as_busy(dir_b); // ... and b's still is not

    kv_close(a_again);
    kv_close(b);

    remove_store_dir(dir_a);
    remove_store_dir(dir_b);

    alarm(0);

    TEST_PASSED();
}

// an open that fails after it took the lock gives the lock back, whatever way it failed
void test_failed_open_releases_the_lock(void)
{
    alarm(LOCK_TEST_TIMEOUT_SECONDS);

    uint64_t max = data_record_size(0) + data_record_size(1);

    kv_t *kv = fresh_store_sized(max);

    put_all(kv);
    kv_close(kv);

    flip_byte(FIRST_SEGMENT, 1); // damage in a sealed segment: the open fails with corruption

    // every attempt fails in the same way: none finds the lock still held by an earlier one
    for (int i = 0; i < 3; i++)
        assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_CORRUPT);

    // same for a first segment that cannot be created
    remove_store();

    char path[PATH_CAP];
    segment_path(path, STORE_DIR, FIRST_SEGMENT);

    assert(mkdir(path, 0755) == 0);

    for (int i = 0; i < 3; i++)
        assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_IO);

    assert(rmdir(path) == 0);

    // and the store opens as soon as the cause is gone
    kv = open_store();
    kv_close(kv);

    alarm(0);

    TEST_PASSED();
}

// the lock file is the store's own: it sits in the directory, and is not a segment
void test_lock_file_is_not_a_segment(void)
{
    char dir[PATH_CAP], lock[PATH_CAP];

    make_temp_dir(dir);
    join_path(lock, dir, "LOCK");

    assert_missing(lock);

    kv_t *kv = open_dir(dir);

    assert(access(lock, F_OK) == 0);
    assert(segment_count(dir) == 1);

    assert(kv_put(kv, "hello", "world") == KV_OK);

    kv_close(kv);

    // it can stay between runs: the lock is the flock held on it, not its existence
    kv = open_dir(dir);
    assert_get(kv, "hello", "world");
    kv_close(kv);

    remove_store_dir(dir);

    TEST_PASSED();
}

#define CHILD_OPENED 10
#define CHILD_BUSY 11
#define CHILD_OTHER 12

// tries to open the store in a separate process and reports how that went
static int child_open_result(const char *dir)
{
    fflush(stdout); // so output that is still buffered is not written a second time
    fflush(stderr);

    pid_t pid = fork();
    assert(pid != -1);

    if (pid == 0)
    {
        alarm(LOCK_TEST_TIMEOUT_SECONDS);

        // Start with a stderr that has never been written to, as in a program whose first
        // message is the refusal: the first write to a stream can change errno, and the
        // refusal has to report EWOULDBLOCK even then. This also keeps its messages out
        // of the test output.
        assert(freopen("/dev/null", "w", stderr) != NULL);

        kv_t *kv = NULL;
        kv_status_t rc = try_open_dir(dir, &kv);

        if (rc == KV_OK)
        {
            kv_close(kv);
            _exit(CHILD_OPENED);
        }

        _exit(rc == KV_ERR_IO && (errno == EWOULDBLOCK || errno == EAGAIN) ? CHILD_BUSY : CHILD_OTHER);
    }

    int status = 0;

    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status));

    return WEXITSTATUS(status);
}

// what the lock is for: another process cannot open a store that this one has open
void test_lock_blocks_another_process(void)
{
    alarm(LOCK_TEST_TIMEOUT_SECONDS * 3);

    char dir[PATH_CAP];
    make_temp_dir(dir);

    kv_t *kv = open_dir(dir);

    assert(kv_put(kv, "hello", "world") == KV_OK);

    assert(child_open_result(dir) == CHILD_BUSY);

    // the refused process did not disturb it
    assert_get(kv, "hello", "world");

    kv_close(kv);

    // once it is closed, another process can have it, and finds the data
    assert(child_open_result(dir) == CHILD_OPENED);

    kv = open_dir(dir);

    assert_get(kv, "hello", "world");

    kv_close(kv);

    remove_store_dir(dir);

    alarm(0);

    TEST_PASSED();
}

int main(void)
{
    test_open();
    test_put_and_get();
    test_put_close_and_get();
    test_put_close_and_get_absent();
    test_key_override();
    test_delete();
    test_torn_tail_payload();
    test_torn_tail_header();
    test_tail_corruption();
    test_mid_file_corruption();
    test_open_io_error();
    test_open_rejects_bad_interval();
    test_open_rejects_null_out();
    test_null_handle();
    test_sync_modes_round_trip();
    test_sync_interval_elapses();
    test_should_sync();
    test_kv_strerror();
    test_invalid_keys();
    test_null_value();
    test_empty_value();
    test_exists();
    test_reset();
    test_open_creates_directory();
    test_two_stores_are_independent();
    test_open_missing_parent();
    test_open_path_is_a_file();
    test_open_rejects_bad_dir();

    test_record_size_on_disk();
    test_rolls_when_segment_is_full();
    test_many_records_many_segments();
    test_overwrite_and_delete_across_segments();
    test_oversized_record_gets_its_own_segment();
    test_reopen_continues_in_last_segment();
    test_torn_tail_in_active_segment_after_roll();
    test_damage_in_sealed_segment_is_corruption();
    test_segment_ids_with_gaps();
    test_unrelated_files_are_ignored();
    test_seal_cuts_off_stray_bytes();
    test_reset_with_many_segments();
    test_segments_live_in_the_store_directory();
    test_open_and_close_do_not_leak_descriptors();
    test_reset_does_not_leak_descriptors();
    test_reset_failing_halfway();
    test_tombstone_without_its_put();
    test_put_after_orphaned_tombstone();
    test_orphaned_tombstone_does_not_hide_what_follows();
    test_unreadable_segment_fails_open();
    test_default_segment_size_is_not_tiny();

    test_second_open_of_a_directory_is_refused();
    test_lock_is_per_directory();
    test_failed_open_releases_the_lock();
    test_lock_file_is_not_a_segment();
    test_lock_blocks_another_process();

    remove_store(); // leave no segments behind in the current directory
}
