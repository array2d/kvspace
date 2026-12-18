#ifndef KVSPACE_XVALUE_INTERNAL_H
#define KVSPACE_XVALUE_INTERNAL_H
#include "kvspace_internal.h"
void storage_write_head(uint8_t *destination, uint64_t body_length, uint64_t attribute_length);
void release_value_allocation(kvspace_t *store, uint64_t offset);
#endif
