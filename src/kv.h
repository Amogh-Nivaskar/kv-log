#ifndef KV_H
#define KV_H

#include <stdint.h>

typedef enum
{
    KV_SYNC_NONE,
    KV_SYNC_ALWAYS,
    KV_SYNC_INTERVAL
} kv_sync_mode_t;

// Status returned by the kv API.
//   KV_OK and KV_NOT_FOUND are not errors; every error is negative, so
//   `rc < 0` means "something went wrong" whichever code it is.
typedef enum
{
    KV_OK = 0,        // success (get: key found)
    KV_NOT_FOUND = 1, // get only: the key is absent

    KV_ERR_IO = -1,      // open/read/write/truncate failed; errno holds the cause
    KV_ERR_CORRUPT = -2, // CRC mismatch, truncated record or inconsistent log
    KV_ERR_NOMEM = -3,   // an allocation failed
    KV_ERR_SYNC = -4,    // fdatasync failed, or the store is poisoned by an earlier
                         // failure: reopen it with kv_open()
    KV_ERR_INVALID = -5, // bad argument from the caller
    KV_ERR_OTHER = -6    // anything else; details are printed to stderr
} kv_status_t;

// human-readable message for a status; never returns NULL
const char *kv_strerror(kv_status_t status);

kv_status_t kv_open(kv_sync_mode_t sync_mode, int interval_ms);

// whether a write at time `now` (ms) should be followed by a sync; exposed for tests
int kv_should_sync(kv_sync_mode_t mode, uint64_t now, uint64_t last_sync_time, uint64_t interval);

// key must be non-NULL and non-empty; value must be non-NULL (an empty string is fine)
kv_status_t kv_put(char *key, char *value);

// on KV_OK, *value is a heap string owned by the caller (free it);
// on any other status *value is left untouched
kv_status_t kv_get(char *key, char **value);

// KV_OK if the key is present, KV_NOT_FOUND if not. Only consults the in-memory
// index, so it is cheap but does not verify the record on disk.
kv_status_t kv_exists(char *key);

kv_status_t kv_delete(char *key);

// syncs pending writes to disk and closes the store; safe to call twice
void kv_close(void);

// deletes ALL data (the log file) and closes the store. Call kv_open again to
// start from scratch. A store that has no data yet is not an error. On
// KV_ERR_IO the log could not be removed and the store is left as it was.
kv_status_t kv_reset(void);

#endif