#ifndef KVSPACE_INTERNAL_H
#define KVSPACE_INTERNAL_H
#include <nestedslotboxmalloc/nestedslotboxmalloc.h>
#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef struct kvspace kvspace_t;
#define KVSPACE_MAGIC "kvspace-bindings"
#define KEY_REGION_SLAB_INITIAL (64UL * 1024 * 1024)
#define KEY_REGION_RESERVE (1ULL << 36)
#define VALUE_REGION_SIZE (1ULL << 39)
#define MINIMUM_HOLE_PUNCH_SIZE (64UL * 1024)
#define RECOVERY_SLOT_COUNT 64
typedef struct {
    uint32_t process_id;
    uint32_t claim_id;
    uint64_t start_time;
    uint64_t readers;
} recovery_slot_t;
#define MAXIMUM_WRITE_CLAIM ((1u << 30) - 1u)
#define WRITE_LOCK_STATE(metadata) ((uint32_t)((metadata) & 3u))
#define WRITE_LOCK_CLAIM(metadata) ((uint32_t)((metadata) >> 2))
#define WRITE_LOCK_MAKE(state,claim_id) ((((uint32_t)(claim_id)) << 2) | (uint32_t)(state))
typedef struct {
    uint32_t phase, node;
    uint64_t previous, replacement, previous_offset, replacement_offset;
    uint64_t generation, parent_update;
    uint32_t body_length;
    uint16_t attribute_length;
    uint8_t directory, operation;
} resource_change_t;
typedef struct {
    char magic[sizeof(KVSPACE_MAGIC)];
    uint64_t key_region_size, allocator_head_size, value_region_size;
    uint64_t used;
    uint32_t free_nodes, free_names[37], free_tables[32];
    uint32_t name_root, free_name_branches[4];
    uint32_t write_lock;
    uint64_t list_generation;
    uint32_t claim_sequence, slot_limit;
    recovery_slot_t slots[RECOVERY_SLOT_COUNT];
    uint32_t resource_index;
    resource_change_t resource_change;
} kvspace_header_t;
#define KEY_REGION_OFFSET ((sizeof(kvspace_header_t) + 127u) & ~(size_t)127u)
typedef struct {
    int file_descriptor;
    uint8_t *base;
    size_t mapped;
    size_t reserve;
} shared_memory_region_t;
struct kvspace {
    shared_memory_region_t region_keys, region_header, region_data;
    kvspace_header_t *header;
    int recovery_slot;
    uint32_t process_id;
    uint32_t fork_generation;
    pthread_mutex_t local_write_lock;
    pthread_mutex_t local_state_lock;
    struct resource_extension *extensions;
    uint32_t locks_initialized;
    uint8_t *keys;
};
static inline void kvspace_cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    (void)0;
#endif
}
int store_sync(kvspace_t *store);
int region_map(shared_memory_region_t *region, size_t size);
void recover_resource_change(kvspace_t *store);
void close_resource_extensions(kvspace_t *store);
#endif
