#ifndef KVSPACE_TEST_HOOKS_H
#define KVSPACE_TEST_HOOKS_H
#include <kvspace/kvspace.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef struct kvspace kvspace_t;
#ifdef RECOVERY_TEST_HOOKS
uint32_t kvspaceTestNameReferences(void *handle, const char *text);
uint32_t kvspaceTestSharedNameReferences(void *handle, const void *bytes, uint64_t length);
void kvspaceTestSetDataSize(size_t data_size);
#endif
#endif
