#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kvspace_recovery.h"
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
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
#if defined(__linux__)
static void recovery_futex_wait(uint32_t *address, uint32_t value, int milliseconds) {
    struct timespec time_specification = {(time_t)(milliseconds / 1000), (long)(milliseconds % 1000) * 1000000L};
    syscall(SYS_futex, address, FUTEX_WAIT, value, &time_specification, NULL, 0);
}
static void recovery_futex_wake(uint32_t *address) {
    syscall(SYS_futex, address, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}
#else
static void recovery_futex_wait(uint32_t *address, uint32_t value, int milliseconds) { (void)address; (void)value; usleep((useconds_t)milliseconds * 1000); }
static void recovery_futex_wake(uint32_t *address) { (void)address; }
#endif
enum { WRITE_LOCK_FREE = 0, WRITE_LOCK_HELD = 1, WRITE_LOCK_CONTENDED = 2 };
static uint32_t recovery_my_claim(kvspace_t *store) {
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
void recovery_repair_dead_writer(kvspace_t *store) {
    uint32_t current = __atomic_load_n(&store->header->write_lock, __ATOMIC_ACQUIRE);
    if (current == WRITE_LOCK_FREE)
        return;
    uint32_t holder = WRITE_LOCK_CLAIM(current);
    if (recovery_claim_alive(store, holder))
        return;
    if (index_enter(store, true) == KVSPACE_OK)
        index_leave(store, true);
}
int store_write_lock(kvspace_t *store) {
    uint32_t mine = recovery_my_claim(store);
    if (!mine)
        return -1;
    pthread_mutex_lock(&store->local_write_lock);
    uint32_t expected = WRITE_LOCK_FREE;
    uint32_t held = WRITE_LOCK_MAKE(WRITE_LOCK_HELD, mine);
    if (__atomic_compare_exchange_n(&store->header->write_lock, &expected, held, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
    uint32_t desired = held;
    for (;;) {
        for (int spin = 0; spin < 128; spin++) {
            uint32_t current = __atomic_load_n(&store->header->write_lock, __ATOMIC_RELAXED);
            if (current == WRITE_LOCK_FREE) {
                expected = WRITE_LOCK_FREE;
                if (__atomic_compare_exchange_n(&store->header->write_lock, &expected, desired,
                                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    return 0;
            }
            kvspace_cpu_relax();
        }
        desired = WRITE_LOCK_MAKE(WRITE_LOCK_CONTENDED, mine);
        uint32_t current = __atomic_load_n(&store->header->write_lock, __ATOMIC_ACQUIRE);
        if (current == WRITE_LOCK_FREE) {
            if (__atomic_compare_exchange_n(&store->header->write_lock, &current, desired,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return 0;
            continue;
        }
        uint32_t holder = WRITE_LOCK_CLAIM(current);
        if (holder == mine) {
            pthread_mutex_unlock(&store->local_write_lock);
            return -1;
        }
        if (!recovery_claim_alive(store, holder)) {
            if (__atomic_compare_exchange_n(&store->header->write_lock, &current, desired,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return 0;
            }
            continue;
        }
        if (WRITE_LOCK_STATE(current) == WRITE_LOCK_HELD) {
            uint32_t marked = WRITE_LOCK_MAKE(WRITE_LOCK_CONTENDED, holder);
            if (!__atomic_compare_exchange_n(&store->header->write_lock, &current, marked,
                                             false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            current = marked;
        }
        recovery_futex_wait(&store->header->write_lock, current, 2);
    }
}
void store_write_unlock(kvspace_t *store) {
    uint32_t previous = __atomic_exchange_n(&store->header->write_lock, WRITE_LOCK_FREE,
                                            __ATOMIC_RELEASE);
    if (WRITE_LOCK_STATE(previous) == WRITE_LOCK_CONTENDED)
        recovery_futex_wake(&store->header->write_lock);
    pthread_mutex_unlock(&store->local_write_lock);
}
int recovery_register_claim(kvspace_t *store) {
    kvspace_header_t *header = store->header;
    if (header->claim_sequence >= MAXIMUM_WRITE_CLAIM)
        return -3;
    for (int index = 0; index < RECOVERY_SLOT_COUNT; index++) {
        recovery_slot_t *slot = &header->slots[index];
        if (__atomic_load_n(&slot->claim_id, __ATOMIC_ACQUIRE) && recovery_slot_alive(slot))
            continue;
        uint64_t start_time = 0;
        recovery_process_start_time(store->process_id, &start_time);
        __atomic_store_n(&slot->readers, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot->process_id, store->process_id, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->start_time, start_time, __ATOMIC_RELEASE);
        if ((uint32_t)index == __atomic_load_n(&header->slot_limit, __ATOMIC_RELAXED))
            __atomic_store_n(&header->slot_limit, index + 1, __ATOMIC_SEQ_CST);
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

int index_enter(kvspace_t *store, bool writing) {
    if (writing) {
        if (store_write_lock(store))
            return KVSPACE_BACKEND;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t limit = __atomic_load_n(&store->header->slot_limit, __ATOMIC_SEQ_CST);
        for (uint32_t index = 0; index < limit; ++index) {
            recovery_slot_t *slot = &store->header->slots[index];
            for (unsigned spin = 0; __atomic_load_n(&slot->readers, __ATOMIC_SEQ_CST); ++spin) {
                if (spin == 4096) {
                    if (!recovery_slot_alive(slot))
                        break;
                    spin = 0;
                }
                kvspace_cpu_relax();
            }
        }
    } else {
        if (!recovery_my_claim(store))
            return KVSPACE_BACKEND;
        uint64_t *readers = &store->header->slots[store->recovery_slot].readers;
        for (;;) {
            __atomic_add_fetch(readers, 1, __ATOMIC_SEQ_CST);
            if (!__atomic_load_n(&store->header->write_lock, __ATOMIC_SEQ_CST)) {
                if (!__atomic_load_n(&store->header->resource_change.phase, __ATOMIC_ACQUIRE))
                    break;
                __atomic_sub_fetch(readers, 1, __ATOMIC_SEQ_CST);
                int status = index_enter(store, true);
                if (status)
                    return status;
                index_leave(store, true);
                continue;
            }
            __atomic_sub_fetch(readers, 1, __ATOMIC_SEQ_CST);
            for (unsigned spin = 0; __atomic_load_n(&store->header->write_lock, __ATOMIC_ACQUIRE); ++spin) {
                if (spin == 4096) {
                    recovery_repair_dead_writer(store);
                    spin = 0;
                }
                kvspace_cpu_relax();
            }
        }
    }
    int status = store_sync(store) ? KVSPACE_BACKEND : KVSPACE_OK;
    if (!status && writing && __atomic_load_n(&store->header->resource_change.phase, __ATOMIC_ACQUIRE))
        status = recover_resource_change(store);
    if (status)
        index_leave(store, writing);
    return status;
}
void index_leave(kvspace_t *store, bool writing) {
    if (writing)
        store_write_unlock(store);
    else
        __atomic_sub_fetch(&store->header->slots[store->recovery_slot].readers, 1, __ATOMIC_SEQ_CST);
}
