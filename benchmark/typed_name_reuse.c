#undef NDEBUG
#include "kvspace_internal.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

enum { total_children = 65536 };

int main(int argument_count, char **arguments) {
    assert(argument_count == 4);
    unsigned parents = strtoul(arguments[2], NULL, 10);
    assert(parents && total_children % parents == 0);
    unsigned columns = total_children / parents;
    bool numeric = !strcmp(arguments[3], "uint64");
    bool shared = !strcmp(arguments[3], "shared");
    assert(numeric || shared || !strcmp(arguments[3], "unique"));
    kvspace_t *store = kvspaceConnect(arguments[1]);
    assert(store);
    kvspace_anchor_t *anchors = calloc(parents, sizeof *anchors);
    assert(anchors);
    for (uint32_t row = 0; row < parents; ++row) {
        kvspace_segment_t directory = {&row, sizeof row, KVSPACE_UINT32, 1};
        assert(!kvspaceMakeIndex(store, &directory, 1, NULL, KVSPACE_KEY_SEGMENTS));
        assert(!kvspaceAnchorOf(store, &directory, 1, NULL, KVSPACE_KEY_SEGMENTS, anchors + row));
    }
    uint64_t initial = store->header->used;
    printf("%u,%s", parents, arguments[3]);
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        for (unsigned phase = 0; phase < 2; ++phase) {
            for (unsigned row = 0; row < parents; ++row) {
                for (unsigned column = 0; column < columns; ++column) {
                    uint64_t number = 1000000000 + cycle * total_children + column;
                    if (!shared)
                        number += row * columns;
                    char name[16];
                    assert(snprintf(name, sizeof name, "%" PRIu64, number) == 10);
                    kvspace_segment_t member = numeric
                        ? (kvspace_segment_t){&number, 8, KVSPACE_UINT64, 0}
                        : (kvspace_segment_t){name, 10, KVSPACE_STRING, 0};
                    uint64_t offset;
                    if (phase == 0)
                        assert(!kvspaceRealloc(store, &member, 1, anchors + row, KVSPACE_KEY_SEGMENTS, 8, 0, &offset));
                    else
                        assert(!kvspaceFree(store, &member, 1, anchors + row, KVSPACE_KEY_SEGMENTS));
                }
                kvspace_listing_t listing = {0};
                assert(!kvspaceListMembers(store, NULL, 0, anchors + row, KVSPACE_KEY_SEGMENTS, &listing));
                assert(listing.count == (phase ? 0 : columns));
            }
        }
        printf(",%" PRIu64, store->header->used - initial);
    }
    puts("");
    free(anchors);
    kvspaceClose(store);
}
