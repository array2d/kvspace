#include "device_exchange.h"
#include <kvspace/kvspace_device.h>
#include <cuda.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct {
    kvspace_device_mapping_t view;
    CUcontext context;
    int descriptor;
    CUdeviceptr base;
    device_descriptor_t body;
} device_mapping_t;

static int current_device(CUdevice *device, uint8_t identity[16]) {
    CUuuid identifier;
    if (cuCtxGetDevice(device) != CUDA_SUCCESS || cuDeviceGetUuid(&identifier, *device) != CUDA_SUCCESS)
        return KVSPACE_BACKEND;
    memcpy(identity, identifier.bytes, sizeof identifier.bytes);
    return KVSPACE_OK;
}

static int map_allocation(CUdevice device, CUmemGenericAllocationHandle allocation,
                          int descriptor, const device_descriptor_t *body, kvspace_device_mapping_t **output) {
    CUmemAccessDesc access = {.location = {.type = CU_MEM_LOCATION_TYPE_DEVICE, .id = device},
                              .flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
    device_mapping_t *mapping = calloc(1, sizeof *mapping);
    if (!mapping)
        return KVSPACE_BACKEND;
    if (cuCtxGetCurrent(&mapping->context) != CUDA_SUCCESS ||
        cuMemAddressReserve(&mapping->base, body->capacity, 0, 0, 0) != CUDA_SUCCESS)
        goto failed;
    if (cuMemMap(mapping->base, body->capacity, 0, allocation, 0) != CUDA_SUCCESS)
        goto release_address;
    if (cuMemSetAccess(mapping->base, body->capacity, &access, 1) != CUDA_SUCCESS) {
        cuMemUnmap(mapping->base, body->capacity);
        goto release_address;
    }
    mapping->descriptor = descriptor;
    mapping->body = *body;
    mapping->view.address = (void *)(uintptr_t)(mapping->base + body->offset);
    mapping->view.length = body->length;
    *output = &mapping->view;
    return KVSPACE_OK;
release_address:
    cuMemAddressFree(mapping->base, body->capacity);
failed:
    free(mapping);
    return KVSPACE_BACKEND;
}

KVSPACE_PUBLIC int kvspaceDeviceAllocate(uint64_t length, kvspace_device_mapping_t **output) {
    *output = NULL;
    device_descriptor_t body = {.length = length};
    CUmemAllocationProp properties = {.type = CU_MEM_ALLOCATION_TYPE_PINNED,
        .location.type = CU_MEM_LOCATION_TYPE_DEVICE,
        .requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR};
    size_t granularity;
    if (current_device(&properties.location.id, body.device) != KVSPACE_OK ||
        cuMemGetAllocationGranularity(&granularity, &properties, CU_MEM_ALLOC_GRANULARITY_MINIMUM) != CUDA_SUCCESS)
        return KVSPACE_BACKEND;
    if (!length || length > SIZE_MAX - (granularity - 1))
        return KVSPACE_INVALID;
    body.capacity = (length + granularity - 1) / granularity * granularity;
    CUmemGenericAllocationHandle allocation;
    CUresult result = cuMemCreate(&allocation, body.capacity, &properties, 0);
    if (result != CUDA_SUCCESS)
        return result == CUDA_ERROR_OUT_OF_MEMORY ? KVSPACE_CAPACITY : KVSPACE_BACKEND;
    int descriptor;
    result = cuMemExportToShareableHandle(&descriptor, allocation,
                                          CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0);
    if (result != CUDA_SUCCESS) {
        cuMemRelease(allocation);
        return KVSPACE_BACKEND;
    }
    int status = fcntl(descriptor, F_SETFD, FD_CLOEXEC) == 0 ?
        map_allocation(properties.location.id, allocation, descriptor, &body, output) : KVSPACE_BACKEND;
    cuMemRelease(allocation);
    if (status != KVSPACE_OK) {
        close(descriptor);
        return status;
    }
    if (cuMemsetD8((CUdeviceptr)(*output)->address, 0, body.capacity) != CUDA_SUCCESS ||
        cuCtxSynchronize() != CUDA_SUCCESS) {
        kvspaceDeviceClose(*output);
        *output = NULL;
        return KVSPACE_BACKEND;
    }
    return status;
}

static bool current_context(const device_mapping_t *mapping) {
    CUcontext context;
    return cuCtxGetCurrent(&context) == CUDA_SUCCESS && context == mapping->context;
}

KVSPACE_PUBLIC int kvspaceDevicePublish(void *store, const char *key, const kvspace_device_mapping_t *view,
                                        const void *attributes, uint16_t attributes_length) {
    const device_mapping_t *mapping = (const device_mapping_t *)view;
    if (!current_context(mapping) || (attributes_length && !attributes))
        return KVSPACE_INVALID;
    if (cuCtxSynchronize() != CUDA_SUCCESS)
        return KVSPACE_BACKEND;
    device_descriptor_t body = mapping->body;
    return device_publish(store, key, mapping->descriptor, &body, attributes, attributes_length);
}

KVSPACE_PUBLIC int kvspaceDeviceOpen(void *store, const char *key, kvspace_device_mapping_t **output) {
    *output = NULL;
    CUdevice device;
    uint8_t identity[16];
    if (current_device(&device, identity) != KVSPACE_OK)
        return KVSPACE_BACKEND;
    device_descriptor_t body;
    int descriptor;
    int status = device_acquire(store, key, &body, &descriptor);
    if (status != KVSPACE_OK)
        return status;
    if (memcmp(identity, body.device, sizeof identity) || !body.length ||
        body.offset > body.capacity || body.length > body.capacity - body.offset) {
        close(descriptor);
        return KVSPACE_INVALID;
    }
    CUmemGenericAllocationHandle allocation;
    CUresult result = cuMemImportFromShareableHandle(&allocation, (void *)(uintptr_t)descriptor,
                                                     CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR);
    if (result != CUDA_SUCCESS) {
        close(descriptor);
        return KVSPACE_BACKEND;
    }
    status = map_allocation(device, allocation, descriptor, &body, output);
    cuMemRelease(allocation);
    if (status != KVSPACE_OK)
        close(descriptor);
    return status;
}

KVSPACE_PUBLIC int kvspaceDeviceClose(kvspace_device_mapping_t *view) {
    device_mapping_t *mapping = (device_mapping_t *)view;
    if (!current_context(mapping))
        return KVSPACE_INVALID;
    CUresult completed = cuCtxSynchronize();
    CUresult unmapped = cuMemUnmap(mapping->base, mapping->body.capacity);
    CUresult released = cuMemAddressFree(mapping->base, mapping->body.capacity);
    close(mapping->descriptor);
    free(mapping);
    return completed == CUDA_SUCCESS && unmapped == CUDA_SUCCESS && released == CUDA_SUCCESS
               ? KVSPACE_OK : KVSPACE_BACKEND;
}
