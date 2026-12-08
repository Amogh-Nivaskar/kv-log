#include <stdint.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "segments.h"
#include "kv.h"

void get_segment_name(uint32_t file_id, char *out)
{
    snprintf(out, 16, "%010" PRIu32 ".data", file_id);
}

int get_segment_id(const char *filename, uint32_t *out)
{
    if (strlen(filename) != 15 || strcmp(filename + 10, ".data") != 0)
        return -1;

    for (int i = 0; i < 10; i++)
    {
        if (filename[i] < '0' || filename[i] > '9')
            return -1;
    }

    char *end;
    uintmax_t value = strtoumax(filename, &end, 10);

    if (*end != '.')
        return -1;

    if (value > UINT32_MAX)
        return -1;

    *out = (uint32_t)value;
    return 0;
}

segment_t *get_active_segment(segment_array_t *segments)
{
    return &segments->items[segments->size - 1];
}

segment_t *get_segment_by_id(segment_array_t *segments, uint32_t id)
{
    for (int i = 0; i < (int)segments->size; i++)
    {
        if (segments->items[i].id == id)
            return &segments->items[i];
    }

    return NULL;
}

int append_segment(segment_t *new_seg, segment_array_t *segments)
{

    if (segments->capacity == segments->size)
    {
        size_t new_cap = segments->capacity == 0 ? DEF_SEGS_CAP : segments->capacity * 2;

        if (new_cap > SIZE_MAX / sizeof(segment_t))
            return -1;

        segment_t *new_items = realloc(segments->items, new_cap * sizeof(segment_t));

        if (new_items == NULL)
            return -1;

        segments->items = new_items;
        segments->capacity = new_cap;
    }

    memcpy(segments->items + segments->size, new_seg, sizeof(segment_t));
    segments->size += 1;

    return 0;
}

static int compare_segments(const void *a, const void *b)
{
    const segment_t *seg_a = a;
    const segment_t *seg_b = b;

    if (seg_a->id < seg_b->id)
        return -1;

    if (seg_a->id > seg_b->id)
        return 1;

    return 0;
}

void sort_segments(segment_array_t *segments)
{
    qsort(segments->items, segments->size, sizeof(segment_t), compare_segments);
}