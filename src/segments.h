#ifndef SEGMENTS_H
#define SEGMENTS_H

#include <stdint.h>
#include <stddef.h>

#define DEF_SEG_SIZE (64ULL * 1024 * 1024) // 64 MB
#define DEF_SEGS_CAP 8

typedef struct
{
    uint32_t id;
    int fd;
} segment_t;

typedef struct
{
    segment_t *items;
    size_t capacity;
    size_t size;
} segment_array_t;

void get_segment_name(uint32_t file_id, char *out);
int get_segment_id(const char *filename, uint32_t *out);
segment_t *get_active_segment(segment_array_t *segments);
int append_segment(segment_t *new_seg, segment_array_t *segments);
void sort_segments(segment_array_t *segments);
segment_t *get_segment_by_id(segment_array_t *segments, uint32_t id);

#endif