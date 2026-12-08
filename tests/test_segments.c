#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "segments.h"
#include "test_util.h"

// "0000000001.data" is 15 characters; with the terminating NUL it needs 16 bytes
#define NAME_CAP 16
#define NAME_LEN 15

// the segment module never touches the descriptors, so tests give each id a
// recognisable fake one and check that the two stay together
static int fd_for(uint32_t id)
{
    return 1000 + (int)(id % 1000);
}

// an array holding the given ids, in that order
static segment_array_t make_array(const uint32_t *ids, size_t n)
{
    segment_array_t arr = {0}; // no items, no capacity: how kv_open starts

    for (size_t i = 0; i < n; i++)
    {
        segment_t seg = {.id = ids[i], .fd = fd_for(ids[i])};

        assert(append_segment(&seg, &arr) == 0);
    }

    return arr;
}

static void assert_ids(const segment_array_t *arr, const uint32_t *expected, size_t n)
{
    assert(arr->size == n);

    for (size_t i = 0; i < n; i++)
    {
        assert(arr->items[i].id == expected[i]);
        assert(arr->items[i].fd == fd_for(expected[i])); // still paired with its id
    }
}

// ---- file names ---------------------------------------------------------

void test_get_segment_name(void)
{
    struct
    {
        uint32_t id;
        const char *expected;
    } cases[] = {
        {0, "0000000000.data"},
        {1, "0000000001.data"},
        {42, "0000000042.data"},
        {123456, "0000123456.data"},
        {UINT32_MAX, "4294967295.data"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char name[NAME_CAP];

        get_segment_name(cases[i].id, name);

        assert(strcmp(name, cases[i].expected) == 0);
        assert(strlen(name) == NAME_LEN);
    }

    // it writes into a buffer of NAME_CAP bytes and not one byte past it
    unsigned char buf[NAME_CAP + 16];
    memset(buf, 0xAA, sizeof(buf));

    get_segment_name(UINT32_MAX, (char *)buf);

    for (size_t i = NAME_CAP; i < sizeof(buf); i++)
        assert(buf[i] == 0xAA);

    TEST_PASSED();
}

// names are fixed width so that sorting the names sorts the ids
void test_names_sort_like_ids(void)
{
    uint32_t pairs[][2] = {{1, 2}, {9, 10}, {99, 100}, {999, 1000}, {65535, 65536}, {UINT32_MAX - 1, UINT32_MAX}};

    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++)
    {
        char smaller[NAME_CAP], bigger[NAME_CAP];

        get_segment_name(pairs[i][0], smaller);
        get_segment_name(pairs[i][1], bigger);

        assert(strcmp(smaller, bigger) < 0);
    }

    TEST_PASSED();
}

void test_get_segment_id_accepts_segment_names(void)
{
    struct
    {
        const char *name;
        uint32_t expected;
    } cases[] = {
        {"0000000000.data", 0},
        {"0000000001.data", 1},
        {"0000000042.data", 42},
        {"0000001000.data", 1000},
        {"4294967295.data", UINT32_MAX},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        uint32_t id = 0xDEADBEEF;

        assert(get_segment_id(cases[i].name, &id) == 0);
        assert(id == cases[i].expected);
    }

    TEST_PASSED();
}

// anything that is not exactly ten digits and ".data" is not a segment, and *out is left alone
void test_get_segment_id_rejects_other_names(void)
{
    const char *names[] = {
        "",
        ".",
        "..",
        "notes.txt",
        "LOCK",
        "MANIFEST",
        "0000000001.hint",     // a hint file is not a segment
        "0000000001.dat",      // extension cut short
        "0000000001.DATA",     // wrong case
        "0000000001.data.tmp", // a leftover temporary file
        "0000000001.data ",    // trailing space
        " 000000001.data",     // leading space
        "0000000001data",      // no dot
        "0000000001_data",     // wrong separator
        "00000001.data",       // too few digits
        "000000000001.data",   // too many digits
        "00000000a1.data",     // not all digits
        "-000000001.data",     // a sign is not a digit
        "+000000001.data",
        "0x00000001.data",     // not decimal
        "9999999999.data",     // ten digits, but too big for 32 bits
        "4294967296.data",     // one more than the biggest id
    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        uint32_t id = 0xDEADBEEF;

        assert(get_segment_id(names[i], &id) == -1);
        assert(id == 0xDEADBEEF);
    }

    TEST_PASSED();
}

void test_segment_name_round_trip(void)
{
    uint32_t ids[] = {0, 1, 9, 10, 255, 256, 65535, 65536, 123456789, INT32_MAX, (uint32_t)INT32_MAX + 1, UINT32_MAX};

    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
    {
        char name[NAME_CAP];
        uint32_t back = 0;

        get_segment_name(ids[i], name);

        assert(get_segment_id(name, &back) == 0);
        assert(back == ids[i]);
    }

    TEST_PASSED();
}

// ---- the array ----------------------------------------------------------

void test_append_to_empty_array(void)
{
    segment_array_t arr = {0};
    segment_t seg = {.id = 7, .fd = 3};

    assert(append_segment(&seg, &arr) == 0);

    assert(arr.size == 1);
    assert(arr.capacity >= arr.size);
    assert(arr.items != NULL);
    assert(arr.items[0].id == 7 && arr.items[0].fd == 3);

    // the segment is copied in: changing the caller's copy changes nothing
    seg.id = 99;
    seg.fd = 99;

    assert(arr.items[0].id == 7 && arr.items[0].fd == 3);

    free(arr.items);

    TEST_PASSED();
}

// every append past the capacity grows the array, and nothing already in it is lost
void test_append_grows_and_keeps_contents(void)
{
    const uint32_t count = 100; // well past DEF_SEGS_CAP, so it grows several times

    segment_array_t arr = {0};

    for (uint32_t i = 0; i < count; i++)
    {
        segment_t seg = {.id = i + 1, .fd = fd_for(i + 1)};

        assert(append_segment(&seg, &arr) == 0);

        assert(arr.size == i + 1);
        assert(arr.capacity >= arr.size);

        // checked after every append, so a bad copy at a growth boundary shows up
        for (uint32_t j = 0; j <= i; j++)
        {
            assert(arr.items[j].id == j + 1);
            assert(arr.items[j].fd == fd_for(j + 1));
        }
    }

    free(arr.items);

    TEST_PASSED();
}

// when the array cannot grow any further, append says so and changes nothing
void test_append_fails_cleanly_when_it_cannot_grow(void)
{
    // doubling this much would make the size in bytes wrap around to 0, which
    // looks like a successful tiny allocation; the check has to catch it first
    size_t huge = SIZE_MAX / sizeof(segment_t) / 2 + 1;

    segment_array_t arr = {.items = NULL, .size = huge, .capacity = huge};
    segment_t seg = {.id = 1, .fd = 1};

    assert(append_segment(&seg, &arr) == -1);

    assert(arr.items == NULL);
    assert(arr.size == huge);
    assert(arr.capacity == huge);

    TEST_PASSED();
}

// ---- sorting ------------------------------------------------------------

// sorts ids with a plain insertion sort: a second opinion on what sort_segments should give
static void expected_order(const uint32_t *ids, size_t n, uint32_t *out)
{
    for (size_t i = 0; i < n; i++)
    {
        size_t j = i;

        while (j > 0 && out[j - 1] > ids[i])
        {
            out[j] = out[j - 1];
            j--;
        }

        out[j] = ids[i];
    }
}

static void assert_sorts(const uint32_t *ids, size_t n)
{
    uint32_t sorted[64];
    assert(n <= 64);

    expected_order(ids, n, sorted);

    segment_array_t arr = make_array(ids, n);

    sort_segments(&arr);

    assert_ids(&arr, sorted, n);

    free(arr.items);
}

void test_sort_segments(void)
{
    uint32_t scrambled[] = {5, 1, 9, 3, 7, 2, 8};
    uint32_t sorted[] = {1, 2, 3, 4, 5};
    uint32_t reversed[] = {9, 8, 7, 6, 5, 4, 3, 2, 1};
    uint32_t single[] = {42};
    uint32_t pair[] = {2, 1};
    uint32_t duplicates[] = {3, 3, 1, 3, 2};

    assert_sorts(scrambled, sizeof(scrambled) / sizeof(scrambled[0]));
    assert_sorts(sorted, sizeof(sorted) / sizeof(sorted[0]));
    assert_sorts(reversed, sizeof(reversed) / sizeof(reversed[0]));
    assert_sorts(single, 1);
    assert_sorts(pair, 2);
    assert_sorts(duplicates, sizeof(duplicates) / sizeof(duplicates[0]));

    TEST_PASSED();
}

// ids are compared as unsigned numbers: the difference of two ids can overflow an int
void test_sort_segments_handles_extreme_ids(void)
{
    uint32_t ids[] = {UINT32_MAX, 0, UINT32_MAX - 1, 1, (uint32_t)INT32_MAX + 1, INT32_MAX};

    assert_sorts(ids, sizeof(ids) / sizeof(ids[0]));

    TEST_PASSED();
}

void test_sort_segments_many(void)
{
    uint32_t ids[64];
    uint32_t state = 12345;

    for (size_t i = 0; i < 64; i++)
    {
        state = state * 1664525u + 1013904223u; // a fixed pseudo-random sequence
        ids[i] = state;
    }

    assert_sorts(ids, 64);

    TEST_PASSED();
}

void test_sort_segments_on_empty_array(void)
{
    segment_array_t arr = {0};

    // an allocated array with nothing in it, which is what a cleared array looks like
    arr.items = malloc(sizeof(segment_t));
    arr.capacity = 1;
    assert(arr.items != NULL);

    sort_segments(&arr);

    assert(arr.size == 0);

    free(arr.items);

    TEST_PASSED();
}

// ---- lookup -------------------------------------------------------------

void test_get_segment_by_id(void)
{
    uint32_t ids[] = {0, 1, 5, 8, UINT32_MAX}; // ids are not consecutive: compaction leaves gaps
    size_t n = sizeof(ids) / sizeof(ids[0]);

    segment_array_t arr = make_array(ids, n);

    // each one is found, and what comes back is the entry in the array itself
    for (size_t i = 0; i < n; i++)
    {
        segment_t *seg = get_segment_by_id(&arr, ids[i]);

        assert(seg == &arr.items[i]);
        assert(seg->id == ids[i]);
        assert(seg->fd == fd_for(ids[i]));
    }

    // so a change made through it is a change to the array
    get_segment_by_id(&arr, 5)->fd = -1;
    assert(arr.items[2].fd == -1);

    // ids that are not there
    uint32_t missing[] = {2, 3, 4, 6, 7, 9, 100, UINT32_MAX - 1};

    for (size_t i = 0; i < sizeof(missing) / sizeof(missing[0]); i++)
        assert(get_segment_by_id(&arr, missing[i]) == NULL);

    free(arr.items);

    TEST_PASSED();
}

void test_get_segment_by_id_on_empty_array(void)
{
    segment_array_t arr = {0};

    assert(get_segment_by_id(&arr, 0) == NULL);
    assert(get_segment_by_id(&arr, 1) == NULL);

    TEST_PASSED();
}

// ---- the active segment -------------------------------------------------

// the active segment is the newest one: the last entry once the array is sorted
void test_get_active_segment(void)
{
    uint32_t one[] = {7};

    segment_array_t arr = make_array(one, 1);

    assert(get_active_segment(&arr) == &arr.items[0]);
    assert(get_active_segment(&arr)->id == 7);

    free(arr.items);

    uint32_t ids[] = {1, 5, 8};

    arr = make_array(ids, 3);

    assert(get_active_segment(&arr) == &arr.items[2]);
    assert(get_active_segment(&arr)->id == 8);

    // a segment appended after it (a roll) becomes the active one
    segment_t next = {.id = 9, .fd = fd_for(9)};
    assert(append_segment(&next, &arr) == 0);

    assert(get_active_segment(&arr) == &arr.items[3]);
    assert(get_active_segment(&arr)->id == 9);

    free(arr.items);

    // after sorting, the highest id is the active one whatever order they were found in
    uint32_t scrambled[] = {5, 9, 1, 7, 3};

    arr = make_array(scrambled, 5);
    sort_segments(&arr);

    assert(get_active_segment(&arr)->id == 9);
    assert(get_active_segment(&arr)->fd == fd_for(9));

    free(arr.items);

    TEST_PASSED();
}

int main(void)
{
    test_get_segment_name();
    test_names_sort_like_ids();
    test_get_segment_id_accepts_segment_names();
    test_get_segment_id_rejects_other_names();
    test_segment_name_round_trip();

    test_append_to_empty_array();
    test_append_grows_and_keeps_contents();
    test_append_fails_cleanly_when_it_cannot_grow();

    test_sort_segments();
    test_sort_segments_handles_extreme_ids();
    test_sort_segments_many();
    test_sort_segments_on_empty_array();

    test_get_segment_by_id();
    test_get_segment_by_id_on_empty_array();

    test_get_active_segment();
}
