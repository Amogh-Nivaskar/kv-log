#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "io.h"

#define SCRATCH "test_io_scratch.log"

static int open_scratch(void)
{
    int fd = open(SCRATCH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    assert(fd != -1);
    return fd;
}

static void close_scratch(int fd)
{
    close(fd);
    unlink(SCRATCH);
}

// deterministic, non-repeating-looking test pattern
static void fill_pattern(uint8_t *buf, size_t n)
{
    for (size_t i = 0; i < n; i++)
        buf[i] = (uint8_t)(i * 31 + (i >> 8));
}

void test_write_then_read_back(void)
{
    int fd = open_scratch();

    char out[] = "hello, world";
    char in[sizeof(out)] = {0};

    assert(write_full(fd, out, sizeof(out), 0) == (int)sizeof(out));
    assert(read_full(fd, in, sizeof(in), 0) == (int)sizeof(in));
    assert(memcmp(out, in, sizeof(out)) == 0);

    close_scratch(fd);

    printf("test_write_then_read_back: passed\n");
}

// a large buffer at an unaligned, nonzero offset comes back byte for byte
void test_large_round_trip_at_offset(void)
{
    int fd = open_scratch();

    size_t n = 4 * 1024 * 1024;
    off_t offset = 3;

    uint8_t *out = malloc(n);
    uint8_t *in = malloc(n);
    assert(out != NULL && in != NULL);

    fill_pattern(out, n);

    assert(write_full(fd, out, n, offset) == (int)n);
    assert(read_full(fd, in, n, offset) == (int)n);
    assert(memcmp(out, in, n) == 0);

    // the 3 bytes before the offset were never written: a hole of zeros
    uint8_t head[3] = {0xFF, 0xFF, 0xFF};
    assert(read_full(fd, head, sizeof(head), 0) == 3);
    assert(head[0] == 0 && head[1] == 0 && head[2] == 0);

    free(out);
    free(in);
    close_scratch(fd);

    printf("test_large_round_trip_at_offset: passed\n");
}

// writing at an offset must not disturb the bytes around it
void test_write_at_offset_leaves_neighbours(void)
{
    int fd = open_scratch();

    char base[] = "aaaaaaaaaa";
    assert(write_full(fd, base, 10, 0) == 10);

    assert(write_full(fd, "XYZ", 3, 4) == 3);

    char in[10];
    assert(read_full(fd, in, 10, 0) == 10);
    assert(memcmp(in, "aaaaXYZaaa", 10) == 0);

    close_scratch(fd);

    printf("test_write_at_offset_leaves_neighbours: passed\n");
}

// reading past the end is not an error: it returns the bytes that exist
void test_read_short_at_eof(void)
{
    int fd = open_scratch();

    assert(write_full(fd, "12345", 5, 0) == 5);

    char in[16];
    memset(in, 'z', sizeof(in));

    assert(read_full(fd, in, sizeof(in), 0) == 5);
    assert(memcmp(in, "12345", 5) == 0);

    // partway into the file
    assert(read_full(fd, in, sizeof(in), 3) == 2);
    assert(memcmp(in, "45", 2) == 0);

    close_scratch(fd);

    printf("test_read_short_at_eof: passed\n");
}

void test_read_at_or_past_eof_returns_zero(void)
{
    int fd = open_scratch();

    assert(write_full(fd, "12345", 5, 0) == 5);

    char in[4];

    assert(read_full(fd, in, sizeof(in), 5) == 0);    // exactly at EOF
    assert(read_full(fd, in, sizeof(in), 100) == 0);  // well past EOF

    close_scratch(fd);

    printf("test_read_at_or_past_eof_returns_zero: passed\n");
}

void test_zero_length(void)
{
    int fd = open_scratch();

    char b = 'x';

    assert(write_full(fd, &b, 0, 0) == 0);
    assert(read_full(fd, &b, 0, 0) == 0);
    assert(b == 'x');

    close_scratch(fd);

    printf("test_zero_length: passed\n");
}

// real errors are -1 with the real errno, not a made-up one
void test_bad_fd(void)
{
    char b[4] = {0};

    errno = 0;
    assert(read_full(-1, b, sizeof(b), 0) == -1);
    assert(errno == EBADF);

    errno = 0;
    assert(write_full(-1, b, sizeof(b), 0) == -1);
    assert(errno == EBADF);

    printf("test_bad_fd: passed\n");
}

void test_write_to_read_only_fd(void)
{
    int fd = open_scratch();
    assert(write_full(fd, "abc", 3, 0) == 3);
    close(fd);

    fd = open(SCRATCH, O_RDONLY);
    assert(fd != -1);

    errno = 0;
    assert(write_full(fd, "xyz", 3, 0) == -1);
    assert(errno == EBADF);

    close_scratch(fd);

    printf("test_write_to_read_only_fd: passed\n");
}

// /dev/full accepts the open but every write fails with ENOSPC
void test_write_to_full_device(void)
{
    int fd = open("/dev/full", O_WRONLY);
    assert(fd != -1);

    errno = 0;
    assert(write_full(fd, "abc", 3, 0) == -1);
    assert(errno == ENOSPC);

    close(fd);

    printf("test_write_to_full_device: passed\n");
}

// the kernel does a short write at the file size limit, then fails the
// next call with EFBIG: write_full must report the failure, and the bytes
// that did fit must be on disk
void test_short_write_then_error(void)
{
    int fd = open_scratch();

    struct rlimit old, lim;
    assert(getrlimit(RLIMIT_FSIZE, &old) == 0);

    // without this the process is killed by SIGXFSZ instead of getting EFBIG
    signal(SIGXFSZ, SIG_IGN);

    lim = old;
    lim.rlim_cur = 1000;
    assert(setrlimit(RLIMIT_FSIZE, &lim) == 0);

    size_t n = 4096;
    uint8_t *out = malloc(n);
    assert(out != NULL);
    fill_pattern(out, n);

    errno = 0;
    int r = write_full(fd, out, n, 0);
    int err = errno;

    assert(setrlimit(RLIMIT_FSIZE, &old) == 0);

    assert(r == -1);
    assert(err == EFBIG);

    struct stat st;
    assert(fstat(fd, &st) == 0);
    assert(st.st_size == 1000);

    uint8_t in[1000];
    assert(read_full(fd, in, sizeof(in), 0) == 1000);
    assert(memcmp(in, out, 1000) == 0);

    free(out);
    close_scratch(fd);

    printf("test_short_write_then_error: passed\n");
}

// ---- open_or_create_dir and open_file_in_dir ----------------------------

#define PATH_CAP 256

// builds "<dir>/<name>" in out
static void join_path(char out[PATH_CAP], const char *dir, const char *name)
{
    int n = snprintf(out, PATH_CAP, "%s/%s", dir, name);
    assert(n > 0 && n < PATH_CAP);
}

// a new, empty directory (mode 0700) under the current one
static void make_temp_dir(char out[PATH_CAP])
{
    strcpy(out, "test_io_tmp.XXXXXX");
    assert(mkdtemp(out) != NULL);
}

static void create_file(const char *path, const char *contents)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    assert(fd != -1);
    assert(write_full(fd, contents, strlen(contents), 0) == (ssize_t)strlen(contents));
    close(fd);
}

static struct stat stat_of(const char *path)
{
    struct stat st;
    assert(stat(path, &st) == 0);
    return st;
}

static void assert_missing(const char *path)
{
    errno = 0;
    assert(access(path, F_OK) == -1);
    assert(errno == ENOENT);
}

// fd is open on exactly the directory that path names
static void assert_fd_is_dir(int fd, const char *path)
{
    struct stat by_fd;
    assert(fstat(fd, &by_fd) == 0);
    assert(S_ISDIR(by_fd.st_mode));

    struct stat by_path = stat_of(path);
    assert(by_fd.st_dev == by_path.st_dev && by_fd.st_ino == by_path.st_ino);
}

static int has_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    assert(flags != -1);
    return (flags & FD_CLOEXEC) != 0;
}

void test_open_or_create_dir_creates(void)
{
    char root[PATH_CAP], dir[PATH_CAP];

    make_temp_dir(root);
    join_path(dir, root, "new");
    assert_missing(dir);

    // umask 0, so the directory gets exactly the mode we ask for
    mode_t old_mask = umask(0);
    int fd = open_or_create_dir(dir, 0750);
    umask(old_mask);

    assert(fd >= 0);
    assert_fd_is_dir(fd, dir);
    assert((stat_of(dir).st_mode & 0777) == 0750);
    assert(has_cloexec(fd));

    close(fd);
    assert(rmdir(dir) == 0);
    assert(rmdir(root) == 0);

    printf("test_open_or_create_dir_creates: passed\n");
}

// an existing directory is opened as it is: same mode, same contents
void test_open_or_create_dir_existing(void)
{
    char root[PATH_CAP], file[PATH_CAP];

    make_temp_dir(root);
    join_path(file, root, "keep.log");
    create_file(file, "keep");

    int fd = open_or_create_dir(root, 0755);

    assert(fd >= 0);
    assert_fd_is_dir(fd, root);
    assert((stat_of(root).st_mode & 0777) == 0700); // not changed to 0755
    assert(stat_of(file).st_size == 4);
    assert(has_cloexec(fd));

    close(fd);
    assert(unlink(file) == 0);
    assert(rmdir(root) == 0);

    printf("test_open_or_create_dir_existing: passed\n");
}

void test_open_or_create_dir_errors(void)
{
    char root[PATH_CAP], parent[PATH_CAP], nested[PATH_CAP], file[PATH_CAP];

    make_temp_dir(root);
    join_path(parent, root, "missing");
    join_path(nested, parent, "child");
    join_path(file, root, "plain.log");
    create_file(file, "data");

    // only the last level is created
    errno = 0;
    assert(open_or_create_dir(nested, 0755) == -1);
    assert(errno == ENOENT);
    assert_missing(parent);

    // a regular file is not a directory, and is left alone
    errno = 0;
    assert(open_or_create_dir(file, 0755) == -1);
    assert(errno == ENOTDIR);
    assert(S_ISREG(stat_of(file).st_mode));
    assert(stat_of(file).st_size == 4);

    errno = 0;
    assert(open_or_create_dir("", 0755) == -1);
    assert(errno == ENOENT);

    assert(unlink(file) == 0);
    assert(rmdir(root) == 0);

    printf("test_open_or_create_dir_errors: passed\n");
}

void test_open_file_in_dir_creates_inside_dir(void)
{
    char root[PATH_CAP], path[PATH_CAP];
    const char *name = "test_io_inside.log";

    make_temp_dir(root);
    join_path(path, root, name);
    assert_missing(name); // nothing by that name in the current directory

    int dir_fd = open_or_create_dir(root, 0755);
    assert(dir_fd >= 0);

    mode_t old_mask = umask(0);
    int fd = open_file_in_dir(dir_fd, name, O_RDWR | O_CREAT, 0640);
    umask(old_mask);

    assert(fd >= 0);
    assert((stat_of(path).st_mode & 0777) == 0640);
    assert_missing(name); // created in dir_fd, not in the current directory

    assert(write_full(fd, "hello", 5, 0) == 5);
    close(fd);

    // reopening with O_CREAT but no O_TRUNC keeps what was there
    fd = open_file_in_dir(dir_fd, name, O_RDWR | O_CREAT, 0640);
    assert(fd >= 0);

    char in[5];
    assert(read_full(fd, in, sizeof(in), 0) == 5);
    assert(memcmp(in, "hello", 5) == 0);

    close(fd);
    close(dir_fd);
    assert(unlink(path) == 0);
    assert(rmdir(root) == 0);

    printf("test_open_file_in_dir_creates_inside_dir: passed\n");
}

// the flags reach openat unchanged: nothing is added or dropped
void test_open_file_in_dir_passes_flags(void)
{
    char root[PATH_CAP], path[PATH_CAP];

    make_temp_dir(root);
    join_path(path, root, "flags.log");
    create_file(path, "abc");

    int dir_fd = open_or_create_dir(root, 0755);
    assert(dir_fd >= 0);

    int fd = open_file_in_dir(dir_fd, "flags.log", O_RDONLY, 0);
    assert(fd >= 0);
    assert(!has_cloexec(fd));

    errno = 0;
    assert(write_full(fd, "xyz", 3, 0) == -1); // read-only means read-only
    assert(errno == EBADF);
    close(fd);

    fd = open_file_in_dir(dir_fd, "flags.log", O_RDONLY | O_CLOEXEC, 0);
    assert(fd >= 0);
    assert(has_cloexec(fd));
    close(fd);

    errno = 0;
    assert(open_file_in_dir(dir_fd, "flags.log", O_WRONLY | O_CREAT | O_EXCL, 0644) == -1);
    assert(errno == EEXIST);

    fd = open_file_in_dir(dir_fd, "flags.log", O_WRONLY | O_TRUNC, 0);
    assert(fd >= 0);
    close(fd);
    assert(stat_of(path).st_size == 0);

    close(dir_fd);
    assert(unlink(path) == 0);
    assert(rmdir(root) == 0);

    printf("test_open_file_in_dir_passes_flags: passed\n");
}

void test_open_file_in_dir_errors(void)
{
    char root[PATH_CAP], path[PATH_CAP];

    make_temp_dir(root);
    join_path(path, root, "plain.log");
    create_file(path, "data");

    int dir_fd = open_or_create_dir(root, 0755);
    assert(dir_fd >= 0);

    // missing file without O_CREAT
    errno = 0;
    assert(open_file_in_dir(dir_fd, "absent.log", O_RDONLY, 0) == -1);
    assert(errno == ENOENT);

    // a descriptor that is not open
    errno = 0;
    assert(open_file_in_dir(-1, "plain.log", O_RDONLY, 0) == -1);
    assert(errno == EBADF);

    // a descriptor that is open on a file, not a directory
    int file_fd = open(path, O_RDONLY);
    assert(file_fd != -1);

    errno = 0;
    assert(open_file_in_dir(file_fd, "plain.log", O_RDONLY, 0) == -1);
    assert(errno == ENOTDIR);

    close(file_fd);
    close(dir_fd);
    assert(unlink(path) == 0);
    assert(rmdir(root) == 0);

    printf("test_open_file_in_dir_errors: passed\n");
}

// why the store keeps a directory descriptor: it keeps meaning the same
// directory after that directory is renamed or the process changes directory
void test_dir_fd_follows_the_directory(void)
{
    char root[PATH_CAP], before[PATH_CAP], after[PATH_CAP], other[PATH_CAP];
    char made[PATH_CAP], stray[PATH_CAP];

    make_temp_dir(root);
    join_path(before, root, "before");
    join_path(after, root, "after");
    join_path(other, root, "other");
    join_path(made, after, "made.log");
    join_path(stray, other, "made.log");

    int dir_fd = open_or_create_dir(before, 0755);
    assert(dir_fd >= 0);

    assert(mkdir(other, 0755) == 0);
    assert(rename(before, after) == 0);

    int home_fd = open(".", O_RDONLY | O_DIRECTORY);
    assert(home_fd != -1);
    assert(chdir(other) == 0);

    int fd = open_file_in_dir(dir_fd, "made.log", O_WRONLY | O_CREAT, 0644);

    assert(fchdir(home_fd) == 0);
    assert(fd >= 0);

    assert(access(made, F_OK) == 0);
    assert_missing(stray);
    assert_missing(before);

    close(fd);
    close(home_fd);
    close(dir_fd);
    assert(unlink(made) == 0);
    assert(rmdir(after) == 0);
    assert(rmdir(other) == 0);
    assert(rmdir(root) == 0);

    printf("test_dir_fd_follows_the_directory: passed\n");
}

int main(void)
{
    test_write_then_read_back();
    test_large_round_trip_at_offset();
    test_write_at_offset_leaves_neighbours();
    test_read_short_at_eof();
    test_read_at_or_past_eof_returns_zero();
    test_zero_length();
    test_bad_fd();
    test_write_to_read_only_fd();
    test_write_to_full_device();
    test_short_write_then_error();
    test_open_or_create_dir_creates();
    test_open_or_create_dir_existing();
    test_open_or_create_dir_errors();
    test_open_file_in_dir_creates_inside_dir();
    test_open_file_in_dir_passes_flags();
    test_open_file_in_dir_errors();
    test_dir_fd_follows_the_directory();
}
