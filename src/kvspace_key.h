#ifndef KVSPACE_KEY_H
#define KVSPACE_KEY_H
#include "kvspace_internal.h"
#include <stdint.h>
enum separator_kind { SEPARATOR_SLASH = 0, SEPARATOR_DOT = 1, SEPARATOR_COUNT = 2, SEPARATOR_NONE = -1 };
typedef struct { const char bytes[3]; uint8_t length; } separator_entry_t;
extern const separator_entry_t separator_table[SEPARATOR_COUNT];
enum { ADAPTIVE_RADIX_TREE_N4 = 0,
       ADAPTIVE_RADIX_TREE_N16 = 1,
       ADAPTIVE_RADIX_TREE_N48 = 2,
       ADAPTIVE_RADIX_TREE_N256 = 3,
       ADAPTIVE_RADIX_TREE_MOVED = 255 };
typedef struct {
    uint8_t type, prefix[ADAPTIVE_RADIX_TREE_PREFIX_MAX];
    uint16_t count;
    uint16_t path_depth;
    uint64_t value;
    uint64_t owners;
} adaptive_radix_tree_header_t;
#define ADAPTIVE_RADIX_TREE_VALUE_HAS(value) ((int)((value) & 1u))
#define ADAPTIVE_RADIX_TREE_VALUE_OFFSET(value) ((uint64_t)((value) >> 1))
#define ADAPTIVE_RADIX_TREE_VALUE_MAKE(has,offset) ((((uint64_t)(offset)) << 1) | ((has) ? 1ull : 0ull))
static inline uint64_t adaptive_radix_tree_value_load(const adaptive_radix_tree_header_t *node_header) {
    return __atomic_load_n(&node_header->value, __ATOMIC_ACQUIRE);
}
static inline void adaptive_radix_tree_value_store(adaptive_radix_tree_header_t *node_header, uint64_t value) {
    __atomic_store_n(&node_header->value, value, __ATOMIC_RELEASE);
}
typedef struct {
    adaptive_radix_tree_header_t header;
    uint8_t keys[4];
    int32_t children[4];
} adaptive_radix_tree_node4_t;
typedef struct {
    adaptive_radix_tree_header_t header;
    uint8_t keys[16];
    int32_t children[16];
} adaptive_radix_tree_node16_t;
typedef struct {
    adaptive_radix_tree_header_t header;
    uint8_t index[256];
    int32_t children[48];
} adaptive_radix_tree_node48_t;
typedef struct {
    adaptive_radix_tree_header_t header;
    int32_t children[256];
} adaptive_radix_tree_node256_t;
_Static_assert(sizeof(adaptive_radix_tree_node4_t) <= ADAPTIVE_RADIX_TREE_BLOCK_SIZE && sizeof(adaptive_radix_tree_node16_t) <= ADAPTIVE_RADIX_TREE_BLOCK_SIZE,
               "N4/N16 must fit one ART block");
typedef struct {
    kvspace_t *store;
    uint32_t claim;
    bool reading;
    uint64_t reader;
    uint64_t *blocked;
    size_t count, capacity, shared_count;
    adaptive_radix_tree_header_t **held;
    adaptive_radix_tree_header_t *local[4];
} index_locks_t;
typedef struct {
    char *name;
    uint64_t source_offset;
    adaptive_radix_tree_header_t *destination;
} copy_entry_t;
typedef struct {
    copy_entry_t *entries;
    int32_t count;
    int32_t capacity;
} keyscan_t;

#ifdef RECOVERY_TEST_HOOKS
extern void (*index_operation_probe)(const char *key);
#endif
void initialize_index(kvspace_t *store);
void begin_index_operation(index_locks_t *locks, kvspace_t *store);
void begin_index_read(index_locks_t *locks, kvspace_t *store);
bool end_index_operation(index_locks_t *locks);
enum separator_kind separator_at(const char *text, size_t index, size_t length);
enum separator_kind ending_separator(const char *text, size_t length);
int separator_length(enum separator_kind kind);
int reserved_meta_path(const char *key);
int key_text_valid(const char *key);
size_t subtree_base_length(const char *path, size_t length);
int subtree_key(const char *base, size_t base_length, const char *key);
void keyscan_free(keyscan_t *scan);
typedef struct {
    adaptive_radix_tree_header_t *node;
    adaptive_radix_tree_header_t *branch;
    int32_t parent;
    int depth;
    int shared;
} key_location_t;
int validated_key_length(const char *key, const kvspace_anchor_t *anchor);
int locate_key(index_locks_t *locks, const char *key, int length, const kvspace_anchor_t *anchor,
               key_location_t *location);
int bind_key(index_locks_t *locks, const key_location_t *location, const char *key, int length, uint64_t value);
adaptive_radix_tree_header_t *current_node(kvspace_t *store, adaptive_radix_tree_header_t *node);
int lock_descendants(index_locks_t *locks, adaptive_radix_tree_header_t *node);
int storage_has_children(kvspace_t *store, const adaptive_radix_tree_header_t *directory);
int storage_is_index_key(const char *key);
int32_t adaptive_radix_tree_id_of(kvspace_t *store, const void *pointer);
typedef struct {
    const char *base;
    size_t length;
    keyscan_t *names;
    bool changed;
} subtree_visit_t;
int visit_subtree_locked(index_locks_t *locks, subtree_visit_t *visit);
void unbind_node_locked(kvspace_t *store, adaptive_radix_tree_header_t *node);
int resolve_anchor(kvspace_t *store, const char *key, const kvspace_anchor_t *anchor, uint64_t *out_offset);
int anchor_of_key(kvspace_t *store, const char *directory_key, kvspace_anchor_t *out_anchor);
int listlen_key(kvspace_t *store, const char *key, int64_t *out_count, uint32_t *out_max_name_length);
int list_names_raw(kvspace_t *store, const char *key, char *out_names, uint32_t out_capacity, uint32_t *out_length, uint32_t *out_count, uint64_t *out_generation);
#endif
