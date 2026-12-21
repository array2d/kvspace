#include "kvspace_key.h"
#include "kvspace_recovery.h"
#include "kvspace_xvalue_internal.h"
#include <kvspace/const.h>
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>

#define SEPARATOR KVSPACE_DIR_INDEX_SUF[0]
#define UNBOUND UINT64_MAX
enum { BLOCK_SIZE = 32, ROOT_NUMBER = 1, ROOT_OFFSET = ROOT_NUMBER * BLOCK_SIZE };
typedef struct {
    _Alignas(BLOCK_SIZE) uint32_t parent;
    uint32_t previous, next, first, collision, buckets, children, live_children;
    uint64_t hash, binding[2], depth;
    union {
        uint8_t scalar[16];
        uint32_t string;
    } name;
    uint8_t type, power, anchored;
} key_node_t;
typedef struct {
    uint64_t length;
    uint32_t references;
    uint8_t bytes[];
} shared_name_t;
static const uint8_t scalar_width[] = {0, 1, 1, 2, 4, 8, 1, 2, 4, 8, 1, 1, 2, 2, 4, 8, 16};
_Static_assert(sizeof(scalar_width) == KVSPACE_FLOAT128_E15M112 + 1, "key type widths");
_Static_assert(sizeof(key_node_t) == 96, "key node size");
_Static_assert(offsetof(shared_name_t, bytes) == 12, "shared name header");
_Static_assert(KEY_REGION_RESERVE / BLOCK_SIZE <= UINT32_MAX, "key block numbers");

static void *block_at(kvspace_t *store, uint32_t number) {
    return store->keys + (uint64_t)number * BLOCK_SIZE;
}
static key_node_t *node_at(kvspace_t *store, uint32_t number) {
    return block_at(store, number);
}
static uint32_t location(kvspace_t *store, const void *block) {
    return ((const uint8_t *)block - store->keys) / BLOCK_SIZE;
}
void initialize_index(kvspace_t *store) {
    store->header->used = ROOT_OFFSET + sizeof(key_node_t);
    *node_at(store, ROOT_NUMBER) = (key_node_t){.depth = 1, .binding = {UNBOUND, UNBOUND}};
}
static uint32_t allocate_block(kvspace_t *store, uint32_t *head, uint64_t bytes) {
    uint32_t number = *head;
    if (number) {
        memcpy(head, block_at(store, number), sizeof *head);
        return number;
    }
    kvspace_header_t *header = store->header;
    uint64_t position = header->used;
    uint64_t end = position + bytes;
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
    return position / BLOCK_SIZE;
}
static void return_block(kvspace_t *store, uint32_t *head, uint32_t number) {
    memcpy(block_at(store, number), head, sizeof *head);
    *head = number;
}
static uint32_t allocate_table(kvspace_t *store, unsigned power) {
    uint64_t bytes = sizeof(uint32_t) << power;
    uint32_t table = allocate_block(store, &store->header->free_tables[power], bytes);
    if (table)
        memset(block_at(store, table), 0, bytes);
    return table;
}
static uint32_t *bucket(kvspace_t *store, uint32_t table, unsigned power, uint64_t hash) {
    uint32_t *entries = block_at(store, table);
    return entries + (hash & ((UINT64_C(1) << power) - 1));
}
static unsigned name_class(uint64_t length) {
    if (length <= BLOCK_SIZE - offsetof(shared_name_t, bytes))
        return 0;
    uint64_t extra = length + offsetof(shared_name_t, bytes) - BLOCK_SIZE;
    return extra <= BLOCK_SIZE ? 5 : 64 - __builtin_clzll(extra - 1);
}
static uint32_t find_name(kvspace_t *store, const void *bytes, uint64_t length, uint32_t *position) {
    const uint32_t *names = block_at(store, store->header->sorted_names);
    uint32_t first = 0, end = store->header->name_count;
    while (first < end) {
        uint32_t middle = first + (end - first) / 2;
        const shared_name_t *name = block_at(store, names[middle]);
        int order = name->length == length ? memcmp(name->bytes, bytes, length)
                                            : name->length < length ? -1 : 1;
        if (!order) {
            *position = middle;
            return names[middle];
        }
        if (order < 0)
            first = middle + 1;
        else
            end = middle;
    }
    *position = first;
    return 0;
}
static uint32_t retain_name(kvspace_t *store, const kvspace_segment_t *segment, uint32_t number) {
    kvspace_header_t *header = store->header;
    uint32_t position;
    if (!number)
        number = find_name(store, segment->data, segment->length, &position);
    if (number) {
        shared_name_t *name = block_at(store, number);
        ++name->references;
        return number;
    }
    if (!header->sorted_names || header->name_count == (UINT32_C(1) << header->name_power)) {
        unsigned power = header->name_power ? header->name_power + 1 : 4;
        uint32_t table = allocate_table(store, power);
        if (!table)
            return 0;
        if (header->sorted_names) {
            memcpy(block_at(store, table), block_at(store, header->sorted_names),
                   header->name_count * sizeof(uint32_t));
            return_block(store, &header->free_tables[header->name_power], header->sorted_names);
        }
        header->sorted_names = table;
        header->name_power = power;
    }
    unsigned power = name_class(segment->length);
    uint64_t bytes = BLOCK_SIZE + (power ? UINT64_C(1) << power : 0);
    number = allocate_block(store, &header->free_names[power], bytes);
    if (!number)
        return 0;
    shared_name_t *name = block_at(store, number);
    name->length = segment->length;
    name->references = 1;
    memcpy(name->bytes, segment->data, segment->length);
    uint32_t *names = block_at(store, header->sorted_names);
    memmove(names + position + 1, names + position, (header->name_count - position) * sizeof *names);
    names[position] = number;
    ++header->name_count;
    return number;
}
static void release_name(kvspace_t *store, uint32_t number) {
    shared_name_t *name = block_at(store, number);
    if (--name->references)
        return;
    kvspace_header_t *header = store->header;
    uint32_t *names = block_at(store, header->sorted_names);
    uint32_t position;
    find_name(store, name->bytes, name->length, &position);
    --header->name_count;
    memmove(names + position, names + position + 1, (header->name_count - position) * sizeof *names);
    return_block(store, &header->free_names[name_class(name->length)], number);
}
static uint64_t name_length(const key_node_t *parent, const key_node_t *node) {
    return node->type == KVSPACE_STRING ? node->depth - parent->depth - 1 : scalar_width[node->type];
}
static const void *name_bytes(kvspace_t *store, const key_node_t *node) {
    if (node->type != KVSPACE_STRING)
        return node->name.scalar;
    const shared_name_t *name = block_at(store, node->name.string);
    return name->bytes;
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
    hash = (hash ^ (hash >> 32)) * multiplier;
    return hash ^ (hash >> 32);
}
#ifdef RECOVERY_TEST_HOOKS
uint32_t kvspaceTestNameReferences(void *handle, const char *text) {
    kvspace_t *store = handle;
    uint32_t position;
    if (index_enter(store, false))
        return UINT32_MAX;
    uint32_t number = find_name(store, text, strlen(text), &position);
    shared_name_t *name = block_at(store, number);
    uint32_t references = number ? name->references : 0;
    index_leave(store, false);
    return references;
}
#endif
static void index_child(kvspace_t *store, key_node_t *parent, key_node_t *child) {
    uint32_t *head = bucket(store, parent->buckets, parent->power, child->hash);
    child->collision = *head;
    *head = location(store, child);
}
static int grow_table(kvspace_t *store, key_node_t *parent) {
    unsigned power = parent->power ? parent->power + 1 : 4;
    uint32_t table = allocate_table(store, power);
    if (!table)
        return KVSPACE_BACKEND;
    if (parent->buckets)
        return_block(store, &store->header->free_tables[parent->power], parent->buckets);
    parent->buckets = table;
    parent->power = power;
    for (uint32_t number = parent->first; number; number = node_at(store, number)->next)
        index_child(store, parent, node_at(store, number));
    return KVSPACE_OK;
}
static key_node_t *member(kvspace_t *store, key_node_t *parent, const kvspace_segment_t *segment,
                          bool create, const key_node_t *source) {
    uint32_t shared = source && source->type == KVSPACE_STRING ? source->name.string : 0;
    uint64_t hash = source ? source->hash : (parent->buckets || create ? member_hash(segment) : 0);
    uint32_t number = parent->buckets ? *bucket(store, parent->buckets, parent->power, hash) : parent->first;
    while (number) {
        key_node_t *child = node_at(store, number);
        if ((!parent->buckets || child->hash == hash) && child->type == segment->type) {
            if (shared ? child->name.string == shared :
                name_length(parent, child) == segment->length &&
                !memcmp(name_bytes(store, child), segment->data, segment->length))
                return child;
        }
        number = parent->buckets ? child->collision : child->next;
    }
    if (!create)
        return NULL;
    uint64_t capacity = parent->power ? UINT64_C(1) << parent->power : 6;
    if (parent->children == capacity && grow_table(store, parent))
        return NULL;
    number = allocate_block(store, &store->header->free_nodes, sizeof(key_node_t));
    if (!number)
        return NULL;
    key_node_t *child = node_at(store, number);
    *child = (key_node_t){.parent = location(store, parent), .hash = hash,
                          .binding = {UNBOUND, UNBOUND}, .type = segment->type,
                          .depth = parent->depth + segment->length + 1};
    if (child->type == KVSPACE_STRING) {
        child->name.string = retain_name(store, segment, shared);
        if (!child->name.string) {
            return_block(store, &store->header->free_nodes, number);
            return NULL;
        }
    } else
        memcpy(child->name.scalar, segment->data, segment->length);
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
static uint32_t next_visible(kvspace_t *store, uint32_t number) {
    while (number && !visible(node_at(store, number)))
        number = node_at(store, number)->next;
    return number;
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
    uint32_t number = location(store, node);
    if (parent->buckets) {
        uint32_t *link = bucket(store, parent->buckets, parent->power, node->hash);
        while (*link != number)
            link = &node_at(store, *link)->collision;
        *link = node->collision;
        if (parent->children <= 5) {
            return_block(store, &store->header->free_tables[parent->power], parent->buckets);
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
    if (node->type == KVSPACE_STRING)
        release_name(store, node->name.string);
    return_block(store, &store->header->free_nodes, number);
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
    if (!path || (path->count && !path->segments) || path->count > SIZE_MAX / sizeof(kvspace_segment_t))
        return KVSPACE_INVALID;
    for (uint64_t index = 0; index < path->count; ++index) {
        const kvspace_segment_t *part = path->segments + index;
        if (!part->data || !part->length || part->directory > 1 ||
            (!part->directory && index + 1 < path->count) || (unsigned)part->type >= sizeof scalar_width)
            return KVSPACE_INVALID;
        if (part->type == KVSPACE_STRING) {
            if (part->length > KEY_REGION_RESERVE)
                return KVSPACE_BACKEND;
            if (memchr(part->data, 0, part->length) || memchr(part->data, SEPARATOR, part->length))
                return KVSPACE_INVALID;
        } else if (part->length != scalar_width[part->type] ||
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
                   offset % BLOCK_SIZE || offset > store->header->used - sizeof(key_node_t)))
        return KVSPACE_ANCHOR_INVALID;
    key_node_t *node = node_at(store, offset / BLOCK_SIZE);
    if (anchor && (!__atomic_load_n(&node->anchored, __ATOMIC_RELAXED) || node->depth != anchor->depth))
        return KVSPACE_ANCHOR_INVALID;
    static const char reserved[] = ".kvspace-meta";
    if (offset == ROOT_OFFSET && path->count && path->segments->type == KVSPACE_STRING &&
        path->segments->length == sizeof reserved - 1 && !memcmp(path->segments->data, reserved, sizeof reserved - 1))
        return KVSPACE_INVALID;
    for (uint64_t index = 0; index < path->count; ++index) {
        key_node_t *next = member(store, node, path->segments + index, create, NULL);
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
            uint32_t parent = node->parent, next = node->next;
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
        uint32_t next = next_visible(store, current->first);
        while (!next) {
            if (current == source) {
                status = KVSPACE_OK;
                goto finish;
            }
            next = next_visible(store, current->next);
            current = node_at(store, current->parent);
            destination = node_at(store, destination->parent);
        }
        current = node_at(store, next);
        kvspace_segment_t part = {
            .data = current->type == KVSPACE_STRING ? NULL : current->name.scalar,
            .length = name_length(node_at(store, current->parent), current),
            .type = current->type,
        };
        destination = member(store, destination, &part, true, current);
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
    for (uint32_t number = parent->first; number;) {
        key_node_t *child = node_at(store, number);
        if (text && child->type != KVSPACE_STRING && visible(child))
            return KVSPACE_INVALID;
        for (unsigned kind = 0; kind < 2; ++kind) {
            if (child->binding[kind] == UNBOUND && !(kind && child->live_children))
                continue;
            uint64_t length = name_length(parent, child) + (text && kind);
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
    for (uint32_t number = parent->first; number;) {
        key_node_t *child = node_at(store, number);
        for (unsigned kind = 0; kind < 2; ++kind) {
            if (child->binding[kind] == UNBOUND && !(kind && child->live_children))
                continue;
            uint64_t length = name_length(parent, child);
            if (!text)
                *output++ = (kvspace_segment_t){destination, length, child->type, kind};
            memcpy(destination, name_bytes(store, child), length);
            destination += length;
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
            *anchor = (kvspace_anchor_t){(uint64_t)location(store, node) * BLOCK_SIZE, store->header->list_generation,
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
    if (attributes > UINT16_MAX || body > INT32_MAX - KVSPACE_XVALUE_HEAD_LEN - attributes)
        return KVSPACE_INVALID;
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
