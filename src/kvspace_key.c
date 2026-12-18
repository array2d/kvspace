#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kvspace_key.h"
#include "device_exchange.h"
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
void structure_seq_begin(kvspace_t *store) {
    __atomic_add_fetch(&store->header->structure_epoch, 1ull, __ATOMIC_ACQ_REL);
}
void structure_seq_end(kvspace_t *store) {
    __atomic_add_fetch(&store->header->structure_epoch, 1ull, __ATOMIC_RELEASE);
}
uint64_t structure_seq_read_begin(kvspace_t *store) {
    for (int spin = 0;; spin++) {
        uint64_t epoch = __atomic_load_n(&store->header->structure_epoch, __ATOMIC_ACQUIRE);
        if ((epoch & 1ull) == 0)
            return epoch;
        if (spin >= 4096) {
            recovery_repair_dead_writer(store);
            spin = 0;
        }
        kvspace_cpu_relax();
    }
}
bool structure_seq_read_retry(const kvspace_t *store, uint64_t before) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&store->header->structure_epoch, __ATOMIC_ACQUIRE) != before;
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
static int adaptive_radix_tree_slab_grow(kvspace_t *store) {
    size_t want = (size_t)store->header->adaptive_radix_tree_slab_size * 2;
    if (ADAPTIVE_RADIX_TREE_OFFSET + want > store->region_adaptive_radix_tree.reserve ||
        ftruncate(store->region_adaptive_radix_tree.file_descriptor, (off_t)(ADAPTIVE_RADIX_TREE_OFFSET + want)) != 0 ||
        region_map(&store->region_adaptive_radix_tree, ADAPTIVE_RADIX_TREE_OFFSET + want) != 0)
        return -1;
    __atomic_store_n(&store->header->adaptive_radix_tree_slab_size, want, __ATOMIC_RELEASE);
    return 0;
}
static void *adaptive_radix_tree_block_sized(kvspace_t *store, int32_t id, size_t needed_bytes) {
    if (id < 0)
        return NULL;
    uint64_t offset = index_node_offset((uint64_t)id);
    size_t mapped = __atomic_load_n(&store->region_adaptive_radix_tree.mapped, __ATOMIC_ACQUIRE);
    if (offset > mapped || ADAPTIVE_RADIX_TREE_OFFSET + offset + needed_bytes > mapped)
        return NULL;
    return store->adaptive_radix_tree_data + offset;
}
static void *adaptive_radix_tree_block(kvspace_t *store, int32_t id) {
    return adaptive_radix_tree_block_sized(store, id, sizeof(adaptive_radix_tree_node4_t));
}
static bool adaptive_radix_tree_node_mapped(kvspace_t *store, const adaptive_radix_tree_header_t *node_header, uint8_t node_type) {
    if (!node_header || node_type > ADAPTIVE_RADIX_TREE_N256)
        return false;
    size_t offset = (size_t)((const uint8_t *)node_header - store->adaptive_radix_tree_data);
    size_t mapped = __atomic_load_n(&store->region_adaptive_radix_tree.mapped, __ATOMIC_ACQUIRE);
    size_t size = (size_t)adaptive_radix_tree_node_size(node_type);
    return ADAPTIVE_RADIX_TREE_OFFSET + offset + size <= mapped;
}
static int32_t adaptive_radix_tree_block_alloc(kvspace_t *store, int node_type) {
    uint64_t first = __atomic_load_n(&store->header->index_units_used, __ATOMIC_RELAXED);
    uint64_t size = (uint64_t)adaptive_radix_tree_node_size(node_type);
    uint64_t next = first + (size + INDEX_UNIT_BYTES - 1) / INDEX_UNIT_BYTES;
    if (index_node_offset(next) > store->header->adaptive_radix_tree_slab_size &&
        adaptive_radix_tree_slab_grow(store) != 0)
        return -1;
    __atomic_store_n(&store->header->index_units_used, next, __ATOMIC_RELEASE);
    return (int32_t)first;
}
static adaptive_radix_tree_header_t *adaptive_radix_tree_header(kvspace_t *store, int32_t id) {
    return (adaptive_radix_tree_header_t *)adaptive_radix_tree_block(store, id);
}
static int shared_prefix_length(const uint8_t *left, int left_length, const uint8_t *right, int right_length) {
    int common_length = left_length < right_length ? left_length : right_length;
    int matched = common_length >= 8 && !memcmp(left, right, 8) ? 8 : 0;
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
        int low = 0, high = (int)count - 1;
        while (low <= high) {
            int middle = (low + high) / 2;
            if (node_data->keys[middle] == byte)
                return &node_data->children[middle];
            if (node_data->keys[middle] < byte)
                low = middle + 1;
            else
                high = middle - 1;
        }
        return NULL;
    }
    case ADAPTIVE_RADIX_TREE_N48: {
        adaptive_radix_tree_node48_t *node_data = (adaptive_radix_tree_node48_t *)node_header;
        uint8_t index = node_data->index[byte];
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
static inline int walk_key(kvspace_t *store, int32_t *incoming, int32_t node_id,
                    const uint8_t *key, int length, key_location_t *location) {
    int depth = 0, shared = 0;
    adaptive_radix_tree_header_t *node = NULL;
    while (node_id >= 0) {
        node = adaptive_radix_tree_header(store, node_id);
        if (node && __atomic_load_n(&node->type, __ATOMIC_ACQUIRE) == ADAPTIVE_RADIX_TREE_MOVED)
            node = adaptive_radix_tree_header(store, adaptive_radix_tree_follow(store, node_id));
        if (!node)
            return incoming ? KVSPACE_BACKEND : KVSPACE_ANCHOR_INVALID;
        int prefix = __atomic_load_n(&node->prefix_len, __ATOMIC_ACQUIRE);
        if (prefix > ADAPTIVE_RADIX_TREE_PREFIX_MAX ||
            (!incoming && __atomic_load_n(&node->type, __ATOMIC_ACQUIRE) > ADAPTIVE_RADIX_TREE_N256))
            return incoming ? KVSPACE_BACKEND : KVSPACE_ANCHOR_INVALID;
        shared = prefix;
        if (incoming && prefix) {
            shared = shared_prefix_length(node->prefix, prefix, key + depth, length - depth);
            depth += shared;
            if (shared != prefix)
                break;
        }
        if (depth == length) {
            location->node = node;
            return KVSPACE_OK;
        }
        int32_t *child = child_link(store, node, key[depth]);
        if (!child)
            break;
        incoming = child;
        node_id = __atomic_load_n(child, __ATOMIC_ACQUIRE);
        depth++;
    }
    *location = (key_location_t){NULL, node, incoming, depth, shared};
    return KVSPACE_OK;
}
static adaptive_radix_tree_header_t *adaptive_radix_tree_walk(kvspace_t *store, int32_t node_id,
                                                              const uint8_t *key, int length) {
    key_location_t location;
    return walk_key(store, &node_id, node_id, key, length, &location) == KVSPACE_OK ? location.node : NULL;
}
static int32_t adaptive_radix_tree_new_leaf(kvspace_t *store, uint64_t offset) {
    int32_t id = adaptive_radix_tree_block_alloc(store, ADAPTIVE_RADIX_TREE_N4);
    if (id < 0)
        return -1;
    adaptive_radix_tree_node4_t *node_data = adaptive_radix_tree_block_sized(store, id, sizeof(*node_data));
    if (!node_data)
        return -1;
    memset(node_data, 0, sizeof(*node_data));
    node_data->header.type = ADAPTIVE_RADIX_TREE_N4;
    adaptive_radix_tree_value_store(&node_data->header, ADAPTIVE_RADIX_TREE_VALUE_MAKE(1, offset));
    return id;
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
static int32_t adaptive_radix_tree_grow(kvspace_t *store, void *old_node) {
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
    new_header->prefix_len = old_header->prefix_len;
    memcpy(new_header->prefix, old_header->prefix, old_header->prefix_len);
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
    if (new_type == ADAPTIVE_RADIX_TREE_N16) {
        adaptive_radix_tree_node16_t *node_data = (adaptive_radix_tree_node16_t *)new_header;
        for (int i = 0; i < (int)new_header->count - 1; i++)
            for (int j = i + 1; j < (int)new_header->count; j++)
                if (node_data->keys[i] > node_data->keys[j]) {
                    uint8_t temporary_key = node_data->keys[i];
                    node_data->keys[i] = node_data->keys[j];
                    node_data->keys[j] = temporary_key;
                    int32_t temporary_child = node_data->children[i];
                    node_data->children[i] = node_data->children[j];
                    node_data->children[j] = temporary_child;
                }
    }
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
        int position = (int)node_header->count;
        while (position > 0 && node_data->keys[position - 1] > byte) {
            node_data->keys[position] = node_data->keys[position - 1];
            node_data->children[position] = node_data->children[position - 1];
            position--;
        }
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
        node_data->index[byte] = (uint8_t)slot;
        __atomic_store_n(&node_header->count, (uint16_t)(node_header->count + 1), __ATOMIC_RELEASE);
        return 0;
    }
    case ADAPTIVE_RADIX_TREE_N256: {
        adaptive_radix_tree_node256_t *node_data = node;
        if (node_data->children[byte] >= 0)
            return -1;
        node_data->children[byte] = child_id;
        __atomic_store_n(&node_header->count, (uint16_t)(node_header->count + 1), __ATOMIC_RELEASE);
        return 0;
    }
    }
    return -1;
}
static int32_t adaptive_radix_tree_leaf_chain(kvspace_t *store, const uint8_t *key, int key_length,
                              int depth, uint64_t offset) {
    int remaining = key_length - depth;
    if (remaining <= ADAPTIVE_RADIX_TREE_PREFIX_MAX) {
        int32_t id = adaptive_radix_tree_new_leaf(store, offset);
        if (id < 0)
            return -1;
        adaptive_radix_tree_node4_t *node_data = adaptive_radix_tree_block(store, id);
        if (!node_data)
            return -1;
        if (remaining > 0)
            memcpy(node_data->header.prefix, key + depth, (size_t)remaining);
        node_data->header.prefix_len = (uint8_t)remaining;
        return id;
    }
    int32_t id = adaptive_radix_tree_new_node(store, ADAPTIVE_RADIX_TREE_N4);
    if (id < 0)
        return -1;
    adaptive_radix_tree_header_t *node_data = adaptive_radix_tree_header(store, id);
    if (!node_data)
        return -1;
    memcpy(node_data->prefix, key + depth, ADAPTIVE_RADIX_TREE_PREFIX_MAX);
    node_data->prefix_len = ADAPTIVE_RADIX_TREE_PREFIX_MAX;
    int32_t subtree_node = adaptive_radix_tree_leaf_chain(store, key, key_length, depth + ADAPTIVE_RADIX_TREE_PREFIX_MAX + 1, offset);
    if (subtree_node < 0)
        return -1;
    adaptive_radix_tree_add(node_data, key[depth + ADAPTIVE_RADIX_TREE_PREFIX_MAX], subtree_node);
    return id;
}
static int32_t split_prefix(kvspace_t *store, const key_location_t *location,
                            const uint8_t *key, int length, uint64_t offset) {
    int32_t branch_id = adaptive_radix_tree_new_node(store, ADAPTIVE_RADIX_TREE_N4);
    if (branch_id < 0)
        return -1;
    adaptive_radix_tree_header_t *branch = adaptive_radix_tree_header(store, branch_id);
    adaptive_radix_tree_header_t *existing = location->branch;
    int shared = location->shared;
    branch->prefix_len = (uint8_t)shared;
    memcpy(branch->prefix, existing->prefix, (size_t)shared);
    adaptive_radix_tree_add(branch, existing->prefix[shared], adaptive_radix_tree_id_of(store, existing));
    int depth = location->depth;
    if (depth == length) {
        adaptive_radix_tree_value_store(branch, ADAPTIVE_RADIX_TREE_VALUE_MAKE(1, offset));
    } else {
        int32_t leaf = adaptive_radix_tree_leaf_chain(store, key, length, depth + 1, offset);
        if (leaf < 0)
            return -1;
        adaptive_radix_tree_add(branch, key[depth], leaf);
    }
    existing->prefix_len -= (uint8_t)(shared + 1);
    memmove(existing->prefix, existing->prefix + shared + 1, existing->prefix_len);
    return branch_id;
}
int bind_key(kvspace_t *store, const key_location_t *location, const char *key, int length, uint64_t offset) {
    if (location->node) {
        adaptive_radix_tree_value_store(location->node, ADAPTIVE_RADIX_TREE_VALUE_MAKE(1, offset));
        return KVSPACE_OK;
    }
    const uint8_t *bytes = (const uint8_t *)key;
    adaptive_radix_tree_header_t *branch = location->branch;
    if (!branch || location->shared < branch->prefix_len) {
        int32_t replacement = branch ? split_prefix(store, location, bytes, length, offset)
                                     : adaptive_radix_tree_leaf_chain(store, bytes, length, 0, offset);
        if (replacement < 0)
            return KVSPACE_BACKEND;
        __atomic_store_n(location->incoming, replacement, __ATOMIC_RELEASE);
        return KVSPACE_OK;
    }
    int depth = location->depth;
    int32_t leaf = adaptive_radix_tree_leaf_chain(store, bytes, length, depth + 1, offset);
    if (leaf < 0)
        return KVSPACE_BACKEND;
    if ((branch->type == ADAPTIVE_RADIX_TREE_N4 && branch->count == 4) ||
        (branch->type == ADAPTIVE_RADIX_TREE_N16 && branch->count == 16) ||
        (branch->type == ADAPTIVE_RADIX_TREE_N48 && branch->count == 48)) {
        int32_t grown = adaptive_radix_tree_grow(store, branch);
        if (grown < 0)
            return KVSPACE_BACKEND;
        int32_t *root = &store->header->adaptive_radix_tree_root;
        if (location->incoming)
            __atomic_store_n(location->incoming, grown, __ATOMIC_RELEASE);
        else if (__atomic_load_n(root, __ATOMIC_ACQUIRE) == adaptive_radix_tree_id_of(store, branch))
            __atomic_store_n(root, grown, __ATOMIC_RELEASE);
        branch = adaptive_radix_tree_header(store, grown);
    }
    return adaptive_radix_tree_add(branch, bytes[depth], leaf) == 0 ? KVSPACE_OK : KVSPACE_BACKEND;
}
static int32_t adaptive_radix_tree_cover(kvspace_t *store, int32_t node_id, const uint8_t *prefix,
                         int prefix_length, char *buffer, int buffer_capacity, int *buffer_position) {
    int depth = 0;
    if (node_id < 0 || !prefix || prefix_length < 0 || !buffer || !buffer_position)
        return -1;
    while (node_id >= 0 && depth <= prefix_length) {
        node_id = adaptive_radix_tree_follow(store, node_id);
        if (node_id < 0)
            return -1;
        adaptive_radix_tree_header_t *node_header = adaptive_radix_tree_header(store, node_id);
        if (!node_header)
            return -1;
        uint8_t prefix_len = __atomic_load_n(&node_header->prefix_len, __ATOMIC_ACQUIRE);
        if (prefix_len > ADAPTIVE_RADIX_TREE_PREFIX_MAX)
            return -1;
        int prefix_depth = depth, cover = 0;
        if (prefix_len) {
            int shared = shared_prefix_length(node_header->prefix, prefix_len, prefix + depth, prefix_length - depth);
            if (shared < prefix_len) {
                if (depth + shared < prefix_length)
                    return -1;
                cover = 1;
            } else
                depth += prefix_len;
        }
        if (cover || depth == prefix_length) {
            if (prefix_depth >= buffer_capacity)
                return -1;
            if (prefix_depth)
                memcpy(buffer, prefix, (size_t)prefix_depth);
            *buffer_position = prefix_depth;
            return node_id;
        }
        int32_t *link = child_link(store, node_header, prefix[depth++]);
        if (!link)
            return -1;
        node_id = __atomic_load_n(link, __ATOMIC_ACQUIRE);
    }
    return -1;
}
void keyscan_free(keyscan_t *scan) {
    for (int32_t i = 0; i < scan->count; i++)
        free(scan->keys[i]);
    free(scan->keys);
    scan->keys = NULL;
    scan->count = scan->capacity = 0;
}
static int keyscan_add_name(keyscan_t *scan, const char *key, size_t length) {
    if (scan->count == INT32_MAX)
        return -1;
    if (scan->count == scan->capacity) {
        int32_t capacity = scan->capacity > INT32_MAX / 2 ? INT32_MAX :
                      scan->capacity ? scan->capacity * 2 : 64;
        char **keys = realloc(scan->keys, (size_t)capacity * sizeof *keys);
        if (!keys)
            return -1;
        scan->keys = keys;
        scan->capacity = capacity;
    }
    char *copy = strndup(key, length);
    if (!copy)
        return -1;
    scan->keys[scan->count++] = copy;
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
static int has_live_descendant(kvspace_t *store, const adaptive_radix_tree_header_t *node_header, int depth) {
    if (depth > 1024)
        return -1;
    uint8_t node_type = __atomic_load_n(&node_header->type, __ATOMIC_ACQUIRE);
    if (!adaptive_radix_tree_node_mapped(store, node_header, node_type))
        return -1;
    const int32_t *children;
    int count = __atomic_load_n(&node_header->count, __ATOMIC_ACQUIRE);
    switch (node_type) {
    case ADAPTIVE_RADIX_TREE_N4:
        if (count > 4)
            return -1;
        children = ((adaptive_radix_tree_node4_t *)node_header)->children;
        break;
    case ADAPTIVE_RADIX_TREE_N16:
        if (count > 16)
            return -1;
        children = ((adaptive_radix_tree_node16_t *)node_header)->children;
        break;
    case ADAPTIVE_RADIX_TREE_N48:
        if (count > 48)
            return -1;
        children = ((adaptive_radix_tree_node48_t *)node_header)->children;
        break;
    case ADAPTIVE_RADIX_TREE_N256:
        children = ((adaptive_radix_tree_node256_t *)node_header)->children;
        count = 256;
        break;
    default:
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (children[i] < 0)
            continue;
        int32_t child = adaptive_radix_tree_follow(store, children[i]);
        const adaptive_radix_tree_header_t *node = adaptive_radix_tree_header(store, child);
        if (!node)
            return -1;
        if (ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(node)))
            return 1;
        int live = has_live_descendant(store, node, depth + 1);
        if (live != 0)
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
    uint8_t prefix_len = __atomic_load_n(&node_header->prefix_len, __ATOMIC_ACQUIRE);
    if (prefix_len > ADAPTIVE_RADIX_TREE_PREFIX_MAX || prefix_len > buffer_capacity - buffer_position - 1)
        return -1;
    uint16_t count = __atomic_load_n(&node_header->count, __ATOMIC_ACQUIRE);
    int bound = ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(node_header));
    if (!count && !bound)
        return 0;
    for (int i = 0; i < prefix_len; i++)
        buffer[buffer_position++] = node_header->prefix[i];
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
static int adaptive_radix_tree_scan_prefix(kvspace_t *store, const char *prefix, int prefix_length, char *buffer,
                        int buffer_capacity, directory_listing_t *listing) {
    if (prefix_length >= buffer_capacity)
        return -1;
    int32_t root = __atomic_load_n(&store->header->adaptive_radix_tree_root, __ATOMIC_ACQUIRE);
    int buffer_position = 0;
    int32_t node_id = adaptive_radix_tree_cover(store, root, (const uint8_t *)prefix,
                            prefix_length, buffer, buffer_capacity, &buffer_position);
    if (node_id < 0)
        return 0;
    return adaptive_radix_tree_scan_children(store, node_id, buffer, buffer_position, buffer_capacity, prefix_length, listing);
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
    uint8_t prefix_len = __atomic_load_n(&node_header->prefix_len, __ATOMIC_ACQUIRE);
    if (prefix_len > ADAPTIVE_RADIX_TREE_PREFIX_MAX || prefix_len > buffer_capacity - buffer_position - 1)
        return -1;
    for (int i = 0; i < prefix_len; i++)
        buffer[buffer_position++] = node_header->prefix[i];
    if (ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(node_header))) {
        buffer[buffer_position] = 0;
        if (subtree_key(visit->base, visit->length, buffer) && !reserved_meta_path(buffer)) {
            if (visit->require_inline) {
                uint64_t offset = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(adaptive_radix_tree_value_load(node_header));
                const kvspaceXvalueHead *head = (const void *)(store->region_data.base + offset);
                if (head->body_storage != KVSPACE_BODY_INLINE) {
                    visit->device_found = true;
                    return -1;
                }
            }
            if (visit->names) {
                if (keyscan_add_name(visit->names, buffer, (size_t)buffer_position) != 0)
                    return -1;
            } else if (!visit->require_inline) {
                if (unbind_node_locked(store, node_header) != KVSPACE_OK)
                    return -1;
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
int visit_subtree_locked(kvspace_t *store, subtree_visit_t *visit) {
    char buffer[1024];
    int position = 0;
    int32_t node = adaptive_radix_tree_cover(store, store->header->adaptive_radix_tree_root,
                                            (const uint8_t *)visit->base, (int)visit->length,
                                            buffer, sizeof buffer, &position);
    return visit_subtree_node(store, node, buffer, position, sizeof buffer, visit);
}
int unbind_node_locked(kvspace_t *store, adaptive_radix_tree_header_t *node) {
    uint64_t offset = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(adaptive_radix_tree_value_load(node));
    const uint8_t *wire = store->region_data.base + offset;
    const kvspaceXvalueHead *head = (const void *)wire;
    if (head->body_storage == KVSPACE_BODY_CUDA) {
#ifdef __linux__
        device_descriptor_t body;
        if (!kvspaceXvalueHeadTotalLen(head))
            return KVSPACE_INVALID;
        memcpy(&body, wire + KVSPACE_XVALUE_HEAD_LEN, sizeof body);
        if (device_exchange_remove(&body) != KVSPACE_OK)
            return KVSPACE_BACKEND;
#else
        return KVSPACE_STORAGE_MISMATCH;
#endif
    }
    adaptive_radix_tree_value_store(node, 0);
    release_value_allocation(store, offset);
    return KVSPACE_OK;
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
inline int locate_key(kvspace_t *store, const char *key, int length, const kvspace_anchor_t *anchor,
                      key_location_t *location) {
    if (store_sync(store) != 0)
        return KVSPACE_BACKEND;
    int32_t *incoming = &store->header->adaptive_radix_tree_root;
    int32_t start;
    if (anchor) {
        if (!anchor_offset_valid(store, anchor->node_offset, &start))
            return KVSPACE_ANCHOR_INVALID;
        incoming = NULL;
    } else {
        start = __atomic_load_n(incoming, __ATOMIC_ACQUIRE);
    }
    return walk_key(store, incoming, start, (const uint8_t *)key, length, location);
}
static int resolve_binding(kvspace_t *store, const char *key, int length,
                           const kvspace_anchor_t *anchor, uint64_t *offset) {
    key_location_t location;
    int status = locate_key(store, key, length, anchor, &location);
    if (status != KVSPACE_OK)
        return status;
    uint64_t value = location.node ? adaptive_radix_tree_value_load(location.node) : 0;
    if (!ADAPTIVE_RADIX_TREE_VALUE_HAS(value))
        return KVSPACE_MISSING;
    *offset = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(value);
    return KVSPACE_OK;
}
#ifdef RECOVERY_TEST_HOOKS
int kvspaceTestArtWalkFromNode(kvspace_t *store, uint64_t node_offset, const char *suffix,
                               uint64_t *out_value_offset, int *out_start_moved) {
    int32_t start_id = -1;
    *out_value_offset = 0;
    *out_start_moved = 0;
    if (!store || !anchor_offset_valid(store, node_offset, &start_id))
        return KVSPACE_ANCHOR_INVALID;
    adaptive_radix_tree_header_t *start = adaptive_radix_tree_header(store, start_id);
    int32_t live_id = adaptive_radix_tree_follow(store, start_id);
    adaptive_radix_tree_header_t *live = live_id < 0 ? NULL : adaptive_radix_tree_header(store, live_id);
    if (!start || !live)
        return KVSPACE_ANCHOR_INVALID;
    *out_start_moved = start->type == ADAPTIVE_RADIX_TREE_MOVED;
    uint8_t key[ADAPTIVE_RADIX_TREE_PREFIX_MAX + 1024];
    size_t prefix_length = live->prefix_len;
    size_t suffix_length = strlen(suffix);
    if (prefix_length > ADAPTIVE_RADIX_TREE_PREFIX_MAX || suffix_length >= 1024)
        return KVSPACE_INVALID;
    memcpy(key, live->prefix, prefix_length);
    memcpy(key + prefix_length, suffix, suffix_length);
    adaptive_radix_tree_header_t *found_header = adaptive_radix_tree_walk(
        store, start_id, key, (int)(prefix_length + suffix_length));
    if (!found_header)
        return KVSPACE_MISSING;
    uint64_t value = adaptive_radix_tree_value_load(found_header);
    if (!ADAPTIVE_RADIX_TREE_VALUE_HAS(value))
        return KVSPACE_MISSING;
    *out_value_offset = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(value);
    return KVSPACE_OK;
}
#endif
int resolve_anchor(kvspace_t *store, const char *key, const kvspace_anchor_t *anchor,
                   uint64_t *out_offset) {
    int length = validated_key_length(key, anchor);
    if (length < 0)
        return length;
    for (unsigned attempt = 0; !anchor || attempt < 64; attempt++) {
        uint64_t before = structure_seq_read_begin(store);
        int status = resolve_binding(store, key, length, anchor, out_offset);
        if (!structure_seq_read_retry(store, before))
            return status;
        *out_offset = 0;
        kvspace_cpu_relax();
    }
    return KVSPACE_ANCHOR_INVALID;
}
int resolve_root_locked(kvspace_t *store, const char *key, uint64_t *out_offset) {
    *out_offset = 0;
    int length = validated_key_length(key, NULL);
    return length < 0 ? length : resolve_binding(store, key, length, NULL, out_offset);
}
int anchor_of_key(kvspace_t *store, const char *directory_key,
                  kvspace_anchor_t *out_anchor) {
    size_t key_len = strlen(directory_key);
    if (!key_text_valid(directory_key))
        return KVSPACE_INVALID;
    if (!storage_is_index_key(directory_key))
        return KVSPACE_NOT_INDEX;
    for (;;) {
        uint64_t before = structure_seq_read_begin(store);
        if (store_sync(store) != 0)
            return KVSPACE_BACKEND;
        int32_t root = __atomic_load_n(&store->header->adaptive_radix_tree_root, __ATOMIC_ACQUIRE);
        adaptive_radix_tree_header_t *node = adaptive_radix_tree_walk(
            store, root, (const uint8_t *)directory_key, (int)key_len);
        if (!node || !ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(node))) {
            if (!structure_seq_read_retry(store, before))
                return KVSPACE_MISSING;
            kvspace_cpu_relax();
            continue;
        }
        int32_t id = adaptive_radix_tree_id_of(store, node);
        uint64_t offset = id >= 0 ? (uint64_t)index_node_offset((uint64_t)id) : 0;
        if (!structure_seq_read_retry(store, before)) {
            if (id < 0 || offset == 0)
                return KVSPACE_BACKEND;
            out_anchor->node_offset = offset;
            out_anchor->epoch = before;
            out_anchor->depth = (uint32_t)key_len;
            out_anchor->flags = KVSPACE_ANCHOR_FLAG_INDEX;
            return KVSPACE_OK;
        }
        kvspace_cpu_relax();
    }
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
static int list_children(kvspace_t *store, const char *key, directory_listing_t *children) {
    int32_t root = __atomic_load_n(&store->header->adaptive_radix_tree_root, __ATOMIC_ACQUIRE);
    int directory = storage_is_index_key(key);
    if (directory && root >= 0) {
        char buffer[1024];
        if (adaptive_radix_tree_scan_prefix(store, key, (int)strlen(key), buffer, sizeof buffer, children) != 0) {
            return KVSPACE_BACKEND;
        }
        if (children->count)
            return KVSPACE_OK;
    }
    adaptive_radix_tree_header_t *node = adaptive_radix_tree_walk(store, root, (const uint8_t *)key, (int)strlen(key));
    if (!node || !ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(node)))
        return KVSPACE_MISSING;
    return directory ? KVSPACE_OK : KVSPACE_NOT_INDEX;
}
static int read_directory(kvspace_t *store, const char *key, directory_listing_t *listing,
                          uint64_t *generation) {
    if (!key_text_valid(key))
        return KVSPACE_INVALID;
    for (;;) {
        uint64_t before = structure_seq_read_begin(store);
        if (store_sync(store) != 0)
            return KVSPACE_BACKEND;
        uint64_t current = __atomic_load_n(&store->header->list_generation, __ATOMIC_ACQUIRE);
        int status = list_children(store, key, listing);
        if (!structure_seq_read_retry(store, before)) {
            if (generation && status == KVSPACE_OK)
                *generation = current;
            return status;
        }
        listing->maximum = listing->count = 0;
        listing->bytes = 0;
        kvspace_cpu_relax();
    }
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
