#include "kvspace_key.h"
#include "kvspace_recovery.h"
#include "kvspace_xvalue_internal.h"
#include <kvspace/const.h>
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>

#define SEPARATOR KVSPACE_DIR_INDEX_SUF[0]
#define UNBOUND UINT64_MAX
enum { INDEX_BLOCK, NAME_BLOCK, ROOT_OFFSET = 128 };
typedef struct {
    uint64_t parent, previous, next, first, children, live_children;
    uint64_t buckets, collision, hash, binding[2], length;
    union { uint8_t bytes[16]; uint64_t offset; } name;
    uint64_t depth;
    uint32_t type;
    uint8_t power, anchored;
} key_node_t;
_Static_assert(sizeof(key_node_t) == 128, "key node size");

static key_node_t *node_at(kvspace_t *store, uint64_t offset) {
    return (key_node_t *)(store->keys + offset);
}
static uint64_t location(kvspace_t *store, const key_node_t *node) {
    return (const uint8_t *)node - store->keys;
}
void initialize_index(kvspace_t *store) {
    store->header->used = ROOT_OFFSET + sizeof(key_node_t);
    *node_at(store, ROOT_OFFSET) = (key_node_t){.depth = 1, .binding = {UNBOUND, UNBOUND}};
}
static unsigned size_power(uint64_t bytes) {
    return 64 - __builtin_clzll(bytes - 1);
}
static uint64_t allocate_block(kvspace_t *store, unsigned area, unsigned power) {
    kvspace_header_t *header = store->header;
    uint64_t *head = &header->free_blocks[area][power];
    uint64_t position = *head;
    if (position) {
        memcpy(head, store->keys + position, sizeof *head);
        return position;
    }
    position = header->used;
    uint64_t end = position + (UINT64_C(1) << power);
    uint64_t limit = KEY_REGION_RESERVE - KEY_REGION_OFFSET;
    if (end > limit)
        return 0;
    uint64_t size = header->key_region_size;
    if (end > size) {
        while (end > size)
            size = size > limit / 2 ? limit : size * 2;
        if (ftruncate(store->region_keys.file_descriptor, KEY_REGION_OFFSET + size) ||
            region_map(&store->region_keys, KEY_REGION_OFFSET + size))
            return 0;
        __atomic_store_n(&header->key_region_size, size, __ATOMIC_RELEASE);
    }
    header->used = end;
    return position;
}
static void return_block(kvspace_t *store, unsigned area, unsigned power, uint64_t position) {
    uint64_t *head = &store->header->free_blocks[area][power];
    memcpy(store->keys + position, head, sizeof *head);
    *head = position;
}
static const void *name_bytes(kvspace_t *store, const key_node_t *node) {
    return node->length <= sizeof node->name.bytes ? node->name.bytes : store->keys + node->name.offset;
}
static uint64_t member_hash(const kvspace_segment_t *segment) {
    const uint8_t *bytes = segment->data;
    size_t length = segment->length;
    uint64_t hash = segment->type + (length << 8);
    const uint64_t multiplier = UINT64_C(0x9e3779b185ebca87);
    while (length >= 8) {
        uint64_t word;
        memcpy(&word, bytes, 8);
        hash = (hash ^ word) * multiplier;
        bytes += 8;
        length -= 8;
    }
    uint64_t last = 0;
    if (length)
        memcpy(&last, bytes, length);
    hash = (hash ^ last) * multiplier;
    return hash ^ (hash >> 32);
}
static uint64_t *bucket(kvspace_t *store, key_node_t *parent, uint64_t hash) {
    uint64_t *table = (uint64_t *)(store->keys + parent->buckets);
    return table + (hash & ((UINT64_C(1) << parent->power) - 1));
}
static void index_child(kvspace_t *store, key_node_t *parent, key_node_t *child) {
    uint64_t *head = bucket(store, parent, child->hash);
    child->collision = *head;
    *head = location(store, child);
}
static int grow_table(kvspace_t *store, key_node_t *parent) {
    unsigned power = parent->power ? parent->power + 1 : 4;
    uint64_t table = allocate_block(store, INDEX_BLOCK, power + 3);
    if (!table)
        return KVSPACE_BACKEND;
    memset(store->keys + table, 0, sizeof(uint64_t) << power);
    if (parent->buckets)
        return_block(store, INDEX_BLOCK, parent->power + 3, parent->buckets);
    parent->buckets = table;
    parent->power = power;
    for (uint64_t number = parent->first; number; number = node_at(store, number)->next)
        index_child(store, parent, node_at(store, number));
    return KVSPACE_OK;
}
static key_node_t *member(kvspace_t *store, key_node_t *parent, const kvspace_segment_t *segment, bool create) {
    uint64_t hash = member_hash(segment);
    uint64_t number = parent->buckets ? *bucket(store, parent, hash) : parent->first;
    while (number) {
        key_node_t *child = node_at(store, number);
        if (child->hash == hash && child->type == segment->type && child->length == segment->length &&
            !memcmp(name_bytes(store, child), segment->data, segment->length))
            return child;
        number = parent->buckets ? child->collision : child->next;
    }
    if (!create)
        return NULL;
    uint64_t capacity = parent->power ? UINT64_C(1) << parent->power : 6;
    if (parent->children == capacity && grow_table(store, parent))
        return NULL;
    number = allocate_block(store, INDEX_BLOCK, size_power(sizeof(key_node_t)));
    if (!number)
        return NULL;
    key_node_t *child = node_at(store, number);
    *child = (key_node_t){.parent = location(store, parent), .hash = hash,
                          .binding = {UNBOUND, UNBOUND}, .type = segment->type, .length = segment->length,
                          .depth = parent->depth + segment->length + 1};
    uint8_t *destination = child->name.bytes;
    if (segment->length > sizeof child->name.bytes) {
        child->name.offset = allocate_block(store, NAME_BLOCK, size_power(segment->length));
        if (!child->name.offset) {
            return_block(store, INDEX_BLOCK, size_power(sizeof *child), number);
            return NULL;
        }
        destination = store->keys + child->name.offset;
    }
    memcpy(destination, segment->data, segment->length);
    if (parent->buckets)
        index_child(store, parent, child);
    if (parent->first) {
        key_node_t *first = node_at(store, parent->first);
        child->previous = first->previous;
        node_at(store, first->previous)->next = number;
        first->previous = number;
    } else {
        parent->first = child->previous = number;
    }
    ++parent->children;
    return child;
}
static bool visible(const key_node_t *node) {
    return node->live_children || node->binding[0] != UNBOUND || node->binding[1] != UNBOUND;
}
static void replace_binding(kvspace_t *store, key_node_t *node, unsigned directory, uint64_t value) {
    uint64_t old = node->binding[directory];
    bool before = visible(node);
    node->binding[directory] = value;
    if (old != UNBOUND)
        release_value_allocation(store, old);
    if ((old == UNBOUND) != (value == UNBOUND))
        ++store->header->list_generation;
    while (node->parent && before != visible(node)) {
        node = node_at(store, node->parent);
        bool removing = before;
        before = visible(node);
        if (removing)
            --node->live_children;
        else
            ++node->live_children;
    }
}
static void unlink_member(kvspace_t *store, key_node_t *node) {
    key_node_t *parent = node_at(store, node->parent);
    uint64_t number = location(store, node);
    if (parent->buckets) {
        uint64_t *link = bucket(store, parent, node->hash);
        while (*link != number)
            link = &node_at(store, *link)->collision;
        *link = node->collision;
        if (parent->children <= 5) {
            return_block(store, INDEX_BLOCK, parent->power + 3, parent->buckets);
            parent->power = parent->buckets = 0;
        }
    }
    if (parent->first == number)
        parent->first = node->next;
    else
        node_at(store, node->previous)->next = node->next;
    if (parent->first)
        node_at(store, node->next ? node->next : parent->first)->previous = node->previous;
    --parent->children;
    if (node->length > sizeof node->name.bytes)
        return_block(store, NAME_BLOCK, size_power(node->length), node->name.offset);
    return_block(store, INDEX_BLOCK, size_power(sizeof *node), number);
}
static bool disposable(const key_node_t *node) {
    return node->parent && !node->anchored && !node->first && !visible(node);
}
static void prune(kvspace_t *store, key_node_t *node) {
    while (disposable(node)) {
        key_node_t *parent = node_at(store, node->parent);
        unlink_member(store, node);
        node = parent;
    }
}

typedef struct {
    kvspace_path_t path;
    kvspace_segment_t local[8];
} text_path_t;
static int split_text(text_path_t *input, const char *key, const kvspace_anchor_t *anchor) {
    kvspace_segment_t *segments = input->local;
    input->path = (kvspace_path_t){.segments = segments, .anchor = anchor};
    if (!key || (key[0] == SEPARATOR) == (anchor != NULL))
        return KVSPACE_INVALID;
    size_t capacity = sizeof input->local / sizeof input->local[0];
    const char *name = key + !anchor;
    while (*name) {
        const char *end = name;
        while (*end && *end != SEPARATOR && end - name < 16)
            ++end;
        if (*end && *end != SEPARATOR) {
            const char *separator = strchr(end, SEPARATOR);
            end = separator ? separator : end + strlen(end);
        }
        if (end == name)
            return KVSPACE_INVALID;
        if (input->path.count == capacity) {
            if (capacity > SIZE_MAX / sizeof *segments / 2)
                return KVSPACE_BACKEND;
            capacity *= 2;
            kvspace_segment_t *grown = realloc(segments == input->local ? NULL : segments, capacity * sizeof *segments);
            if (!grown)
                return KVSPACE_BACKEND;
            if (segments == input->local)
                memcpy(grown, segments, sizeof input->local);
            input->path.segments = segments = grown;
        }
        size_t length = end - name;
        if (length > KEY_REGION_RESERVE)
            return KVSPACE_BACKEND;
        segments[input->path.count++] = (kvspace_segment_t){name, length, KVSPACE_STRING, *end != 0};
        if (!*end)
            break;
        name = end + 1;
    }
    return KVSPACE_OK;
}
static void release_text(text_path_t *input) {
    if (input->path.segments != input->local)
        free((void *)input->path.segments);
}
static int validate(const kvspace_path_t *path) {
    static const uint8_t widths[] = {0, 1, 1, 2, 4, 8, 1, 2, 4, 8, 1, 1, 2, 2, 4, 8, 16};
    if (!path || (path->count && !path->segments) || path->count > SIZE_MAX / sizeof(kvspace_segment_t))
        return KVSPACE_INVALID;
    for (uint64_t index = 0; index < path->count; ++index) {
        const kvspace_segment_t *part = path->segments + index;
        if (!part->data || !part->length || part->directory > 1 ||
            (!part->directory && index + 1 < path->count) || (unsigned)part->type >= sizeof widths)
            return KVSPACE_INVALID;
        if (part->type == KVSPACE_STRING) {
            if (part->length > KEY_REGION_RESERVE)
                return KVSPACE_BACKEND;
            if (memchr(part->data, 0, part->length) || memchr(part->data, SEPARATOR, part->length))
                return KVSPACE_INVALID;
        } else if (part->length != widths[part->type] ||
                   (part->type == KVSPACE_BOOL && *(const uint8_t *)part->data > 1))
            return KVSPACE_INVALID;
    }
    return KVSPACE_OK;
}
static bool directory_path(const kvspace_path_t *path) {
    return !path->count || path->segments[path->count - 1].directory;
}
static int locate(kvspace_t *store, const kvspace_path_t *path, bool create, key_node_t **result) {
    const kvspace_anchor_t *anchor = path->anchor;
    uint64_t offset = anchor ? anchor->node_offset : ROOT_OFFSET;
    if (anchor && (anchor->flags != KVSPACE_ANCHOR_FLAG_INDEX || offset < ROOT_OFFSET ||
                   offset % 32 || offset > store->header->used - sizeof(key_node_t)))
        return KVSPACE_ANCHOR_INVALID;
    key_node_t *node = node_at(store, offset);
    if (anchor && (!__atomic_load_n(&node->anchored, __ATOMIC_RELAXED) || node->depth != anchor->depth))
        return KVSPACE_ANCHOR_INVALID;
    static const char reserved[] = ".kvspace-meta";
    if (offset == ROOT_OFFSET && path->count && path->segments->type == KVSPACE_STRING &&
        path->segments->length == sizeof reserved - 1 && !memcmp(path->segments->data, reserved, sizeof reserved - 1))
        return KVSPACE_INVALID;
    for (uint64_t index = 0; index < path->count; ++index) {
        key_node_t *next = member(store, node, path->segments + index, create);
        if (!next) {
            if (!create) {
                *result = node;
                return KVSPACE_MISSING;
            }
            prune(store, node);
            return KVSPACE_BACKEND;
        }
        node = next;
    }
    *result = node;
    return KVSPACE_OK;
}
static int resize_value(kvspace_t *store, key_node_t *node, bool directory, uint64_t body,
                        uint64_t attributes, uint64_t *result) {
    if (attributes > UINT16_MAX || body > INT32_MAX - KVSPACE_XVALUE_HEAD_LEN - attributes)
        return KVSPACE_INVALID;
    size_t bytes = KVSPACE_XVALUE_HEAD_LEN + body + attributes;
    void *allocator = store->region_header.base;
    uint64_t offset = node->binding[directory];
    if (offset != UNBOUND && nestedslotboxmalloc_allocated_size(allocator, offset) >= bytes) {
        storage_write_head(store->region_data.base + offset, body, attributes);
    } else {
        offset = nestedslotboxmalloc_allocate(allocator, bytes);
        if (offset == UNBOUND)
            return KVSPACE_BACKEND;
        uint8_t *record = store->region_data.base + offset;
        storage_write_head(record, body, attributes);
        memset(record + KVSPACE_XVALUE_HEAD_LEN, 0, body + attributes);
        replace_binding(store, node, directory, offset);
    }
    *result = offset;
    return KVSPACE_OK;
}
static uint64_t duplicate_value(kvspace_t *store, uint64_t offset) {
    const uint8_t *source = store->region_data.base + offset;
    size_t size = kvspaceXvalueHeadTotalLen((const kvspaceXvalueHead *)source);
    uint64_t copy = nestedslotboxmalloc_allocate(store->region_header.base, size);
    if (copy != UNBOUND)
        memcpy(store->region_data.base + copy, source, size);
    return copy;
}
static void sweep(kvspace_t *store, key_node_t *base, bool remove, bool reclaim) {
    key_node_t *node = base;
    for (;;) {
        while (node->first)
            node = node_at(store, node->first);
        for (;;) {
            uint64_t parent = node->parent, next = node->next;
            if (remove) {
                for (unsigned kind = 0; kind < 2; ++kind)
                    if (node->binding[kind] != UNBOUND)
                        replace_binding(store, node, kind, UNBOUND);
            }
            if (node == base) {
                if (reclaim)
                    prune(store, node);
                return;
            }
            if (reclaim && disposable(node))
                unlink_member(store, node);
            if (next) {
                node = node_at(store, next);
                break;
            }
            node = node_at(store, parent);
        }
    }
}
static bool contains(kvspace_t *store, key_node_t *ancestor, key_node_t *node) {
    for (;;) {
        if (node == ancestor)
            return true;
        if (!node->parent)
            return false;
        node = node_at(store, node->parent);
    }
}
typedef struct {
    key_node_t *node;
    unsigned directory;
    uint64_t offset;
} pending_copy_t;
static int copy_tree(kvspace_t *store, key_node_t *source, key_node_t *target) {
    if (source == target)
        return KVSPACE_OK;
    if (contains(store, source, target) || contains(store, target, source)) {
        prune(store, target);
        return KVSPACE_INVALID;
    }
    pending_copy_t *copies = NULL;
    size_t count = 0, capacity = 0;
    key_node_t *current = source, *destination = target;
    int status = KVSPACE_BACKEND;
    for (;;) {
        for (unsigned kind = 0; kind < 2; ++kind) {
            if (current->binding[kind] == UNBOUND)
                continue;
            if (count == capacity) {
                capacity = capacity ? capacity * 2 : 16;
                pending_copy_t *grown = realloc(copies, capacity * sizeof *copies);
                if (!grown)
                    goto finish;
                copies = grown;
            }
            uint64_t offset = duplicate_value(store, current->binding[kind]);
            if (offset == UNBOUND)
                goto finish;
            copies[count++] = (pending_copy_t){destination, kind, offset};
        }
        uint64_t next = current->first;
        while (!next) {
            if (current == source) {
                status = KVSPACE_OK;
                goto finish;
            }
            next = current->next;
            current = node_at(store, current->parent);
            destination = node_at(store, destination->parent);
        }
        current = node_at(store, next);
        kvspace_segment_t part = {name_bytes(store, current), current->length, current->type, 1};
        destination = member(store, destination, &part, true);
        if (!destination)
            goto finish;
    }
finish:
    if (!status)
        sweep(store, target, true, false);
    for (size_t index = 0; index < count; ++index) {
        pending_copy_t *copy = copies + index;
        if (status)
            release_value_allocation(store, copy->offset);
        else
            replace_binding(store, copy->node, copy->directory, copy->offset);
    }
    free(copies);
    sweep(store, target, false, true);
    return status;
}

static int list_members(kvspace_t *store, key_node_t *parent, kvspace_listing_t *listing, bool text) {
    if (!parent->live_children && parent->binding[1] == UNBOUND)
        return KVSPACE_MISSING;
    uint64_t count = 0, bytes = 0, maximum = 0;
    for (uint64_t number = parent->first; number;) {
        key_node_t *child = node_at(store, number);
        if (text && child->type != KVSPACE_STRING && visible(child))
            return KVSPACE_INVALID;
        for (unsigned kind = 0; kind < 2; ++kind) {
            if (child->binding[kind] == UNBOUND && !(kind && child->live_children))
                continue;
            uint64_t length = child->length + (text && kind);
            if (length > maximum)
                maximum = length;
            bytes += length + text;
            ++count;
        }
        number = child->next;
    }
    listing->count = count;
    listing->bytes = bytes;
    listing->maximum = maximum;
    listing->generation = store->header->list_generation;
    if (!listing->members && !listing->data)
        return KVSPACE_OK;
    if (!listing->data || bytes > listing->data_capacity ||
        (!text && (!listing->members || count > listing->member_capacity)))
        return KVSPACE_CAPACITY;
    uint8_t *destination = listing->data;
    kvspace_segment_t *output = listing->members;
    for (uint64_t number = parent->first; number;) {
        key_node_t *child = node_at(store, number);
        for (unsigned kind = 0; kind < 2; ++kind) {
            if (child->binding[kind] == UNBOUND && !(kind && child->live_children))
                continue;
            if (!text)
                *output++ = (kvspace_segment_t){destination, child->length, child->type, kind};
            memcpy(destination, name_bytes(store, child), child->length);
            destination += child->length;
            if (text) {
                if (kind)
                    *destination++ = SEPARATOR;
                *destination++ = 0;
            }
        }
        number = child->next;
    }
    return KVSPACE_OK;
}
static int list_path(kvspace_t *store, const kvspace_path_t *path, kvspace_listing_t *listing, bool text) {
    int status = index_enter(store, false);
    if (status)
        return status;
    key_node_t *node;
    status = locate(store, path, false, &node);
    if (!status) {
        if (directory_path(path))
            status = list_members(store, node, listing, text);
        else
            status = node->binding[0] == UNBOUND ? KVSPACE_MISSING : KVSPACE_NOT_INDEX;
    }
    index_leave(store, false);
    return status;
}
static int resolve(kvspace_t *store, const kvspace_path_t *path, uint64_t *offset, kvspace_anchor_t *anchor) {
    if (anchor && !directory_path(path))
        return KVSPACE_NOT_INDEX;
    int status = index_enter(store, false);
    if (status)
        return status;
    key_node_t *node;
    status = locate(store, path, false, &node);
    if (!status) {
        uint64_t binding = node->binding[directory_path(path)];
        if (binding == UNBOUND)
            status = KVSPACE_MISSING;
        else if (anchor) {
            __atomic_store_n(&node->anchored, 1, __ATOMIC_RELAXED);
            *anchor = (kvspace_anchor_t){location(store, node), store->header->list_generation,
                                         node->depth, KVSPACE_ANCHOR_FLAG_INDEX};
        } else
            *offset = binding;
    }
    index_leave(store, false);
    return status;
}
enum modification { RESIZE, CREATE_DIRECTORY, RELEASE, DELETE_TREE };
static int modify(kvspace_t *store, const kvspace_path_t *path, enum modification operation,
                  uint64_t body, uint64_t attributes, uint64_t *offset) {
    bool directory = directory_path(path);
    if (operation == CREATE_DIRECTORY && !directory)
        return KVSPACE_INVALID;
    int status = index_enter(store, true);
    if (status)
        return status;
    key_node_t *node;
    status = locate(store, path, operation == RESIZE || operation == CREATE_DIRECTORY, &node);
    if (operation == DELETE_TREE) {
        if (!status)
            sweep(store, node, true, true);
        else if (status == KVSPACE_MISSING)
            status = KVSPACE_OK;
    } else if (!status) {
        bool bound = node->binding[directory] != UNBOUND;
        if (operation == RELEASE) {
            if (!bound)
                status = KVSPACE_MISSING;
            else if (directory && node->live_children)
                status = KVSPACE_HAS_CHILDREN;
            else {
                replace_binding(store, node, directory, UNBOUND);
                prune(store, node);
            }
        } else if (operation == RESIZE || !bound) {
            status = resize_value(store, node, directory, body, attributes, offset);
            if (status)
                prune(store, node);
        }
    }
    index_leave(store, true);
    return status;
}
static int copy_paths(kvspace_t *store, const kvspace_path_t *source, const kvspace_path_t *target, bool tree) {
    int status = index_enter(store, true);
    if (status)
        return status;
    key_node_t *from = NULL, *to = NULL;
    status = locate(store, source, false, &from);
    if (tree && status == KVSPACE_MISSING) {
        status = locate(store, target, false, &to);
        if (status == KVSPACE_MISSING)
            status = KVSPACE_OK;
        else if (!status) {
            if (contains(store, to, from))
                status = KVSPACE_INVALID;
            else
                sweep(store, to, true, true);
        }
        index_leave(store, true);
        return status;
    }
    if (!status && !tree && from->binding[directory_path(source)] == UNBOUND)
        status = KVSPACE_MISSING;
    if (!status)
        status = locate(store, target, true, &to);
    if (!status && tree)
        status = copy_tree(store, from, to);
    else if (!status && (from != to || directory_path(source) != directory_path(target))) {
        uint64_t value = duplicate_value(store, from->binding[directory_path(source)]);
        if (value == UNBOUND) {
            prune(store, to);
            status = KVSPACE_BACKEND;
        } else
            replace_binding(store, to, directory_path(target), value);
    }
    index_leave(store, true);
    return status;
}

KVSPACE_PUBLIC int kvspacePathResolveOffset(void *handle, const kvspace_path_t *path, uint64_t *out_offset) {
    *out_offset = 0;
    int status = validate(path);
    return status ? status : resolve(handle, path, out_offset, NULL);
}
KVSPACE_PUBLIC int kvspacePathAnchorOf(void *handle, const kvspace_path_t *path, kvspace_anchor_t *out_anchor) {
    int status = validate(path);
    return status ? status : resolve(handle, path, NULL, out_anchor);
}
KVSPACE_PUBLIC int kvspacePathRealloc(void *handle, const kvspace_path_t *path, uint64_t body_length,
                                      uint64_t attribute_length, uint64_t *out_offset) {
    *out_offset = 0;
    int status = validate(path);
    return status ? status : modify(handle, path, RESIZE, body_length, attribute_length, out_offset);
}
KVSPACE_PUBLIC int kvspacePathMakeIndex(void *handle, const kvspace_path_t *path) {
    uint64_t offset;
    int status = validate(path);
    return status ? status : modify(handle, path, CREATE_DIRECTORY, 0, 0, &offset);
}
KVSPACE_PUBLIC int kvspacePathFree(void *handle, const kvspace_path_t *path) {
    int status = validate(path);
    return status ? status : modify(handle, path, RELEASE, 0, 0, NULL);
}
KVSPACE_PUBLIC int kvspacePathDeleteTree(void *handle, const kvspace_path_t *path) {
    int status = validate(path);
    return status ? status : modify(handle, path, DELETE_TREE, 0, 0, NULL);
}
static int typed_copy(void *handle, const kvspace_path_t *source, const kvspace_path_t *target, bool tree) {
    int status = validate(source);
    if (!status)
        status = validate(target);
    return status ? status : copy_paths(handle, source, target, tree);
}
KVSPACE_PUBLIC int kvspacePathCopy(void *handle, const kvspace_path_t *source, const kvspace_path_t *target) {
    return typed_copy(handle, source, target, false);
}
KVSPACE_PUBLIC int kvspacePathCopyTree(void *handle, const kvspace_path_t *source, const kvspace_path_t *target) {
    return typed_copy(handle, source, target, true);
}
KVSPACE_PUBLIC int kvspacePathList(void *handle, const kvspace_path_t *path, kvspace_listing_t *listing) {
    listing->count = listing->bytes = listing->maximum = listing->generation = 0;
    int status = validate(path);
    return status ? status : list_path(handle, path, listing, false);
}

static int text_lookup(void *handle, const char *key, const kvspace_anchor_t *anchor,
                       uint64_t *offset, kvspace_anchor_t *directory) {
    text_path_t input;
    int status = split_text(&input, key, anchor);
    if (!status)
        status = resolve(handle, &input.path, offset, directory);
    release_text(&input);
    return status;
}
KVSPACE_PUBLIC int (kvspaceResolveOffset)(void *handle, const char *key, const kvspace_anchor_t *anchor,
                                         uint64_t *out_value_offset) {
    *out_value_offset = 0;
    return text_lookup(handle, key, anchor, out_value_offset, NULL);
}
KVSPACE_PUBLIC int kvspaceAnchorOf(void *handle, const char *directory_key, kvspace_anchor_t *out_anchor) {
    return text_lookup(handle, directory_key, NULL, NULL, out_anchor);
}
static int text_modify(void *handle, const char *key, const kvspace_anchor_t *anchor,
                       enum modification operation, uint64_t body, uint64_t attributes, uint64_t *offset) {
    text_path_t input;
    int status = split_text(&input, key, anchor);
    if (!status)
        status = modify(handle, &input.path, operation, body, attributes, offset);
    release_text(&input);
    return status;
}
KVSPACE_PUBLIC int kvspaceRealloc(void *handle, const char *key, const kvspace_anchor_t *anchor,
                                  uint64_t body, uint64_t attributes, uint64_t *offset) {
    *offset = 0;
    return text_modify(handle, key, anchor, RESIZE, body, attributes, offset);
}
KVSPACE_PUBLIC int kvspaceFree(void *handle, const char *key, const kvspace_anchor_t *anchor) {
    return text_modify(handle, key, anchor, RELEASE, 0, 0, NULL);
}
KVSPACE_PUBLIC int kvspaceMkindex(void *handle, const char *key) {
    uint64_t offset;
    return text_modify(handle, key, NULL, CREATE_DIRECTORY, 0, 0, &offset);
}
KVSPACE_PUBLIC int kvspaceDeltree(void *handle, const char *key) {
    return text_modify(handle, key, NULL, DELETE_TREE, 0, 0, NULL);
}
static int text_copy(void *handle, const char *source, const char *target, bool tree) {
    text_path_t from, to;
    int status = split_text(&from, source, NULL);
    if (!status) {
        status = split_text(&to, target, NULL);
        if (!status)
            status = copy_paths(handle, &from.path, &to.path, tree);
        release_text(&to);
    }
    release_text(&from);
    return status;
}
KVSPACE_PUBLIC int kvspaceCp(void *handle, const char *source, const char *target) {
    return text_copy(handle, source, target, false);
}
KVSPACE_PUBLIC int kvspaceCpdir(void *handle, const char *source, const char *target) {
    return text_copy(handle, source, target, true);
}
static int text_list(void *handle, const char *key, kvspace_listing_t *listing) {
    text_path_t input;
    int status = split_text(&input, key, NULL);
    if (!status)
        status = list_path(handle, &input.path, listing, true);
    release_text(&input);
    return status;
}
KVSPACE_PUBLIC int kvspaceListlen(void *handle, const char *key, int64_t *count, uint64_t *maximum) {
    kvspace_listing_t listing = {0};
    int status = text_list(handle, key, &listing);
    *count = listing.count;
    *maximum = listing.maximum;
    return status;
}
KVSPACE_PUBLIC int kvspaceList(void *handle, const char *key, char *names, uint64_t capacity,
                               uint64_t *length, uint64_t *count, uint64_t *generation) {
    kvspace_listing_t listing = {.data = names, .data_capacity = capacity};
    int status = text_list(handle, key, &listing);
    if (length)
        *length = listing.bytes;
    if (count)
        *count = listing.count;
    if (generation)
        *generation = listing.generation;
    return status;
}
