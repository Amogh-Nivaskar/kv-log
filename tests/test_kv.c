#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdint.h>

#include "kv.h"

// most tests use the current directory as the store; the directory tests at the
// bottom create their own
#define STORE_DIR "."
#define LOG_PATH STORE_DIR "/data.log"

static char *data[][2] = {
    {"fruit", "mango"},
    {"vegetable", "potato"},
    {"tree", "banyan"}};

#define N ((int)(sizeof(data) / sizeof(data[0])))

// ---- opening and closing ------------------------------------------------

static kv_status_t try_open(kv_sync_mode_t mode, int interval_ms, kv_t **out)
{
    kv_options_t options = {.sync_mode = mode, .interval_ms = interval_ms};

    return kv_open(STORE_DIR, options, out);
}

static kv_t *open_store_with(kv_sync_mode_t mode, int interval_ms)
{
    kv_t *kv = NULL;

    assert(try_open(mode, interval_ms, &kv) == KV_OK);
    assert(kv != NULL);

    return kv;
}

static kv_t *open_store(void)
{
    return open_store_with(KV_SYNC_ALWAYS, 0);
}

// deletes any log an earlier test left behind; no store may be open
static void remove_store(void)
{
    int u = unlink(LOG_PATH);
    assert(u == 0 || errno == ENOENT);
}

static kv_t *fresh_store(void)
{
    remove_store();

    return open_store();
}

// closes and reopens the store, as a restart would
static void reopen(kv_t **kv)
{
    kv_close(*kv);
    *kv = open_store();
}

// a failed open returns the expected status and leaves the handle NULL
static void assert_open_fails(kv_sync_mode_t mode, int interval_ms, kv_status_t expected)
{
    kv_t *kv = (kv_t *)0x1; // junk, so we can tell that kv_open cleared it

    assert(try_open(mode, interval_ms, &kv) == expected);
    assert(kv == NULL);
}

// ---- checking contents --------------------------------------------------

// bytes of key + value in the last record of data
static size_t last_payload_len(void)
{
    return strlen(data[N - 1][0]) + strlen(data[N - 1][1]);
}

static off_t file_size_of(const char *path)
{
    struct stat st;
    assert(stat(path, &st) != -1);
    return st.st_size;
}

static off_t log_size(void)
{
    return file_size_of(LOG_PATH);
}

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

// puts every record of data; returns the log size just before the last one
static off_t put_all(kv_t *kv)
{
    off_t before_last = 0;

    for (int i = 0; i < N; i++)
    {
        if (i == N - 1)
            before_last = log_size();

        assert(kv_put(kv, data[i][0], data[i][1]) == KV_OK);
    }

    return before_last;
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

    assert(log_size() == trunc_size);

    assert(kv_put(*kv, "river", "ganga") == KV_OK);

    reopen(kv);

    assert_good_records(*kv);
    assert_get(*kv, "river", "ganga");
}

// ---- damaging the log (only while the store is closed) ------------------

static void flip_byte(off_t offset)
{
    int fd = open(LOG_PATH, O_RDWR, 0644);
    assert(fd != -1);

    uint8_t byte;

    assert(pread(fd, &byte, 1, offset) == 1);

    byte ^= 1;

    assert(pwrite(fd, &byte, 1, offset) == 1);

    close(fd);
}

static void truncate_log(off_t size)
{
    assert(truncate(LOG_PATH, size) != -1);
}

// ---- tests --------------------------------------------------------------

void test_open(void)
{
    kv_t *kv = fresh_store();

    kv_close(kv);

    printf("test_open: passed\n");
}

void test_put_and_get(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    assert_get(kv, "hello", "world");

    kv_close(kv);

    printf("test_put_and_get: passed\n");
}

void test_put_close_and_get(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    reopen(&kv);

    assert_get(kv, "hello", "world");

    kv_close(kv);

    printf("test_put_close_and_get: passed\n");
}

void test_put_close_and_get_absent(void)
{
    kv_t *kv = fresh_store();

    assert(kv_put(kv, "hello", "world") == KV_OK);

    reopen(&kv);

    assert_absent(kv, "hello100");

    kv_close(kv);

    printf("test_put_close_and_get_absent: passed\n");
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

    printf("test_key_override: passed\n");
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

    printf("test_delete: passed\n");
}

void test_torn_tail_payload(void)
{
    kv_t *kv = fresh_store();

    off_t trunc_size = put_all(kv);

    kv_close(kv);

    // cut the last byte of the last record's value
    truncate_log(log_size() - 1);

    kv = open_store();

    assert_recovered_and_writable(&kv, trunc_size);

    kv_close(kv);

    printf("test_torn_tail_payload: passed\n");
}

void test_torn_tail_header(void)
{
    kv_t *kv = fresh_store();

    off_t trunc_size = put_all(kv);

    kv_close(kv);

    // leave the last record with one byte short of a full header
    truncate_log(log_size() - last_payload_len() - 1);

    kv = open_store();

    assert_recovered_and_writable(&kv, trunc_size);

    kv_close(kv);

    printf("test_torn_tail_header: passed\n");
}

void test_tail_corruption(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    kv_close(kv);

    // flip the last header byte of the last record; its length is unchanged
    flip_byte(log_size() - last_payload_len() - 1);

    kv = open_store();

    assert_good_records(kv);

    kv_close(kv);

    printf("test_tail_corruption: passed\n");
}

void test_mid_file_corruption(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    kv_close(kv);

    // flip a byte inside the first record
    flip_byte(1);

    off_t size_before = log_size();

    assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_CORRUPT);

    // a refused open must not cut anything off the log
    assert(log_size() == size_before);

    printf("test_mid_file_corruption: passed\n");
}

void test_open_io_error(void)
{
    remove_store();

    // a directory where the log should be makes open() fail
    assert(mkdir(LOG_PATH, 0755) == 0);

    assert_open_fails(KV_SYNC_ALWAYS, 0, KV_ERR_IO);

    assert(rmdir(LOG_PATH) == 0);

    printf("test_open_io_error: passed\n");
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

    printf("test_open_rejects_bad_interval: passed\n");
}

void test_open_rejects_null_out(void)
{
    remove_store();

    assert(try_open(KV_SYNC_ALWAYS, 0, NULL) == KV_ERR_INVALID);

    printf("test_open_rejects_null_out: passed\n");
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

    printf("test_null_handle: passed\n");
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

    printf("test_sync_modes_round_trip: passed\n");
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

    printf("test_sync_interval_elapses: passed\n");
}

void test_kv_should_sync(void)
{
    // KV_SYNC_NONE never syncs, whatever the times are
    assert(kv_should_sync(KV_SYNC_NONE, 0, 0, 0) == 0);
    assert(kv_should_sync(KV_SYNC_NONE, 1000000, 0, 10) == 0);

    // KV_SYNC_ALWAYS always syncs, even with no time elapsed
    assert(kv_should_sync(KV_SYNC_ALWAYS, 5, 5, 0) == 1);
    assert(kv_should_sync(KV_SYNC_ALWAYS, 5, 5, 1000) == 1);

    // KV_SYNC_INTERVAL syncs once now - last >= interval
    assert(kv_should_sync(KV_SYNC_INTERVAL, 1000, 1000, 50) == 0); // 0 elapsed
    assert(kv_should_sync(KV_SYNC_INTERVAL, 1049, 1000, 50) == 0); // 49 < 50
    assert(kv_should_sync(KV_SYNC_INTERVAL, 1050, 1000, 50) == 1); // exactly 50
    assert(kv_should_sync(KV_SYNC_INTERVAL, 5000, 1000, 50) == 1); // well past

    // a huge interval (what the sync_interval = timestamp bug produced)
    // must keep it from syncing
    assert(kv_should_sync(KV_SYNC_INTERVAL, 1050, 1000, 1000000) == 0);

    printf("test_kv_should_sync: passed\n");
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

    printf("test_kv_strerror: passed\n");
}

// NULL and empty keys are rejected by every call, and nothing is touched
void test_invalid_keys(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    off_t size_before = log_size();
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
    assert(log_size() == size_before);
    assert_all_records(kv);

    kv_close(kv);

    printf("test_invalid_keys: passed\n");
}

void test_null_value(void)
{
    kv_t *kv = fresh_store();

    put_all(kv);

    off_t size_before = log_size();

    // put rejects a NULL value
    assert(kv_put(kv, "newkey", NULL) == KV_ERR_INVALID);
    assert(kv_exists(kv, "newkey") == KV_NOT_FOUND);

    // get rejects a NULL out-pointer, even for a key that exists
    assert(kv_get(kv, data[0][0], NULL) == KV_ERR_INVALID);

    assert(log_size() == size_before);
    assert_all_records(kv);

    kv_close(kv);

    printf("test_null_value: passed\n");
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

    printf("test_empty_value: passed\n");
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

    printf("test_exists: passed\n");
}

// kv_reset empties the store but leaves the handle open and usable
void test_reset(void)
{
    kv_t *kv = fresh_store();

    // resetting an empty store is not an error
    assert(kv_reset(kv) == KV_OK);
    assert(kv_reset(kv) == KV_OK);

    assert(kv_put(kv, "hello", "world") == KV_OK);
    off_t one_record = log_size();
    put_all(kv);

    assert(kv_reset(kv) == KV_OK);

    assert(log_size() == 0);
    assert_absent(kv, "hello");
    for (int i = 0; i < N; i++)
        assert(kv_exists(kv, data[i][0]) == KV_NOT_FOUND);

    // the same handle accepts writes, starting again at the front of the log
    assert(kv_put(kv, "hello", "world") == KV_OK);
    assert(log_size() == one_record);
    assert_get(kv, "hello", "world");

    // after a restart only what was written after the reset is there
    reopen(&kv);

    assert_get(kv, "hello", "world");
    for (int i = 0; i < N; i++)
        assert(kv_exists(kv, data[i][0]) == KV_NOT_FOUND);

    // reset followed directly by close must be safe
    assert(kv_reset(kv) == KV_OK);
    kv_close(kv);

    printf("test_reset: passed\n");
}

// ---- directories and multiple stores ------------------------------------

#define PATH_CAP 256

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

// removes a store directory; fails if it holds anything besides the log
static void remove_store_dir(const char *dir)
{
    char log[PATH_CAP];
    join_path(log, dir, "data.log");

    assert(unlink(log) == 0);
    assert(rmdir(dir) == 0);
}

static kv_status_t try_open_dir(const char *dir, kv_t **out)
{
    kv_options_t options = {.sync_mode = KV_SYNC_ALWAYS};

    return kv_open(dir, options, out);
}

static kv_t *open_dir(const char *dir)
{
    kv_t *kv = NULL;

    assert(try_open_dir(dir, &kv) == KV_OK);
    assert(kv != NULL);

    return kv;
}

static void assert_dir_open_fails(const char *dir, kv_status_t expected)
{
    kv_t *kv = (kv_t *)0x1; // junk, so we can tell that kv_open cleared it

    assert(try_open_dir(dir, &kv) == expected);
    assert(kv == NULL);
}

void test_open_creates_directory(void)
{
    char root[PATH_CAP], dir[PATH_CAP], log[PATH_CAP];

    make_temp_dir(root);
    join_path(dir, root, "store");
    join_path(log, dir, "data.log");

    assert(access(dir, F_OK) == -1 && errno == ENOENT);

    kv_t *kv = open_dir(dir);

    struct stat st;
    assert(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));
    assert(file_size_of(log) == 0);

    // the record lands in this directory's log
    assert(kv_put(kv, "hello", "world") == KV_OK);
    assert(file_size_of(log) > 0);

    kv_close(kv);

    // opening a directory that already exists keeps its data
    kv = open_dir(dir);
    assert_get(kv, "hello", "world");
    kv_close(kv);

    remove_store_dir(dir);
    assert(rmdir(root) == 0);

    printf("test_open_creates_directory: passed\n");
}

// two stores open at the same time must not see or disturb each other
void test_two_stores_are_independent(void)
{
    char dir_a[PATH_CAP], dir_b[PATH_CAP], log_b[PATH_CAP];

    make_temp_dir(dir_a);
    make_temp_dir(dir_b);
    join_path(log_b, dir_b, "data.log");

    kv_t *a = open_dir(dir_a);
    kv_t *b = open_dir(dir_b);

    // the same key holds a different value in each
    assert(kv_put(a, "who", "store-a") == KV_OK);
    assert(kv_put(b, "who", "store-b") == KV_OK);
    assert_get(a, "who", "store-a");
    assert_get(b, "who", "store-b");

    // a key written to one is not visible in the other, and its log is untouched
    off_t b_size = file_size_of(log_b);

    assert(kv_put(a, "only-a", "1") == KV_OK);
    assert_absent(b, "only-a");
    assert(file_size_of(log_b) == b_size);

    // deleting in one leaves the other alone
    assert(kv_delete(a, "who") == KV_OK);
    assert_absent(a, "who");
    assert_get(b, "who", "store-b");
    assert(file_size_of(log_b) == b_size);

    // so does resetting one
    assert(kv_reset(a) == KV_OK);
    assert(kv_exists(a, "only-a") == KV_NOT_FOUND);
    assert_get(b, "who", "store-b");
    assert(file_size_of(log_b) == b_size);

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

    printf("test_two_stores_are_independent: passed\n");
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

    printf("test_open_missing_parent: passed\n");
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

    printf("test_open_path_is_a_file: passed\n");
}

void test_open_rejects_bad_dir(void)
{
    assert_dir_open_fails(NULL, KV_ERR_INVALID);
    assert_dir_open_fails("", KV_ERR_INVALID);

    printf("test_open_rejects_bad_dir: passed\n");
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
    test_kv_should_sync();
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
}
