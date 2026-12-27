#include "kvspace_key.h"
#ifdef RECOVERY_TEST_HOOKS
#include "kvspace_recovery.h"
#endif

_Static_assert(offsetof(shared_name_t, bytes) == 12, "shared name header");
static unsigned name_class(uint64_t length) {
    if (length <= KEY_BLOCK_SIZE - offsetof(shared_name_t, bytes))
        return 0;
    uint64_t extra = length + offsetof(shared_name_t, bytes) - KEY_BLOCK_SIZE;
    return extra <= KEY_BLOCK_SIZE ? 5 : 64 - __builtin_clzll(extra - 1);
}
enum { NAME_NODE4, NAME_NODE16, NAME_NODE48, NAME_NODE256 };
#define NAME_LEAF (UINT32_C(1) << 31)
_Static_assert(KEY_REGION_RESERVE / KEY_BLOCK_SIZE <= NAME_LEAF, "name leaf marker");
typedef struct {
    uint64_t depth;
    uint16_t count, kind;
    uint32_t storage[];
} name_branch_t;
static const uint16_t name_capacity[] = {4, 16, 48, 256};
static const uint16_t name_selector_bytes[] = {4, 16, 256, 0};

static uint32_t *name_children(name_branch_t *branch) {
    return branch->storage + name_selector_bytes[branch->kind] / sizeof(uint32_t);
}
static uint32_t allocate_name_branch(kvspace_t *store, unsigned kind, uint64_t depth) {
    size_t bytes = offsetof(name_branch_t, storage) + name_selector_bytes[kind] +
                   sizeof(uint32_t) * name_capacity[kind];
    bytes = (bytes + KEY_BLOCK_SIZE - 1) & ~(size_t)(KEY_BLOCK_SIZE - 1);
    uint32_t number = key_block_allocate(store, &store->header->free_name_branches[kind], bytes);
    if (number) {
        name_branch_t *branch = key_block_at(store, number);
        if (kind >= NAME_NODE48)
            memset(branch, 0, bytes);
        branch->count = 0;
        branch->depth = depth;
        branch->kind = kind;
    }
    return number;
}
static uint8_t name_byte(const uint8_t *bytes, uint64_t length, uint64_t depth) {
    return depth < length ? bytes[depth] : 0;
}
static uint32_t *name_edge(name_branch_t *branch, uint8_t byte) {
    const uint8_t *selectors = (const uint8_t *)branch->storage;
    uint32_t *children = name_children(branch);
    if (branch->kind == NAME_NODE256)
        return children[byte] ? children + byte : NULL;
    if (branch->kind == NAME_NODE48)
        return selectors[byte] ? children + (selectors[byte] - 1) : NULL;
    for (unsigned index = 0; index < branch->count; ++index)
        if (selectors[index] == byte)
            return children + index;
    return NULL;
}
static void add_name_edge(name_branch_t *branch, uint8_t byte, uint32_t child) {
    uint8_t *selectors = (uint8_t *)branch->storage;
    uint32_t *children = name_children(branch);
    unsigned index = branch->count++;
    if (branch->kind == NAME_NODE256) {
        index = byte;
    } else if (branch->kind == NAME_NODE48) {
        index = 0;
        while (children[index])
            ++index;
        selectors[byte] = index + 1;
    } else
        selectors[index] = byte;
    children[index] = child;
}
static uint32_t first_name_child(name_branch_t *branch) {
    uint32_t *children = name_children(branch);
    while (!*children)
        ++children;
    return *children;
}
static bool resize_name_branch(kvspace_t *store, uint32_t *link, unsigned kind) {
    name_branch_t *old = key_block_at(store, *link);
    uint32_t number = allocate_name_branch(store, kind, old->depth);
    if (!number)
        return false;
    name_branch_t *replacement = key_block_at(store, number);
    if (old->kind <= NAME_NODE16) {
        const uint8_t *selectors = (const uint8_t *)old->storage;
        uint32_t *children = name_children(old);
        for (unsigned index = 0; index < old->count; ++index)
            add_name_edge(replacement, selectors[index], children[index]);
    } else {
        for (unsigned byte = 0; byte < 256; ++byte) {
            uint32_t *child = name_edge(old, byte);
            if (child)
                add_name_edge(replacement, byte, *child);
        }
    }
    key_block_release(store, &store->header->free_name_branches[old->kind], *link);
    *link = number;
    return true;
}
typedef struct {
    uint32_t *link;
    uint64_t minimum_depth;
} name_position_t;
static uint32_t find_name(kvspace_t *store, const uint8_t *bytes, uint64_t length, name_position_t *position) {
    uint32_t *link = &store->header->name_root;
    uint64_t minimum_depth = 0;
    while (*link && !(*link & NAME_LEAF)) {
        name_branch_t *branch = key_block_at(store, *link);
        uint32_t *child = name_edge(branch, name_byte(bytes, length, branch->depth));
        if (!child)
            break;
        minimum_depth = branch->depth + 1;
        link = child;
    }
    position->link = link;
    position->minimum_depth = minimum_depth;
    uint32_t number = *link;
    while (number && !(number & NAME_LEAF))
        number = first_name_child(key_block_at(store, number));
    return number & ~NAME_LEAF;
}
static bool insert_name(kvspace_t *store, uint32_t number, const shared_name_t *previous, uint64_t common,
                        name_position_t position) {
    uint32_t *link = common < position.minimum_depth ? &store->header->name_root : position.link;
    uint32_t leaf = number | NAME_LEAF;
    if (!*link) {
        *link = leaf;
        return true;
    }
    const shared_name_t *name = key_block_at(store, number);
    uint8_t byte = name_byte(name->bytes, name->length, common);
    while (!(*link & NAME_LEAF)) {
        name_branch_t *branch = key_block_at(store, *link);
        if (branch->depth > common)
            break;
        if (branch->depth == common) {
            if (branch->count == name_capacity[branch->kind] &&
                !resize_name_branch(store, link, branch->kind + 1))
                return false;
            add_name_edge(key_block_at(store, *link), byte, leaf);
            return true;
        }
        link = name_edge(branch, name->bytes[branch->depth]);
    }
    uint32_t split = allocate_name_branch(store, NAME_NODE4, common);
    if (!split)
        return false;
    name_branch_t *branch = key_block_at(store, split);
    add_name_edge(branch, name_byte(previous->bytes, previous->length, common), *link);
    add_name_edge(branch, byte, leaf);
    *link = split;
    return true;
}
static uint32_t intern_bytes(kvspace_t *store, const uint8_t *bytes, uint64_t length) {
    uint64_t common = 0;
    const shared_name_t *previous = NULL;
    name_position_t position;
    uint32_t number = find_name(store, bytes, length, &position);
    if (number) {
        previous = key_block_at(store, number);
        if ((*position.link & NAME_LEAF) && previous->length == length && !memcmp(previous->bytes, bytes, length))
            return name_tree_retain(store, number);
        uint64_t limit = previous->length < length ? previous->length : length;
        while (limit - common >= sizeof(uint64_t) &&
               !memcmp(previous->bytes + common, bytes + common, sizeof(uint64_t)))
            common += sizeof(uint64_t);
        while (common < limit && previous->bytes[common] == bytes[common])
            ++common;
    }
    unsigned power = name_class(length);
    uint64_t size = KEY_BLOCK_SIZE + (power ? UINT64_C(1) << power : 0);
    number = key_block_allocate(store, &store->header->free_names[power], size);
    if (!number)
        return 0;
    shared_name_t *name = key_block_at(store, number);
    name->length = length;
    name->references = 1;
    memcpy(name->bytes, bytes, length);
    if (!insert_name(store, number, previous, common, position)) {
        key_block_release(store, &store->header->free_names[power], number);
        return 0;
    }
    return number;
}
uint32_t name_tree_intern(kvspace_t *store, const kvspace_segment_t *segment) {
    if (segment->type == KVSPACE_STRING)
        return intern_bytes(store, segment->data, segment->length);
    uint8_t name[ARRAY_HEADER_SIZE + KVSPACE_ARRAY_MAX_COUNT * sizeof(uint64_t)];
    array_header(name, segment->type);
    memcpy(name + ARRAY_HEADER_SIZE, segment->data, segment->length);
    return intern_bytes(store, name, ARRAY_HEADER_SIZE + segment->length);
}
static void remove_name(kvspace_t *store, const shared_name_t *name) {
    uint32_t *link = &store->header->name_root;
    if (*link & NAME_LEAF) {
        *link = 0;
        return;
    }
    for (;;) {
        name_branch_t *branch = key_block_at(store, *link);
        uint8_t byte = name_byte(name->bytes, name->length, branch->depth);
        uint32_t *child = name_edge(branch, byte);
        if (!(*child & NAME_LEAF)) {
            link = child;
            continue;
        }
        uint8_t *selectors = (uint8_t *)branch->storage;
        --branch->count;
        if (branch->kind <= NAME_NODE16) {
            uint32_t *children = name_children(branch);
            selectors[child - children] = selectors[branch->count];
            *child = children[branch->count];
        } else {
            *child = 0;
            if (branch->kind == NAME_NODE48)
                selectors[byte] = 0;
        }
        if (branch->count == 1) {
            uint32_t remaining = first_name_child(branch);
            key_block_release(store, &store->header->free_name_branches[branch->kind], *link);
            *link = remaining;
        } else if (branch->kind && branch->count <= name_capacity[branch->kind - 1] * 3 / 4 &&
                   store->header->free_name_branches[branch->kind - 1]) {
            resize_name_branch(store, link, branch->kind - 1);
        }
        return;
    }
}
void name_tree_release(kvspace_t *store, uint32_t number) {
    shared_name_t *name = key_block_at(store, number);
    if (--name->references)
        return;
    remove_name(store, name);
    key_block_release(store, &store->header->free_names[name_class(name->length)], number);
}
#ifdef RECOVERY_TEST_HOOKS
uint32_t kvspaceTestSharedNameReferences(void *handle, const void *bytes, uint64_t length) {
    kvspace_t *store = handle;
    if (index_enter(store, false))
        return UINT32_MAX;
    name_position_t position;
    uint32_t number = find_name(store, bytes, length, &position);
    shared_name_t *name = key_block_at(store, number);
    uint32_t references = number && name->length == length && !memcmp(name->bytes, bytes, length)
                              ? name->references : 0;
    index_leave(store, false);
    return references;
}
uint32_t kvspaceTestNameReferences(void *handle, const char *text) {
    return kvspaceTestSharedNameReferences(handle, text, strlen(text));
}
#endif
