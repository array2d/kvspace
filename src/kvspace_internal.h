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
#define KVSPACE_MAGIC "kvspace-shared"
#define ADAPTIVE_RADIX_TREE_PREFIX_MAX 10
#define ADAPTIVE_RADIX_TREE_BLOCK_SIZE 112
#define ADAPTIVE_RADIX_TREE_SLAB_INITIAL (64UL * 1024 * 1024)
#define ADAPTIVE_RADIX_TREE_RESERVE (1ULL << 36)
#define VALUE_REGION_SIZE (1ULL << 39)
#define MINIMUM_HOLE_PUNCH_SIZE (64UL * 1024)
#define RECOVERY_SLOT_COUNT 64
#define INDEX_READER_COUNT 63
#define INDEX_WRITER (UINT64_C(1) << INDEX_READER_COUNT)
typedef struct {
    uint32_t process_id;
    uint32_t claim_id;
    uint64_t start_time;
} recovery_slot_t;
typedef struct {
    char magic[sizeof(KVSPACE_MAGIC)];
    uint64_t adaptive_radix_tree_slab_size, allocator_head_size, value_region_size;
    uint64_t index_units_used;
    int32_t adaptive_radix_tree_root;
    uint64_t growth_owner;
    uint64_t list_generation;
    uint32_t claim_sequence;
    recovery_slot_t slots[RECOVERY_SLOT_COUNT];
    uint32_t readers[INDEX_READER_COUNT];
} kvspace_header_t;
#define ADAPTIVE_RADIX_TREE_OFFSET sizeof(kvspace_header_t)
#define INDEX_UNIT_BYTES 112ULL
#define INDEX_FIRST_OFFSET 8ULL
_Static_assert(ADAPTIVE_RADIX_TREE_RESERVE / INDEX_UNIT_BYTES <= INT32_MAX, "index exceeds node number range");
_Static_assert(INDEX_UNIT_BYTES >= ADAPTIVE_RADIX_TREE_BLOCK_SIZE, "small nodes must fit one unit");
typedef struct {
    int file_descriptor;
    uint8_t *base;
    size_t mapped;
    size_t reserve;
} shared_memory_region_t;
struct kvspace {
    shared_memory_region_t region_adaptive_radix_tree, region_header, region_data;
    kvspace_header_t *header;
    int recovery_slot;
    uint32_t process_id;
    uint32_t fork_generation;
    pthread_mutex_t map_lock;
    uint8_t *adaptive_radix_tree_data;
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
#endif
