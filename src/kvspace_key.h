#ifndef KVSPACE_KEY_H
#define KVSPACE_KEY_H
#include "kvspace_internal.h"

#include <kvspace/const.h>
#define SEPARATOR KVSPACE_DIR_INDEX_SUF[0]
static const uint8_t scalar_width[] = {0, 1, 1, 2, 4, 8, 1, 2, 4, 8, 1, 1, 2, 2, 4, 8, 16};
_Static_assert(sizeof(scalar_width) == KVSPACE_FLOAT128_E15M112 + 1, "key type widths");

static inline bool reserved_name(const kvspace_segment_t *part) {
    static const char reserved[] = ".kvspace-meta";
    return part->type == KVSPACE_STRING && part->length == sizeof reserved - 1 &&
           !memcmp(part->data, reserved, sizeof reserved - 1);
}
static inline int validate_segment(const kvspace_segment_t *part) {
    if (!part->data || !part->length || part->directory > 1 || (unsigned)part->type >= sizeof scalar_width)
        return KVSPACE_INVALID;
    if (part->type == KVSPACE_STRING) {
        if (part->length > KEY_REGION_RESERVE)
            return KVSPACE_BACKEND;
        if (memchr(part->data, 0, part->length) || memchr(part->data, SEPARATOR, part->length))
            return KVSPACE_INVALID;
    } else if (part->length != scalar_width[part->type] ||
               (part->type == KVSPACE_BOOL && *(const uint8_t *)part->data > 1))
        return KVSPACE_INVALID;
    return KVSPACE_OK;
}
int decode_segments(const kvspace_key_t *key, kvspace_segment_t *segments, uint64_t capacity, uint64_t *count);

enum { KEY_BLOCK_SIZE = 32 };
static inline void *key_block_at(kvspace_t *store, uint32_t number) {
    return store->keys + (uint64_t)number * KEY_BLOCK_SIZE;
}
uint32_t key_block_allocate(kvspace_t *store, uint32_t *head, uint64_t bytes);
void key_block_release(kvspace_t *store, uint32_t *head, uint32_t number);
void initialize_index(kvspace_t *store);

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
uint32_t name_tree_intern(kvspace_t *store, const uint8_t *bytes, uint64_t length);
void name_tree_release(kvspace_t *store, uint32_t number);
#endif
