#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "hashmap.h"
#include "test_util.h"

void test_initialization_and_destroy()
{

    hashmap_t map;

    hashmap_init(&map, NULL);

    hashmap_destroy(&map);

    TEST_PASSED();
}

void test_add_and_get()
{
    hashmap_t map;
    hashmap_init(&map, NULL);

    char *key = "Hello";
    char *value1 = "World";

    assert(hashmap_add(&map, key, value1) == 1);
    assert(map.size == 1);

    void *value2 = NULL;

    assert(hashmap_get(&map, key, &value2) == 1);
    assert(strcmp(value1, value2) == 0);

    hashmap_destroy(&map);

    TEST_PASSED();
}

void test_get_absent()
{
    hashmap_t map;
    hashmap_init(&map, NULL);

    char *key1 = "Hello";
    char *value1 = "World";

    assert(hashmap_add(&map, key1, value1) == 1);

    char *key2 = "Hello2";
    void *value2 = NULL;

    assert(hashmap_get(&map, key2, &value2) == 0);

    hashmap_destroy(&map);

    TEST_PASSED();
}

void test_upsize()
{
    hashmap_t map;
    hashmap_init(&map, free);
    int initial_capacity = map.capacity;

    int iters = 100;

    for (int i = 0; i < iters; i++)
    {
        char key[32];
        char buf[32];

        snprintf(key, sizeof(key), "KEY_%d", i);
        snprintf(buf, sizeof(buf), "VAL_%d", i);

        char *value = strdup(buf);

        assert(hashmap_add(&map, key, value) == 1);
        assert(map.size == i + 1);
    }

    assert(map.capacity > initial_capacity);

    for (int i = 0; i < iters; i++)
    {
        char key[32];
        char expected[32];

        snprintf(key, sizeof(key), "KEY_%d", i);
        snprintf(expected, sizeof(expected), "VAL_%d", i);
        void *actual = NULL;

        assert(hashmap_get(&map, key, &actual) == 1);
        assert(strcmp(actual, expected) == 0);
    }

    hashmap_destroy(&map);

    TEST_PASSED();
}

void test_delete()
{
    hashmap_t map;
    hashmap_init(&map, NULL);

    char *key = "Hello";
    char *value1 = "World";

    assert(hashmap_add(&map, key, value1) == 1);
    assert(map.size == 1);

    void *value2 = NULL;

    assert(hashmap_get(&map, key, &value2) == 1);
    assert(strcmp(value1, value2) == 0);

    hashmap_delete(&map, key);

    assert(map.size == 0);
    assert(hashmap_get(&map, key, &value2) == 0);

    hashmap_destroy(&map);

    TEST_PASSED();
}

void test_downsize()
{
    hashmap_t map;
    hashmap_init(&map, free);
    int initial_capacity = map.capacity;

    int iters = 100;

    for (int i = 0; i < iters; i++)
    {
        char key[32];
        char buf[32];

        snprintf(key, sizeof(key), "KEY_%d", i);
        snprintf(buf, sizeof(buf), "VAL_%d", i);

        char *value = strdup(buf);

        assert(hashmap_add(&map, key, value) == 1);
        assert(map.size == i + 1);
    }

    int grown_capacity = map.capacity;

    assert(grown_capacity > initial_capacity);

    for (int i = 0; i < iters - 1; i++)
    {
        char key[32];

        snprintf(key, sizeof(key), "KEY_%d", i);

        hashmap_delete(&map, key);
    }

    assert(map.capacity < grown_capacity);

    hashmap_destroy(&map);

    TEST_PASSED();
}

// ---- delete: absent keys, chains, shrinking -----------------------------

// buckets that hold at least one entry
static int used_buckets(const hashmap_t *map)
{
    int used = 0;

    for (int i = 0; i < map->capacity; i++)
    {
        if (map->entries[i] != NULL)
            used++;
    }

    return used;
}

static void assert_present(hashmap_t *map, char *key)
{
    void *value = NULL;

    assert(hashmap_get(map, key, &value) == 1);
    assert(strcmp(value, key) == 0); // these tests store each key as its own value
}

static void assert_absent(hashmap_t *map, char *key)
{
    void *value = NULL;

    assert(hashmap_get(map, key, &value) == 0);
}

// adds KEY_<i> -> VAL_<i> for i in [0, count); the map owns the values
static void add_numbered(hashmap_t *map, int count)
{
    for (int i = 0; i < count; i++)
    {
        char key[32], buf[32];

        snprintf(key, sizeof(key), "KEY_%d", i);
        snprintf(buf, sizeof(buf), "VAL_%d", i);

        assert(hashmap_add(map, key, strdup(buf)) == 1);
    }
}

// KEY_<i> is present with VAL_<i> for every i in [from, to)
static void assert_numbered_present(hashmap_t *map, int from, int to)
{
    for (int i = from; i < to; i++)
    {
        char key[32], expected[32];
        void *actual = NULL;

        snprintf(key, sizeof(key), "KEY_%d", i);
        snprintf(expected, sizeof(expected), "VAL_%d", i);

        assert(hashmap_get(map, key, &actual) == 1);
        assert(strcmp(actual, expected) == 0);
    }
}

// deleting a key that is not there changes nothing, however many times it is done
void test_delete_absent_key(void)
{
    hashmap_t map;
    hashmap_init(&map, NULL);

    // from an empty map
    hashmap_delete(&map, "nothing");

    assert(map.size == 0);
    assert(map.capacity == INITIAL_CAPACITY);

    // from a map with other keys in it
    char *keys[] = {"a", "b", "c", "d", "e"};
    int count = sizeof(keys) / sizeof(keys[0]);

    for (int i = 0; i < count; i++)
        assert(hashmap_add(&map, keys[i], keys[i]) == 1);

    hashmap_delete(&map, "missing");

    assert(map.size == count);
    for (int i = 0; i < count; i++)
        assert_present(&map, keys[i]);

    // a key that has already been deleted
    hashmap_delete(&map, "c");
    assert(map.size == count - 1);
    assert_absent(&map, "c");

    hashmap_delete(&map, "c");
    assert(map.size == count - 1);

    assert_present(&map, "a");
    assert_present(&map, "b");
    assert_present(&map, "d");
    assert_present(&map, "e");

    hashmap_destroy(&map);

    // a miss that lands in a bucket which is not empty, so the lookup compares keys
    // and runs off the end of the chain: "BBBB" has the same hash as "AaAa"
    hashmap_init(&map, NULL);

    assert(hashmap_add(&map, "AaAa", "AaAa") == 1);
    assert(used_buckets(&map) == 1);

    hashmap_delete(&map, "BBBB");

    assert(map.size == 1);
    assert_present(&map, "AaAa");

    hashmap_destroy(&map);

    TEST_PASSED();
}

// a miss in a table that has grown leaves its size and capacity alone
void test_delete_absent_key_in_grown_map(void)
{
    hashmap_t map;
    hashmap_init(&map, free);

    add_numbered(&map, 100);

    int size = map.size;
    int capacity = map.capacity;

    for (int i = 0; i < 20; i++)
    {
        char key[32];
        snprintf(key, sizeof(key), "ABSENT_%d", i);

        hashmap_delete(&map, key);
    }

    assert(map.size == size);
    assert(map.capacity == capacity);
    assert_numbered_present(&map, 0, 100);

    hashmap_destroy(&map);

    TEST_PASSED();
}

// "AaAa", "AaBB", "BBAa" and "BBBB" have the same hash, so they share one bucket:
// deleting from the middle, the head and the tail of a chain keeps the rest of it
void test_delete_from_chain(void)
{
    hashmap_t map;
    hashmap_init(&map, free);

    char *keys[] = {"AaAa", "AaBB", "BBAa", "BBBB"};

    for (int i = 0; i < 4; i++)
        assert(hashmap_add(&map, keys[i], strdup(keys[i])) == 1);

    assert(map.size == 4);
    assert(used_buckets(&map) == 1); // really one chain of four

    // a key with the same hash that is not in the chain: the whole chain is walked, nothing goes
    hashmap_delete(&map, "AaAaAa");

    assert(map.size == 4);
    for (int i = 0; i < 4; i++)
        assert_present(&map, keys[i]);

    hashmap_delete(&map, "AaBB"); // middle

    assert(map.size == 3);
    assert_absent(&map, "AaBB");
    assert_present(&map, "AaAa");
    assert_present(&map, "BBAa");
    assert_present(&map, "BBBB");

    hashmap_delete(&map, "AaAa"); // head

    assert(map.size == 2);
    assert_absent(&map, "AaAa");
    assert_present(&map, "BBAa");
    assert_present(&map, "BBBB");

    hashmap_delete(&map, "BBBB"); // tail

    assert(map.size == 1);
    assert_absent(&map, "BBBB");
    assert_present(&map, "BBAa");

    hashmap_delete(&map, "BBAa"); // the only one left

    assert(map.size == 0);
    assert(used_buckets(&map) == 0);

    hashmap_destroy(&map);

    TEST_PASSED();
}

// after every removal, everything that should be left is still reachable, including
// right after the table shrank and every entry was moved to a new bucket
void test_delete_shrinks_and_keeps_keys(void)
{
    hashmap_t map;
    hashmap_init(&map, free);

    const int count = 100;

    add_numbered(&map, count);

    int grown_capacity = map.capacity;
    assert(grown_capacity > INITIAL_CAPACITY);

    for (int i = 0; i < count; i++)
    {
        char key[32];
        snprintf(key, sizeof(key), "KEY_%d", i);

        int capacity_before = map.capacity;

        hashmap_delete(&map, key);

        assert(map.size == count - i - 1);
        assert(map.capacity >= INITIAL_CAPACITY);

        // the table stays as it is, or is halved: never smaller steps or bigger ones
        assert(map.capacity == capacity_before || map.capacity == capacity_before / 2);

        assert_absent(&map, key);
        assert_numbered_present(&map, i + 1, count);

        // it never holds more empty room than it needs to
        if (map.capacity > INITIAL_CAPACITY)
            assert((float)map.size / map.capacity > DOWNSIZE_THRESHOLD);
    }

    // everything is gone, and the table is back to its smallest size
    assert(map.size == 0);
    assert(map.capacity < grown_capacity);
    assert(map.capacity == INITIAL_CAPACITY);

    // and it is still a working map
    add_numbered(&map, 5);
    assert_numbered_present(&map, 0, 5);

    hashmap_destroy(&map);

    TEST_PASSED();
}

int main(void)
{
    test_initialization_and_destroy();
    test_add_and_get();
    test_get_absent();
    test_upsize();
    test_delete();
    test_downsize();
    test_delete_absent_key();
    test_delete_absent_key_in_grown_map();
    test_delete_from_chain();
    test_delete_shrinks_and_keeps_keys();
}