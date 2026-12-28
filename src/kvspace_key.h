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

#define UNBOUND UINT64_MAX
enum { ROOT_NUMBER = 1, ROOT_OFFSET = ROOT_NUMBER * KEY_BLOCK_SIZE };
typedef struct {
    _Alignas(KEY_BLOCK_SIZE) uint32_t parent;
    uint32_t previous, next, first, collision, buckets, children, live_children;
    uint64_t hash, binding[2], depth;
    union {
        uint8_t scalar[16];
        uint32_t shared;
    } name;
    uint8_t type, power;
    uint64_t directory_epoch;
} key_node_t;
_Static_assert(sizeof(key_node_t) == 96, "key node size");
_Static_assert(KEY_REGION_RESERVE / KEY_BLOCK_SIZE <= UINT32_MAX, "key block numbers");

static inline key_node_t *node_at(kvspace_t *store, uint32_t number) {
    return key_block_at(store, number);
}
static inline uint32_t location(kvspace_t *store, const void *block) {
    return ((const uint8_t *)block - store->keys) / KEY_BLOCK_SIZE;
}
static inline bool directory_path(const segment_path_t *path) {
    return !path->count || path->segments[path->count - 1].directory;
}

#define RESOURCE_BINDING (UINT64_C(1) << 63)
static inline bool managed_binding(uint64_t binding) {
    return binding != UNBOUND && (binding & RESOURCE_BINDING);
}
static inline uint64_t binding_generation(kvspace_t *store, uint64_t previous, uint64_t replacement) {
    if ((previous == UNBOUND) == (replacement == UNBOUND))
        return 0;
    if (store->header->list_generation == UINT64_MAX)
        abort();
    return store->header->list_generation + 1;
}
int locate(kvspace_t *store, const segment_path_t *path, bool create, key_node_t **result);
void prune(kvspace_t *store, key_node_t *node);
uint64_t binding_offset(kvspace_t *store, uint64_t binding);
void apply_binding(kvspace_t *store, key_node_t *node, unsigned directory, uint64_t value,
                   uint64_t generation, uint64_t *parent_update);
void commit_resource_binding(kvspace_t *store, key_node_t *node, unsigned directory, uint64_t value,
                             uint32_t body_length, uint16_t attribute_length);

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
