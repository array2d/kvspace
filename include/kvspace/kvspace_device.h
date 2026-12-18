#ifndef KVSPACE_DEVICE_H
#define KVSPACE_DEVICE_H
#include <kvspace/kvspace.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    void *address;
    uint64_t length;
} kvspace_device_mapping_t;
int kvspaceDeviceAllocate(uint64_t length, kvspace_device_mapping_t **mapping);
int kvspaceDevicePublish(void *store, const char *key, const kvspace_device_mapping_t *mapping,
                         const void *attributes, uint16_t attributes_length);
int kvspaceDeviceOpen(void *store, const char *key, kvspace_device_mapping_t **mapping);
int kvspaceDeviceClose(kvspace_device_mapping_t *mapping);
#ifdef __cplusplus
}
#endif
#endif
