#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define BLOCKMALLOC_IMPLEMENTATION
#define NESTEDSLOTBOXMALLOC_IMPLEMENTATION
#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include "kvspace_internal.h"
#include "device_exchange.h"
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
static uint8_t *storage_data_base(kvspace_t *store);
static int realloc_key_locked(kvspace_t *store, const char *key, int length, const kvspace_anchor_t *anchor,
                              uint64_t body_length,
                              uint64_t attribute_length, const device_descriptor_t *device,
                              const void *attributes, uint64_t *out_offset);
static inline void list_generation_bump(kvspace_t *store) {
    __atomic_add_fetch(&store->header->list_generation, 1ull, __ATOMIC_RELEASE);
}
int region_map(shared_memory_region_t *region, size_t size) {
    if (size > region->reserve)
        return -1;
    if (size <= __atomic_load_n(&region->mapped, __ATOMIC_ACQUIRE))
        return 0;
    if (mmap(region->base, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
             region->file_descriptor, 0) == MAP_FAILED)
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
    if (pthread_mutex_init(&store->local_write_lock, NULL) != 0) {
        free(store);
        return NULL;
    }
    if (pthread_mutex_init(&store->map_lock, NULL) != 0) {
        pthread_mutex_destroy(&store->local_write_lock);
        free(store);
        return NULL;
    }
    store->locks_initialized = 1;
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
        store->header->adaptive_radix_tree_root = -1;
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
        fprintf(stderr, "kvspace: claim_id exhausted (2^30 opens): "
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
        if (store->locks_initialized) {
            pthread_mutex_destroy(&store->map_lock);
            pthread_mutex_destroy(&store->local_write_lock);
        }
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
#ifdef __linux__
    device_exchange_close(store);
#endif
    recovery_register_release(store);
    region_close(&store->region_adaptive_radix_tree);
    region_close(&store->region_header);
    region_close(&store->region_data);
    if (store->locks_initialized) {
        pthread_mutex_destroy(&store->map_lock);
        pthread_mutex_destroy(&store->local_write_lock);
    }
    free(store);
}
static int delete_tree_locked(kvspace_t *store, const char *prefix) {
    if (store_sync(store) != 0)
        return KVSPACE_BACKEND;
    subtree_visit_t visit = {.base = prefix, .length = subtree_base_length(prefix, strlen(prefix))};
    structure_seq_begin(store);
    int result = visit_subtree_locked(store, &visit);
    if (visit.changed)
        list_generation_bump(store);
    structure_seq_end(store);
    return result == 0 ? KVSPACE_OK : KVSPACE_BACKEND;
}
static int read_wire_locked(kvspace_t *store, const char *key, const uint8_t **out,
                            uint64_t *out_length) {
    uint64_t offset = 0;
    int status = resolve_root_locked(store, key, &offset);
    if (status != KVSPACE_OK)
        return status;
    uint8_t *base = storage_data_base(store);
    if (!base)
        return KVSPACE_BACKEND;
    const uint8_t *wire = base + offset;
    const kvspaceXvalueHead *head = (const kvspaceXvalueHead *)(const void *)wire;
    uint64_t total = kvspaceXvalueHeadTotalLen(head);
    if (total < KVSPACE_XVALUE_HEAD_LEN)
        return KVSPACE_BACKEND;
    *out = wire;
    *out_length = total;
    return KVSPACE_OK;
}
static int write_wire_locked(kvspace_t *store, const char *key, const uint8_t *wire,
                             uint64_t length) {
    if (length < KVSPACE_XVALUE_HEAD_LEN)
        return KVSPACE_INVALID;
    const kvspaceXvalueHead *head = (const kvspaceXvalueHead *)(const void *)wire;
    uint64_t body = kvspaceXvalueHeadLen(head);
    uint64_t attributes = kvspaceXvalueHeadAttrsLen(head);
    if (KVSPACE_XVALUE_HEAD_LEN + body + attributes != length)
        return KVSPACE_INVALID;
    uint64_t offset = 0;
    int status = realloc_key_locked(store, key, (int)strlen(key), NULL, body, attributes, NULL, NULL, &offset);
    if (status != KVSPACE_OK)
        return status;
    uint8_t *base = storage_data_base(store);
    if (!base)
        return KVSPACE_BACKEND;
    uint8_t *destination = base + offset;
    memcpy(destination + KVSPACE_XVALUE_HEAD_LEN, wire + KVSPACE_XVALUE_HEAD_LEN, (size_t)body);
    if (attributes)
        memcpy(destination + KVSPACE_XVALUE_HEAD_LEN + body,
               wire + KVSPACE_XVALUE_HEAD_LEN + body, (size_t)attributes);
    return KVSPACE_OK;
}
static int copy_key_locked(kvspace_t *store, const char *source, const char *destination) {
    if (!key_text_valid(source) || !key_text_valid(destination))
        return KVSPACE_INVALID;
    const uint8_t *raw = NULL;
    uint64_t raw_length = 0;
    int status = read_wire_locked(store, source, &raw, &raw_length);
    if (status != KVSPACE_OK)
        return status;
    if (raw[offsetof(kvspaceXvalueHead, body_storage)] != KVSPACE_BODY_INLINE)
        return KVSPACE_STORAGE_MISMATCH;
    uint8_t *temporary = malloc((size_t)raw_length);
    if (!temporary)
        return KVSPACE_BACKEND;
    memcpy(temporary, raw, (size_t)raw_length);
    status = write_wire_locked(store, destination, temporary, raw_length);
    free(temporary);
    return status;
}
static int copy_tree_locked(kvspace_t *store, const char *source, const char *destination) {
    if (!key_text_valid(source) || !key_text_valid(destination))
        return KVSPACE_INVALID;
    if (store_sync(store) != 0)
        return KVSPACE_BACKEND;
    size_t source_length = strlen(source);
    size_t destination_length = strlen(destination);
    size_t source_base_length = subtree_base_length(source, source_length);
    size_t destination_base_length = subtree_base_length(destination, destination_length);
    char source_base[1024], destination_base[1024];
    if (source_base_length)
        memcpy(source_base, source, source_base_length);
    source_base[source_base_length] = 0;
    if (destination_base_length)
        memcpy(destination_base, destination, destination_base_length);
    destination_base[destination_base_length] = 0;
    if (source_base_length == destination_base_length &&
        memcmp(source_base, destination_base, source_base_length) == 0)
        return KVSPACE_OK;
    if (subtree_key(source_base, source_base_length, destination_base) ||
        subtree_key(destination_base, destination_base_length, source_base))
        return KVSPACE_INVALID;
    keyscan_t keys = {0};
    subtree_visit_t visit = {.base = source_base, .length = source_base_length, .names = &keys, .require_inline = true};
    subtree_visit_t target_visit = {.base = destination_base, .length = destination_base_length, .require_inline = true};
    if (visit_subtree_locked(store, &visit) != 0 || visit_subtree_locked(store, &target_visit) != 0) {
        keyscan_free(&keys);
        return visit.device_found || target_visit.device_found ? KVSPACE_STORAGE_MISMATCH : KVSPACE_BACKEND;
    }
    char target[1024];
    for (int32_t i = 0; i < keys.count; i++) {
        const char *key = keys.keys[i];
        const char *suffix = key + source_base_length;
        size_t suffix_length = strlen(suffix);
        if (destination_base_length + suffix_length >= sizeof target) {
            keyscan_free(&keys);
            return KVSPACE_INVALID;
        }
        memcpy(target, destination_base, destination_base_length);
        memcpy(target + destination_base_length, suffix, suffix_length + 1);
        if (!key_text_valid(target)) {
            keyscan_free(&keys);
            return KVSPACE_INVALID;
        }
    }
    int status = delete_tree_locked(store, destination);
    if (status != KVSPACE_OK) {
        keyscan_free(&keys);
        return status;
    }
    for (int32_t i = 0; i < keys.count; i++) {
        const char *key = keys.keys[i];
        const char *suffix = key + source_base_length;
        size_t suffix_length = strlen(suffix);
        memcpy(target, destination_base, destination_base_length);
        memcpy(target + destination_base_length, suffix, suffix_length + 1);
        status = copy_key_locked(store, key, target);
        if (status != KVSPACE_OK) {
            keyscan_free(&keys);
            return status;
        }
    }
    keyscan_free(&keys);
    return KVSPACE_OK;
}
static uint8_t *storage_data_base(kvspace_t *store) {
    return store->region_data.base;
}
static int realloc_key_locked(kvspace_t *store, const char *key, int length, const kvspace_anchor_t *anchor,
                              uint64_t body_length, uint64_t attribute_length,
                              const device_descriptor_t *device, const void *attributes,
                              uint64_t *out_offset) {
    *out_offset = 0;
    if (attribute_length > UINT16_MAX)
        return KVSPACE_INVALID;
    uint64_t need = KVSPACE_XVALUE_HEAD_LEN + body_length;
    if (need < body_length || need > UINT64_MAX - attribute_length)
        return KVSPACE_INVALID;
    need += attribute_length;
    if (need > INT32_MAX)
        return KVSPACE_INVALID;
    key_location_t location;
    int status = locate_key(store, key, length, anchor, &location);
    if (status != KVSPACE_OK)
        return status;
    uint64_t old_header_value = location.node ? adaptive_radix_tree_value_load(location.node) : 0;
    if (ADAPTIVE_RADIX_TREE_VALUE_HAS(old_header_value)) {
        uint64_t offset = ADAPTIVE_RADIX_TREE_VALUE_OFFSET(old_header_value);
        if (device)
            return KVSPACE_EXISTS;
        const kvspaceXvalueHead *head = (const void *)(store->region_data.base + offset);
        if (head->body_storage != KVSPACE_BODY_INLINE)
            return KVSPACE_STORAGE_MISMATCH;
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
    uint8_t *wire = store->region_data.base + offset;
    storage_write_head(wire, body_length, attribute_length);
    if (device) {
        wire[offsetof(kvspaceXvalueHead, body_storage)] = KVSPACE_BODY_CUDA;
        memcpy(wire + KVSPACE_XVALUE_HEAD_LEN, device, sizeof *device);
        if (attribute_length)
            memcpy(wire + KVSPACE_XVALUE_HEAD_LEN + body_length, attributes, attribute_length);
        uint64_t effective_length;
        if (kvspaceXvalueHeadEffectiveLen(wire, need, &effective_length)) {
            release_value_allocation(store, offset);
            return KVSPACE_INVALID;
        }
    }
    structure_seq_begin(store);
    status = bind_key(store, &location, key, length, offset);
    if (status != KVSPACE_OK) {
        structure_seq_end(store);
        release_value_allocation(store, offset);
        return status;
    }
    if (ADAPTIVE_RADIX_TREE_VALUE_HAS(old_header_value))
        release_value_allocation(store, ADAPTIVE_RADIX_TREE_VALUE_OFFSET(old_header_value));
    else
        list_generation_bump(store);
    structure_seq_end(store);
    *out_offset = offset;
    return KVSPACE_OK;
}
static int free_key_locked(kvspace_t *store, const char *key, int length, const kvspace_anchor_t *anchor) {
    key_location_t location;
    int status = locate_key(store, key, length, anchor, &location);
    if (status != KVSPACE_OK)
        return status;
    if (!location.node || !ADAPTIVE_RADIX_TREE_VALUE_HAS(adaptive_radix_tree_value_load(location.node)))
        return KVSPACE_MISSING;
    if (!length || ending_separator(key, (size_t)length) != SEPARATOR_NONE) {
        status = storage_has_children(store, location.node);
        if (status != KVSPACE_OK)
            return status;
    }
    structure_seq_begin(store);
    status = unbind_node_locked(store, location.node);
    if (status == KVSPACE_OK)
        list_generation_bump(store);
    structure_seq_end(store);
    return status;
}
#ifdef __linux__
void device_unpublish(kvspace_t *store, const char *key, const device_descriptor_t *body) {
    if (store_write_lock(store) != 0)
        return;
    const uint8_t *wire;
    uint64_t length;
    if (read_wire_locked(store, key, &wire, &length) == KVSPACE_OK &&
        wire[offsetof(kvspaceXvalueHead, body_storage)] == KVSPACE_BODY_CUDA &&
        !memcmp(wire + KVSPACE_XVALUE_HEAD_LEN, body, sizeof *body))
        free_key_locked(store, key, (int)strlen(key), NULL);
    store_write_unlock(store);
}

int device_publish(kvspace_t *store, const char *key, int descriptor, device_descriptor_t *body,
                   const void *attributes, uint16_t attributes_length) {
    if (!key_text_valid(key) || storage_is_index_key(key))
        return KVSPACE_INVALID;
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    int status = device_exchange_register(store, key, descriptor, body);
    if (status == KVSPACE_OK) {
        uint64_t offset;
        status = realloc_key_locked(store, key, (int)strlen(key), NULL, sizeof *body, attributes_length, body, attributes, &offset);
        if (status != KVSPACE_OK)
            device_exchange_remove(body);
    }
    store_write_unlock(store);
    return status;
}

int device_acquire(kvspace_t *store, const char *key, device_descriptor_t *body, int *descriptor) {
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    const uint8_t *wire;
    uint64_t length;
    int status = read_wire_locked(store, key, &wire, &length);
    if (status == KVSPACE_OK) {
        const kvspaceXvalueHead *head = (const void *)wire;
        if (head->body_storage != KVSPACE_BODY_CUDA)
            status = KVSPACE_STORAGE_MISMATCH;
        else
            memcpy(body, wire + KVSPACE_XVALUE_HEAD_LEN, sizeof *body);
    }
    store_write_unlock(store);
    return status == KVSPACE_OK ? device_exchange_open(body, descriptor) : status;
}
#endif
static int makeindex_key_locked(kvspace_t *store, const char *key) {
    if (!key_text_valid(key))
        return KVSPACE_INVALID;
    if (!storage_is_index_key(key))
        return KVSPACE_INVALID;
    uint64_t offset = 0;
    int return_code = resolve_root_locked(store, key, &offset);
    if (return_code == KVSPACE_OK)
        return KVSPACE_OK;
    if (return_code != KVSPACE_MISSING)
        return return_code;
    return realloc_key_locked(store, key, (int)strlen(key), NULL, 0, 0, NULL, NULL, &offset);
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
    return storage_data_base((kvspace_t *)handle);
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
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    int status = realloc_key_locked(store, key, length, anchor, body_length, attribute_length, NULL, NULL, out_value_offset);
    store_write_unlock(store);
    return status;
}
KVSPACE_PUBLIC int kvspaceFree(void *handle, const char *key, const kvspace_anchor_t *anchor) {
    kvspace_t *store = handle;
    int length = validated_key_length(key, anchor);
    if (length < 0)
        return length;
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    int status = free_key_locked(store, key, length, anchor);
    store_write_unlock(store);
    return status;
}
KVSPACE_PUBLIC int kvspaceCp(void *handle, const char *old_key,
                             const char *new_key) {
    kvspace_t *store = (kvspace_t *)handle;
    if (!key_text_valid(old_key) || !key_text_valid(new_key))
        return KVSPACE_INVALID;
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    int status = copy_key_locked(store, old_key, new_key);
    store_write_unlock(store);
    return status;
}
KVSPACE_PUBLIC int kvspaceMkindex(void *handle, const char *key) {
    kvspace_t *store = (kvspace_t *)handle;
    if (!key_text_valid(key) || !storage_is_index_key(key))
        return KVSPACE_INVALID;
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    int status = makeindex_key_locked(store, key);
    store_write_unlock(store);
    return status;
}
KVSPACE_PUBLIC int kvspaceDeltree(void *handle, const char *key) {
    kvspace_t *store = (kvspace_t *)handle;
    if (!key_text_valid(key))
        return KVSPACE_INVALID;
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    int status = delete_tree_locked(store, key);
    store_write_unlock(store);
    return status;
}
KVSPACE_PUBLIC int kvspaceCpdir(void *handle, const char *source_key,
                                const char *destination_key) {
    kvspace_t *store = (kvspace_t *)handle;
    if (!key_text_valid(source_key) || !key_text_valid(destination_key))
        return KVSPACE_INVALID;
    if (store_write_lock(store) != 0)
        return KVSPACE_BACKEND;
    int status = copy_tree_locked(store, source_key, destination_key);
    store_write_unlock(store);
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
