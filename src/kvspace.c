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
    size_t required = KEY_REGION_OFFSET +
                      (size_t)__atomic_load_n(&store->header->key_region_size, __ATOMIC_ACQUIRE);
    if (required <= __atomic_load_n(&store->region_keys.mapped, __ATOMIC_ACQUIRE))
        return 0;
    pthread_mutex_lock(&store->local_state_lock);
    int result = region_map(&store->region_keys, required);
    pthread_mutex_unlock(&store->local_state_lock);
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
    if (pthread_mutex_init(&store->local_state_lock, NULL) != 0) {
        pthread_mutex_destroy(&store->local_write_lock);
        free(store);
        return NULL;
    }
    store->locks_initialized = 1;
    store->recovery_slot = -1;
    store->region_keys.file_descriptor = store->region_header.file_descriptor = store->region_data.file_descriptor = -1;
    bool created = false;
    store->region_keys.file_descriptor = open(path, O_RDWR);
    if (store->region_keys.file_descriptor < 0) {
        if (!value_region_size_valid(data_size)) {
            errno = EINVAL;
            goto fail;
        }
        store->region_keys.file_descriptor = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
        if (store->region_keys.file_descriptor < 0)
            goto fail;
        created = true;
    }
    if (flock(store->region_keys.file_descriptor, LOCK_EX) != 0)
        goto fail;
    size_t key_region_size, allocator_head_size;
    if (created) {
        key_region_size = KEY_REGION_SLAB_INITIAL;
        size_t groups = (data_size + 32767) / 32768;
        allocator_head_size = nestedslotboxmalloc_metadata_size(groups * 1280);
    } else {
        kvspace_header_t temporary;
        if (pread(store->region_keys.file_descriptor, &temporary, sizeof temporary, 0) != (ssize_t)sizeof temporary ||
            memcmp(temporary.magic, KVSPACE_MAGIC, sizeof(KVSPACE_MAGIC) - 1) != 0) {
            errno = EINVAL;
            goto fail;
        }
        key_region_size = (size_t)temporary.key_region_size;
        allocator_head_size = (size_t)temporary.allocator_head_size;
        data_size = (size_t)temporary.value_region_size;
    }
    int open_flags = created ? O_RDWR | O_CREAT | O_TRUNC : O_RDWR;
    if (region_attach(&store->region_keys, created, KEY_REGION_OFFSET + key_region_size,
                      KEY_REGION_RESERVE) != 0 ||
        (store->region_header.file_descriptor = open(head_path, open_flags, 0644)) < 0 ||
        region_attach(&store->region_header, created, allocator_head_size, allocator_head_size) != 0 ||
        (store->region_data.file_descriptor = open(data_path, open_flags, 0644)) < 0 ||
        region_attach(&store->region_data, created, data_size, data_size) != 0)
        goto fail;
    store->header = (kvspace_header_t *)store->region_keys.base;
    store->keys = store->region_keys.base + KEY_REGION_OFFSET;
    if (created) {
        memset(store->header, 0, sizeof(*store->header));
        store->header->key_region_size = key_region_size;
        store->header->allocator_head_size = allocator_head_size;
        store->header->value_region_size = data_size;
        if (nestedslotboxmalloc_initialize(store->region_header.base, allocator_head_size, data_size,
                                           NESTEDSLOTBOXMALLOC_SEPARATE, NESTEDSLOTBOXMALLOC_BIN_PACKING) != 0 ||
            initialize_index(store) != KVSPACE_OK) {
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
    if (flock(store->region_keys.file_descriptor, LOCK_UN) != 0)
        goto fail;
    return store;
fail:
    {
        int saved_errno = errno;
        if (store->recovery_slot >= 0 && store->header)
            recovery_register_release(store);
        region_close(&store->region_keys);
        region_close(&store->region_header);
        region_close(&store->region_data);
        if (store->locks_initialized) {
            pthread_mutex_destroy(&store->local_state_lock);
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
    close_resource_extensions(store);
    recovery_register_release(store);
    region_close(&store->region_keys);
    region_close(&store->region_header);
    region_close(&store->region_data);
    if (store->locks_initialized) {
        pthread_mutex_destroy(&store->local_state_lock);
        pthread_mutex_destroy(&store->local_write_lock);
    }
    free(store);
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
