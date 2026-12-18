#ifndef KVSPACE_RECOVERY_H
#define KVSPACE_RECOVERY_H
#include "kvspace_internal.h"
int recovery_register_claim(kvspace_t *store);
void recovery_register_release(kvspace_t *store);
uint32_t recovery_fork_generation(void);
uint32_t connection_claim(kvspace_t *store);
uint64_t reserve_reader(kvspace_t *store, uint32_t claim);
void release_reader(kvspace_t *store, uint64_t reader);
void wait_for_owner(kvspace_t *store, uint64_t *owners);
#endif
