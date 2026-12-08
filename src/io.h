#ifndef IO_H
#define IO_H

#include <stddef.h>
#include <sys/types.h>

ssize_t read_full(int fd, void *buf, size_t n, off_t offset);
ssize_t write_full(int fd, const void *buf, size_t n, off_t offset);
int open_or_create_dir(const char *path, mode_t mode);
int open_file_in_dir(const int dirfd, const char *file, int oflags);
int create_file_in_dir(const int dirfd, const char *file, int oflags, mode_t mode);
int open_file_by_name(const char *file, int oflags);
int create_file_by_name(const char *file, int oflags, mode_t mode);

#endif