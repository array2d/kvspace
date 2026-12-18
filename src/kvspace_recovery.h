#ifndef KVSPACE_RECOVERY_H
#define KVSPACE_RECOVERY_H
#include "kvspace_internal.h"
int recovery_register_claim(kvspace_t *store);
void recovery_register_release(kvspace_t *store);
uint32_t recovery_fork_generation(void);
int store_write_lock(kvspace_t *store);
void store_write_unlock(kvspace_t *store);
void recovery_repair_dead_writer(kvspace_t *store);
#endif
