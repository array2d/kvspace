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
    bool coordinate = !strcmp(arguments[3], "array");
    bool distinct = !strcmp(arguments[3], "distinct");
    bool bracket = !strcmp(arguments[3], "bracket");
    assert(numeric || shared || coordinate || distinct || bracket || !strcmp(arguments[3], "unique"));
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
                    unsigned ordinal = column + ((shared || coordinate || bracket) ? 0 : row * columns);
                    uint64_t number = 1000000000 + cycle * total_children + ordinal;
                    const int32_t positions[] = {0, -1, -2, 1};
                    int32_t pair[] = {(int32_t)(ordinal / 4 + 1), positions[ordinal % 4]};
                    char name[24];
                    kvspace_segment_t member;
                    if (numeric)
                        member = (kvspace_segment_t){&number, 8, KVSPACE_UINT64, 0};
                    else if (coordinate || distinct)
                        member = (kvspace_segment_t){pair, 8, kvspaceArrayType(KVSPACE_INT32, 2), 0};
                    else {
                        unsigned length = bracket ? snprintf(name, sizeof name, "[%d,%d]", pair[0], pair[1]) :
                                                    snprintf(name, sizeof name, "%" PRIu64, number);
                        member = (kvspace_segment_t){name, length, KVSPACE_STRING, 0};
                    }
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
