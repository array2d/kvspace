#ifndef KVSPACE_TEST_HOOKS_H
#define KVSPACE_TEST_HOOKS_H
#include <kvspace/kvspace.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef struct kvspace kvspace_t;
#ifdef RECOVERY_TEST_HOOKS
enum {
    KVSPACE_TEST_RESOURCE_FULL = 1,
    KVSPACE_TEST_RESOURCE_PREPARED,
    KVSPACE_TEST_RESOURCE_COMMITTED,
    KVSPACE_TEST_RESOURCE_PUBLISHED,
    KVSPACE_TEST_RESOURCE_RECORDED,
    KVSPACE_TEST_RESOURCE_RELEASED,
    KVSPACE_TEST_RESOURCE_PHYSICAL_RELEASE
};
void kvspaceTestResourceFault(unsigned point);
uint64_t kvspaceTestResourceOffset(void *handle, const kvspace_resource_identity_t *identity);
uint32_t kvspaceTestNameReferences(void *handle, const char *text);
uint32_t kvspaceTestSharedNameReferences(void *handle, const void *bytes, uint64_t length);
void kvspaceTestSetDataSize(size_t data_size);
#endif
#endif
