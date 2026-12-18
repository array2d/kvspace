#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define BLOCKMALLOC_IMPLEMENTATION
#define NESTEDSLOTBOXMALLOC_IMPLEMENTATION
#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include "kvspace_internal.h"
#include "kvspace_key.h"
#include "kvspace_recovery.h"
#include "kvspace_xvalue_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
static size_t kvspace_data_size = VALUE_REGION_SIZE;
static inline void list_generation_bump(kvspace_t *store) {
    __atomic_add_fetch(&store->header->list_generation, 1ull, __ATOMIC_RELEASE);
}
int region_map(shared_memory_region_t *region, size_t size) {
    if (size > region->reserve)
        return -1;
    size_t mapped = __atomic_load_n(&region->mapped, __ATOMIC_ACQUIRE);
    if (size <= mapped)
        return 0;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t start = (mapped + page - 1) & ~(page - 1);
    if (size > start && mmap(region->base + start, size - start, PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_FIXED, region->file_descriptor, (off_t)start) == MAP_FAILED)
        return -1;
    __atomic_store_n(&region->mapped, size, __ATOMIC_RELEASE);
    return 0;
}
static int region_attach(shared_memory_region_t *region, bool create, size_t size,
                         size_t reserve) {
    struct stat stat_result;
    if (create ? ftruncate(region->file_descriptor, (off_t)size) != 0
               : fstat(region->file_descriptor, &stat_result) != 0 || stat_result.st_size < (off_t)size)
        return -1;
    region->reserve = size > reserve ? size : reserve;
    void *mapping = mmap(NULL, region->reserve, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapping == MAP_FAILED)
        return -1;
    region->base = mapping;
    return region_map(region, size);
}
static void region_close(shared_memory_region_t *region) {
    if (region->base)
        munmap(region->base, region->reserve);
    if (region->file_descriptor >= 0)
        close(region->file_descriptor);
}
#ifdef RECOVERY_TEST_HOOKS
void kvspaceTestSetDataSize(size_t data_size) {
    kvspace_data_size = data_size;
}
#endif
int store_sync(kvspace_t *store) {
    size_t art_size = ADAPTIVE_RADIX_TREE_OFFSET +
                      (size_t)__atomic_load_n(&store->header->adaptive_radix_tree_slab_size, __ATOMIC_ACQUIRE);
    if (art_size <= __atomic_load_n(&store->region_adaptive_radix_tree.mapped, __ATOMIC_ACQUIRE))
        return 0;
    pthread_mutex_lock(&store->map_lock);
    int result = region_map(&store->region_adaptive_radix_tree, art_size);
    pthread_mutex_unlock(&store->map_lock);
    return result;
}
static bool value_region_size_valid(size_t data_size) {
    for (uint64_t size = 512; size <= VALUE_REGION_SIZE; size *= 64)
        if (size == data_size)
            return true;
    return false;
}
static kvspace_t *open_shared_memory_store(const char *path, size_t data_size) {
    char head_path[PATH_MAX], data_path[PATH_MAX];
    if (snprintf(head_path, sizeof head_path, "%s.values.head", path) >=
            (int)sizeof head_path ||
        snprintf(data_path, sizeof data_path, "%s.values.body", path) >=
            (int)sizeof data_path) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    kvspace_t *store = calloc(1, sizeof(*store));
    if (!store)
        return NULL;
    if (pthread_mutex_init(&store->map_lock, NULL) != 0) {
        free(store);
        return NULL;
    }
    store->recovery_slot = -1;
    store->region_adaptive_radix_tree.file_descriptor = store->region_header.file_descriptor = store->region_data.file_descriptor = -1;
    bool created = false;
    store->region_adaptive_radix_tree.file_descriptor = open(path, O_RDWR);
    if (store->region_adaptive_radix_tree.file_descriptor < 0) {
        if (!value_region_size_valid(data_size)) {
            errno = EINVAL;
            goto fail;
        }
        store->region_adaptive_radix_tree.file_descriptor = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
        if (store->region_adaptive_radix_tree.file_descriptor < 0)
            goto fail;
        created = true;
    }
    if (flock(store->region_adaptive_radix_tree.file_descriptor, LOCK_EX) != 0)
        goto fail;
    size_t adaptive_radix_tree_slab, allocator_head_size;
    if (created) {
        adaptive_radix_tree_slab = ADAPTIVE_RADIX_TREE_SLAB_INITIAL;
        size_t groups = (data_size + 32767) / 32768;
        allocator_head_size = nestedslotboxmalloc_metadata_size(groups * 1280);
    } else {
        kvspace_header_t temporary;
        if (pread(store->region_adaptive_radix_tree.file_descriptor, &temporary, sizeof temporary, 0) != (ssize_t)sizeof temporary ||
            memcmp(temporary.magic, KVSPACE_MAGIC, sizeof(KVSPACE_MAGIC) - 1) != 0) {
            errno = EINVAL;
            goto fail;
        }
        adaptive_radix_tree_slab = (size_t)temporary.adaptive_radix_tree_slab_size;
        allocator_head_size = (size_t)temporary.allocator_head_size;
        data_size = (size_t)temporary.value_region_size;
    }
    int open_flags = created ? O_RDWR | O_CREAT | O_TRUNC : O_RDWR;
    if (region_attach(&store->region_adaptive_radix_tree, created, ADAPTIVE_RADIX_TREE_OFFSET + adaptive_radix_tree_slab,
                      ADAPTIVE_RADIX_TREE_RESERVE) != 0 ||
        (store->region_header.file_descriptor = open(head_path, open_flags, 0644)) < 0 ||
        region_attach(&store->region_header, created, allocator_head_size, allocator_head_size) != 0 ||
        (store->region_data.file_descriptor = open(data_path, open_flags, 0644)) < 0 ||
        region_attach(&store->region_data, created, data_size, data_size) != 0)
        goto fail;
    store->header = (kvspace_header_t *)store->region_adaptive_radix_tree.base;
    store->adaptive_radix_tree_data = store->region_adaptive_radix_tree.base + ADAPTIVE_RADIX_TREE_OFFSET;
    if (created) {
        memset(store->header, 0, sizeof(*store->header));
        store->header->adaptive_radix_tree_slab_size = adaptive_radix_tree_slab;
        store->header->allocator_head_size = allocator_head_size;
        store->header->value_region_size = data_size;
        initialize_index(store);
        if (nestedslotboxmalloc_initialize(store->region_header.base, allocator_head_size, data_size,
                                           NESTEDSLOTBOXMALLOC_SEPARATE, NESTEDSLOTBOXMALLOC_BIN_PACKING) != 0) {
            errno = EIO;
            goto fail;
        }
        memcpy(store->header->magic, KVSPACE_MAGIC, sizeof(KVSPACE_MAGIC) - 1);
    }
    store->process_id = (uint32_t)getpid();
    store->fork_generation = recovery_fork_generation();
    store->recovery_slot = recovery_register_claim(store);
    if (store->recovery_slot == -2) {
        fprintf(stderr, "kvspace: too many connections, maximum=%d\n", RECOVERY_SLOT_COUNT);
        errno = EMFILE;
        goto fail;
    }
    if (store->recovery_slot == -3) {
        fprintf(stderr, "kvspace: claim_id exhausted: "
                        "rebuild the store\n");
        errno = EOVERFLOW;
        goto fail;
    }
    if (store->recovery_slot < 0) {
        errno = EIO;
        goto fail;
    }
    if (flock(store->region_adaptive_radix_tree.file_descriptor, LOCK_UN) != 0)
        goto fail;
    return store;
fail:
    {
        int saved_errno = errno;
        if (store->recovery_slot >= 0 && store->header)
            recovery_register_release(store);
        region_close(&store->region_adaptive_radix_tree);
        region_close(&store->region_header);
        region_close(&store->region_data);
        pthread_mutex_destroy(&store->map_lock);
        free(store);
        if (created) {
            unlink(path);
            unlink(head_path);
            unlink(data_path);
        }
        errno = saved_errno ? saved_errno : EIO;
    }
    return NULL;
}
static void close_shared_memory_store(kvspace_t *store) {
    recovery_register_release(store);
    region_close(&store->region_adaptive_radix_tree);
    region_close(&store->region_header);
    region_close(&store->region_data);
    pthread_mutex_destroy(&store->map_lock);
    free(store);
}
static int delete_tree_locked(index_locks_t *locks, const char *prefix) {
    subtree_visit_t visit = {.base = prefix, .length = subtree_base_length(prefix, strlen(prefix))};
    int status = visit_subtree_locked(locks, &visit);
    if (visit.changed)
        list_generation_bump(locks->store);
    return status;
}
static int resize_binding(index_locks_t *locks, const key_location_t *location, const char *key,
                          int length, uint64_t body_length, uint64_t attribute_length,
                          uint64_t *out_offset) {
    kvspace_t *store = locks->store;
    if (attribute_length > UINT16_MAX || body_length > INT32_MAX - KVSPACE_XVALUE_HEAD_LEN - attribute_length)
        return KVSPACE_INVALID;
#ifdef RECOVERY_TEST_HOOKS
    if (index_operation_probe && key)
        index_operation_probe(key);
#endif
    uint64_t need = KVSPACE_XVALUE_HEAD_LEN + body_length + attribute_length;
    uint64_t old_header_value = location->node ? adaptive_radix_tree_value_load(location->node) : 0;
    if (ADAPTIVE_RADIX_TREE_VALUE_HAS(old_header_value)) {
        uint64_t offset = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(old_header_value);
        uint64_t old_capacity = nestedslotboxmalloc_allocated_size(store->region_header.base, offset);
        if (need <= old_capacity) {
            storage_write_head(store->region_data.base + offset, body_length, attribute_length);
            *out_offset = offset;
            return KVSPACE_OK;
        }
    }
    uint64_t offset = nestedslotboxmalloc_allocate(store->region_header.base, (size_t)need);
    if (offset == NESTEDSLOTBOXMALLOC_ALLOCATION_FAILURE)
        return KVSPACE_BACKEND;
    memset(store->region_data.base + offset + KVSPACE_XVALUE_HEAD_LEN, 0, (size_t)need - KVSPACE_XVALUE_HEAD_LEN);
    storage_write_head(store->region_data.base + offset, body_length, attribute_length);
    int status = bind_key(locks, location, key, length, ADAPTIVE_RADIX_TREE_VALUE_MAKE(1, offset));
    if (status != KVSPACE_OK) {
        release_value_allocation(store, offset);
        return status;
    }
    if (ADAPTIVE_RADIX_TREE_VALUE_HAS(old_header_value))
        release_value_allocation(store, ADAPTIVE_RADIX_TREE_VALUE_OFFSET(old_header_value));
    else
        list_generation_bump(store);
    *out_offset = offset;
    return KVSPACE_OK;
}
static int free_binding(index_locks_t *locks, const key_location_t *location, const char *key, int length) {
    if (!location->node || !ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(location->node)))
        return KVSPACE_MISSING;
    if (!length || ending_separator(key, (size_t)length) != SEPARATOR_NONE) {
        int status = lock_descendants(locks, location->node);
        if (status)
            return status;
        status = storage_has_children(locks->store, location->node);
        if (status)
            return status;
    }
    unbind_node_locked(locks->store, location->node);
    list_generation_bump(locks->store);
    return KVSPACE_OK;
}
static int copy_binding(index_locks_t *locks, uint64_t source_offset, const key_location_t *destination,
                        const char *key, int length) {
    uint8_t *base = locks->store->region_data.base;
    const kvspaceXvalueHead *source = (const kvspaceXvalueHead *)(base + source_offset);
    uint64_t body = kvspaceXvalueHeadLen(source);
    uint64_t attributes = kvspaceXvalueHeadAttrsLen(source);
    uint64_t offset;
    int status = resize_binding(locks, destination, key, length, body, attributes, &offset);
    if (!status && offset != source_offset)
        memcpy(base + offset + KVSPACE_XVALUE_HEAD_LEN, base + source_offset + KVSPACE_XVALUE_HEAD_LEN,
               (size_t)(body + attributes));
    return status;
}
static int copy_key_locked(index_locks_t *locks, const char *source, int source_length,
                           const char *destination, int destination_length) {
    key_location_t location;
    int status = locate_key(locks, source, source_length, NULL, &location);
    if (status)
        return status;
    uint64_t value = location.node ? adaptive_radix_tree_value_load(location.node) : 0;
    if (!ADAPTIVE_RADIX_TREE_VALUE_HAS(value))
        return KVSPACE_MISSING;
    locks->reading = false;
    status = locate_key(locks, destination, destination_length, NULL, &location);
    return status ? status : copy_binding(locks, ADAPTIVE_RADIX_TREE_VALUE_OFFSET(value),
                                           &location, destination, destination_length);
}
static int copy_tree_locked(index_locks_t *locks, const char *source, const char *destination,
                            size_t source_length, size_t destination_length, keyscan_t *keys) {
    subtree_visit_t visit = {.base = source, .length = source_length, .names = keys};
    int status = visit_subtree_locked(locks, &visit);
    if (status)
        return status;
    locks->reading = false;
    char target[1024];
    memcpy(target, destination, destination_length);
    for (int32_t index = 0; index < keys->count; index++) {
        copy_entry_t *entry = &keys->entries[index];
        const char *suffix = entry->name + source_length;
        size_t suffix_length = strlen(suffix);
        if (destination_length + suffix_length >= sizeof target)
            return KVSPACE_INVALID;
        memcpy(target + destination_length, suffix, suffix_length + 1);
        int length = validated_key_length(target, NULL);
        if (length < 0)
            return length;
        key_location_t location;
        status = locate_key(locks, target, length, NULL, &location);
        if (status)
            return status;
        if (!location.node) {
            status = bind_key(locks, &location, target, length, 0);
            if (status)
                return status;
            status = locate_key(locks, target, length, NULL, &location);
            if (status)
                return status;
        }
        entry->destination = location.node;
    }
    status = delete_tree_locked(locks, destination);
    for (int32_t index = 0; !status && index < keys->count; index++) {
        copy_entry_t *entry = &keys->entries[index];
        key_location_t location = {.node = current_node(locks->store, entry->destination)};
        status = copy_binding(locks, entry->source_offset, &location, NULL, 0);
    }
    return status;
}
static int kvspace_data_source_name_path(const char *data_source_name, char *out, size_t out_size) {
    if (!data_source_name)
        return -1;
    const char *separator = strstr(data_source_name, "://");
    if (!separator || separator - data_source_name != 3 || strncmp(data_source_name, "shm", 3) != 0)
        return -1;
    int written = snprintf(out, out_size, "%s", separator + 3);
    return written > 0 && (size_t)written < out_size ? 0 : -1;
}
KVSPACE_PUBLIC void *kvspaceConnect(const char *data_source_name) {
    int entry_errno = errno;
    char path[1024];
    if (kvspace_data_source_name_path(data_source_name, path, sizeof path) != 0) {
        errno = EINVAL;
        return NULL;
    }
    errno = 0;
    void *handle = (void *)open_shared_memory_store(path, kvspace_data_size);
    if (handle != NULL) {
        errno = entry_errno;
        return handle;
    }
    if (errno == 0)
        errno = EIO;
    return NULL;
}
KVSPACE_PUBLIC void kvspaceClose(void *handle) {
    close_shared_memory_store((kvspace_t *)handle);
}
KVSPACE_PUBLIC uint8_t *kvspaceXvalueInProcessAddress(void *handle) {
    return ((kvspace_t *)handle)->region_data.base;
}
KVSPACE_PUBLIC int kvspaceResolveOffset(void *handle, const char *key,
                                 const kvspace_anchor_t *anchor,
                                 uint64_t *out_value_offset) {
    kvspace_t *store = (kvspace_t *)handle;
    *out_value_offset = 0;
    return resolve_anchor(store, key, anchor, out_value_offset);
}
KVSPACE_PUBLIC int kvspaceAnchorOf(void *handle, const char *directory_key,
                                   kvspace_anchor_t *out_anchor) {
    kvspace_t *store = (kvspace_t *)handle;
    return anchor_of_key(store, directory_key, out_anchor);
}
KVSPACE_PUBLIC int kvspaceRealloc(void *handle, const char *key, const kvspace_anchor_t *anchor,
                                 uint64_t body_length, uint64_t attribute_length, uint64_t *out_value_offset) {
    kvspace_t *store = handle;
    *out_value_offset = 0;
    int length = validated_key_length(key, anchor);
    if (length < 0)
        return length;
    index_locks_t locks;
    int status;
    do {
        begin_index_operation(&locks, store);
        key_location_t location;
        status = locate_key(&locks, key, length, anchor, &location);
        if (!status)
            status = resize_binding(&locks, &location, key, length, body_length, attribute_length, out_value_offset);
    } while (end_index_operation(&locks));
    return status;
}
KVSPACE_PUBLIC int kvspaceFree(void *handle, const char *key, const kvspace_anchor_t *anchor) {
    int length = validated_key_length(key, anchor);
    if (length < 0)
        return length;
    index_locks_t locks;
    int status;
    do {
        begin_index_operation(&locks, handle);
        key_location_t location;
        status = locate_key(&locks, key, length, anchor, &location);
        if (!status)
            status = free_binding(&locks, &location, key, length);
    } while (end_index_operation(&locks));
    return status;
}
KVSPACE_PUBLIC int kvspaceCp(void *handle, const char *source, const char *destination) {
    int source_length = validated_key_length(source, NULL);
    int destination_length = validated_key_length(destination, NULL);
    if (source_length < 0 || destination_length < 0)
        return KVSPACE_INVALID;
    index_locks_t locks;
    int status;
    do {
        begin_index_read(&locks, handle);
        status = copy_key_locked(&locks, source, source_length, destination, destination_length);
    } while (end_index_operation(&locks));
    return status;
}
KVSPACE_PUBLIC int kvspaceMkindex(void *handle, const char *key) {
    int length = validated_key_length(key, NULL);
    if (length < 0 || !storage_is_index_key(key))
        return KVSPACE_INVALID;
    index_locks_t locks;
    int status;
    do {
        begin_index_operation(&locks, handle);
        key_location_t location;
        status = locate_key(&locks, key, length, NULL, &location);
        if (!status && (!location.node || !ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(location.node)))) {
            uint64_t offset;
            status = resize_binding(&locks, &location, key, length, 0, 0, &offset);
        }
    } while (end_index_operation(&locks));
    return status;
}
KVSPACE_PUBLIC int kvspaceDeltree(void *handle, const char *key) {
    if (!key_text_valid(key))
        return KVSPACE_INVALID;
    index_locks_t locks;
    int status;
    do {
        begin_index_operation(&locks, handle);
        status = delete_tree_locked(&locks, key);
    } while (end_index_operation(&locks));
    return status;
}
KVSPACE_PUBLIC int kvspaceCpdir(void *handle, const char *source, const char *destination) {
    if (!key_text_valid(source) || !key_text_valid(destination))
        return KVSPACE_INVALID;
    size_t source_length = subtree_base_length(source, strlen(source));
    size_t destination_length = subtree_base_length(destination, strlen(destination));
    if (source_length == destination_length && !memcmp(source, destination, source_length))
        return KVSPACE_OK;
    if (subtree_key(source, source_length, destination) || subtree_key(destination, destination_length, source))
        return KVSPACE_INVALID;
    index_locks_t locks;
    int status;
    do {
        begin_index_read(&locks, handle);
        keyscan_t keys = {0};
        status = copy_tree_locked(&locks, source, destination, source_length, destination_length, &keys);
        keyscan_free(&keys);
    } while (end_index_operation(&locks));
    return status;
}
KVSPACE_PUBLIC int kvspaceListlen(void *handle, const char *key,
                                  int64_t *out_count,
                                  uint32_t *out_max_name_length) {
    kvspace_t *store = (kvspace_t *)handle;
    *out_count = 0;
    *out_max_name_length = 0;
    return listlen_key(store, key, out_count, out_max_name_length);
}
KVSPACE_PUBLIC int kvspaceList(void *handle, const char *key, char *out_names,
                               uint32_t out_capacity, uint32_t *out_length,
                               uint32_t *out_count, uint64_t *out_generation) {
    kvspace_t *store = (kvspace_t *)handle;
    return list_names_raw(store, key, out_names, out_capacity,
                          out_length, out_count, out_generation);
}
