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

static char *data[][2] = {
    {"fruit", "mango"},
    {"vegetable", "potato"},
    {"tree", "banyan"}};

#define N ((int)(sizeof(data) / sizeof(data[0])))

// bytes of key + value in the last record of data
static size_t last_payload_len(void)
{
    return strlen(data[N - 1][0]) + strlen(data[N - 1][1]);
}

static off_t log_size(void)
{
    struct stat st;
    assert(stat("data.log", &st) != -1);
    return st.st_size;
}

// asserts the key is present with exactly the expected value; frees it
static void assert_get(char *key, char *expected)
{
    char *value = NULL;

    assert(kv_get(key, &value) == KV_OK);
    assert(strcmp(expected, value) == 0);

    free(value);
}

static void assert_absent(char *key)
{
    char *value = NULL;

    assert(kv_get(key, &value) == KV_NOT_FOUND);
}

// puts every record of data; returns the log size just before the last one
static off_t put_all(void)
{
    off_t before_last = 0;

    for (int i = 0; i < N; i++)
    {
        if (i == N - 1)
            before_last = log_size();

        assert(kv_put(data[i][0], data[i][1]) == KV_OK);
    }

    return before_last;
}

// all records except the last are readable, the last is gone
static void assert_good_records(void)
{
    for (int i = 0; i < N - 1; i++)
        assert_get(data[i][0], data[i][1]);

    assert_absent(data[N - 1][0]);
}

// the torn record was cut off, and the store accepts writes afterwards
static void assert_recovered_and_writable(off_t trunc_size)
{
    assert_good_records();

    assert(log_size() == trunc_size);

    assert(kv_put("river", "ganga") == KV_OK);

    kv_close();

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_good_records();
    assert_get("river", "ganga");
}

static void flip_byte(off_t offset)
{
    int fd = open("data.log", O_RDWR, 0644);
    assert(fd != -1);

    uint8_t byte;

    assert(pread(fd, &byte, 1, offset) == 1);

    byte ^= 1;

    assert(pwrite(fd, &byte, 1, offset) == 1);

    close(fd);
}

static void truncate_log(off_t size)
{
    assert(truncate("data.log", size) != -1);
}

void test_open(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    printf("test_open: passed\n");
}

void test_put_and_get(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_put("hello", "world") == KV_OK);

    assert_get("hello", "world");

    printf("test_put_and_get: passed\n");
}

void test_put_close_and_get(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_put("hello", "world") == KV_OK);

    kv_close();

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_get("hello", "world");

    printf("test_put_close_and_get: passed\n");
}

void test_put_close_and_get_absent(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_put("hello", "world") == KV_OK);

    kv_close();

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_absent("hello100");

    printf("test_put_close_and_get_absent: passed\n");
}

void test_key_override(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_put("hello", "world") == KV_OK);

    kv_close();

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_put("hello", "darkness") == KV_OK);

    kv_close();

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_get("hello", "darkness");

    printf("test_key_override: passed\n");
}

void test_delete(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_put("hello", "world") == KV_OK);

    assert(kv_delete("hello") == KV_OK);

    assert_absent("hello");

    kv_close();

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_absent("hello");

    printf("test_delete: passed\n");
}

void test_torn_tail_payload(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    off_t trunc_size = put_all();

    kv_close();

    // cut the last byte of the last record's value
    truncate_log(log_size() - 1);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_recovered_and_writable(trunc_size);

    printf("test_torn_tail_payload: passed\n");
}

void test_torn_tail_header(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    off_t trunc_size = put_all();

    kv_close();

    // leave the last record with one byte short of a full header
    truncate_log(log_size() - last_payload_len() - 1);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_recovered_and_writable(trunc_size);

    printf("test_torn_tail_header: passed\n");
}

void test_tail_corruption(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    put_all();

    kv_close();

    // flip the last header byte of the last record; its length is unchanged
    flip_byte(log_size() - last_payload_len() - 1);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_good_records();

    printf("test_tail_corruption: passed\n");
}

void test_mid_file_corruption(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    put_all();

    kv_close();

    // flip a byte inside the first record
    flip_byte(1);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_ERR_CORRUPT);

    printf("test_mid_file_corruption: passed\n");
}

// every record of data is readable
static void assert_all_records(void)
{
    for (int i = 0; i < N; i++)
        assert_get(data[i][0], data[i][1]);
}

void test_open_rejects_bad_interval(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_INTERVAL, 0) == KV_ERR_INVALID);
    assert(kv_open(KV_SYNC_INTERVAL, -5) == KV_ERR_INVALID);

    // a rejected kv_open must not leave the store unusable
    assert(kv_open(KV_SYNC_NONE, 0) == KV_OK);
    put_all();
    assert_all_records();

    printf("test_open_rejects_bad_interval: passed\n");
}

void test_sync_modes_round_trip(void)
{
    kv_sync_mode_t modes[] = {KV_SYNC_NONE, KV_SYNC_ALWAYS, KV_SYNC_INTERVAL};

    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++)
    {
        int interval = modes[m] == KV_SYNC_INTERVAL ? 50 : 0;

        assert(kv_reset() == KV_OK);

        assert(kv_open(modes[m], interval) == KV_OK);
        put_all();
        assert(kv_delete(data[0][0]) == KV_OK);
        assert_absent(data[0][0]);

        kv_close();

        assert(kv_open(modes[m], interval) == KV_OK);

        assert_absent(data[0][0]);
        for (int i = 1; i < N; i++)
            assert_get(data[i][0], data[i][1]);

        kv_close();
    }

    printf("test_sync_modes_round_trip: passed\n");
}

// writes before and after the interval elapses both work, so the
// fdatasync path in KV_SYNC_INTERVAL mode is exercised, not just skipped
void test_sync_interval_elapses(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_INTERVAL, 20) == KV_OK);

    assert(kv_put(data[0][0], data[0][1]) == KV_OK);   // within the interval: no sync

    usleep(40 * 1000);

    assert(kv_put(data[1][0], data[1][1]) == KV_OK);   // interval elapsed: syncs
    assert(kv_put(data[2][0], data[2][1]) == KV_OK);

    kv_close();

    assert(kv_open(KV_SYNC_INTERVAL, 20) == KV_OK);
    assert_all_records();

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
    assert(kv_should_sync(KV_SYNC_INTERVAL, 1000, 1000, 50) == 0);   // 0 elapsed
    assert(kv_should_sync(KV_SYNC_INTERVAL, 1049, 1000, 50) == 0);   // 49 < 50
    assert(kv_should_sync(KV_SYNC_INTERVAL, 1050, 1000, 50) == 1);   // exactly 50
    assert(kv_should_sync(KV_SYNC_INTERVAL, 5000, 1000, 50) == 1);   // well past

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
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);
    put_all();

    off_t size_before = log_size();
    char *bad_keys[] = {NULL, ""};

    for (int i = 0; i < 2; i++)
    {
        char *value = NULL;

        assert(kv_put(bad_keys[i], "v") == KV_ERR_INVALID);
        assert(kv_get(bad_keys[i], &value) == KV_ERR_INVALID);
        assert(value == NULL);
        assert(kv_exists(bad_keys[i]) == KV_ERR_INVALID);
        assert(kv_delete(bad_keys[i]) == KV_ERR_INVALID);
    }

    // the rejected calls wrote nothing and changed nothing
    assert(log_size() == size_before);
    assert_all_records();

    printf("test_invalid_keys: passed\n");
}

void test_null_value(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);
    put_all();

    off_t size_before = log_size();

    // put rejects a NULL value
    assert(kv_put("newkey", NULL) == KV_ERR_INVALID);
    assert(kv_exists("newkey") == KV_NOT_FOUND);

    // get rejects a NULL out-pointer, even for a key that exists
    assert(kv_get(data[0][0], NULL) == KV_ERR_INVALID);

    assert(log_size() == size_before);
    assert_all_records();

    printf("test_null_value: passed\n");
}

// an empty value is a real value: it round-trips and survives a restart
void test_empty_value(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_put("blank", "") == KV_OK);
    assert_get("blank", "");

    // overwriting with an empty value replaces the old one
    assert(kv_put("fruit", "mango") == KV_OK);
    assert(kv_put("fruit", "") == KV_OK);
    assert_get("fruit", "");

    kv_close();

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert_get("blank", "");
    assert_get("fruit", "");

    // an empty value is not a delete
    assert(kv_exists("blank") == KV_OK);

    printf("test_empty_value: passed\n");
}

void test_exists(void)
{
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);

    assert(kv_exists("hello") == KV_NOT_FOUND);

    assert(kv_put("hello", "world") == KV_OK);
    assert(kv_exists("hello") == KV_OK);
    assert(kv_exists("hello100") == KV_NOT_FOUND);

    // survives a restart
    kv_close();
    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);
    assert(kv_exists("hello") == KV_OK);

    // gone after a delete, including after another restart
    assert(kv_delete("hello") == KV_OK);
    assert(kv_exists("hello") == KV_NOT_FOUND);

    kv_close();
    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);
    assert(kv_exists("hello") == KV_NOT_FOUND);

    printf("test_exists: passed\n");
}

void test_reset(void)
{
    // nothing to remove is not an error, even when called repeatedly
    assert(kv_reset() == KV_OK);
    assert(kv_reset() == KV_OK);

    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);
    put_all();

    assert(kv_reset() == KV_OK);

    // the log is gone, and the store is closed (closing again is harmless)
    assert(access("data.log", F_OK) == -1 && errno == ENOENT);
    kv_close();

    // starting again gives an empty store
    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);
    assert(log_size() == 0);
    for (int i = 0; i < N; i++)
        assert(kv_exists(data[i][0]) == KV_NOT_FOUND);

    // and it is fully usable
    put_all();
    assert_all_records();

    printf("test_reset: passed\n");
}

// if the log cannot be removed, kv_reset reports it instead of exiting
void test_reset_failure(void)
{
    assert(kv_reset() == KV_OK);

    // a directory named data.log makes unlink fail
    assert(mkdir("data.log", 0755) == 0);

    errno = 0;
    assert(kv_reset() == KV_ERR_IO);
    assert(errno == EISDIR || errno == EPERM);

    assert(rmdir("data.log") == 0);

    // the store still works afterwards
    assert(kv_open(KV_SYNC_ALWAYS, 0) == KV_OK);
    put_all();
    assert_all_records();

    printf("test_reset_failure: passed\n");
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
    test_open_rejects_bad_interval();
    test_sync_modes_round_trip();
    test_sync_interval_elapses();
    test_kv_should_sync();
    test_kv_strerror();
    test_invalid_keys();
    test_null_value();
    test_empty_value();
    test_exists();
    test_reset();
    test_reset_failure();
}
