#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <inttypes.h>
#include <sched.h>
#include <sys/mman.h>
#include "kvspace_internal.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>

#ifndef KVLANG_RECORD
static uint64_t nanoseconds(void) {
    struct timespec current;
    assert(!clock_gettime(CLOCK_MONOTONIC, &current));
    return (uint64_t)current.tv_sec * 1000000000 + current.tv_nsec;
}
#endif

#ifdef KVLANG_RUNTIME
#include <kvlang_runtime.h>
#ifdef KVLANG_RECORD
#include <dlfcn.h>

typedef struct {
    kvspace_anchor_t anchor;
    kvspace_listing_t listing;
    uint64_t *offsets;
    unsigned first;
} coordinate_directory_t;

static coordinate_directory_t *directories;
static unsigned directory_count;
static bool recording;
static int (*resolve_original)(void *, const void *, uint64_t, const kvspace_anchor_t *,
                               kvspace_key_format_t, uint64_t *);

int kvspaceResolveOffset(void *store, const void *key, uint64_t length, const kvspace_anchor_t *anchor,
                         kvspace_key_format_t format, uint64_t *offset) {
    int status = resolve_original(store, key, length, anchor, format, offset);
    if (!recording || !anchor || format != KVSPACE_KEY_SEGMENTS || length != 1)
        return status;
    for (unsigned number = 0; number < directory_count; ++number) {
        coordinate_directory_t *directory = directories + number;
        if (directory->anchor.node_offset != anchor->node_offset)
            continue;
        const kvspace_segment_t *member = key;
        assert(!status && directory->anchor.epoch == anchor->epoch);
        assert(member->type == kvspaceArrayType(KVSPACE_INT32, 2) && member->length == 8 && !member->directory);
        for (unsigned index = 0; index < directory->listing.count; ++index) {
            if (directory->offsets[index] == *offset) {
                assert(!memcmp(member->data, directory->listing.members[index].data, 8));
                printf("read,%u\n", directory->first + index);
                return status;
            }
        }
        abort();
    }
    return status;
}

static void enumerate_coordinates(void *store, unsigned functions, char **names) {
    unsigned total = 0;
    directory_count = 2 * functions;
    directories = calloc(directory_count, sizeof *directories);
    assert(directories);
    for (unsigned number = 0; number < directory_count; ++number) {
        char path[256];
        int length = snprintf(path, sizeof path, "/lib/%s/.%s/", names[number / 2], number % 2 ? "param" : "text");
        assert(length > 0 && (size_t)length < sizeof path);
        coordinate_directory_t *directory = directories + number;
        assert(!kvspaceAnchorOf(store, path, length, NULL, KVSPACE_TEXT_STRICT, &directory->anchor));
        kvspace_listing_t *listing = &directory->listing;
        assert(!kvspaceListMembers(store, NULL, 0, &directory->anchor, KVSPACE_KEY_SEGMENTS, listing));
        listing->member_capacity = listing->count;
        listing->data_capacity = listing->bytes;
        listing->members = calloc(listing->count, sizeof *listing->members);
        listing->data = malloc(listing->bytes);
        directory->offsets = calloc(listing->count, sizeof *directory->offsets);
        directory->first = total;
        assert(listing->members && listing->data && directory->offsets);
        assert(!kvspaceListMembers(store, NULL, 0, &directory->anchor, KVSPACE_KEY_SEGMENTS, listing));
        for (unsigned index = 0; index < listing->count; ++index) {
            const kvspace_segment_t *member = listing->members + index;
            int32_t pair[2];
            assert(member->type == kvspaceArrayType(KVSPACE_INT32, 2));
            assert(member->length == sizeof pair && !member->directory);
            assert(!kvspaceResolveOffset(store, member, 1, &directory->anchor,
                                         KVSPACE_KEY_SEGMENTS, directory->offsets + index));
            memcpy(pair, member->data, sizeof pair);
            printf("slot,%u,%d,%d\n", number, pair[0], pair[1]);
            ++total;
        }
    }
}
#endif

int main(int argument_count, char **arguments) {
    assert(argument_count >= 8);
    unsigned inputs = strtoul(arguments[5], NULL, 10);
    unsigned iterations = strtoul(arguments[4], NULL, 10);
    uint64_t expected = strtoull(arguments[3], NULL, 10), values[4], answer;
    assert(inputs <= 4 && argument_count > 6 + (int)inputs && iterations);
    for (unsigned index = 0; index < inputs; ++index)
        values[index] = strtoull(arguments[6 + index], NULL, 10);
#ifdef KVLANG_RECORD
    resolve_original = dlsym(RTLD_NEXT, "kvspaceResolveOffset");
    assert(resolve_original && iterations == 1);
#endif
    KVLangRuntime runtime = {.kvspace = kvspaceConnect(arguments[1])};
    assert(runtime.kvspace);
#ifdef KVLANG_RECORD
    enumerate_coordinates(runtime.kvspace, argument_count - 6 - inputs, arguments + 6 + inputs);
    recording = true;
#else
    assert(!interpretrwfunc(&runtime, arguments[2], values, inputs, &answer, 1) && answer == expected);
    uint64_t start = nanoseconds();
#endif
    for (unsigned index = 0; index < iterations; ++index) {
        answer = UINT64_MAX;
        int status = interpretrwfunc(&runtime, arguments[2], values, inputs, &answer, 1);
        assert(!status && answer == expected);
    }
#ifdef KVLANG_RECORD
    recording = false;
    for (unsigned number = 0; number < directory_count; ++number) {
        free(directories[number].listing.data);
        free(directories[number].listing.members);
        free(directories[number].offsets);
    }
    free(directories);
#else
    printf("call,%u,%" PRIu64 "\n", iterations, nanoseconds() - start);
#endif
    kvspaceClose(runtime.kvspace);
}
#else

static const char directory[] = "/runtime/vthread/7/frame/";
static const char address[] = "shm://";
enum { path_depth = 5, frame_size = 32, read_count = 256 };

typedef struct {
    const void *key;
    uint64_t length;
    uint64_t offset;
} request_t;

typedef struct {
    request_t *requests;
    kvspace_anchor_t *anchor;
    kvspace_key_format_t format;
    kvspace_segment_t *segments;
    uint8_t *bytes;
} workload_t;

static workload_t prepare(unsigned count, const char *kind, kvspace_anchor_t *anchor, kvspace_key_format_t format) {
    unsigned depth = anchor ? 1 : path_depth;
    workload_t workload = {.anchor = anchor, .format = format, .requests = calloc(count, sizeof(request_t)),
                           .bytes = malloc(count * 64)};
    assert(workload.requests && workload.bytes);
    if (format == KVSPACE_KEY_SEGMENTS) {
        workload.segments = calloc(count * depth, sizeof(kvspace_segment_t));
        assert(workload.segments);
    }
    bool tagged = !strcmp(kind, "tagged");
    bool mixed = tagged || !strcmp(kind, "mixed");
    uint8_t *destination = workload.bytes;
    for (unsigned index = 0; index < count; ++index) {
        request_t *request = workload.requests + index;
        bool numeric = mixed ? index % 2 : !strcmp(kind, "uint64");
        uint64_t number = 1000000000 + (mixed ? index / 2 : index);
        char text[64];
        int length = snprintf(text, sizeof text, "%s%s%" PRIu64,
                              anchor ? "" : directory, numeric ? "@uint64:" : "", number);
        if (format == KVSPACE_KEY_SEGMENTS) {
            kvspace_segment_t parts[] = {
                {"runtime", 7, KVSPACE_STRING, 1}, {"vthread", 7, KVSPACE_STRING, 1},
                {"7", 1, KVSPACE_STRING, 1}, {"frame", 5, KVSPACE_STRING, 1},
                {destination, 10, KVSPACE_STRING, 0}
            };
            kvspace_segment_t *member = parts + path_depth - 1;
            if (numeric && !tagged) {
                member->type = KVSPACE_UINT64;
                member->length = sizeof number;
                memcpy(destination, &number, sizeof number);
            } else {
                member->length = length - (anchor ? 0 : sizeof directory - 1);
                memcpy(destination, text + length - member->length, member->length);
            }
            destination += member->length;
            kvspace_segment_t *segments = workload.segments + index * depth;
            memcpy(segments, parts + path_depth - depth, depth * sizeof *segments);
            request->key = segments;
            request->length = depth;
        } else {
            request->key = destination;
            if (format == KVSPACE_KEY_BINARY) {
                assert(!kvspaceKeyEncode(text, length, anchor, KVSPACE_TEXT_STRICT,
                                         destination, 64, &request->length));
            } else {
                assert(!numeric || format == KVSPACE_TEXT_STRICT);
                memcpy(destination, text, length);
                request->length = length;
            }
            destination += request->length;
        }
    }
    return workload;
}

static void dispose(workload_t workload) {
    free(workload.segments);
    free(workload.bytes);
    free(workload.requests);
}

static void allocate(void *store, workload_t workload, unsigned index) {
    request_t *request = workload.requests + index;
    assert(!kvspaceRealloc(store, request->key, request->length, workload.anchor,
                           workload.format, sizeof(uint64_t), 0, &request->offset));
}

static uint64_t resolve(void *store, workload_t workload, unsigned index) {
    request_t *request = workload.requests + index;
    uint64_t offset;
    assert(!kvspaceResolveOffset(store, request->key, request->length, workload.anchor,
                                 workload.format, &offset));
    return offset;
}

static void release(void *store, workload_t workload, unsigned index) {
    request_t *request = workload.requests + index;
    assert(!kvspaceFree(store, request->key, request->length, workload.anchor, workload.format));
}

static void measure_directory(void *store, workload_t workload, unsigned count, unsigned operations,
                              const unsigned *order, kvspace_anchor_t *anchor) {
    kvspace_listing_t listing = {.members = calloc(count, sizeof(kvspace_segment_t)),
        .member_capacity = count, .data = malloc(count * 48), .data_capacity = count * 48};
    assert(listing.members && listing.data);
    unsigned batches = (operations / 8 + count - 1) / count;
    uint64_t creation = 0, removal = 0, listing_time = 0;
    for (unsigned batch = 0; batch <= batches; ++batch) {
        uint64_t start = nanoseconds();
        for (unsigned index = 0; index < count; ++index)
            allocate(store, workload, order[index]);
        uint64_t created = nanoseconds();
        assert(!kvspaceListMembers(store, NULL, 0, anchor, KVSPACE_KEY_SEGMENTS, &listing));
        uint64_t listed = nanoseconds();
        assert(listing.count == count);
        for (unsigned index = 0; index < count; ++index)
            release(store, workload, order[index]);
        uint64_t removed = nanoseconds();
        if (batch) {
            creation += created - start;
            listing_time += listed - created;
            removal += removed - listed;
        }
    }
    printf("create,%u,%" PRIu64 "\nlist,%u,%" PRIu64 "\nfree,%u,%" PRIu64 "\n",
           batches * count, creation, batches, listing_time, batches * count, removal);
    free(listing.data);
    free(listing.members);
}

typedef struct {
    uint32_t parent;
    int32_t pair[2];
} coordinate_t;

static unsigned *read_order(unsigned count, unsigned operations) {
    unsigned *order = malloc(operations * sizeof *order);
    assert(order && fread(order, sizeof *order, operations, stdin) == operations);
    bool *visited = calloc(count, sizeof *visited);
    assert(visited);
    for (unsigned position = 0; position < operations; ++position) {
        assert(order[position] < count);
        visited[order[position]] = true;
    }
    for (unsigned index = 0; index < count; ++index)
        assert(visited[index]);
    free(visited);
    return order;
}

static unsigned spelling(char *text, const int32_t *pair) {
    return snprintf(text, 32, "[%d,%d]", pair[0], pair[1]);
}

static char *write_integer_backwards(char *end, int32_t value) {
    uint32_t magnitude = value < 0 ? 0u - (uint32_t)value : (uint32_t)value;
    do {
        *--end = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    if (value < 0)
        *--end = '-';
    return end;
}

static kvspace_segment_t decimal_pair(char *end, const int32_t *pair) {
    char *start = end;
    *--start = ']';
    start = write_integer_backwards(start, pair[1]);
    *--start = ',';
    start = write_integer_backwards(start, pair[0]);
    *--start = '[';
    return (kvspace_segment_t){start, end - start, KVSPACE_STRING, 0};
}

static void measure_coordinates(void *store, const char *kind, unsigned count, unsigned operations,
                                unsigned parents, bool mutations) {
    _Static_assert(sizeof(coordinate_t) == 12, "three words per coordinate");
    coordinate_t *coordinates = calloc(count, sizeof *coordinates);
    assert(coordinates && fread(coordinates, sizeof *coordinates, count, stdin) == count);
    unsigned *order = read_order(count, operations);
    kvspace_anchor_t *anchors = calloc(parents, sizeof *anchors);
    assert(anchors);
    for (unsigned index = 0; index < parents; ++index) {
        kvspace_segment_t name = {&index, 4, KVSPACE_UINT32, 1};
        assert(!kvspaceMakeIndex(store, &name, 1, NULL, KVSPACE_KEY_SEGMENTS));
        assert(!kvspaceAnchorOf(store, &name, 1, NULL, KVSPACE_KEY_SEGMENTS, anchors + index));
    }
    bool split = !strcmp(kind, "split"), formatted = !strcmp(kind, "format");
    bool decimal = !strcmp(kind, "decimal"), pack = !strcmp(kind, "pack");
    bool construct = decimal || formatted || pack || !strcmp(kind, "stack");
    bool dense = !strcmp(kind, "dense-array") || !strcmp(kind, "dense-bracket");
    bool binary = !strcmp(kind, "binary"), strict = !strcmp(kind, "strict");
    unsigned width = !strncmp(kind, "width", 5) ? strtoul(kind + 5, NULL, 10) : 0;
    unsigned depth = split ? 2 : 1;
    workload_t workload = {.format = binary ? KVSPACE_KEY_BINARY : strict ? KVSPACE_TEXT_STRICT : KVSPACE_KEY_SEGMENTS,
                           .requests = calloc(count, sizeof(request_t)), .bytes = calloc(count, 64),
                           .segments = calloc(count * depth, sizeof(kvspace_segment_t))};
    assert(workload.requests && workload.bytes && workload.segments && width <= KVSPACE_ARRAY_MAX_COUNT);
    uint64_t initial = ((kvspace_t *)store)->header->used;
    uint8_t *bytes = workload.bytes;
    for (unsigned index = 0; index < count; ++index) {
        coordinate_t *coordinate = coordinates + index;
        assert(coordinate->parent < parents);
        workload.anchor = anchors + coordinate->parent;
        const int32_t *pair = coordinate->pair;
        memcpy(bytes, pair, 8);
        kvspace_segment_t *key = workload.segments + index * depth;
        *key = (kvspace_segment_t){bytes, 8, kvspaceArrayType(KVSPACE_INT32, 2), 0};
        request_t *request = workload.requests + index;
        request->key = key;
        request->length = depth;
        if (width) {
            for (unsigned item = 0; item < width; ++item) {
                int32_t value = (int32_t)(index + item);
                memcpy(bytes + item * 4, &value, 4);
            }
            *key = (kvspace_segment_t){bytes, 4 * width, kvspaceArrayType(KVSPACE_INT32, width), 0};
        } else if (split) {
            key[0] = (kvspace_segment_t){bytes, 4, KVSPACE_INT32, 1};
            key[1] = (kvspace_segment_t){bytes + 4, 4, KVSPACE_INT32, 0};
        } else if (pack || !strcmp(kind, "packed")) {
            key->type = KVSPACE_UINT64;
        } else if (formatted || decimal || !strcmp(kind, "bracket") || !strcmp(kind, "dense-bracket")) {
            *key = (kvspace_segment_t){bytes, spelling((char *)bytes, pair), KVSPACE_STRING, 0};
        } else if (strict) {
            key->data = pair;
            assert(!kvspaceKeyToText(key, 1, workload.anchor, KVSPACE_KEY_SEGMENTS, KVSPACE_TEXT_STRICT,
                                      (char *)bytes, 64, &request->length));
            request->key = bytes;
        } else if (binary || !strcmp(kind, "opaque")) {
            key->data = pair;
            uint64_t length;
            assert(!kvspaceKeyEncode(key, 1, workload.anchor, KVSPACE_KEY_SEGMENTS, bytes, 64, &length));
            assert(length == 11);
            if (binary) {
                request->key = bytes;
                request->length = length;
            } else {
                *key = (kvspace_segment_t){bytes, length, kvspaceArrayType(KVSPACE_UINT8, length), 0};
            }
        } else {
            assert(construct || dense || !strcmp(kind, "array"));
        }
        bytes += dense ? key->length : 64;
        allocate(store, workload, index);
        uint64_t identifier = index;
        memcpy(kvspaceXvalueInProcessAddress(store) + request->offset + KVSPACE_XVALUE_HEAD_LEN,
               &identifier, sizeof identifier);
    }
    for (unsigned index = 0; index < count; ++index) {
        workload.anchor = anchors + coordinates[index].parent;
        uint64_t found = resolve(store, workload, index), identifier;
        memcpy(&identifier, kvspaceXvalueInProcessAddress(store) + found + KVSPACE_XVALUE_HEAD_LEN, sizeof identifier);
        assert(found == workload.requests[index].offset && identifier == index);
    }
    uint64_t errors = 0;
    uint64_t start = nanoseconds();
    for (unsigned iteration = 0; iteration < operations; ++iteration) {
        unsigned index = order[iteration];
        coordinate_t *coordinate = coordinates + index;
        workload.anchor = anchors + coordinate->parent;
        uint64_t offset;
        if (construct) {
            char text[32];
            int32_t pair[] = {coordinate->pair[0], coordinate->pair[1]};
            kvspace_segment_t key = {pair, sizeof pair, pack ? KVSPACE_UINT64 : kvspaceArrayType(KVSPACE_INT32, 2), 0};
            if (decimal)
                key = decimal_pair(text + sizeof text, pair);
            if (formatted)
                key = (kvspace_segment_t){text, spelling(text, pair), KVSPACE_STRING, 0};
            assert(!kvspaceResolveOffset(store, &key, 1, workload.anchor, KVSPACE_KEY_SEGMENTS, &offset));
        } else {
            offset = resolve(store, workload, index);
        }
        errors |= offset ^ workload.requests[index].offset;
    }
    uint64_t elapsed = nanoseconds() - start;
    assert(!errors);
    printf("lookup,%u,%" PRIu64 "\n", operations, elapsed);
    printf("growth,%u,%" PRIu64 "\n", count, ((kvspace_t *)store)->header->used - initial);
    if (mutations) {
        assert(parents == 1 && !split && !construct && !binary && !strict);
        for (unsigned index = 0; index < count; ++index)
            release(store, workload, index);
        measure_directory(store, workload, count, operations, order, anchors);
    }
    dispose(workload);
    free(anchors);
    free(order);
    free(coordinates);
}

static void measure_lookup(void *store, workload_t workload, unsigned count, unsigned operations,
                           const unsigned *order) {
    uint8_t *base = kvspaceXvalueInProcessAddress(store);
    for (uint64_t index = 0; index < count; ++index) {
        allocate(store, workload, index);
        memcpy(base + workload.requests[index].offset + KVSPACE_XVALUE_HEAD_LEN, &index, sizeof index);
    }
    for (unsigned index = 0; index < count; ++index) {
        uint64_t found = resolve(store, workload, index), identifier;
        memcpy(&identifier, base + found + KVSPACE_XVALUE_HEAD_LEN, sizeof identifier);
        assert(found == workload.requests[index].offset && identifier == index);
    }
    uint64_t errors = 0;
    uint64_t start = nanoseconds();
    for (unsigned index = 0; index < operations; ++index) {
        unsigned member = order[index];
        errors |= resolve(store, workload, member) ^ workload.requests[member].offset;
    }
    uint64_t elapsed = nanoseconds() - start;
    assert(!errors);
    printf("lookup,%u,%" PRIu64 "\n", operations, elapsed);
}

static void signal_peer(int descriptor) {
    assert(write(descriptor, "x", 1) == 1);
}

static void await_peer(int descriptor) {
    char value;
    assert(read(descriptor, &value, 1) == 1 && value == 'x');
}

static void select_core(unsigned core) {
    cpu_set_t selected;
    CPU_ZERO(&selected);
    CPU_SET(core, &selected);
    assert(!sched_setaffinity(0, sizeof selected, &selected));
}

static void wait_for_reader(pid_t reader) {
    int status;
    assert(waitpid(reader, &status, 0) == reader && WIFEXITED(status) && !WEXITSTATUS(status));
}

static int compare_time(const void *first, const void *second) {
    uint64_t left = *(const uint64_t *)first, right = *(const uint64_t *)second;
    return (left > right) - (left < right);
}

static void measure_scan(void *store, const char *location, workload_t workload, unsigned count,
                         bool scanning, unsigned core) {
    for (unsigned index = 0; index < count; ++index)
        allocate(store, workload, index);
    int ready[2];
    assert(!pipe(ready));
    unsigned *stop = mmap(NULL, sizeof *stop, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(stop != MAP_FAILED);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(ready[0]);
        select_core(core);
        void *reader = kvspaceConnect(location);
        assert(reader);
        kvspace_listing_t listing = {.members = calloc(count, sizeof(kvspace_segment_t)),
            .member_capacity = count, .data = malloc(count * 10), .data_capacity = count * 10};
        assert(listing.members && listing.data);
        assert(!kvspaceListMembers(reader, NULL, 0, workload.anchor, KVSPACE_KEY_SEGMENTS, &listing));
        assert(listing.count == count);
        signal_peer(ready[1]);
        while (!__atomic_load_n(stop, __ATOMIC_ACQUIRE)) {
            if (scanning) {
                assert(!kvspaceListMembers(reader, NULL, 0, workload.anchor, KVSPACE_KEY_SEGMENTS, &listing));
                assert(listing.count == count);
            } else {
                kvspace_cpu_relax();
            }
        }
        free(listing.members);
        free(listing.data);
        kvspaceClose(reader);
        _exit(0);
    }
    close(ready[1]);
    await_peer(ready[0]);
    uint64_t latencies[512];
    const char target[] = "/other/@uint64:3";
    for (unsigned index = 0; index < 512; ++index) {
        uint64_t offset, start = nanoseconds();
        assert(!kvspaceRealloc(store, target, sizeof target - 1, NULL, KVSPACE_TEXT_STRICT, 8, 0, &offset));
        assert(!kvspaceFree(store, target, sizeof target - 1, NULL, KVSPACE_TEXT_STRICT));
        latencies[index] = nanoseconds() - start;
    }
    __atomic_store_n(stop, 1, __ATOMIC_RELEASE);
    wait_for_reader(child);
    close(ready[0]);
    assert(!munmap(stop, sizeof *stop));
    qsort(latencies, 512, sizeof *latencies, compare_time);
    printf("mutation50,1,%" PRIu64 "\nmutation99,1,%" PRIu64 "\n", latencies[255], latencies[506]);
}

static void publish_names(workload_t producer, kvspace_key_type_t type, unsigned frame) {
    for (unsigned member = 0; member < frame_size; ++member) {
        int32_t values[2] = {(int32_t)frame, -1 - (int32_t)(member / 2)};
        uint8_t *payload = producer.bytes + member * 11;
        kvspace_segment_t name = {values, sizeof values, kvspaceArrayType(KVSPACE_INT32, 2), 0};
        uint64_t length = 8;
        if (type == kvspaceArrayType(KVSPACE_UINT8, 11)) {
            assert(!kvspaceKeyEncode(&name, 1, producer.anchor, KVSPACE_KEY_SEGMENTS, payload, 11, &length));
            assert(length == 11);
        } else {
            memcpy(payload, values, length);
        }
        producer.segments[member] = (kvspace_segment_t){payload, length, type, member % 2};
    }
}

typedef struct {
    uint64_t listing, first_pass;
    uint8_t bytes[11 * frame_size];
    kvspace_segment_t members[frame_size];
} discovery_t;

static void discover_frame(void *reader, uint8_t *base, workload_t consumer, discovery_t *state,
                           unsigned frame, unsigned reads, bool cached) {
    kvspace_listing_t listing = {.members = state->members, .member_capacity = frame_size,
                                 .data = state->bytes, .data_capacity = sizeof state->bytes};
    uint64_t offsets[frame_size], identifiers[frame_size];
    uint64_t start = nanoseconds();
    assert(!kvspaceListMembers(reader, NULL, 0, consumer.anchor, KVSPACE_KEY_SEGMENTS, &listing));
    uint64_t listed = nanoseconds();
    assert(listing.count == frame_size);
    uint32_t seen = 0;
    for (unsigned index = 0; index < frame_size; ++index) {
        kvspace_segment_t name = state->members[index];
        consumer.requests[index] = (request_t){.key = state->members + index, .length = 1};
        if (name.type == kvspaceArrayType(KVSPACE_UINT8, 11)) {
            uint64_t count;
            assert(!kvspaceKeyDecode(name.data, name.length, consumer.anchor, KVSPACE_KEY_BINARY, &name, 1, &count));
            assert(count == 1 && name.type == kvspaceArrayType(KVSPACE_INT32, 2));
        }
        assert(name.length == 8 && (name.type == KVSPACE_UINT64 || name.type == kvspaceArrayType(KVSPACE_INT32, 2)));
        int32_t pair[2];
        memcpy(pair, name.data, sizeof pair);
        assert(pair[0] == (int32_t)frame && pair[1] < 0 && pair[1] >= -frame_size / 2);
        unsigned member = (-pair[1] - 1) * 2 + state->members[index].directory;
        seen |= UINT32_C(1) << member;
        identifiers[index] = (uint64_t)frame * frame_size + member;
        offsets[index] = resolve(reader, consumer, index);
        uint64_t identifier;
        memcpy(&identifier, base + offsets[index] + KVSPACE_XVALUE_HEAD_LEN, sizeof identifier);
        assert(identifier == identifiers[index]);
    }
    assert(seen == UINT32_MAX);
    if (frame) {
        state->listing += listed - start;
        state->first_pass += nanoseconds() - listed;
    }
    for (unsigned index = frame_size; index < reads; ++index) {
        unsigned member = index % frame_size;
        uint64_t offset = cached ? offsets[member] : resolve(reader, consumer, member);
        uint64_t identifier;
        memcpy(&identifier, base + offset + KVSPACE_XVALUE_HEAD_LEN, sizeof identifier);
        assert(identifier == identifiers[member]);
    }
}

static void measure_exchange(void *store, const char *location, workload_t producer,
                             workload_t consumer, const char *mode, unsigned frames, unsigned core,
                             kvspace_key_type_t discovery) {
    int ready[2], complete[2];
    assert(!pipe(ready) && !pipe(complete));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(ready[1]);
        close(complete[0]);
        select_core(core);
        void *reader = kvspaceConnect(location);
        assert(reader);
        uint8_t *base = kvspaceXvalueInProcessAddress(reader);
        assert(base != kvspaceXvalueInProcessAddress(store));
        bool cached = !strcmp(mode, "cached");
        unsigned reads = !strcmp(mode, "once") ? frame_size : read_count;
        discovery_t state = {0};
        uint64_t offsets[frame_size];
        signal_peer(complete[1]);
        for (unsigned frame = 0; frame <= frames; ++frame) {
            await_peer(ready[0]);
            if (discovery != KVSPACE_TYPE_INVALID) {
                discover_frame(reader, base, consumer, &state, frame, reads, cached);
                signal_peer(complete[1]);
                continue;
            }
            for (unsigned index = 0; index < read_count; ++index) {
                unsigned member = index % frame_size;
                if (!cached || index < frame_size)
                    offsets[member] = resolve(reader, consumer, member);
                uint64_t value;
                memcpy(&value, base + offsets[member] + KVSPACE_XVALUE_HEAD_LEN, sizeof value);
                assert(value == (uint64_t)frame * frame_size + member);
            }
            signal_peer(complete[1]);
        }
        if (discovery != KVSPACE_TYPE_INVALID)
            dprintf(STDOUT_FILENO, "enumerate,%u,%" PRIu64 "\nfirst,%u,%" PRIu64 "\n",
                    frames, state.listing, frames, state.first_pass);
        kvspaceClose(reader);
        _exit(0);
    }
    close(ready[0]);
    close(complete[1]);
    uint8_t *base = kvspaceXvalueInProcessAddress(store);
    await_peer(complete[0]);
    uint64_t start = 0;
    for (unsigned frame = 0; frame <= frames; ++frame) {
        if (frame == 1)
            start = nanoseconds();
        if (discovery != KVSPACE_TYPE_INVALID)
            publish_names(producer, discovery, frame);
        for (unsigned member = 0; member < frame_size; ++member) {
            allocate(store, producer, member);
            uint64_t value = (uint64_t)frame * frame_size + member;
            memcpy(base + producer.requests[member].offset + KVSPACE_XVALUE_HEAD_LEN, &value, sizeof value);
        }
        signal_peer(ready[1]);
        await_peer(complete[0]);
        for (unsigned member = 0; member < frame_size; ++member)
            release(store, producer, member);
    }
    uint64_t elapsed = nanoseconds() - start;
    wait_for_reader(child);
    close(ready[1]);
    close(complete[0]);
    printf("exchange,%u,%" PRIu64 "\n", frames, elapsed);
}

typedef struct {
    uint8_t bytes[10], length;
} expected_key_t;

static unsigned select_columns(const kvspace_segment_t *members, unsigned count, unsigned *selected,
                               int32_t boundary, const uint8_t *encoded_boundary) {
    unsigned found = 0;
    if (members->type == KVSPACE_UINT64) {
        for (unsigned index = 0; index < count; ++index) {
            uint64_t word;
            memcpy(&word, members[index].data, sizeof word);
            if ((int32_t)(word >> 32) < boundary)
                selected[found++] = index;
        }
    } else if (members->type == kvspaceArrayType(KVSPACE_INT32, 2)) {
        for (unsigned index = 0; index < count; ++index) {
            int32_t column;
            memcpy(&column, (const uint8_t *)members[index].data + sizeof column, sizeof column);
            if (column < boundary)
                selected[found++] = index;
        }
    } else {
        for (unsigned index = 0; index < count; ++index) {
            const uint8_t *bytes = members[index].data;
            unsigned start = 1 + abs((int)bytes[0] - 0x14);
            if (memcmp(bytes + start, encoded_boundary, members[index].length - start) < 0)
                selected[found++] = index;
        }
    }
    return found;
}

static void measure_members(void *reader, const kvspace_anchor_t *anchor, unsigned count, unsigned operations,
                            bool filter, int32_t boundary, const uint8_t *encoded_boundary,
                            const expected_key_t *expected) {
    uint8_t *base = kvspaceXvalueInProcessAddress(reader);
    kvspace_listing_t listing = {.members = calloc(count, sizeof(kvspace_segment_t)), .member_capacity = count,
                                 .data = malloc(10 * count), .data_capacity = 10 * count};
    unsigned *selected = calloc(count, sizeof *selected);
    uint64_t *observed = calloc(count, sizeof *observed);
    bool *seen = calloc(count, sizeof *seen);
    unsigned matches = filter ? count / 4 : count;
    uint64_t list_time = 0, filter_time = 0, lookup_time = 0;
    assert(operations % count == 0 && count % 32 == 0);
    for (unsigned pass = 0; pass <= operations / count; ++pass) {
        uint64_t start = nanoseconds();
        assert(!kvspaceListMembers(reader, NULL, 0, anchor, KVSPACE_KEY_SEGMENTS, &listing));
        uint64_t listed = nanoseconds();
        assert(listing.count == count);
        if (filter)
            assert(select_columns(listing.members, count, selected, boundary, encoded_boundary) == matches);
        uint64_t filtered = filter ? nanoseconds() : listed;
        for (unsigned index = 0; index < matches; ++index) {
            kvspace_segment_t *member = listing.members + (filter ? selected[index] : index);
            uint64_t offset;
            assert(!kvspaceResolveOffset(reader, member, 1, anchor, KVSPACE_KEY_SEGMENTS, &offset));
            memcpy(observed + index, base + offset + KVSPACE_XVALUE_HEAD_LEN, sizeof *observed);
        }
        uint64_t end = nanoseconds();
        if (pass) {
            list_time += listed - start;
            filter_time += filtered - listed;
            lookup_time += end - filtered;
        }
        memset(seen, 0, count * sizeof *seen);
        for (unsigned index = 0; index < matches; ++index) {
            uint64_t identifier = observed[index];
            assert(identifier < count && !seen[identifier] && (!filter || identifier % 32 < 8));
            const kvspace_segment_t *member = listing.members + (filter ? selected[index] : index);
            const expected_key_t *original = expected + identifier / 2;
            assert((identifier & 1) == member->directory && member->length == original->length);
            assert(!memcmp(member->data, original->bytes, member->length));
            seen[identifier] = true;
        }
    }
    printf("%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
           matches, listing.bytes, list_time, filter_time, lookup_time);
    fflush(stdout);
    free(seen);
    free(observed);
    free(selected);
    free(listing.data);
    free(listing.members);
}

static void inspect_bindings(void *store, const char *connection, kvspace_anchor_t *anchor, const char *kind,
                             unsigned count, unsigned operations, unsigned core, bool filter) {
    int32_t boundary;
    uint8_t encoded_boundary[5];
    assert(fread(&boundary, sizeof boundary, 1, stdin) == 1);
    assert(fread(encoded_boundary, sizeof encoded_boundary, 1, stdin) == 1);
    size_t bytes = count / 2 * sizeof(expected_key_t);
    expected_key_t *expected = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(expected != MAP_FAILED);
    int ready[2];
    assert(!pipe(ready));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(ready[1]);
        select_core(core);
        void *reader = kvspaceConnect(connection);
        assert(reader && kvspaceXvalueInProcessAddress(reader) != kvspaceXvalueInProcessAddress(store));
        await_peer(ready[0]);
        measure_members(reader, anchor, count, operations, filter, boundary, encoded_boundary, expected);
        kvspaceClose(reader);
        _exit(0);
    }
    close(ready[0]);
    for (unsigned index = 0; index < count / 2; ++index) {
        uint32_t ordinal;
        int32_t pair[2];
        uint8_t tuple[10], length;
        assert(fread(&ordinal, sizeof ordinal, 1, stdin) == 1 && ordinal < count / 2);
        assert(fread(pair, sizeof pair, 1, stdin) == 1);
        assert(fread(&length, 1, 1, stdin) == 1 && length >= 2 && length <= sizeof tuple);
        assert(fread(tuple, sizeof tuple, 1, stdin) == 1);
        kvspace_segment_t member = {pair, sizeof pair, kvspaceArrayType(KVSPACE_INT32, 2), 0};
        if (!strcmp(kind, "tuple"))
            member = (kvspace_segment_t){tuple, length, kvspaceArrayType(KVSPACE_UINT8, length), 0};
        else if (!strcmp(kind, "packed"))
            member.type = KVSPACE_UINT64;
        else
            assert(!strcmp(kind, "array"));
        expected[ordinal].length = member.length;
        memcpy(expected[ordinal].bytes, member.data, member.length);
        for (member.directory = 0; member.directory <= 1; ++member.directory) {
            uint64_t offset, identifier = 2 * ordinal + member.directory;
            assert(!kvspaceRealloc(store, &member, 1, anchor, KVSPACE_KEY_SEGMENTS, sizeof identifier, 0, &offset));
            memcpy(kvspaceXvalueInProcessAddress(store) + offset + KVSPACE_XVALUE_HEAD_LEN, &identifier, sizeof identifier);
        }
    }
    signal_peer(ready[1]);
    close(ready[1]);
    wait_for_reader(child);
    assert(!munmap(expected, bytes));
}

int main(int argument_count, char **arguments) {
    assert(argument_count == 8);
    const char *kind = arguments[1], *mode = arguments[3];
    unsigned count = strtoul(arguments[4], NULL, 10);
    unsigned operations = strtoul(arguments[5], NULL, 10);
    bool exchange = !strcmp(arguments[6], "exchange");
    char location[4096];
    assert(getcwd(location, sizeof location));
    char connection[4200];
    snprintf(connection, sizeof connection, "%s%s/store", address, location);
    void *store = kvspaceConnect(connection);
    assert(store);
    if (!strcmp(arguments[2], "coordinates")) {
        measure_coordinates(store, kind, count, operations, atoi(arguments[7]), !strcmp(arguments[6], "directory"));
        kvspaceClose(store);
        return 0;
    }
    const char *formats[] = {NULL, "binary", "segments", "literal", "strict"};
    unsigned format = 1;
    while (format <= KVSPACE_TEXT_STRICT && strcmp(formats[format], arguments[2]))
        ++format;
    assert(format <= KVSPACE_TEXT_STRICT);
    kvspace_anchor_t anchor;
    assert(!kvspaceMakeIndex(store, directory, sizeof directory - 1, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(store, directory, sizeof directory - 1, NULL, KVSPACE_TEXT_LITERAL, &anchor));
    if (!strcmp(arguments[6], "members")) {
        assert(!strcmp(mode, "reuse") || !strcmp(mode, "filter"));
        inspect_bindings(store, connection, &anchor, kind, count, operations, atoi(arguments[7]), !strcmp(mode, "filter"));
        kvspaceClose(store);
        return 0;
    }
    bool root = !strcmp(mode, "root");
    workload_t producer = prepare(count, kind, root || !strcmp(mode, "reader") ? NULL : &anchor, format);
    bool discover = !strcmp(arguments[6], "discover");
    if (exchange || discover) {
        assert(count == frame_size);
        kvspace_key_type_t type = KVSPACE_TYPE_INVALID;
        if (discover) {
            assert(!strcmp(kind, "array") || !strcmp(kind, "packed") || !strcmp(kind, "opaque"));
            type = !strcmp(kind, "array") ? kvspaceArrayType(KVSPACE_INT32, 2) :
                   !strcmp(kind, "packed") ? KVSPACE_UINT64 : kvspaceArrayType(KVSPACE_UINT8, 11);
        }
        workload_t consumer = discover ?
            (workload_t){.requests = calloc(count, sizeof(request_t)), .anchor = &anchor, .format = KVSPACE_KEY_SEGMENTS} :
            prepare(count, kind, root ? NULL : &anchor, format);
        assert(consumer.requests);
        measure_exchange(store, connection, producer, consumer, mode, operations, atoi(arguments[7]), type);
        dispose(consumer);
    } else if (!strcmp(arguments[6], "scan")) {
        measure_scan(store, connection, producer, count, !strcmp(mode, "scanning"), atoi(arguments[7]));
    } else {
        assert(operations >= count);
        unsigned *order = read_order(count, operations);
        uint64_t before = ((kvspace_t *)store)->header->used;
        measure_lookup(store, producer, count, operations, order);
        if (!strcmp(arguments[6], "directory")) {
            printf("growth,%u,%" PRIu64 "\n", count, ((kvspace_t *)store)->header->used - before);
            for (unsigned index = 0; index < count; ++index)
                release(store, producer, index);
            measure_directory(store, producer, count, operations, order, &anchor);
        }
        free(order);
    }
    kvspaceClose(store);
    dispose(producer);
    return 0;
}
#endif
