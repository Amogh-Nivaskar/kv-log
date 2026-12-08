#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <assert.h>
#include <stdbool.h>
#include <inttypes.h>
#include <dirent.h>

#include "hashmap.h"
#include "crc.h"
#include "bytes.h"
#include "io.h"
#include "kv.h"
#include "segments.h"

#define HEADER_SIZE 21 // Without padding
#define INIT_SEG_ID 1
#define LOCK_FILE "LOCK"

struct kv_t
{
    kv_options_t options;
    int dir_fd;
    int lock_fd;
    segment_array_t segments;
    hashmap_t map;
    off_t write_offset;
    uint64_t last_sync;
    bool sync_failed;
};

typedef struct
{
    uint32_t crc;
    uint64_t timestamp;
    uint32_t key_len;
    uint32_t val_len;
    uint8_t flags;
} header_t;

typedef struct
{
    uint32_t file_id;
    off_t offset; // where the record starts in the log
    size_t size;  // total record length (header + key + value)
} loc_t;

const char *kv_strerror(kv_status_t status)
{
    switch (status)
    {
    case KV_OK:
        return "success";
    case KV_NOT_FOUND:
        return "key not found";
    case KV_ERR_IO:
        return "I/O error";
    case KV_ERR_CORRUPT:
        return "corrupt data";
    case KV_ERR_NOMEM:
        return "out of memory";
    case KV_ERR_SYNC:
        return "sync failed; reopen the store";
    case KV_ERR_INVALID:
        return "invalid argument";
    case KV_ERR_OTHER:
        return "other error (see stderr)";
    }

    return "unknown status";
}

static int valid_key(const char *key)
{
    return key != NULL && key[0] != '\0';
}

static kv_status_t io_error(const char *what)
{
    int saved = errno;

    perror(what);
    errno = saved;

    return KV_ERR_IO;
}

static void encode_header(uint8_t *out, const header_t *h)
{
    uint8_t *p = out;

    put_u32(p, h->crc);
    p += sizeof(uint32_t);
    put_u64(p, h->timestamp);
    p += sizeof(uint64_t);
    put_u32(p, h->key_len);
    p += sizeof(uint32_t);
    put_u32(p, h->val_len);
    p += sizeof(uint32_t);
    *p = h->flags;
    p += sizeof(uint8_t);

    assert(p - out == HEADER_SIZE);
}

static void decode_header(const uint8_t *in, header_t *h)
{
    const uint8_t *p = in;

    h->crc = get_u32(p);
    p += sizeof(uint32_t);
    h->timestamp = get_u64(p);
    p += sizeof(uint64_t);
    h->key_len = get_u32(p);
    p += sizeof(uint32_t);
    h->val_len = get_u32(p);
    p += sizeof(uint32_t);
    h->flags = *p;
    p += sizeof(uint8_t);

    assert(p - in == HEADER_SIZE);
}

static uint64_t get_timestamp_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static kv_status_t replay_segment(kv_t *kv, segment_t *seg)
{
    struct stat st;
    if (fstat(seg->fd, &st) == -1)
        return io_error("kv_open: fstat");

    off_t file_size = st.st_size;

    off_t offset = 0;
    uint8_t rawhdr[HEADER_SIZE];
    header_t hdr;

    bool is_active_seg = seg->id == get_active_segment(&kv->segments)->id;

    while (1)
    {
        ssize_t n = read_full(seg->fd, rawhdr, HEADER_SIZE, offset);

        if (n == 0)
            break;

        if (n < 0)
            return io_error("kv_open: read_full - header");

        if ((size_t)n < HEADER_SIZE)
        {
            if (is_active_seg)
            {
                if (ftruncate(seg->fd, offset) == -1)
                {
                    perror("kv_open: ftruncate");
                    return KV_ERR_IO;
                }
                break;
            }
            return KV_ERR_CORRUPT;
        }

        decode_header(rawhdr, &hdr);

        size_t rec_size = HEADER_SIZE + hdr.key_len + hdr.val_len;

        if (rec_size > (size_t)file_size - offset)
        {
            if (is_active_seg)
            {
                if (ftruncate(seg->fd, offset) == -1)
                {
                    perror("kv_open: ftruncate");
                    return KV_ERR_IO;
                }
                break;
            }
            return KV_ERR_CORRUPT;
        }

        uint8_t *buf = malloc(rec_size);

        if (buf == NULL)
        {
            perror("kv_open: malloc - buf");
            return KV_ERR_NOMEM;
        }

        n = read_full(seg->fd, buf, rec_size, offset);

        if (n < 0)
        {
            free(buf);
            return io_error("kv_open: read_full - record");
        }

        if ((size_t)n < rec_size)
        {
            free(buf);
            if (is_active_seg)
            {
                if (ftruncate(seg->fd, offset) == -1)
                {
                    perror("kv_open: ftruncate");
                    return KV_ERR_IO;
                }
                break;
            }
            return KV_ERR_CORRUPT;
        }

        if (hdr.crc != crc32(buf + sizeof(hdr.crc), rec_size - sizeof(hdr.crc)))
        {
            if (offset + (off_t)rec_size == file_size)
            {
                free(buf);
                if (is_active_seg)
                {
                    if (ftruncate(seg->fd, offset) == -1)
                    {
                        perror("kv_open: ftruncate");
                        return KV_ERR_IO;
                    }
                    break;
                }
                return KV_ERR_CORRUPT;
            }

            fprintf(stderr, "kv_open: corrupt record at offset %lld\n", (long long)offset);
            free(buf);
            return KV_ERR_CORRUPT;
        }

        char *key = malloc(hdr.key_len + 1);

        if (key == NULL)
        {
            perror("kv_open: malloc - key");
            free(buf);
            return KV_ERR_NOMEM;
        }

        memcpy(key, buf + HEADER_SIZE, hdr.key_len);
        key[hdr.key_len] = '\0';

        if (hdr.flags == 0)
        {
            hashmap_delete(&kv->map, key);
        }
        else
        {
            loc_t *loc = malloc(sizeof(loc_t));

            if (loc == NULL)
            {
                perror("kv_open: malloc - loc");
                free(buf);
                free(key);
                return KV_ERR_NOMEM;
            }

            loc->file_id = seg->id;
            loc->offset = offset;
            loc->size = rec_size;

            int r = hashmap_add(&kv->map, key, loc);

            if (r == 0)
            {
                fprintf(stderr, "kv_open: hashmap_add failed\n");
                free(buf);
                free(key);
                free(loc);
                return KV_ERR_NOMEM;
            }
        }

        free(key);
        free(buf);

        offset += rec_size;
    }

    if (is_active_seg)
    {
        kv->write_offset = offset;
        kv->last_sync = get_timestamp_ms();
    }

    return KV_OK;
}

static kv_status_t maybe_roll_new_segment(kv_t *kv, size_t rec_size)
{

    if (kv->write_offset == 0 || kv->write_offset + rec_size <= kv->options.max_seg_size)
        return KV_OK;

    segment_t *active_seg = get_active_segment(&kv->segments);

    if (ftruncate(active_seg->fd, kv->write_offset) == -1)
    {
        perror("maybe_roll_new_segment: fdatasync");
        return KV_ERR_IO;
    }

    if (fdatasync(active_seg->fd) == -1)
    {
        perror("maybe_roll_new_segment: fdatasync");
        return KV_ERR_SYNC;
    }

    uint32_t new_id = active_seg->id + 1;

    char filename[32];
    get_segment_name(new_id, filename);

    int new_fd = create_file_in_dir(kv->dir_fd, filename, O_RDWR | O_CREAT | O_CLOEXEC, 0644);

    if (new_fd == -1)
    {
        fprintf(stderr, "maybe_roll_new_segment: create_file_in_dir\n");
        return KV_ERR_IO;
    }

    if (fsync(kv->dir_fd) == -1)
    {
        perror("maybe_roll_new_segment: fsync");
        return KV_ERR_SYNC;
    }

    segment_t new_active_seg = {
        .fd = new_fd,
        .id = new_id};

    if (append_segment(&new_active_seg, &kv->segments) == -1)
    {
        fprintf(stderr, "maybe_roll_new_segment: append_segment\n");
        close(new_fd);
        return KV_ERR_OTHER;
    }

    kv->write_offset = 0;

    return KV_OK;
}

int should_sync(kv_sync_mode_t mode, uint64_t now, uint64_t last_sync_time, uint64_t interval)
{
    if (mode == KV_SYNC_ALWAYS)
        return 1;

    if (mode == KV_SYNC_INTERVAL)
        return now - last_sync_time >= interval;

    return 0;
}

static int maybe_sync(kv_t *kv)
{
    uint64_t curr_timestamp = get_timestamp_ms();

    if (should_sync(kv->options.sync_mode, curr_timestamp, kv->last_sync, kv->options.interval_ms))
    {
        if (fdatasync(get_active_segment(&kv->segments)->fd) == -1)
        {
            perror("maybe_sync: fdatasync");
            return 0;
        }
        kv->last_sync = curr_timestamp;
    }
    return 1;
}

kv_status_t kv_open(const char *dir, kv_options_t options, kv_t **out)
{
    if (out == NULL)
    {
        fprintf(stderr, "kv_open: 'out' can't be NULL\n");
        return KV_ERR_INVALID;
    }

    *out = NULL;

    if (dir == NULL || dir[0] == '\0')
    {
        fprintf(stderr, "kv_open: dir path cannot be NULL or empty\n");
        return KV_ERR_INVALID;
    }

    if (options.sync_mode == KV_SYNC_INTERVAL && options.interval_ms <= 0)
    {
        fprintf(stderr, "kv_open: KV_SYNC_INTERVAL needs interval_ms > 0\n");
        return KV_ERR_INVALID;
    }

    int kv_dirfd = open_or_create_dir(dir, 0755);

    if (kv_dirfd == -1)
        return io_error("kv_open: open - dir");

    int kv_lockfd = create_file_in_dir(kv_dirfd, LOCK_FILE, O_RDONLY | O_CREAT | O_CLOEXEC, 0644);

    if (kv_lockfd == -1)
    {
        close(kv_dirfd);
        return io_error("kv_open: open - LOCK");
    }

    if (flock(kv_lockfd, LOCK_EX | LOCK_NB) == -1)
    {
        close(kv_lockfd);
        close(kv_dirfd);
        return io_error("kv_open: flock");
    }

    DIR *kv_dir = fdopendir(kv_dirfd);

    if (kv_dir == NULL)
    {
        close(kv_dirfd);
        flock(kv_lockfd, LOCK_UN);
        close(kv_lockfd);
        return io_error("kv_open: fdopendir");
    }

    kv_t *kv = malloc(sizeof(kv_t));

    if (kv == NULL)
    {
        closedir(kv_dir);
        flock(kv_lockfd, LOCK_UN);
        close(kv_lockfd);
        perror("kv_open: malloc - kv");
        return KV_ERR_NOMEM;
    }

    options.max_seg_size = options.max_seg_size > 0 ? options.max_seg_size : DEF_SEG_SIZE;

    *kv = (kv_t){
        .dir_fd = dup(kv_dirfd),
        .lock_fd = kv_lockfd,
        .segments = {
            .items = NULL,
            .size = 0,
            .capacity = 0},
        .options = options,
        .sync_failed = false};

    hashmap_init(&kv->map, free);

    struct dirent *entry;
    kv_status_t status = KV_ERR_OTHER;

    while ((entry = readdir(kv_dir)) != NULL)
    {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        uint32_t seg_id;
        if (entry->d_type == DT_REG && get_segment_id(entry->d_name, &seg_id) != -1)
        {
            int seg_fd = open_file_in_dir(kv->dir_fd, entry->d_name, O_RDWR | O_CLOEXEC);

            if (seg_fd == -1)
            {
                status = io_error("kv_open: open_file_in_dir");
                goto fail;
            }

            segment_t seg = {
                .fd = seg_fd,
                .id = seg_id};

            if (append_segment(&seg, &kv->segments) < 0)
            {
                status = KV_ERR_OTHER;
                fprintf(stderr, "kv_open: append_segment");
                goto fail;
            }
        }
    }

    if (kv->segments.size == 0)
    {
        uint32_t seg_id = INIT_SEG_ID;

        char filename[32];
        get_segment_name(seg_id, filename);

        int seg_fd = create_file_in_dir(kv->dir_fd, filename, O_RDWR | O_CREAT | O_CLOEXEC, 0644);

        if (seg_fd == -1)
        {
            status = io_error("kv_open: create_file_in_dir");
            goto fail;
        }

        if (fsync(kv->dir_fd) == -1)
        {
            perror("kv_open: fsync");
            goto fail;
        }

        segment_t seg = {
            .fd = seg_fd,
            .id = seg_id};

        append_segment(&seg, &kv->segments);
    }

    sort_segments(&kv->segments);

    for (int i = 0; i < (int)kv->segments.size; i++)
    {
        if ((status = replay_segment(kv, &kv->segments.items[i])) != KV_OK)
        {
            fprintf(stderr, "kv_open: replay_segment\n");
            goto fail;
        }
    }

    closedir(kv_dir);

    *out = kv;

    return KV_OK;

fail:
    for (int i = 0; i < (int)kv->segments.size; i++)
    {
        segment_t *seg = &kv->segments.items[i];
        if (seg->fd != -1)
        {
            close(seg->fd);
            seg->fd = -1;
        }
    }

    closedir(kv_dir);

    if (kv->dir_fd != -1)
    {
        close(kv->dir_fd);
        kv->dir_fd = -1;
    }

    kv_lockfd = kv->lock_fd;

    hashmap_destroy(&kv->map);
    free(kv->segments.items);
    free(kv);
    *out = NULL;
    flock(kv_lockfd, LOCK_UN);
    close(kv_lockfd);

    return status;
}

kv_status_t kv_put(kv_t *kv, char *key, char *value)
{
    if (kv == NULL)
        return KV_ERR_INVALID;

    if (!valid_key(key) || value == NULL)
        return KV_ERR_INVALID;

    if (kv->sync_failed == true)
        return KV_ERR_SYNC;

    header_t hdr = {
        .crc = 0,
        .flags = 1,
        .timestamp = time(NULL),
        .key_len = strlen(key),
        .val_len = strlen(value)};

    size_t rec_size = HEADER_SIZE + hdr.key_len + hdr.val_len;

    uint8_t *buf = malloc(rec_size);

    if (buf == NULL)
    {
        perror("kv_put: malloc - buf");
        return KV_ERR_NOMEM;
    }

    encode_header(buf, &hdr);
    memcpy(buf + HEADER_SIZE, key, hdr.key_len);
    memcpy(buf + HEADER_SIZE + hdr.key_len, value, hdr.val_len);

    hdr.crc = crc32(buf + sizeof(hdr.crc), rec_size - sizeof(hdr.crc));
    put_u32(buf, hdr.crc);

    kv_status_t status;
    if ((status = maybe_roll_new_segment(kv, rec_size)) != KV_OK)
    {
        fprintf(stderr, "kv_put: maybe_roll_new_segment\n");
        free(buf);
        return status;
    }

    segment_t *active_seg = get_active_segment(&kv->segments);

    if (write_full(active_seg->fd, buf, rec_size, kv->write_offset) < 0)
    {
        kv_status_t status = io_error("kv_put: write_full");
        int saved_errno = errno;

        free(buf);

        // drop any half-written record so the log still ends on a record boundary
        if (ftruncate(active_seg->fd, kv->write_offset) == -1)
            perror("kv_put: ftruncate");

        errno = saved_errno;
        return status;
    }

    if (maybe_sync(kv) == 0)
    {
        fprintf(stderr, "kv_put: maybe_sync failed\n");
        free(buf);
        kv->sync_failed = true;
        return KV_ERR_SYNC;
    }

    loc_t *loc = malloc(sizeof(loc_t));

    if (loc == NULL)
    {
        perror("kv_put: malloc - loc");
        free(buf);
        return KV_ERR_NOMEM;
    }

    loc->file_id = active_seg->id;
    loc->offset = kv->write_offset;
    loc->size = rec_size;

    int r = hashmap_add(&kv->map, key, loc);
    if (r == 0)
    {
        fprintf(stderr, "kv_put: hashmap_add failed\n");
        free(buf);
        free(loc);
        return KV_ERR_NOMEM;
    }

    kv->write_offset += rec_size;
    free(buf);

    return KV_OK;
}

kv_status_t kv_get(kv_t *kv, char *key, char **value)
{
    if (kv == NULL)
        return KV_ERR_INVALID;

    if (!valid_key(key) || value == NULL)
        return KV_ERR_INVALID;

    void *rawloc;

    int found = hashmap_get(&kv->map, key, &rawloc);

    if (found == 0)
        return KV_NOT_FOUND;

    loc_t *loc = rawloc;

    int val_offset = HEADER_SIZE + strlen(key);

    uint8_t *rcd = malloc(loc->size);

    if (rcd == NULL)
    {
        perror("kv_get: malloc - rcd");
        return KV_ERR_NOMEM;
    }

    segment_t *seg = get_segment_by_id(&kv->segments, loc->file_id);

    if (seg == NULL)
    {
        perror("kv_get: get_segment_by_id");
        free(rcd);
        return KV_ERR_OTHER;
    }

    ssize_t n = read_full(seg->fd, rcd, loc->size, loc->offset);

    if (n < 0)
    {
        kv_status_t status = io_error("kv_get: read_full");

        free(rcd);
        return status;
    }

    if ((size_t)n < loc->size)
    {
        // the record is no longer fully on disk
        fprintf(stderr, "kv_get: short record at offset %lld\n", (long long)loc->offset);
        free(rcd);
        return KV_ERR_CORRUPT;
    }

    header_t hdr;
    decode_header(rcd, &hdr);

    if (hdr.crc != crc32(rcd + sizeof(hdr.crc), loc->size - sizeof(hdr.crc)))
    {
        fprintf(stderr, "kv_get: corrupt record at offset %lld\n", (long long)loc->offset);
        free(rcd);
        return KV_ERR_CORRUPT;
    }

    char *v = malloc(hdr.val_len + 1);

    if (v == NULL)
    {
        perror("kv_get: malloc - v");
        free(rcd);
        return KV_ERR_NOMEM;
    }

    memcpy(v, rcd + val_offset, hdr.val_len);
    v[hdr.val_len] = '\0';

    *value = v;

    free(rcd);

    return KV_OK;
}

kv_status_t kv_exists(kv_t *kv, char *key)
{
    if (kv == NULL)
        return KV_ERR_INVALID;

    if (!valid_key(key))
        return KV_ERR_INVALID;

    // index lookup only: nothing is read from disk, so the record's CRC is not checked
    return hashmap_get(&kv->map, key, NULL) ? KV_OK : KV_NOT_FOUND;
}

kv_status_t kv_delete(kv_t *kv, char *key)
{
    if (kv == NULL)
        return KV_ERR_INVALID;

    if (!valid_key(key))
        return KV_ERR_INVALID;

    if (kv->sync_failed == true)
        return KV_ERR_SYNC;

    header_t hdr = {
        .crc = 0,
        .flags = 0,
        .timestamp = time(NULL),
        .key_len = strlen(key),
        .val_len = 0};

    int rec_size = HEADER_SIZE + hdr.key_len + hdr.val_len;

    int r = hashmap_get(&kv->map, key, NULL);

    if (r == 0)
    {
        return KV_OK; // nothing to delete
    }

    uint8_t *buf = malloc(rec_size);

    if (buf == NULL)
    {
        perror("kv_delete: malloc");
        return KV_ERR_NOMEM;
    }

    encode_header(buf, &hdr);
    memcpy(buf + HEADER_SIZE, key, hdr.key_len);

    hdr.crc = crc32(buf + sizeof(hdr.crc), rec_size - sizeof(hdr.crc));
    put_u32(buf, hdr.crc);

    kv_status_t status;
    if ((status = maybe_roll_new_segment(kv, rec_size)) != KV_OK)
    {
        fprintf(stderr, "kv_put: maybe_roll_new_segment\n");
        free(buf);
        return status;
    }

    segment_t *active_seg = get_active_segment(&kv->segments);

    if (write_full(active_seg->fd, buf, rec_size, kv->write_offset) < 0)
    {
        kv_status_t status = io_error("kv_delete: write_full");
        int saved_errno = errno;

        free(buf);

        // drop any half-written record so the log still ends on a record boundary
        if (ftruncate(active_seg->fd, kv->write_offset) == -1)
            perror("kv_delete: ftruncate");

        errno = saved_errno;
        return status;
    }

    if (maybe_sync(kv) == 0)
    {
        fprintf(stderr, "kv_delete: maybe_sync failed\n");
        free(buf);
        kv->sync_failed = true;
        return KV_ERR_SYNC;
    }

    hashmap_delete(&kv->map, key);

    kv->write_offset += rec_size;

    free(buf);

    return KV_OK;
}

void kv_close(kv_t *kv)
{
    if (kv == NULL)
        return;

    for (int i = 0; i < (int)kv->segments.size; i++)
    {
        segment_t *seg = &kv->segments.items[i];

        if (seg->fd == -1)
            continue;

        if (fdatasync(seg->fd) == -1)
            perror("kv_close: fdatasync");

        close(seg->fd);
    }

    if (fsync(kv->dir_fd) == -1)
        perror("kv_close: fsync");

    int kv_lockfd = kv->lock_fd;
    close(kv->dir_fd);
    hashmap_destroy(&kv->map);
    free(kv->segments.items);
    free(kv);
    flock(kv_lockfd, LOCK_UN);
    close(kv_lockfd);
}

kv_status_t kv_reset(kv_t *kv)
{
    if (kv == NULL)
        return KV_ERR_INVALID;

    if (kv->sync_failed)
        return KV_ERR_SYNC;

    segment_t *active_seg = get_active_segment(&kv->segments);

    uint32_t new_id = active_seg->id + 1;

    char filename[32];
    get_segment_name(new_id, filename);

    int new_fd = create_file_in_dir(kv->dir_fd, filename, O_RDWR | O_CREAT, 0644);

    if (new_fd == -1)
    {
        fprintf(stderr, "maybe_roll_new_segment: create_file_in_dir\n");
        return KV_ERR_IO;
    }

    if (fdatasync(new_fd) == -1)
    {
        perror("kv_reset: fdatasync");
        close(new_fd);
        return KV_ERR_SYNC;
    }

    segment_t new_active_seg = {
        .fd = new_fd,
        .id = new_id};

    for (int i = 0; i < (int)kv->segments.size; i++)
    {
        segment_t *seg = &kv->segments.items[i];

        if (seg->fd != -1)
        {
            close(seg->fd);
            seg->fd = -1;
        }

        char filename[32];
        get_segment_name(seg->id, filename);

        if (unlinkat(kv->dir_fd, filename, 0) == -1)
        {
            perror("kv_reset: unlink");
            kv->sync_failed = true;
            close(new_fd);
            return KV_ERR_IO;
        }

        if (fsync(kv->dir_fd) == -1)
        {
            perror("kv_reset: fysnc");
            kv->sync_failed = true;
            close(new_fd);
            return KV_ERR_SYNC;
        }
    }

    kv->segments.size = 0;

    if (append_segment(&new_active_seg, &kv->segments) == -1)
    {
        fprintf(stderr, "maybe_roll_new_segment: append_segment\n");
        close(new_fd);
        return KV_ERR_OTHER;
    }

    kv->last_sync = get_timestamp_ms();
    hashmap_destroy(&kv->map);
    hashmap_init(&kv->map, free);
    kv->write_offset = 0;

    return KV_OK;
}
