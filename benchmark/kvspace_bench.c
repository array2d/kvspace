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

static uint64_t nanoseconds(void) {
    struct timespec current;
    assert(!clock_gettime(CLOCK_MONOTONIC, &current));
    return (uint64_t)current.tv_sec * 1000000000 + current.tv_nsec;
}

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
        .member_capacity = count, .data = malloc(count * 18), .data_capacity = count * 18};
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

static void measure_lookup(void *store, workload_t workload, unsigned count, unsigned operations,
                           const unsigned *order) {
    for (unsigned index = 0; index < count; ++index)
        allocate(store, workload, index);
    for (unsigned index = 0; index < count; ++index)
        assert(resolve(store, workload, index) == workload.requests[index].offset);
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

static void measure_exchange(void *store, const char *location, workload_t producer,
                             workload_t consumer, const char *mode, unsigned frames, unsigned core) {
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
        uint64_t offsets[frame_size];
        signal_peer(complete[1]);
        for (unsigned frame = 0; frame <= frames; ++frame) {
            await_peer(ready[0]);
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

int main(int argument_count, char **arguments) {
    assert(argument_count == 8);
    const char *kind = arguments[1], *mode = arguments[3];
    unsigned count = strtoul(arguments[4], NULL, 10);
    unsigned operations = strtoul(arguments[5], NULL, 10);
    bool exchange = !strcmp(arguments[6], "exchange");
    const char *formats[] = {NULL, "binary", "segments", "literal", "strict"};
    unsigned format = 1;
    while (format <= KVSPACE_TEXT_STRICT && strcmp(formats[format], arguments[2]))
        ++format;
    assert(format <= KVSPACE_TEXT_STRICT);
    char location[4096];
    assert(getcwd(location, sizeof location));
    char connection[4200];
    snprintf(connection, sizeof connection, "%s%s/store", address, location);
    void *store = kvspaceConnect(connection);
    assert(store);
    kvspace_anchor_t anchor;
    assert(!kvspaceMakeIndex(store, directory, sizeof directory - 1, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(store, directory, sizeof directory - 1, NULL, KVSPACE_TEXT_LITERAL, &anchor));
    bool root = !strcmp(mode, "root");
    workload_t producer = prepare(count, kind, root || !strcmp(mode, "reader") ? NULL : &anchor, format);
    if (exchange) {
        assert(count == frame_size);
        workload_t consumer = prepare(count, kind, root ? NULL : &anchor, format);
        measure_exchange(store, connection, producer, consumer, mode, operations, atoi(arguments[7]));
        dispose(consumer);
    } else if (!strcmp(arguments[6], "scan")) {
        measure_scan(store, connection, producer, count, !strcmp(mode, "scanning"), atoi(arguments[7]));
    } else {
        assert(operations >= count);
        unsigned *order = malloc(operations * sizeof *order);
        assert(order && fread(order, sizeof *order, operations, stdin) == operations);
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
