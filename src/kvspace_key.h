#ifndef KVSPACE_KEY_H
#define KVSPACE_KEY_H
#include "kvspace_internal.h"

#include <kvspace/const.h>
#include <stdlib.h>
#define SEPARATOR KVSPACE_DIR_INDEX_SUF[0]
typedef struct {
    const kvspace_segment_t *segments;
    uint64_t count;
    const kvspace_anchor_t *anchor;
} segment_path_t;
typedef struct {
    segment_path_t path;
    kvspace_segment_t local[8];
    uint8_t text[128];
    kvspace_segment_t *allocated_segments;
    uint8_t *allocated_text;
} path_input_t;
int open_path(path_input_t *input, const void *key, uint64_t length, const kvspace_anchor_t *anchor, kvspace_key_format_t format);
static inline void close_path(path_input_t *input) {
    if (input->allocated_segments)
        free(input->allocated_segments);
    if (input->allocated_text)
        free(input->allocated_text);
}

enum { KEY_BLOCK_SIZE = 32, ARRAY_HEADER_SIZE = 3 };
static inline void array_header(uint8_t *bytes, kvspace_key_type_t type) {
    bytes[0] = 0;
    bytes[1] = kvspaceArrayCount(type);
    bytes[2] = kvspaceElementType(type);
}
static inline void *key_block_at(kvspace_t *store, uint32_t number) {
    return store->keys + (uint64_t)number * KEY_BLOCK_SIZE;
}
uint32_t key_block_allocate(kvspace_t *store, uint32_t *head, uint64_t bytes);
void key_block_release(kvspace_t *store, uint32_t *head, uint32_t number);
int initialize_index(kvspace_t *store);

typedef struct {
    uint64_t length;
    uint32_t references;
    uint8_t bytes[];
} shared_name_t;
static inline const uint8_t *name_tree_bytes(kvspace_t *store, uint32_t number) {
    const shared_name_t *name = key_block_at(store, number);
    return name->bytes;
}
static inline uint32_t name_tree_retain(kvspace_t *store, uint32_t number) {
    shared_name_t *name = key_block_at(store, number);
    ++name->references;
    return number;
}
uint32_t name_tree_intern(kvspace_t *store, const kvspace_segment_t *segment);
void name_tree_release(kvspace_t *store, uint32_t number);
#endif
