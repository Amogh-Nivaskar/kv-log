#ifndef KV_H
#define KV_H

#include <stdint.h>

// NOTE: a forked child shouldn't use or close a handle it inherited,
// because kv_close releases the lock for everyone sharing the descriptor.
// A child should call kv_open itself.

typedef enum
{
    KV_SYNC_NONE,
    KV_SYNC_ALWAYS,
    KV_SYNC_INTERVAL
} kv_sync_mode_t;

typedef struct
{
    kv_sync_mode_t sync_mode;
    int interval_ms;
    uint64_t max_seg_size;
} kv_options_t;

typedef struct kv_t kv_t;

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

// opens directory `dir` and sets `kv` in `out` before returning
// The store can be opened by one handle at a time, in this process or another. Trying to open
// an already open directory returns KV_ERR_IO with errno of EWOULDBLOCK or EAGAIN.
kv_status_t kv_open(const char *dir, kv_options_t options, kv_t **out);

// INTERNAL, not part of the API (hence no kv_ prefix): whether a write at time
// `now` (ms) should be followed by a sync. Declared here only so tests can call it.
int should_sync(kv_sync_mode_t mode, uint64_t now, uint64_t last_sync_time, uint64_t interval);

// key must be non-NULL and non-empty; value must be non-NULL (an empty string is fine)
kv_status_t kv_put(kv_t *kv, char *key, char *value);

// on KV_OK, *value is a heap string owned by the caller (free it);
// on any other status *value is left untouched
kv_status_t kv_get(kv_t *kv, char *key, char **value);

// KV_OK if the key is present, KV_NOT_FOUND if not. Only consults the in-memory
// index, so it is cheap but does not verify the record on disk.
kv_status_t kv_exists(kv_t *kv, char *key);

kv_status_t kv_delete(kv_t *kv, char *key);

// syncs pending writes to disk, frees `kv` and closes the store
// Releases the store's lock
void kv_close(kv_t *kv);

// deletes ALL data. The handle stays open and empty. The reset is synced to
// disk in every sync mode. On KV_ERR_IO nothing has changed. On KV_ERR_SYNC
// the reset may not survive a crash: close and reopen the store.
kv_status_t kv_reset(kv_t *kv);

#endif