#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kvspace_key.h"
#include "kvspace_recovery.h"
#include "kvspace_xvalue_internal.h"
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static adaptive_radix_tree_header_t *adaptive_radix_tree_header(kvspace_t *store, int32_t id);
static int shared_prefix_length(const uint8_t *left, int left_length, const uint8_t *right, int right_length);
static int32_t adaptive_radix_tree_follow(kvspace_t *store, int32_t id);
const separator_entry_t separator_table[SEPARATOR_COUNT] = {
    {"/", 1}, {"\xC2\xB7", 2}
};
#ifdef RECOVERY_TEST_HOOKS
void (*index_operation_probe)(const char *key);
void kvspaceTestIndexOperationProbe(void (*probe)(const char *key)) {
    index_operation_probe = probe;
}
#endif
void begin_index_operation(index_locks_t *locks, kvspace_t *store) {
    locks->store = store;
    locks->claim = connection_claim(store);
    locks->reading = false;
    locks->reader = 0;
    locks->count = locks->shared_count = 0;
    locks->capacity = sizeof locks->local / sizeof *locks->local;
    locks->held = locks->local;
    locks->blocked = NULL;
}
void begin_index_read(index_locks_t *locks, kvspace_t *store) {
    begin_index_operation(locks, store);
    locks->reading = true;
    if (locks->claim)
        locks->reader = reserve_reader(store, locks->claim);
}
bool end_index_operation(index_locks_t *locks) {
    for (size_t index = 0; index < locks->shared_count; index++) {
        uint64_t *owners = &locks->held[index]->owners;
        if (!(__atomic_load_n(owners, __ATOMIC_RELAXED) & INDEX_WRITER))
            __atomic_fetch_and(owners, ~locks->reader, __ATOMIC_RELEASE);
    }
    while (locks->count > locks->shared_count)
        __atomic_store_n(&locks->held[--locks->count]->owners, 0, __ATOMIC_RELEASE);
    if (locks->reader)
        release_reader(locks->store, locks->reader);
    if (locks->held != locks->local)
        free(locks->held);
    if (!locks->blocked)
        return false;
#ifdef RECOVERY_TEST_HOOKS
    if (index_operation_probe)
        index_operation_probe(NULL);
#endif
    wait_for_owner(locks->store, locks->blocked);
    return true;
}
static int restart_at(index_locks_t *locks, adaptive_radix_tree_header_t *node) {
    locks->blocked = &node->owners;
    return KVSPACE_BACKEND;
}
static bool already_locked(index_locks_t *locks, adaptive_radix_tree_header_t *node, uint64_t owners) {
    size_t position = (owners & ~INDEX_WRITER) >> 32;
    return (owners & INDEX_WRITER) && (uint32_t)owners == locks->claim &&
           position < locks->count && locks->held[position] == node;
}
static int lock_node(index_locks_t *locks, adaptive_radix_tree_header_t *node) {
    if (locks->count == locks->capacity) {
        size_t capacity = locks->capacity * 2;
        adaptive_radix_tree_header_t **expanded = malloc(capacity * sizeof *expanded);
        if (!expanded)
            return KVSPACE_BACKEND;
        memcpy(expanded, locks->held, locks->count * sizeof *expanded);
        if (locks->held != locks->local)
            free(locks->held);
        locks->held = expanded;
        locks->capacity = capacity;
    }
    uint64_t owners = 0;
    if (locks->reading) {
        owners = __atomic_load_n(&node->owners, __ATOMIC_RELAXED);
        do {
            if (owners & INDEX_WRITER)
                return restart_at(locks, node);
        } while (!__atomic_compare_exchange_n(&node->owners, &owners, owners | locks->reader, false,
                                               __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
        locks->shared_count++;
    } else {
        uint64_t writer = INDEX_WRITER | ((uint64_t)locks->count << 32) | locks->claim;
        while (!__atomic_compare_exchange_n(&node->owners, &owners, writer, false,
                                             __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            if (owners != locks->reader)
                return already_locked(locks, node, owners) ? KVSPACE_OK : restart_at(locks, node);
        }
    }
    locks->held[locks->count++] = node;
    return KVSPACE_OK;
}
int separator_length(enum separator_kind kind) {
    if (kind < SEPARATOR_SLASH || kind >= SEPARATOR_COUNT)
        return 0;
    return separator_table[kind].length;
}
enum separator_kind separator_at(const char *text, size_t index, size_t length) {
    for (int kind = SEPARATOR_SLASH; kind < SEPARATOR_COUNT; kind++) {
        int count = separator_length((enum separator_kind)kind);
        if (count > 0 && index + (size_t)count <= length &&
            memcmp(text + index, separator_table[kind].bytes, (size_t)count) == 0)
            return (enum separator_kind)kind;
    }
    return SEPARATOR_NONE;
}
enum separator_kind ending_separator(const char *text, size_t length) {
    for (int kind = SEPARATOR_SLASH; kind < SEPARATOR_COUNT; kind++) {
        int count = separator_length((enum separator_kind)kind);
        if (count > 0 && (size_t)count <= length &&
            separator_at(text, length - (size_t)count, length) == (enum separator_kind)kind)
            return (enum separator_kind)kind;
    }
    return SEPARATOR_NONE;
}
static inline enum separator_kind separator_at_string(const char *text) {
    for (int kind = SEPARATOR_SLASH; kind < SEPARATOR_COUNT; kind++) {
        const separator_entry_t *entry = &separator_table[kind];
        uint8_t matched = 0;
        while (matched < entry->length && text[matched] == entry->bytes[matched])
            matched++;
        if (entry->length > 0 && matched == entry->length)
            return (enum separator_kind)kind;
    }
    return SEPARATOR_NONE;
}
static int reserved_meta_path_sized(const char *key, size_t length) {
    static const char root[] = "/.kvspace-meta";
    size_t index = sizeof root - 1;
    if (length < index || memcmp(key, root, index) != 0)
        return 0;
    return index == length ||
           separator_at(key, index, length) == SEPARATOR_SLASH;
}
int reserved_meta_path(const char *key) {
    return reserved_meta_path_sized(key, strlen(key));
}
static int reserved_meta_relative(uint32_t anchor_depth, const char *suffix, size_t suffix_length) {
    static const char root[] = "/.kvspace-meta";
    int slash_length = separator_length(SEPARATOR_SLASH);
    if (anchor_depth != (uint32_t)slash_length)
        return 0;
    const char *meta_name = root + slash_length;
    size_t meta_length = sizeof root - 1 - (size_t)slash_length;
    if (strncmp(suffix, meta_name, meta_length) != 0)
        return 0;
    return suffix_length == meta_length ||
           separator_at(suffix, meta_length, suffix_length) == SEPARATOR_SLASH;
}
inline int validated_key_length(const char *key, const kvspace_anchor_t *anchor) {
    if (!key || (!anchor && separator_at_string(key) != SEPARATOR_SLASH))
        return KVSPACE_INVALID;
    size_t length = anchor ? 0 : separator_table[SEPARATOR_SLASH].length;
    size_t segment_start = length;
    while (key[length]) {
        enum separator_kind kind = separator_at_string(key + length);
        if (kind == SEPARATOR_NONE) {
            length++;
        } else {
            if (segment_start == length)
                return KVSPACE_INVALID;
            length += separator_table[kind].length;
            segment_start = length;
        }
        if (length >= 1024)
            return KVSPACE_INVALID;
    }
    if (!anchor)
        return reserved_meta_path_sized(key, length) ? KVSPACE_INVALID : (int)length;
    if (!(anchor->flags & KVSPACE_ANCHOR_FLAG_INDEX) || !anchor->depth || !anchor->node_offset)
        return KVSPACE_ANCHOR_INVALID;
    if ((uint64_t)anchor->depth + length >= 1024 || reserved_meta_relative(anchor->depth, key, length))
        return KVSPACE_INVALID;
    return (int)length;
}
int key_text_valid(const char *key) {
    return validated_key_length(key, NULL) >= 0;
}
size_t subtree_base_length(const char *path, size_t length) {
    if (length == (size_t)separator_length(SEPARATOR_SLASH) &&
        separator_at(path, 0, length) == SEPARATOR_SLASH)
        return 0;
    enum separator_kind kind = ending_separator(path, length);
    if (kind != SEPARATOR_NONE)
        return length - (size_t)separator_length(kind);
    return length;
}
static int adaptive_radix_tree_node_size(int node_type) {
    return node_type == ADAPTIVE_RADIX_TREE_N4 ? (int)sizeof(adaptive_radix_tree_node4_t)
           : node_type == ADAPTIVE_RADIX_TREE_N16 ? (int)sizeof(adaptive_radix_tree_node16_t)
           : node_type == ADAPTIVE_RADIX_TREE_N48 ? (int)sizeof(adaptive_radix_tree_node48_t)
                          : (int)sizeof(adaptive_radix_tree_node256_t);
}
static uint64_t index_node_offset(uint64_t number) {
    return INDEX_FIRST_OFFSET + number * INDEX_UNIT_BYTES;
}
int32_t adaptive_radix_tree_id_of(kvspace_t *store, const void *pointer) {
    uint64_t offset = (const uint8_t *)pointer - store->adaptive_radix_tree_data;
    return (int32_t)((offset - INDEX_FIRST_OFFSET) / INDEX_UNIT_BYTES);
}
#ifdef RECOVERY_TEST_HOOKS
int64_t kvspaceTestArtAlignCheck(kvspace_t *store) {
    uint64_t block_count = (store->header->adaptive_radix_tree_slab_size - INDEX_FIRST_OFFSET) / INDEX_UNIT_BYTES;
    for (uint64_t id = 0; id < block_count; id++) {
        uint64_t offset = index_node_offset(id);
        uint64_t value = offset + offsetof(adaptive_radix_tree_header_t, value);
        if (offset % 8 || value % 8 || (value & 63) > 56)
            return (int64_t)id;
    }
    return -1;
}
#endif
static int extend_index(kvspace_t *store, uint64_t required) {
    kvspace_header_t *header = store->header;
    uint64_t owner = 0;
    while (!__atomic_compare_exchange_n(&header->growth_owner, &owner, INDEX_WRITER | connection_claim(store), false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        wait_for_owner(store, &header->growth_owner);
        owner = 0;
    }
    size_t size = __atomic_load_n(&header->adaptive_radix_tree_slab_size, __ATOMIC_ACQUIRE);
    int status = 0;
    if (required > size) {
        size *= 2;
        if (ADAPTIVE_RADIX_TREE_OFFSET + size > store->region_adaptive_radix_tree.reserve ||
            ftruncate(store->region_adaptive_radix_tree.file_descriptor, (off_t)(ADAPTIVE_RADIX_TREE_OFFSET + size)))
            status = -1;
        else
            __atomic_store_n(&header->adaptive_radix_tree_slab_size, size, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&header->growth_owner, 0, __ATOMIC_RELEASE);
    return status;
}
static void *adaptive_radix_tree_block_sized(kvspace_t *store, int32_t id, size_t needed_bytes) {
    if (id < 0)
        return NULL;
    uint64_t offset = index_node_offset((uint64_t)id);
    size_t mapped = __atomic_load_n(&store->region_adaptive_radix_tree.mapped, __ATOMIC_ACQUIRE);
    if (ADAPTIVE_RADIX_TREE_OFFSET + offset + needed_bytes > mapped &&
        (store_sync(store) || ADAPTIVE_RADIX_TREE_OFFSET + offset + needed_bytes >
             __atomic_load_n(&store->region_adaptive_radix_tree.mapped, __ATOMIC_ACQUIRE)))
        return NULL;
    return store->adaptive_radix_tree_data + offset;
}
static void *adaptive_radix_tree_block(kvspace_t *store, int32_t id) {
    return adaptive_radix_tree_block_sized(store, id, INDEX_UNIT_BYTES);
}
static bool adaptive_radix_tree_node_mapped(kvspace_t *store, const adaptive_radix_tree_header_t *node_header, uint8_t node_type) {
    if (node_type <= ADAPTIVE_RADIX_TREE_N16)
        return true;
    if (node_type > ADAPTIVE_RADIX_TREE_N256)
        return false;
    size_t offset = (size_t)((const uint8_t *)node_header - store->region_adaptive_radix_tree.base);
    size_t end = offset + (size_t)adaptive_radix_tree_node_size(node_type);
    return end <= __atomic_load_n(&store->region_adaptive_radix_tree.mapped, __ATOMIC_ACQUIRE) ||
           (!store_sync(store) && end <= __atomic_load_n(&store->region_adaptive_radix_tree.mapped, __ATOMIC_ACQUIRE));
}
static int32_t adaptive_radix_tree_block_alloc(kvspace_t *store, int node_type) {
    uint64_t first = __atomic_load_n(&store->header->index_units_used, __ATOMIC_RELAXED);
    uint64_t size = (uint64_t)adaptive_radix_tree_node_size(node_type);
    uint64_t units = (size + INDEX_UNIT_BYTES - 1) / INDEX_UNIT_BYTES;
    for (;;) {
        uint64_t next = first + units;
        uint64_t required = index_node_offset(next);
        if (required > __atomic_load_n(&store->header->adaptive_radix_tree_slab_size, __ATOMIC_ACQUIRE) &&
            extend_index(store, required))
            return -1;
        if (__atomic_compare_exchange_n(&store->header->index_units_used, &first, next, false,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return (int32_t)first;
    }
}
static adaptive_radix_tree_header_t *adaptive_radix_tree_header(kvspace_t *store, int32_t id) {
    return (adaptive_radix_tree_header_t *)adaptive_radix_tree_block(store, id);
}
static int shared_prefix_length(const uint8_t *left, int left_length, const uint8_t *right, int right_length) {
    int common_length = left_length < right_length ? left_length : right_length;
    int matched = 0;
    if (common_length >= 8 && !memcmp(left, right, 8))
        matched = 8;
    else if (common_length >= 4 && !memcmp(left, right, 4))
        matched = 4;
    while (matched < common_length && left[matched] == right[matched])
        matched++;
    return matched;
}
static inline int32_t *child_link(kvspace_t *store, adaptive_radix_tree_header_t *node_header, uint8_t byte) {
    uint8_t node_type = __atomic_load_n(&node_header->type, __ATOMIC_ACQUIRE);
    if (!adaptive_radix_tree_node_mapped(store, node_header, node_type))
        return NULL;
    uint16_t count = __atomic_load_n(&node_header->count, __ATOMIC_ACQUIRE);
    switch (node_type) {
    case ADAPTIVE_RADIX_TREE_N4: {
        if (count > 4)
            return NULL;
        adaptive_radix_tree_node4_t *node_data = (adaptive_radix_tree_node4_t *)node_header;
        for (int i = 0; i < (int)count; i++)
            if (node_data->keys[i] == byte)
                return &node_data->children[i];
        return NULL;
    }
    case ADAPTIVE_RADIX_TREE_N16: {
        if (count > 16)
            return NULL;
        adaptive_radix_tree_node16_t *node_data = (adaptive_radix_tree_node16_t *)node_header;
        for (int index = 0; index < count; index++)
            if (node_data->keys[index] == byte)
                return &node_data->children[index];
        return NULL;
    }
    case ADAPTIVE_RADIX_TREE_N48: {
        adaptive_radix_tree_node48_t *node_data = (adaptive_radix_tree_node48_t *)node_header;
        uint8_t index = __atomic_load_n(&node_data->index[byte], __ATOMIC_ACQUIRE);
        return index >= 48 ? NULL : &node_data->children[index];
    }
    case ADAPTIVE_RADIX_TREE_N256: {
        int32_t *link = &((adaptive_radix_tree_node256_t *)node_header)->children[byte];
        return __atomic_load_n(link, __ATOMIC_ACQUIRE) < 0 ? NULL : link;
    }
    }
    return NULL;
}
static int32_t adaptive_radix_tree_follow(kvspace_t *store, int32_t id) {
    for (int i = 0; i < 8 && id >= 0; i++) {
        adaptive_radix_tree_header_t *node_header = adaptive_radix_tree_header(store, id);
        if (!node_header)
            return -1;
        if (__atomic_load_n(&node_header->type, __ATOMIC_ACQUIRE) != ADAPTIVE_RADIX_TREE_MOVED)
            return id;
        uint64_t moved_value = adaptive_radix_tree_value_load(node_header);
        if (ADAPTIVE_RADIX_TREE_VALUE_HAS(moved_value))
            return -1;
        uint64_t next_id = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(moved_value);
        if (next_id > INT32_MAX)
            return -1;
        id = (int32_t)next_id;
    }
    return -1;
}
static uint8_t *prefix_bytes(adaptive_radix_tree_header_t *node, int length) {
    return node->prefix + (ADAPTIVE_RADIX_TREE_PREFIX_MAX - length);
}
void initialize_index(kvspace_t *store) {
    store->header->index_units_used = 1;
    store->header->adaptive_radix_tree_root = 0;
    adaptive_radix_tree_header_t *root = adaptive_radix_tree_header(store, 0);
    root->path_depth = separator_table[SEPARATOR_SLASH].length;
    memcpy(prefix_bytes(root, root->path_depth), separator_table[SEPARATOR_SLASH].bytes, root->path_depth);
}
static int lock_current(index_locks_t *locks, int32_t id, adaptive_radix_tree_header_t **result) {
    kvspace_t *store = locks->store;
    adaptive_radix_tree_header_t *node = adaptive_radix_tree_header(store, adaptive_radix_tree_follow(store, id));
    if (!node || lock_node(locks, node))
        return KVSPACE_BACKEND;
    if (node->type == ADAPTIVE_RADIX_TREE_MOVED)
        return restart_at(locks, node);
    if (!adaptive_radix_tree_node_mapped(store, node, node->type))
        return KVSPACE_ANCHOR_INVALID;
    *result = node;
    return KVSPACE_OK;
}
adaptive_radix_tree_header_t *current_node(kvspace_t *store, adaptive_radix_tree_header_t *node) {
    return adaptive_radix_tree_header(store, adaptive_radix_tree_follow(store, adaptive_radix_tree_id_of(store, node)));
}
static int anchor_offset_valid(kvspace_t *store, uint64_t offset,
                               int32_t *out_id) {
    if (offset < INDEX_FIRST_OFFSET || (offset - INDEX_FIRST_OFFSET) % INDEX_UNIT_BYTES)
        return 0;
    uint64_t id = (offset - INDEX_FIRST_OFFSET) / INDEX_UNIT_BYTES;
    if (id >= __atomic_load_n(&store->header->index_units_used, __ATOMIC_ACQUIRE))
        return 0;
    *out_id = (int32_t)id;
    return 1;
}
static inline __attribute__((always_inline)) int walk_key(
    index_locks_t *locks, const char *text, int length, const kvspace_anchor_t *anchor,
    key_location_t *location, uint64_t *binding) {
    if (!binding && !locks->claim)
        return KVSPACE_BACKEND;
    kvspace_t *store = locks->store;
    int32_t node_id = store->header->adaptive_radix_tree_root;
    if (anchor && !anchor_offset_valid(store, anchor->node_offset, &node_id))
        return KVSPACE_ANCHOR_INVALID;
    int origin = anchor ? (int)anchor->depth : 0;
    const uint8_t *key = (const uint8_t *)text;
    int32_t parent = -1;
    int depth = 0;
    for (;;) {
        adaptive_radix_tree_header_t *node = adaptive_radix_tree_header(store, node_id);
        if (node && __atomic_load_n(&node->type, __ATOMIC_ACQUIRE) == ADAPTIVE_RADIX_TREE_MOVED) {
            node_id = adaptive_radix_tree_follow(store, node_id);
            node = adaptive_radix_tree_header(store, node_id);
        }
        if (!node)
            return KVSPACE_BACKEND;
        int prefix = node->path_depth - origin - depth;
        if ((unsigned)prefix > ADAPTIVE_RADIX_TREE_PREFIX_MAX || (origin && parent < 0 && prefix))
            return KVSPACE_ANCHOR_INVALID;
        int shared = 0;
        if (prefix) {
            shared = shared_prefix_length(prefix_bytes(node, prefix), prefix, key + depth, length - depth);
            depth += shared;
        }
        if (shared == prefix && depth < length) {
            int32_t *child = child_link(store, node, key[depth]);
            if (child) {
                int32_t next = __atomic_load_n(child, __ATOMIC_ACQUIRE);
                uint64_t owners = __atomic_load_n(&node->owners, __ATOMIC_ACQUIRE);
                if ((owners & INDEX_WRITER) && (binding || !already_locked(locks, node, owners)))
                    return restart_at(locks, node);
                parent = node_id;
                node_id = next;
                depth++;
                continue;
            }
        }
        if (binding && shared == prefix && depth == length) {
            uint64_t value = adaptive_radix_tree_value_load(node);
            if (ADAPTIVE_RADIX_TREE_VALUE_HAS(value)) {
                if (__atomic_load_n(&node->owners, __ATOMIC_ACQUIRE) & INDEX_WRITER)
                    return restart_at(locks, node);
                *binding = value;
                location->node = node;
                return KVSPACE_OK;
            }
        }
        if (binding) {
            begin_index_read(locks, store);
            if (!locks->claim)
                return KVSPACE_BACKEND;
        }
        int status = lock_node(locks, node);
        if (status)
            return status;
        if (node->type == ADAPTIVE_RADIX_TREE_MOVED ||
            (shared == prefix && depth < length && child_link(store, node, key[depth])))
            return restart_at(locks, node);
        if (!adaptive_radix_tree_node_mapped(store, node, node->type))
            return KVSPACE_ANCHOR_INVALID;
        if (shared < prefix) {
            adaptive_radix_tree_header_t *previous = adaptive_radix_tree_header(store, parent);
            int32_t *incoming = child_link(store, previous, key[depth - shared - 1]);
            if (!incoming || adaptive_radix_tree_follow(store, __atomic_load_n(incoming, __ATOMIC_ACQUIRE)) != node_id ||
                __atomic_load_n(&previous->type, __ATOMIC_ACQUIRE) == ADAPTIVE_RADIX_TREE_MOVED)
                return restart_at(locks, node);
        }
        if (binding) {
            if (shared != prefix || depth != length)
                return KVSPACE_MISSING;
            *binding = adaptive_radix_tree_value_load(node);
            if (!ADAPTIVE_RADIX_TREE_VALUE_HAS(*binding))
                return KVSPACE_MISSING;
        }
        if (shared == prefix && depth == length)
            *location = (key_location_t){.node = node, .depth = depth, .shared = shared};
        else
            *location = (key_location_t){NULL, node, shared < prefix ? parent : -1, depth, shared};
        return KVSPACE_OK;
    }
}
static int32_t adaptive_radix_tree_new_node(kvspace_t *store, int node_type) {
    int32_t id = adaptive_radix_tree_block_alloc(store, node_type);
    if (id < 0)
        return -1;
    int size = adaptive_radix_tree_node_size(node_type);
    void *node_data = adaptive_radix_tree_block_sized(store, id, (size_t)size);
    if (!node_data)
        return -1;
    memset(node_data, 0, (size_t)size);
    ((adaptive_radix_tree_header_t *)node_data)->type = (uint8_t)node_type;
    if (node_type == ADAPTIVE_RADIX_TREE_N48)
        memset(((adaptive_radix_tree_node48_t *)node_data)->index, 255, 256);
    if (node_type == ADAPTIVE_RADIX_TREE_N256) {
        adaptive_radix_tree_node256_t *node256 = node_data;
        for (int i = 0; i < 256; i++)
            node256->children[i] = -1;
    }
    return id;
}
static int32_t adaptive_radix_tree_grow(index_locks_t *locks, void *old_node) {
    kvspace_t *store = locks->store;
    adaptive_radix_tree_header_t *old_header = old_node;
    int new_type;
    if (old_header->type == ADAPTIVE_RADIX_TREE_N4)
        new_type = ADAPTIVE_RADIX_TREE_N16;
    else if (old_header->type == ADAPTIVE_RADIX_TREE_N16)
        new_type = ADAPTIVE_RADIX_TREE_N48;
    else if (old_header->type == ADAPTIVE_RADIX_TREE_N48)
        new_type = ADAPTIVE_RADIX_TREE_N256;
    else
        return -1;
    int32_t node_id = adaptive_radix_tree_new_node(store, new_type);
    if (node_id < 0)
        return -1;
    adaptive_radix_tree_header_t *new_header = adaptive_radix_tree_block_sized(store, node_id, (size_t)adaptive_radix_tree_node_size(new_type));
    if (!new_header)
        return -1;
    new_header->path_depth = old_header->path_depth;
    memcpy(new_header->prefix, old_header->prefix, sizeof new_header->prefix);
    adaptive_radix_tree_value_store(new_header, adaptive_radix_tree_value_load(old_header));
    for (int i = 0; i < (int)old_header->count; i++) {
        uint8_t byte = 0;
        int32_t child_id = -1;
        switch (old_header->type) {
        case ADAPTIVE_RADIX_TREE_N4: {
            adaptive_radix_tree_node4_t *node_data = old_node;
            byte = node_data->keys[i];
            child_id = node_data->children[i];
            break;
        }
        case ADAPTIVE_RADIX_TREE_N16: {
            adaptive_radix_tree_node16_t *node_data = old_node;
            byte = node_data->keys[i];
            child_id = node_data->children[i];
            break;
        }
        case ADAPTIVE_RADIX_TREE_N48: {
            adaptive_radix_tree_node48_t *node_data = old_node;
            child_id = node_data->children[i];
            for (int j = 0; j < 256; j++)
                if (node_data->index[j] == i) {
                    byte = (uint8_t)j;
                    break;
                }
            break;
        }
        }
        switch (new_type) {
        case ADAPTIVE_RADIX_TREE_N16: {
            adaptive_radix_tree_node16_t *node_data = (adaptive_radix_tree_node16_t *)new_header;
            node_data->keys[i] = byte;
            node_data->children[i] = child_id;
            break;
        }
        case ADAPTIVE_RADIX_TREE_N48: {
            adaptive_radix_tree_node48_t *node_data = (adaptive_radix_tree_node48_t *)new_header;
            node_data->index[byte] = (uint8_t)i;
            node_data->children[i] = child_id;
            break;
        }
        case ADAPTIVE_RADIX_TREE_N256: {
            ((adaptive_radix_tree_node256_t *)new_header)->children[byte] = child_id;
            break;
        }
        }
    }
    new_header->count = old_header->count;
    if (lock_node(locks, new_header))
        return -1;
    adaptive_radix_tree_value_store(old_header, ADAPTIVE_RADIX_TREE_VALUE_MAKE(0, (uint32_t)node_id));
    __atomic_store_n(&old_header->type, ADAPTIVE_RADIX_TREE_MOVED, __ATOMIC_RELEASE);
    return node_id;
}
static int adaptive_radix_tree_add(void *node, uint8_t byte, int32_t child_id) {
    adaptive_radix_tree_header_t *node_header = node;
    switch (node_header->type) {
    case ADAPTIVE_RADIX_TREE_N4: {
        if (node_header->count >= 4)
            return -1;
        adaptive_radix_tree_node4_t *node_data = node;
        node_data->keys[node_header->count] = byte;
        node_data->children[node_header->count] = child_id;
        __atomic_store_n(&node_header->count, (uint16_t)(node_header->count + 1), __ATOMIC_RELEASE);
        return 0;
    }
    case ADAPTIVE_RADIX_TREE_N16: {
        if (node_header->count >= 16)
            return -1;
        adaptive_radix_tree_node16_t *node_data = node;
        int position = node_header->count;
        node_data->keys[position] = byte;
        node_data->children[position] = child_id;
        __atomic_store_n(&node_header->count, (uint16_t)(node_header->count + 1), __ATOMIC_RELEASE);
        return 0;
    }
    case ADAPTIVE_RADIX_TREE_N48: {
        if (node_header->count >= 48)
            return -1;
        adaptive_radix_tree_node48_t *node_data = node;
        int slot = (int)node_header->count;
        node_data->children[slot] = child_id;
        __atomic_store_n(&node_data->index[byte], (uint8_t)slot, __ATOMIC_RELEASE);
        __atomic_store_n(&node_header->count, (uint16_t)(node_header->count + 1), __ATOMIC_RELEASE);
        return 0;
    }
    case ADAPTIVE_RADIX_TREE_N256: {
        adaptive_radix_tree_node256_t *node_data = node;
        if (node_data->children[byte] >= 0)
            return -1;
        __atomic_store_n(&node_data->children[byte], child_id, __ATOMIC_RELEASE);
        __atomic_store_n(&node_header->count, (uint16_t)(node_header->count + 1), __ATOMIC_RELEASE);
        return 0;
    }
    }
    return -1;
}
static int32_t adaptive_radix_tree_leaf_chain(kvspace_t *store, const uint8_t *key, int key_length,
                                             int depth, int path_depth, uint64_t value) {
    int32_t id = adaptive_radix_tree_new_node(store, ADAPTIVE_RADIX_TREE_N4);
    if (id < 0)
        return -1;
    adaptive_radix_tree_header_t *node = adaptive_radix_tree_header(store, id);
    int remaining = key_length - depth;
    int prefix = remaining < ADAPTIVE_RADIX_TREE_PREFIX_MAX ? remaining : ADAPTIVE_RADIX_TREE_PREFIX_MAX;
    node->path_depth = (uint16_t)(path_depth + prefix);
    memcpy(prefix_bytes(node, prefix), key + depth, (size_t)prefix);
    if (prefix == remaining) {
        adaptive_radix_tree_value_store(node, value);
    } else {
        int32_t child = adaptive_radix_tree_leaf_chain(store, key, key_length, depth + prefix + 1,
                                                       node->path_depth + 1, value);
        if (child < 0)
            return -1;
        adaptive_radix_tree_add(node, key[depth + prefix], child);
    }
    return id;
}
static int32_t split_prefix(kvspace_t *store, const key_location_t *location, int path_depth,
                            const uint8_t *key, int length, uint64_t value) {
    int32_t branch_id = adaptive_radix_tree_new_node(store, ADAPTIVE_RADIX_TREE_N4);
    if (branch_id < 0)
        return -1;
    adaptive_radix_tree_header_t *branch = adaptive_radix_tree_header(store, branch_id);
    adaptive_radix_tree_header_t *existing = location->branch;
    int shared = location->shared;
    branch->path_depth = (uint16_t)(path_depth + shared);
    uint8_t *original = prefix_bytes(existing, existing->path_depth - path_depth);
    memcpy(prefix_bytes(branch, shared), original, (size_t)shared);
    adaptive_radix_tree_add(branch, original[shared], adaptive_radix_tree_id_of(store, existing));
    int depth = location->depth;
    if (depth == length) {
        adaptive_radix_tree_value_store(branch, value);
    } else {
        int32_t leaf = adaptive_radix_tree_leaf_chain(store, key, length, depth + 1, branch->path_depth + 1, value);
        if (leaf < 0)
            return -1;
        adaptive_radix_tree_add(branch, key[depth], leaf);
    }
    return branch_id;
}
int bind_key(index_locks_t *locks, const key_location_t *location, const char *key, int length, uint64_t value) {
    kvspace_t *store = locks->store;
    if (location->node) {
        adaptive_radix_tree_value_store(location->node, value);
        return KVSPACE_OK;
    }
    const uint8_t *bytes = (const uint8_t *)key;
    adaptive_radix_tree_header_t *branch = location->branch;
    if (location->parent >= 0) {
        adaptive_radix_tree_header_t *parent;
        int status = lock_current(locks, location->parent, &parent);
        if (status)
            return status;
        int32_t *incoming = child_link(store, parent, bytes[location->depth - location->shared - 1]);
        int32_t replacement = split_prefix(store, location, parent->path_depth + 1, bytes, length, value);
        if (replacement < 0)
            return KVSPACE_BACKEND;
        __atomic_store_n(incoming, replacement, __ATOMIC_RELEASE);
        return KVSPACE_OK;
    }
    int depth = location->depth;
    int32_t leaf = adaptive_radix_tree_leaf_chain(store, bytes, length, depth + 1, branch->path_depth + 1, value);
    if (leaf < 0)
        return KVSPACE_BACKEND;
    if ((branch->type == ADAPTIVE_RADIX_TREE_N4 && branch->count == 4) ||
        (branch->type == ADAPTIVE_RADIX_TREE_N16 && branch->count == 16) ||
        (branch->type == ADAPTIVE_RADIX_TREE_N48 && branch->count == 48)) {
        int32_t grown = adaptive_radix_tree_grow(locks, branch);
        if (grown < 0)
            return KVSPACE_BACKEND;
        branch = adaptive_radix_tree_header(store, grown);
    }
    return adaptive_radix_tree_add(branch, bytes[depth], leaf) == 0 ? KVSPACE_OK : KVSPACE_BACKEND;
}
void keyscan_free(keyscan_t *scan) {
    for (int32_t i = 0; i < scan->count; i++)
        free(scan->entries[i].name);
    free(scan->entries);
    scan->entries = NULL;
    scan->count = scan->capacity = 0;
}
static int keyscan_add_name(keyscan_t *scan, const char *key, size_t length, uint64_t offset) {
    if (scan->count == INT32_MAX)
        return -1;
    if (scan->count == scan->capacity) {
        int32_t capacity = scan->capacity > INT32_MAX / 2 ? INT32_MAX :
                      scan->capacity ? scan->capacity * 2 : 64;
        copy_entry_t *keys = realloc(scan->entries, (size_t)capacity * sizeof *keys);
        if (!keys)
            return -1;
        scan->entries = keys;
        scan->capacity = capacity;
    }
    char *copy = strndup(key, length);
    if (!copy)
        return -1;
    scan->entries[scan->count++] = (copy_entry_t){.name = copy, .source_offset = offset};
    return 0;
}
typedef struct {
    char *names;
    size_t bytes, capacity, limit;
    uint32_t count, maximum;
} directory_listing_t;
static int append_child_name(directory_listing_t *listing, const char *name, uint32_t length) {
    size_t next = listing->bytes + length + 1;
    if (next <= listing->limit) {
        if (next > listing->capacity) {
            size_t capacity = next * 2;
            char *names = realloc(listing->names, capacity);
            if (!names)
                return -1;
            listing->names = names;
            listing->capacity = capacity;
        }
        memcpy(listing->names + listing->bytes, name, length);
        listing->names[next - 1] = 0;
    }
    listing->bytes = next;
    listing->count++;
    if (length > listing->maximum)
        listing->maximum = length;
    return 0;
}
static const int32_t *child_array(const adaptive_radix_tree_header_t *node, int *count) {
    *count = node->count;
    switch (node->type) {
    case ADAPTIVE_RADIX_TREE_N4:
        return ((const adaptive_radix_tree_node4_t *)node)->children;
    case ADAPTIVE_RADIX_TREE_N16:
        return ((const adaptive_radix_tree_node16_t *)node)->children;
    case ADAPTIVE_RADIX_TREE_N48:
        return ((const adaptive_radix_tree_node48_t *)node)->children;
    case ADAPTIVE_RADIX_TREE_N256:
        *count = 256;
        return ((const adaptive_radix_tree_node256_t *)node)->children;
    default:
        abort();
    }
}
int lock_descendants(index_locks_t *locks, adaptive_radix_tree_header_t *node) {
    int count;
    const int32_t *children = child_array(node, &count);
    for (int index = 0; index < count; index++) {
        if (children[index] < 0)
            continue;
        adaptive_radix_tree_header_t *child;
        int status = lock_current(locks, children[index], &child);
        if (status)
            return status;
        status = lock_descendants(locks, child);
        if (status)
            return status;
    }
    return KVSPACE_OK;
}
static int has_live_descendant(kvspace_t *store, const adaptive_radix_tree_header_t *node, int depth) {
    if (depth > 1024)
        return -1;
    int count;
    const int32_t *children = child_array(node, &count);
    for (int index = 0; index < count; index++) {
        if (children[index] < 0)
            continue;
        int32_t id = adaptive_radix_tree_follow(store, children[index]);
        const adaptive_radix_tree_header_t *child = adaptive_radix_tree_header(store, id);
        if (!child)
            return -1;
        if (ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(child)))
            return 1;
        int live = has_live_descendant(store, child, depth + 1);
        if (live)
            return live;
    }
    return 0;
}
static int adaptive_radix_tree_scan_children(kvspace_t *store, int32_t node_id, char *buffer, int buffer_position, int buffer_capacity,
                             int prefix_length, directory_listing_t *listing) {
    if (node_id < 0)
        return 0;
    node_id = adaptive_radix_tree_follow(store, node_id);
    if (node_id < 0)
        return -1;
    adaptive_radix_tree_header_t *node_header = adaptive_radix_tree_header(store, node_id);
    if (!node_header)
        return -1;
    int prefix = node_header->path_depth - buffer_position;
    if ((unsigned)prefix > ADAPTIVE_RADIX_TREE_PREFIX_MAX || node_header->path_depth >= buffer_capacity)
        return -1;
    uint16_t count = __atomic_load_n(&node_header->count, __ATOMIC_ACQUIRE);
    int bound = ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(node_header));
    if (!count && !bound)
        return 0;
    memcpy(buffer + buffer_position, prefix_bytes(node_header, prefix), (size_t)prefix);
    buffer_position = node_header->path_depth;
    buffer[buffer_position] = 0;
    if (buffer_position > prefix_length) {
        const char *rest = buffer + prefix_length;
        int rest_length = buffer_position - prefix_length;
        for (int position = 0; position < rest_length; position++) {
            enum separator_kind kind = separator_at(rest, (size_t)position, (size_t)rest_length);
            if (kind != SEPARATOR_NONE) {
                int live = bound ? 1 : has_live_descendant(store, node_header, buffer_position);
                if (live <= 0)
                    return live;
                return append_child_name(listing, rest, (uint32_t)(position + separator_length(kind)));
            }
        }
        if (bound && append_child_name(listing, rest, (uint32_t)rest_length) != 0)
            return -1;
    }
    uint8_t node_type = __atomic_load_n(&node_header->type, __ATOMIC_ACQUIRE);
    if (!adaptive_radix_tree_node_mapped(store, node_header, node_type))
        return -1;
    switch (node_type) {
    case ADAPTIVE_RADIX_TREE_N4: {
        if (count > 4)
            return -1;
        adaptive_radix_tree_node4_t *node_data = (adaptive_radix_tree_node4_t *)node_header;
        for (int i = 0; i < (int)count; i++) {
            if (buffer_position + 1 >= buffer_capacity)
                return -1;
            buffer[buffer_position] = node_data->keys[i];
            if (adaptive_radix_tree_scan_children(store, node_data->children[i], buffer, buffer_position + 1, buffer_capacity,
                                  prefix_length, listing) != 0)
                return -1;
        }
        break;
    }
    case ADAPTIVE_RADIX_TREE_N16: {
        if (count > 16)
            return -1;
        adaptive_radix_tree_node16_t *node_data = (adaptive_radix_tree_node16_t *)node_header;
        for (int i = 0; i < (int)count; i++) {
            if (buffer_position + 1 >= buffer_capacity)
                return -1;
            buffer[buffer_position] = node_data->keys[i];
            if (adaptive_radix_tree_scan_children(store, node_data->children[i], buffer, buffer_position + 1, buffer_capacity,
                                  prefix_length, listing) != 0)
                return -1;
        }
        break;
    }
    case ADAPTIVE_RADIX_TREE_N48: {
        adaptive_radix_tree_node48_t *node_data = (adaptive_radix_tree_node48_t *)node_header;
        for (int i = 0; i < 256; i++) {
            uint8_t idx = node_data->index[i];
            if (idx == 255)
                continue;
            if (idx >= 48 || buffer_position + 1 >= buffer_capacity)
                return -1;
            buffer[buffer_position] = (uint8_t)i;
            if (adaptive_radix_tree_scan_children(store, node_data->children[idx], buffer, buffer_position + 1,
                                  buffer_capacity, prefix_length, listing) != 0)
                return -1;
        }
        break;
    }
    case ADAPTIVE_RADIX_TREE_N256: {
        adaptive_radix_tree_node256_t *node_data = (adaptive_radix_tree_node256_t *)node_header;
        for (int i = 0; i < 256; i++) {
            if (node_data->children[i] < 0)
                continue;
            if (buffer_position + 1 >= buffer_capacity)
                return -1;
            buffer[buffer_position] = (uint8_t)i;
            if (adaptive_radix_tree_scan_children(store, node_data->children[i], buffer, buffer_position + 1, buffer_capacity,
                                  prefix_length, listing) != 0)
                return -1;
        }
        break;
    }
    }
    return 0;
}
static int lock_prefix(index_locks_t *locks, const char *key, int length, char *buffer,
                       int *position, key_location_t *location) {
    int status = locate_key(locks, key, length, NULL, location);
    if (status || location->depth != length)
        return status ? status : KVSPACE_MISSING;
    adaptive_radix_tree_header_t *node = location->node ? location->node : location->branch;
    *position = length - location->shared;
    memcpy(buffer, key, (size_t)*position);
    return lock_descendants(locks, node);
}
static int visit_subtree_node(kvspace_t *store, int32_t node_id, char *buffer, int buffer_position,
                            int buffer_capacity, subtree_visit_t *visit) {
    if (node_id < 0)
        return 0;
    node_id = adaptive_radix_tree_follow(store, node_id);
    if (node_id < 0)
        return -1;
    adaptive_radix_tree_header_t *node_header = adaptive_radix_tree_header(store, node_id);
    if (!node_header)
        return -1;
    int prefix = node_header->path_depth - buffer_position;
    if ((unsigned)prefix > ADAPTIVE_RADIX_TREE_PREFIX_MAX || node_header->path_depth >= buffer_capacity)
        return -1;
    memcpy(buffer + buffer_position, prefix_bytes(node_header, prefix), (size_t)prefix);
    buffer_position = node_header->path_depth;
    if (ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(node_header))) {
        buffer[buffer_position] = 0;
        if (subtree_key(visit->base, visit->length, buffer) && !reserved_meta_path(buffer)) {
            if (visit->names) {
                if (keyscan_add_name(visit->names, buffer, (size_t)buffer_position,
                                     ADAPTIVE_RADIX_TREE_VALUE_OFFSET(adaptive_radix_tree_value_load(node_header))) != 0)
                    return -1;
            } else {
                unbind_node_locked(store, node_header);
                visit->changed = true;
            }
        }
    }
    uint8_t node_type = __atomic_load_n(&node_header->type, __ATOMIC_ACQUIRE);
    if (!adaptive_radix_tree_node_mapped(store, node_header, node_type))
        return -1;
    const uint8_t *keys = NULL;
    const int32_t *children = NULL;
    int count = __atomic_load_n(&node_header->count, __ATOMIC_ACQUIRE);
    switch (node_type) {
    case ADAPTIVE_RADIX_TREE_N4:
        if (count > 4)
            return -1;
        keys = ((adaptive_radix_tree_node4_t *)node_header)->keys;
        children = ((adaptive_radix_tree_node4_t *)node_header)->children;
        break;
    case ADAPTIVE_RADIX_TREE_N16:
        if (count > 16)
            return -1;
        keys = ((adaptive_radix_tree_node16_t *)node_header)->keys;
        children = ((adaptive_radix_tree_node16_t *)node_header)->children;
        break;
    case ADAPTIVE_RADIX_TREE_N48: {
        adaptive_radix_tree_node48_t *node_data = (adaptive_radix_tree_node48_t *)node_header;
        for (int i = 0; i < 256; i++) {
            uint8_t idx = node_data->index[i];
            if (idx == 255)
                continue;
            if (idx >= 48 || buffer_position + 1 >= buffer_capacity)
                return -1;
            buffer[buffer_position] = (char)i;
            if (visit_subtree_node(store, node_data->children[idx], buffer, buffer_position + 1,
                                 buffer_capacity, visit) != 0)
                return -1;
        }
        return 0;
    }
    case ADAPTIVE_RADIX_TREE_N256: {
        adaptive_radix_tree_node256_t *node_data = (adaptive_radix_tree_node256_t *)node_header;
        for (int i = 0; i < 256; i++) {
            if (node_data->children[i] < 0)
                continue;
            if (buffer_position + 1 >= buffer_capacity)
                return -1;
            buffer[buffer_position] = (char)i;
            if (visit_subtree_node(store, node_data->children[i], buffer, buffer_position + 1, buffer_capacity,
                                 visit) != 0)
                return -1;
        }
        return 0;
    }
    default:
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (buffer_position + 1 >= buffer_capacity)
            return -1;
        buffer[buffer_position] = (char)keys[i];
        if (visit_subtree_node(store, children[i], buffer, buffer_position + 1, buffer_capacity, visit) != 0)
            return -1;
    }
    return 0;
}
int visit_subtree_locked(index_locks_t *locks, subtree_visit_t *visit) {
    char buffer[1024];
    int position;
    key_location_t location;
    int length = visit->length ? (int)visit->length : separator_length(SEPARATOR_SLASH);
    int status = lock_prefix(locks, visit->base, length, buffer, &position, &location);
    if (status)
        return status == KVSPACE_MISSING ? KVSPACE_OK : status;
    adaptive_radix_tree_header_t *node = location.node ? location.node : location.branch;
    int32_t id = adaptive_radix_tree_id_of(locks->store, node);
    return visit_subtree_node(locks->store, id, buffer, position, sizeof buffer, visit) ? KVSPACE_BACKEND : KVSPACE_OK;
}
void unbind_node_locked(kvspace_t *store, adaptive_radix_tree_header_t *node) {
    uint64_t value = adaptive_radix_tree_value_load(node);
    adaptive_radix_tree_value_store(node, 0);
    release_value_allocation(store, ADAPTIVE_RADIX_TREE_VALUE_OFFSET(value));
}
int locate_key(index_locks_t *locks, const char *key, int length, const kvspace_anchor_t *anchor,
               key_location_t *location) {
    return walk_key(locks, key, length, anchor, location, NULL);
}
static int read_binding(kvspace_t *store, const char *key, int length, const kvspace_anchor_t *anchor,
                        uint64_t *offset, kvspace_anchor_t *directory) {
    index_locks_t locks;
    int status;
    do {
        locks.store = store;
        locks.held = locks.local;
        locks.count = locks.shared_count = 0;
        locks.reader = 0;
        locks.blocked = NULL;
        key_location_t location;
        uint64_t value;
        status = walk_key(&locks, key, length, anchor, &location, &value);
        if (!status) {
            if (directory) {
                directory->node_offset = index_node_offset(adaptive_radix_tree_id_of(store, location.node));
                directory->epoch = __atomic_load_n(&store->header->list_generation, __ATOMIC_ACQUIRE);
                directory->depth = (uint32_t)length;
                directory->flags = KVSPACE_ANCHOR_FLAG_INDEX;
            } else {
                *offset = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(value);
            }
        }
    } while ((locks.reader || locks.blocked) && end_index_operation(&locks));
    return status;
}
#ifdef RECOVERY_TEST_HOOKS
int kvspaceTestArtWalkFromNode(kvspace_t *store, uint64_t node_offset, const char *suffix,
                               uint64_t *out_value_offset, int *out_start_moved) {
    int32_t id;
    *out_value_offset = 0;
    *out_start_moved = 0;
    if (!store || !anchor_offset_valid(store, node_offset, &id))
        return KVSPACE_ANCHOR_INVALID;
    adaptive_radix_tree_header_t *start = adaptive_radix_tree_header(store, id);
    if (!start)
        return KVSPACE_ANCHOR_INVALID;
    *out_start_moved = __atomic_load_n(&start->type, __ATOMIC_ACQUIRE) == ADAPTIVE_RADIX_TREE_MOVED;
    kvspace_anchor_t anchor = {.node_offset = node_offset, .depth = start->path_depth};
    return read_binding(store, suffix, (int)strlen(suffix), &anchor, out_value_offset, NULL);
}
#endif
int resolve_anchor(kvspace_t *store, const char *key, const kvspace_anchor_t *anchor,
                   uint64_t *out_offset) {
    int length = validated_key_length(key, anchor);
    return length < 0 ? length : read_binding(store, key, length, anchor, out_offset, NULL);
}
int anchor_of_key(kvspace_t *store, const char *directory_key, kvspace_anchor_t *out_anchor) {
    int length = validated_key_length(directory_key, NULL);
    if (length < 0)
        return length;
    if (!storage_is_index_key(directory_key))
        return KVSPACE_NOT_INDEX;
    return read_binding(store, directory_key, length, NULL, NULL, out_anchor);
}
int storage_is_index_key(const char *key) {
    size_t length = strlen(key);
    return length > 0 && ending_separator(key, length) != SEPARATOR_NONE;
}
int storage_has_children(kvspace_t *store, const adaptive_radix_tree_header_t *directory) {
    int live = has_live_descendant(store, directory, 0);
    if (live < 0)
        return KVSPACE_BACKEND;
    return live ? KVSPACE_HAS_CHILDREN : KVSPACE_OK;
}
int subtree_key(const char *base, size_t base_length, const char *key) {
    if (base_length == 0)
        return separator_at(key, 0, strlen(key)) == SEPARATOR_SLASH;
    if (strncmp(key, base, base_length) != 0)
        return 0;
    const char *rest = key + base_length;
    return rest[0] == 0 ||
           separator_at(rest, 0, strlen(rest)) != SEPARATOR_NONE;
}
static int read_directory(kvspace_t *store, const char *key, directory_listing_t *listing,
                          uint64_t *generation) {
    int length = validated_key_length(key, NULL);
    if (length < 0)
        return length;
    index_locks_t locks;
    int status;
    do {
        begin_index_read(&locks, store);
        char buffer[1024];
        int position;
        key_location_t location;
        status = lock_prefix(&locks, key, length, buffer, &position, &location);
        if (status)
            continue;
#ifdef RECOVERY_TEST_HOOKS
        if (index_operation_probe)
            index_operation_probe(key);
#endif
        bool bound = location.node && ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(location.node));
        if (!storage_is_index_key(key)) {
            status = bound ? KVSPACE_NOT_INDEX : KVSPACE_MISSING;
            continue;
        }
        int32_t id = adaptive_radix_tree_id_of(store, location.node ? location.node : location.branch);
        if (adaptive_radix_tree_scan_children(store, id, buffer, position, sizeof buffer, length, listing))
            status = KVSPACE_BACKEND;
        else if (!bound && !listing->count)
            status = KVSPACE_MISSING;
        else if (generation)
            *generation = __atomic_load_n(&store->header->list_generation, __ATOMIC_ACQUIRE);
    } while (end_index_operation(&locks));
    return status;
}
int listlen_key(kvspace_t *store, const char *key, int64_t *out_count,
                uint32_t *out_max_name_length) {
    directory_listing_t listing = {0};
    int status = read_directory(store, key, &listing, NULL);
    if (status == KVSPACE_OK) {
        *out_count = listing.count;
        *out_max_name_length = listing.maximum;
    }
    return status;
}
int list_names_raw(kvspace_t *store, const char *key, char *out_names,
                   uint32_t out_capacity, uint32_t *out_length,
                   uint32_t *out_count, uint64_t *out_generation) {
    if (out_length)
        *out_length = 0;
    if (out_count)
        *out_count = 0;
    if (out_generation)
        *out_generation = 0;
    directory_listing_t listing = {.limit = out_names ? out_capacity : 0};
    int status = read_directory(store, key, &listing, out_generation);
    if (status == KVSPACE_OK) {
        if (out_count)
            *out_count = listing.count;
        if (out_length)
            *out_length = (uint32_t)listing.bytes;
        if (out_names && listing.bytes) {
            if (listing.bytes > out_capacity)
                status = KVSPACE_CAPACITY;
            else
                memcpy(out_names, listing.names, listing.bytes);
        }
    }
    free(listing.names);
    return status;
}
