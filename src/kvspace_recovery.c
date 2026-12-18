#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kvspace_recovery.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/file.h>
#include <unistd.h>
static uint32_t g_fork_generation;
static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;
static void recovery_atfork_child(void) {
    __atomic_add_fetch(&g_fork_generation, 1u, __ATOMIC_ACQ_REL);
}
static void recovery_atfork_install(void) {
    (void)pthread_atfork(NULL, NULL, recovery_atfork_child);
}
uint32_t recovery_fork_generation(void) {
    (void)pthread_once(&g_atfork_once, recovery_atfork_install);
    return __atomic_load_n(&g_fork_generation, __ATOMIC_ACQUIRE);
}
static inline bool recovery_fork_mismatch(const kvspace_t *store) {
    return store->fork_generation != __atomic_load_n(&g_fork_generation, __ATOMIC_ACQUIRE);
}
static int recovery_process_start_time(uint32_t process_id, uint64_t *out) {
#if defined(__linux__)
    char path[64];
    if (snprintf(path, sizeof path, "/proc/%u/stat", process_id) >= (int)sizeof path)
        return 2;
    FILE *file = fopen(path, "r");
    if (!file)
        return errno == ENOENT ? 1 : 2;
    char buffer[1024];
    size_t bytes_read = fread(buffer, 1, sizeof buffer - 1, file);
    fclose(file);
    if (!bytes_read)
        return 2;
    buffer[bytes_read] = 0;
    char *closing_parenthesis = strrchr(buffer, ')');
    if (!closing_parenthesis)
        return 2;
    char *scan_pointer = closing_parenthesis + 1;
    int field = 3;
    while (*scan_pointer) {
        while (*scan_pointer == ' ')
            scan_pointer++;
        if (!*scan_pointer)
            break;
        if (field == 3 && (*scan_pointer == 'Z' || *scan_pointer == 'X'))
            return 1;
        if (field == 22) {
            *out = strtoull(scan_pointer, NULL, 10);
            return 0;
        }
        while (*scan_pointer && *scan_pointer != ' ')
            scan_pointer++;
        field++;
    }
    return 2;
#else
    (void)out;
    if (process_id == 0)
        return 1;
    if (kill((pid_t)process_id, 0) != 0 && errno == ESRCH)
        return 1;
    return 2;
#endif
}
static bool recovery_slot_alive(const recovery_slot_t *slot) {
    uint64_t process_start_time = 0;
    int return_code = recovery_process_start_time(__atomic_load_n(&slot->process_id, __ATOMIC_ACQUIRE), &process_start_time);
    if (return_code == 1)
        return false;
    if (return_code != 0)
        return true;
    return process_start_time == __atomic_load_n(&slot->start_time, __ATOMIC_ACQUIRE);
}
uint32_t connection_claim(kvspace_t *store) {
    if (store->recovery_slot < 0 || recovery_fork_mismatch(store))
        return 0;
    return store->header->slots[store->recovery_slot].claim_id;
}
static bool recovery_claim_alive(kvspace_t *store, uint32_t claim) {
    if (!claim)
        return false;
    for (int i = 0; i < RECOVERY_SLOT_COUNT; i++) {
        recovery_slot_t *slot = &store->header->slots[i];
        if (__atomic_load_n(&slot->claim_id, __ATOMIC_ACQUIRE) != claim)
            continue;
        return recovery_slot_alive(slot);
    }
    return false;
}
static bool claim_reader(kvspace_t *store, unsigned index, uint32_t claim, bool recover) {
    uint32_t *slot = &store->header->readers[index];
    uint32_t holder = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (holder && (!recover || holder == claim || recovery_claim_alive(store, holder)))
        return false;
    return __atomic_compare_exchange_n(slot, &holder, claim, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
uint64_t reserve_reader(kvspace_t *store, uint32_t claim) {
    for (bool recover = false;; recover = true) {
        for (unsigned index = 0; index < INDEX_READER_COUNT; index++)
            if (claim_reader(store, index, claim, recover))
                return UINT64_C(1) << index;
        sched_yield();
    }
}
void release_reader(kvspace_t *store, uint64_t reader) {
    __atomic_store_n(&store->header->readers[__builtin_ctzll(reader)], 0, __ATOMIC_RELEASE);
}
void wait_for_owner(kvspace_t *store, uint64_t *owners) {
    uint64_t holder;
    for (unsigned attempt = 0; attempt < 256; attempt++) {
        holder = __atomic_load_n(owners, __ATOMIC_ACQUIRE);
        if (!holder)
            return;
        kvspace_cpu_relax();
    }
    uint32_t claim = connection_claim(store);
    if (holder & INDEX_WRITER) {
        if ((uint32_t)holder != claim && !recovery_claim_alive(store, (uint32_t)holder))
            __atomic_compare_exchange_n(owners, &holder, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    } else if (claim && claim_reader(store, __builtin_ctzll(holder), claim, true)) {
        uint64_t reader = holder & -holder;
        __atomic_compare_exchange_n(owners, &holder, holder ^ reader, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        release_reader(store, reader);
    }
    sched_yield();
}
int recovery_register_claim(kvspace_t *store) {
    kvspace_header_t *header = store->header;
    if (header->claim_sequence == UINT32_MAX)
        return -3;
    for (int index = 0; index < RECOVERY_SLOT_COUNT; index++) {
        recovery_slot_t *slot = &header->slots[index];
        if (__atomic_load_n(&slot->claim_id, __ATOMIC_ACQUIRE) && recovery_slot_alive(slot))
            continue;
        uint64_t start_time = 0;
        recovery_process_start_time(store->process_id, &start_time);
        __atomic_store_n(&slot->process_id, store->process_id, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->start_time, start_time, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->claim_id, ++header->claim_sequence, __ATOMIC_RELEASE);
        return index;
    }
    return -2;
}
void recovery_register_release(kvspace_t *store) {
    if (recovery_fork_mismatch(store))
        return;
    __atomic_store_n(&store->header->slots[store->recovery_slot].claim_id, 0, __ATOMIC_RELEASE);
}
