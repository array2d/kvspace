#ifndef KVSPACE_TEST_HOOKS_H
#define KVSPACE_TEST_HOOKS_H
#include <kvspace/kvspace.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef struct kvspace kvspace_t;
#ifdef RECOVERY_TEST_HOOKS
void kvspaceTestIndexOperationProbe(void (*probe)(const char *key));
void kvspaceTestSetDataSize(size_t data_size);
int64_t kvspaceTestArtAlignCheck(kvspace_t *store);
int kvspaceTestArtWalkFromNode(kvspace_t *store, uint64_t node_offset, const char *suffix,
                               uint64_t *out_value_offset, int *out_start_moved);
#endif
#endif
