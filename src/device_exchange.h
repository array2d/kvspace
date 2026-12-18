#ifndef KVSPACE_DEVICE_EXCHANGE_H
#define KVSPACE_DEVICE_EXCHANGE_H
#include "kvspace_internal.h"
typedef struct {
    uint8_t endpoint[24];
    uint8_t allocation[32];
    uint64_t capacity;
    uint8_t device[16];
    uint64_t offset;
    uint64_t length;
} device_descriptor_t;
_Static_assert(sizeof(device_descriptor_t) == KVSPACE_DEVICE_DESCRIPTOR_BYTES, "device descriptor size");
int device_publish(kvspace_t *store, const char *key, int descriptor, device_descriptor_t *body,
                   const void *attributes, uint16_t attributes_length);
int device_acquire(kvspace_t *store, const char *key, device_descriptor_t *body, int *descriptor);
int device_exchange_register(kvspace_t *store, const char *key, int descriptor, device_descriptor_t *body);
int device_exchange_open(const device_descriptor_t *body, int *descriptor);
int device_exchange_remove(const device_descriptor_t *body);
void device_unpublish(kvspace_t *store, const char *key, const device_descriptor_t *body);
void device_exchange_close(kvspace_t *store);
#endif
