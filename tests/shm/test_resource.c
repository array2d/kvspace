#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { MAXIMUM_ALLOCATIONS = 4096 };
typedef struct {
    unsigned live[MAXIMUM_ALLOCATIONS], attempts, releases, fail, blocked;
} provider_t;

static int release_allocation(void *context, const kvspace_resource_identity_t *identity) {
    provider_t *provider = context;
    uint32_t number;
    if (identity->allocation.length != sizeof number)
        return -1;
    memcpy(&number, identity->allocation.data, sizeof number);
    if (number >= MAXIMUM_ALLOCATIONS)
        return -1;
    __atomic_add_fetch(&provider->attempts, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&provider->blocked, __ATOMIC_ACQUIRE))
        usleep(1000);
    if (__atomic_exchange_n(&provider->fail, 0, __ATOMIC_ACQ_REL))
        return -1;
    if (__atomic_exchange_n(&provider->live[number], 0, __ATOMIC_ACQ_REL))
        __atomic_add_fetch(&provider->releases, 1, __ATOMIC_SEQ_CST);
    return 0;
}

#ifdef KVSPACE_TEST_EXTENSION
KVSPACE_PUBLIC int kvspaceResourceExtensionRelease(void *context, const kvspace_resource_identity_t *identity) {
    return release_allocation(context, identity);
}
#else
#include "kvspace_test_hooks.h"
#include <sys/mman.h>
#include <sys/wait.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "resource test failed at line %d: %s\n", __LINE__, #expression); \
        exit(100); \
    } \
} while (0)
#define PATH(key) key, (sizeof(key) - 1), NULL, KVSPACE_TEXT_STRICT
#define KEY(key) key, strlen(key), NULL, KVSPACE_TEXT_STRICT
static char address[256];
static provider_t *provider;
static const kvspace_bytes_t device = {"dev\0ice", 7}, network = {"dev\0net", 7};
static const uint8_t attributes[] = {1, 3, 0, 'g', 'p', 'u'};
static const uint8_t updated_attributes[] = {1, 3, 0, 's', 'e', 't', 3, 1, 0, 7};

static kvspace_resource_identity_t identity_of(kvspace_bytes_t reclaimer, const uint32_t *allocation) {
    return (kvspace_resource_identity_t){reclaimer, {allocation, sizeof *allocation}};
}
static kvspace_resource_state_t state_of(void *space, kvspace_bytes_t reclaimer, uint32_t number) {
    kvspace_resource_identity_t identity = identity_of(reclaimer, &number);
    kvspace_resource_state_t state;
    CHECK(!kvspaceResourceState(space, &identity, &state));
    return state;
}
static int bind_value(void *space, const char *key, kvspace_bytes_t reclaimer, uint32_t number,
                      const kvspace_resource_identity_t *expected) {
    uint8_t descriptor[96];
    memset(descriptor, (uint8_t)number, sizeof descriptor);
    memcpy(descriptor, &number, sizeof number);
    kvspace_resource_t resource = {
        .identity = identity_of(reclaimer, &number),
        .descriptor = {descriptor, sizeof descriptor},
        .attributes = {attributes, sizeof attributes},
        .storage = reclaimer.length == network.length && !memcmp(reclaimer.data, network.data, network.length)
            ? KVSPACE_STORAGE_NETWORK : KVSPACE_STORAGE_DEVICE_MEMORY
    };
    return kvspaceBindResource(space, KEY(key), &resource, expected);
}
static void publish(void *space, const char *key, uint32_t number) {
    CHECK(!bind_value(space, key, device, number, NULL));
    CHECK(state_of(space, device, number) == KVSPACE_RESOURCE_BOUND);
}
static void check_snapshot(void *space, const char *key, const kvspace_anchor_t *anchor, uint32_t number) {
    kvspace_resource_t resource;
    uint8_t buffer[160];
    uint64_t required;
    CHECK(!kvspaceReadResource(space, key, strlen(key), anchor, KVSPACE_TEXT_STRICT, &resource,
                               NULL, 0, &required));
    CHECK(!resource.descriptor.data && resource.descriptor.length == 96);
    CHECK(required == device.length + sizeof number + 96 + sizeof attributes);
    CHECK(kvspaceReadResource(space, key, strlen(key), anchor, KVSPACE_TEXT_STRICT, &resource,
                              buffer, required - 1, &required) == KVSPACE_CAPACITY);
    CHECK(!kvspaceReadResource(space, key, strlen(key), anchor, KVSPACE_TEXT_STRICT, &resource,
                               buffer, sizeof buffer, &required));
    CHECK(resource.identity.reclaimer.length == device.length);
    CHECK(!memcmp(resource.identity.reclaimer.data, device.data, device.length));
    CHECK(resource.identity.allocation.length == sizeof number);
    CHECK(!memcmp(resource.identity.allocation.data, &number, sizeof number));
    CHECK(resource.storage == KVSPACE_STORAGE_DEVICE_MEMORY);
    CHECK(resource.descriptor.length == 96 && !memcmp(resource.descriptor.data, &number, sizeof number));
    CHECK(((const uint8_t *)resource.descriptor.data)[95] == (uint8_t)number);
    CHECK(resource.attributes.length == sizeof attributes);
    CHECK(!memcmp(resource.attributes.data, attributes, sizeof attributes));
}
static void check_missing(void *space, const char *key) {
    uint8_t data[160];
    kvspace_resource_t resource;
    uint64_t length;
    CHECK(kvspaceReadResource(space, KEY(key), &resource, data, sizeof data, &length) == KVSPACE_MISSING);
}
static void acknowledge(void *space, kvspace_bytes_t reclaimer, uint32_t number) {
    kvspace_resource_identity_t identity = identity_of(reclaimer, &number);
    CHECK(state_of(space, reclaimer, number) == KVSPACE_RESOURCE_PENDING);
    CHECK(!kvspaceAcknowledgeResourceRelease(space, &identity));
    CHECK(!kvspaceAcknowledgeResourceRelease(space, &identity));
    CHECK(state_of(space, reclaimer, number) == KVSPACE_RESOURCE_ABSENT);
}
static void check_empty(void *space, kvspace_bytes_t reclaimer) {
    uint64_t length;
    CHECK(kvspaceNextResourceRelease(space, reclaimer, NULL, 0, &length) == KVSPACE_MISSING && !length);
}
static uint32_t next_release(void *space, kvspace_bytes_t reclaimer) {
    uint32_t number;
    uint64_t length;
    CHECK(kvspaceNextResourceRelease(space, reclaimer, &number, 1, &length) == KVSPACE_CAPACITY);
    CHECK(length == sizeof number);
    CHECK(!kvspaceNextResourceRelease(space, reclaimer, &number, sizeof number, &length));
    CHECK(length == sizeof number);
    return number;
}
static void wait_for_child(pid_t child, int expected) {
    int result;
    CHECK(child > 0 && waitpid(child, &result, 0) == child);
    CHECK(WIFEXITED(result) && WEXITSTATUS(result) == expected);
}
static void *connect_space(void) {
    void *space = kvspaceConnect(address);
    CHECK(space);
    return space;
}
static void test_processes(void) {
    pid_t child = fork();
    if (!child) {
        void *space = connect_space();
        CHECK(!kvspaceMakeIndex(space, PATH("/model/")));
        provider->live[1] = 1;
        publish(space, "/model/@uint32:3/weight", 1);
        kvspaceClose(space);
        _exit(0);
    }
    wait_for_child(child, 0);
    child = fork();
    if (!child) {
        void *space = connect_space();
        kvspace_anchor_t anchor;
        CHECK(!kvspaceAnchorOf(space, PATH("/model/"), &anchor));
        check_snapshot(space, "@uint32:3/weight", &anchor, 1);
        check_snapshot(space, "/model/@uint32:3/weight", NULL, 1);
        kvspaceClose(space);
        _exit(0);
    }
    wait_for_child(child, 0);
    child = fork();
    if (!child) {
        void *space = connect_space();
        CHECK(!kvspaceDeleteTree(space, PATH("/model/")));
        kvspaceClose(space);
        _exit(0);
    }
    wait_for_child(child, 0);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        child = fork();
        if (!child) {
            void *holder = connect_space();
            uint32_t number = next_release(holder, device);
            CHECK(number == 1);
            kvspace_resource_identity_t identity = identity_of(device, &number);
            if (attempt)
                CHECK(!release_allocation(provider, &identity));
            _exit(0);
        }
        wait_for_child(child, 0);
        CHECK(provider->live[1] == !attempt);
    }
    void *space = connect_space();
    CHECK(next_release(space, device) == 1);
    CHECK(bind_value(space, "/other", device, 1, NULL) == KVSPACE_CONFLICT);
    publish(space, "/model/@uint32:3/weight", 2);
    uint32_t number = 1;
    kvspace_resource_identity_t identity = identity_of(device, &number);
    CHECK(!release_allocation(provider, &identity));
    CHECK(provider->releases == 1 && provider->attempts == 2);
    acknowledge(space, device, 1);
    check_snapshot(space, "/model/@uint32:3/weight", NULL, 2);
    CHECK(!kvspaceFree(space, PATH("/model/@uint32:3/weight")));
    acknowledge(space, device, 2);
    check_empty(space, device);
    kvspaceClose(space);
}

static void test_bind_and_replace(void *space) {
    uint64_t offset, length;
    uint32_t first = 10, second = 11, third = 12;
    kvspace_resource_identity_t expected = identity_of(device, &first);
    kvspace_resource_identity_t wrong = identity_of(network, &first);
    publish(space, "/tensor", first);
    CHECK(kvspaceResolveOffset(space, PATH("/tensor"), &offset) == KVSPACE_MANAGED);
    CHECK(kvspaceAcknowledgeResourceRelease(space, &expected) == KVSPACE_MANAGED);
    CHECK(bind_value(space, "/other", device, first, NULL) == KVSPACE_CONFLICT);
    CHECK(bind_value(space, "/tensor", device, second, NULL) == KVSPACE_CONFLICT);
    CHECK(bind_value(space, "/tensor", device, second, &wrong) == KVSPACE_CONFLICT);
    CHECK(bind_value(space, "/tensor", device, first, &expected) == KVSPACE_CONFLICT);
    CHECK(!bind_value(space, "/other", network, first, NULL));
    CHECK(!kvspaceFree(space, PATH("/other")));
    CHECK(next_release(space, network) == first);
    check_empty(space, device);
    kvspaceTestResourceFault(KVSPACE_TEST_RESOURCE_FULL);
    CHECK(bind_value(space, "/tensor", device, second, &expected) == KVSPACE_BACKEND);
    CHECK(bind_value(space, "/discard/nested", device, third, NULL) == KVSPACE_BACKEND);
    kvspaceTestResourceFault(0);
    CHECK(state_of(space, device, second) == KVSPACE_RESOURCE_ABSENT);
    CHECK(state_of(space, device, third) == KVSPACE_RESOURCE_ABSENT);
    check_snapshot(space, "/tensor", NULL, first);
    CHECK(kvspaceRealloc(space, PATH("/tensor"), 2097152, 0, &offset) == KVSPACE_BACKEND);
    check_snapshot(space, "/tensor", NULL, first);
    check_empty(space, device);
    CHECK(!kvspaceSetResourceAttributes(space, &expected, (kvspace_bytes_t){updated_attributes, sizeof updated_attributes}));
    CHECK(kvspaceSetResourceAttributes(space, &expected, (kvspace_bytes_t){attributes, 2}) == KVSPACE_INVALID);
    kvspace_resource_t resource;
    uint8_t buffer[180];
    CHECK(!kvspaceReadResource(space, PATH("/tensor"), &resource, buffer, sizeof buffer, &length));
    CHECK(resource.attributes.length == sizeof updated_attributes);
    CHECK(!memcmp(resource.attributes.data, updated_attributes, sizeof updated_attributes));
    CHECK(!memcmp(resource.descriptor.data, &first, sizeof first));
    CHECK(resource.storage == KVSPACE_STORAGE_DEVICE_MEMORY);
    CHECK(state_of(space, device, first) == KVSPACE_RESOURCE_BOUND);
    check_empty(space, device);
    resource.identity = identity_of(device, &second);
    resource.storage = KVSPACE_STORAGE_INLINE;
    CHECK(kvspaceBindResource(space, PATH("/tensor"), &resource, &expected) == KVSPACE_INVALID);
    resource.storage = KVSPACE_STORAGE_NETWORK;
    resource.attributes = (kvspace_bytes_t){attributes, 1};
    CHECK(kvspaceBindResource(space, PATH("/tensor"), &resource, &expected) == KVSPACE_INVALID);
    resource.attributes = (kvspace_bytes_t){0};
    CHECK(!kvspaceBindResource(space, PATH("/tensor"), &resource, &expected));
    CHECK(kvspaceSetResourceAttributes(space, &expected, resource.attributes) == KVSPACE_MISSING);
    CHECK(next_release(space, device) == first);
    acknowledge(space, network, first);
    acknowledge(space, device, first);
    CHECK(state_of(space, device, second) == KVSPACE_RESOURCE_BOUND);
    CHECK(!kvspaceReadResource(space, PATH("/tensor"), &resource, buffer, sizeof buffer, &length));
    CHECK(resource.storage == KVSPACE_STORAGE_NETWORK && !resource.attributes.length);
    uint64_t previous = kvspaceTestResourceOffset(space, &resource.identity);
    CHECK(!kvspaceRealloc(space, PATH("/tensor"), 96, 0, &offset));
    CHECK(offset == previous);
    const kvspaceXvalueHead *head = (const void *)(kvspaceXvalueInProcessAddress(space) + offset);
    CHECK(head->bodylen == 96 && kvspaceXvalueHeadStorage(head) == KVSPACE_STORAGE_INLINE);
    check_missing(space, "/tensor");
    CHECK(bind_value(space, "/tensor", device, third, NULL) == KVSPACE_CONFLICT);
    CHECK(!kvspaceFree(space, PATH("/tensor")));
    acknowledge(space, device, second);
    publish(space, "/tensor", third);
    expected = identity_of(device, &third);
    previous = kvspaceTestResourceOffset(space, &expected);
    CHECK(!kvspaceRealloc(space, PATH("/tensor"), 8192, 0, &offset));
    CHECK(offset != previous);
    head = (const void *)(kvspaceXvalueInProcessAddress(space) + offset);
    CHECK(head->bodylen == 8192 && kvspaceXvalueHeadStorage(head) == KVSPACE_STORAGE_INLINE);
    acknowledge(space, device, third);
    CHECK(!kvspaceFree(space, PATH("/tensor")));
    check_empty(space, device);
}

static void test_directories(void *space) {
    kvspace_anchor_t root, current, directory;
    CHECK(!kvspaceAnchorOf(space, PATH("/"), &root));
    publish(space, "/", 20);
    publish(space, "/a", 21);
    publish(space, "/a/", 22);
    CHECK(!kvspaceAnchorOf(space, PATH("/a/"), &directory));
    uint32_t number = 23;
    kvspace_resource_t resource = {
        .identity = identity_of(device, &number),
        .descriptor = {"child", 5}, .storage = KVSPACE_STORAGE_LOCAL
    };
    uint8_t coordinate[2] = {0, 47};
    kvspace_segment_t segment = {coordinate, sizeof coordinate, kvspaceArrayType(KVSPACE_UINT8, 2), 0};
    CHECK(!kvspaceBindResource(space, &segment, 1, &directory, KVSPACE_KEY_SEGMENTS, &resource, NULL));
    uint8_t binary[64], buffer[96];
    uint64_t length;
    CHECK(!kvspaceKeyEncode(PATH("/a/@[2]uint8:0,47"), binary, sizeof binary, &length));
    CHECK(!kvspaceReadResource(space, binary, length, NULL, KVSPACE_KEY_BINARY, &resource,
                               buffer, sizeof buffer, &length));
    CHECK(resource.storage == KVSPACE_STORAGE_LOCAL && !memcmp(resource.descriptor.data, "child", 5));
    CHECK(kvspaceFree(space, PATH("/a/")) == KVSPACE_HAS_CHILDREN);
    check_empty(space, device);
    CHECK(!kvspaceDeleteTree(space, PATH("/a/")));
    CHECK(!kvspaceDeleteTree(space, PATH("/a/")));
    CHECK(kvspaceReadResource(space, &segment, 1, &directory, KVSPACE_KEY_SEGMENTS, &resource,
                              buffer, sizeof buffer, &length) == KVSPACE_ANCHOR_INVALID);
    acknowledge(space, device, 23);
    acknowledge(space, device, 22);
    check_snapshot(space, "/a", NULL, 21);
    CHECK(!kvspaceFree(space, PATH("/")));
    acknowledge(space, device, 21);
    publish(space, "/a/b", 24);
    CHECK(!kvspaceDeleteTree(space, PATH("/")));
    acknowledge(space, device, 24);
    CHECK(!kvspaceAnchorOf(space, PATH("/"), &current));
    CHECK(root.node_offset == current.node_offset && root.epoch == current.epoch);
    check_snapshot(space, "", &root, 20);
    check_empty(space, device);
    CHECK(!kvspaceRealloc(space, PATH("/"), 0, 0, &length));
    acknowledge(space, device, 20);
}
static void test_copy(void *space) {
    uint64_t offset;
    publish(space, "/source", 30);
    CHECK(!kvspaceMakeIndex(space, PATH("/source/")));
    CHECK(!kvspaceRealloc(space, PATH("/source/plain"), 8, 0, &offset));
    memcpy(kvspaceXvalueInProcessAddress(space) + offset + KVSPACE_XVALUE_HEAD_LEN, "original", 8);
    publish(space, "/source/nested/external", 31);
    publish(space, "/target", 32);
    publish(space, "/target/", 33);
    publish(space, "/target/plain", 34);
    publish(space, "/target/other", 35);
    CHECK(!kvspaceCopy(space, PATH("/source"), PATH("/source")));
    CHECK(!kvspaceCopyTree(space, PATH("/source/"), PATH("/source/")));
    CHECK(kvspaceCopy(space, PATH("/source"), PATH("/target")) == KVSPACE_MANAGED);
    CHECK(kvspaceCopyTree(space, PATH("/source/"), PATH("/target/")) == KVSPACE_MANAGED);
    CHECK(kvspaceCopyTree(space, PATH("/source/"), PATH("/missing/")) == KVSPACE_MANAGED);
    CHECK(kvspaceAnchorOf(space, PATH("/missing/"), &(kvspace_anchor_t){0}) == KVSPACE_MISSING);
    check_snapshot(space, "/target", NULL, 32);
    check_snapshot(space, "/target/", NULL, 33);
    check_snapshot(space, "/target/plain", NULL, 34);
    check_snapshot(space, "/target/other", NULL, 35);
    check_empty(space, device);
    CHECK(!kvspaceFree(space, PATH("/source/nested/external")));
    acknowledge(space, device, 31);
    CHECK(!kvspaceRealloc(space, PATH("/source/invalid"), 8, 0, &offset));
    kvspaceXvalueHead *invalid = (void *)(kvspaceXvalueInProcessAddress(space) + offset);
    invalid->storage = UINT8_MAX;
    CHECK(kvspaceCopyTree(space, PATH("/source/"), PATH("/target/")) == KVSPACE_BACKEND);
    check_snapshot(space, "/target/", NULL, 33);
    check_snapshot(space, "/target/plain", NULL, 34);
    check_snapshot(space, "/target/other", NULL, 35);
    check_empty(space, device);
    CHECK(!kvspaceFree(space, PATH("/source/invalid")));
    CHECK(!kvspaceCopyTree(space, PATH("/source/"), PATH("/target/")));
    acknowledge(space, device, 33);
    acknowledge(space, device, 34);
    acknowledge(space, device, 35);
    check_snapshot(space, "/source", NULL, 30);
    check_snapshot(space, "/target", NULL, 32);
    CHECK(!kvspaceCopy(space, PATH("/source/plain"), PATH("/target")));
    CHECK(!kvspaceResolveOffset(space, PATH("/target"), &offset));
    CHECK(!memcmp(kvspaceXvalueInProcessAddress(space) + offset + KVSPACE_XVALUE_HEAD_LEN, "original", 8));
    acknowledge(space, device, 32);
    CHECK(!kvspaceDeleteTree(space, PATH("/")));
    acknowledge(space, device, 30);
    check_empty(space, device);
}

enum interruption { FIRST_BIND, SWAP_BINDING, REMOVE_KEY, RESET_INLINE, CONFIRM_RELEASE, EDIT_ATTRIBUTES };
static void interrupt_writer(enum interruption operation, unsigned point, uint32_t previous, uint32_t replacement) {
    pid_t child = fork();
    if (!child) {
        void *space = connect_space();
        kvspace_resource_identity_t identity = identity_of(device, &previous);
        uint64_t offset;
        kvspaceTestResourceFault(point);
        switch (operation) {
        case FIRST_BIND:
            bind_value(space, "/deep/sub/key", device, replacement, NULL);
            break;
        case SWAP_BINDING:
            bind_value(space, "/deep/sub/key", device, replacement, &identity);
            break;
        case REMOVE_KEY:
            kvspaceFree(space, PATH("/deep/sub/key"));
            break;
        case RESET_INLINE:
            kvspaceRealloc(space, PATH("/deep/sub/key"), 96, 0, &offset);
            break;
        case CONFIRM_RELEASE:
            kvspaceAcknowledgeResourceRelease(space, &identity);
            break;
        case EDIT_ATTRIBUTES:
            kvspaceSetResourceAttributes(space, &identity, (kvspace_bytes_t){updated_attributes, sizeof updated_attributes});
            break;
        }
        _exit(99);
    }
    wait_for_child(child, point);
}
static void test_writer_exit(void *space) {
    for (unsigned point = KVSPACE_TEST_RESOURCE_PREPARED; point <= KVSPACE_TEST_RESOURCE_RELEASED; ++point) {
        uint32_t first = 100 * point, second = first + 1;
        int committed = point != KVSPACE_TEST_RESOURCE_PREPARED;
        interrupt_writer(FIRST_BIND, point, 0, first);
        CHECK(state_of(space, device, first) == (committed ? KVSPACE_RESOURCE_BOUND : KVSPACE_RESOURCE_ABSENT));
        if (!committed) {
            check_missing(space, "/deep/sub/key");
            publish(space, "/deep/sub/key", first);
        }
        check_snapshot(space, "/deep/sub/key", NULL, first);
        int64_t count;
        uint64_t maximum;
        CHECK(!kvspaceListLength(space, PATH("/"), &count, &maximum) && count == 1);
        interrupt_writer(SWAP_BINDING, point, first, second);
        uint32_t live = committed ? second : first;
        check_snapshot(space, "/deep/sub/key", NULL, live);
        if (committed) {
            CHECK(next_release(space, device) == first);
            interrupt_writer(CONFIRM_RELEASE, point, first, 0);
            CHECK(state_of(space, device, first) == KVSPACE_RESOURCE_ABSENT);
        } else {
            CHECK(state_of(space, device, second) == KVSPACE_RESOURCE_ABSENT);
        }
        check_empty(space, device);
        interrupt_writer(REMOVE_KEY, point, live, 0);
        CHECK(!kvspaceListLength(space, PATH("/"), &count, &maximum) && count == !committed);
        if (!committed) {
            check_snapshot(space, "/deep/sub/key", NULL, live);
            CHECK(!kvspaceFree(space, PATH("/deep/sub/key")));
            interrupt_writer(CONFIRM_RELEASE, point, live, 0);
        }
        check_missing(space, "/deep/sub/key");
        CHECK(next_release(space, device) == live);
        acknowledge(space, device, live);
        live = first + 2;
        publish(space, "/deep/sub/key", live);
        interrupt_writer(RESET_INLINE, point, live, 0);
        uint64_t offset;
        if (committed) {
            CHECK(!kvspaceResolveOffset(space, PATH("/deep/sub/key"), &offset));
            const kvspaceXvalueHead *head = (const void *)(kvspaceXvalueInProcessAddress(space) + offset);
            CHECK(head->bodylen == 96 && !head->attrslen && kvspaceXvalueHeadStorage(head) == KVSPACE_STORAGE_INLINE);
        } else {
            check_snapshot(space, "/deep/sub/key", NULL, live);
            check_empty(space, device);
        }
        CHECK(!kvspaceFree(space, PATH("/deep/sub/key")));
        acknowledge(space, device, live);
        if (point != KVSPACE_TEST_RESOURCE_PUBLISHED) {
            ++live;
            publish(space, "/deep/sub/key", live);
            interrupt_writer(EDIT_ATTRIBUTES, point, live, 0);
            kvspace_resource_t resource;
            uint8_t buffer[200];
            CHECK(!kvspaceReadResource(space, PATH("/deep/sub/key"), &resource, buffer, sizeof buffer, &offset));
            CHECK(resource.attributes.length == (committed ? sizeof updated_attributes : sizeof attributes));
            check_empty(space, device);
            CHECK(!kvspaceDeleteTree(space, PATH("/deep/")));
            acknowledge(space, device, live);
        }
    }
    publish(space, "/deep/sub/key", 700);
    interrupt_writer(REMOVE_KEY, KVSPACE_TEST_RESOURCE_COMMITTED, 700, 0);
    pid_t child = fork();
    if (!child) {
        void *recovery = connect_space();
        kvspaceTestResourceFault(KVSPACE_TEST_RESOURCE_PUBLISHED);
        state_of(recovery, device, 700);
        _exit(99);
    }
    wait_for_child(child, KVSPACE_TEST_RESOURCE_PUBLISHED);
    CHECK(!kvspaceMakeIndex(space, PATH("/writer/")));
    CHECK(!kvspaceFree(space, PATH("/writer/")));
    check_missing(space, "/deep/sub/key");
    acknowledge(space, device, 700);
    check_empty(space, device);
}

static void wait_until_reclaimed(void *space, kvspace_bytes_t reclaimer, uint32_t number) {
    for (unsigned attempt = 0; attempt < 3000; ++attempt) {
        if (state_of(space, reclaimer, number) == KVSPACE_RESOURCE_ABSENT)
            return;
        usleep(1000);
    }
    CHECK(0);
}
static void test_extensions(void *space) {
    CHECK(kvspaceLoadResourceExtension(space, device, "/no/kvspace/extension", provider) == KVSPACE_MISSING);
    CHECK(kvspaceLoadResourceExtension(space, device, KVSPACE_LIBRARY_PATH, provider) == KVSPACE_INVALID);
    CHECK(kvspaceRegisterResourceExtension(space, device, NULL, provider) == KVSPACE_INVALID);
    provider->live[40] = provider->live[41] = 1;
    provider->fail = provider->blocked = 1;
    unsigned attempts = provider->attempts;
    unsigned releases = provider->releases;
    publish(space, "/gpu", 40);
    CHECK(!bind_value(space, "/object", network, 41, NULL));
    CHECK(!kvspaceFree(space, PATH("/object")));
    pid_t child = fork();
    if (!child) {
        void *holder = connect_space();
        CHECK(!kvspaceLoadResourceExtension(holder, device, RESOURCE_EXTENSION_PATH, provider));
        CHECK(kvspaceRegisterResourceExtension(holder, device, release_allocation, provider) == KVSPACE_CONFLICT);
        wait_until_reclaimed(holder, device, 40);
        CHECK(!kvspaceUnregisterResourceExtension(holder, device));
        CHECK(kvspaceUnregisterResourceExtension(holder, device) == KVSPACE_MISSING);
        kvspaceClose(holder);
        _exit(0);
    }
    CHECK(!kvspaceFree(space, PATH("/gpu")));
    for (unsigned attempt = 0; attempt < 3000 && __atomic_load_n(&provider->attempts, __ATOMIC_ACQUIRE) == attempts; ++attempt)
        usleep(1000);
    CHECK(__atomic_load_n(&provider->attempts, __ATOMIC_ACQUIRE) == attempts + 1);
    CHECK(next_release(space, device) == 40);
    uint64_t offset;
    CHECK(!kvspaceRealloc(space, PATH("/independent"), 8, 0, &offset));
    CHECK(!kvspaceResolveOffset(space, PATH("/independent"), &offset));
    CHECK(!kvspaceFree(space, PATH("/independent")));
    __atomic_store_n(&provider->blocked, 0, __ATOMIC_RELEASE);
    wait_for_child(child, 0);
    CHECK(provider->attempts == attempts + 2 && provider->releases == releases + 1);
    CHECK(!provider->live[40] && provider->live[41]);
    CHECK(next_release(space, network) == 41);
    void *holder = connect_space();
    uint8_t name[] = "dev\0net";
    CHECK(!kvspaceRegisterResourceExtension(holder, (kvspace_bytes_t){name, 7}, release_allocation, provider));
    memset(name, 0, sizeof name);
    wait_until_reclaimed(space, network, 41);
    kvspaceClose(holder);
    CHECK(provider->attempts == attempts + 3 && provider->releases == releases + 2);
    CHECK(!provider->live[41]);
    check_empty(space, network);
}

static int allocate_and_publish(void *space, uint32_t number, const kvspace_resource_identity_t *expected) {
    if (provider->fail)
        return KVSPACE_BACKEND;
    CHECK(!provider->live[number]);
    provider->live[number] = 1;
    int status = bind_value(space, "/full/", device, number, expected);
    if (status) {
        kvspace_resource_identity_t identity = identity_of(device, &number);
        CHECK(state_of(space, device, number) == KVSPACE_RESOURCE_ABSENT);
        CHECK(!release_allocation(provider, &identity));
    }
    return status;
}
static void test_capacity(void *space) {
    uint32_t number = 50;
    kvspace_resource_identity_t identity = identity_of(device, &number);
    unsigned releases = provider->releases;
    CHECK(!allocate_and_publish(space, number, NULL));
    kvspace_anchor_t original, replacement;
    CHECK(!kvspaceAnchorOf(space, PATH("/full/"), &original));
    uint64_t previous_offset = kvspaceTestResourceOffset(space, &identity);
    provider->fail = 1;
    CHECK(allocate_and_publish(space, 51, &identity) == KVSPACE_BACKEND);
    provider->fail = 0;
    CHECK(provider->live[number] && !provider->live[51] && provider->releases == releases);
    kvspaceTestResourceFault(KVSPACE_TEST_RESOURCE_FULL);
    CHECK(allocate_and_publish(space, 52, &identity) == KVSPACE_BACKEND);
    kvspaceTestResourceFault(0);
    CHECK(provider->live[number] && !provider->live[52] && provider->releases == releases + 1);
    char key[80];
    uint64_t offset;
    unsigned filled = 0;
    for (uint64_t size = 8192; size >= KVSPACE_XVALUE_HEAD_LEN; size /= 2) {
        for (;;) {
            snprintf(key, sizeof key, "/fill/@uint32:%u", filled++);
            int status = kvspaceRealloc(space, KEY(key), size - KVSPACE_XVALUE_HEAD_LEN, 0, &offset);
            if (status == KVSPACE_BACKEND)
                break;
            CHECK(status == KVSPACE_OK);
        }
    }
    CHECK(allocate_and_publish(space, 53, &identity) == KVSPACE_BACKEND);
    CHECK(provider->live[number] && !provider->live[53] && provider->releases == releases + 2);
    check_snapshot(space, "/full/", NULL, number);
    check_empty(space, device);
    kvspaceTestResourceFault(KVSPACE_TEST_RESOURCE_FULL);
    CHECK(!kvspaceFree(space, PATH("/full/")));
    kvspaceTestResourceFault(0);
    CHECK(next_release(space, device) == number);
    uint32_t successor = 54;
    kvspace_resource_identity_t current = identity_of(device, &successor);
    CHECK(!allocate_and_publish(space, successor, NULL));
    CHECK(!kvspaceAnchorOf(space, PATH("/full/"), &replacement));
    CHECK(original.node_offset == replacement.node_offset && original.epoch != replacement.epoch);
    CHECK(kvspaceTestResourceOffset(space, &current) == previous_offset);
    CHECK(!release_allocation(provider, &identity));
    acknowledge(space, device, number);
    CHECK(!provider->live[number] && provider->releases == releases + 3);
    CHECK(provider->live[successor]);
    check_snapshot(space, "", &replacement, successor);
    CHECK(!kvspaceFree(space, PATH("/full/")));
    CHECK(!release_allocation(provider, &current));
    acknowledge(space, device, successor);
    CHECK(!kvspaceDeleteTree(space, PATH("/fill/")));
}

enum { FIRST_SNAPSHOT = 1001, LAST_SNAPSHOT = 3000 };
static void replace_snapshot(void *space, uint32_t number) {
    uint32_t previous = number - 1;
    kvspace_resource_identity_t expected = identity_of(device, &previous);
    uint8_t descriptor[96], metadata[] = {1, 4, 0, 0, 0, 0, 0};
    memset(descriptor, (uint8_t)number, sizeof descriptor);
    memcpy(metadata + 3, &number, sizeof number);
    kvspace_resource_t resource = {
        .identity = identity_of(device, &number),
        .descriptor = {descriptor, sizeof descriptor},
        .attributes = {metadata, sizeof metadata},
        .storage = number % 2 ? KVSPACE_STORAGE_NETWORK : KVSPACE_STORAGE_DEVICE_MEMORY
    };
    CHECK(!kvspaceBindResource(space, PATH("/series"), &resource, number == FIRST_SNAPSHOT ? NULL : &expected));
}
static void test_concurrent_snapshots(void *space) {
    replace_snapshot(space, FIRST_SNAPSHOT);
    pid_t child = fork();
    if (!child) {
        void *writer = connect_space();
        for (uint32_t number = FIRST_SNAPSHOT + 1; number <= LAST_SNAPSHOT; ++number)
            replace_snapshot(writer, number);
        kvspaceClose(writer);
        _exit(0);
    }
    CHECK(child > 0);
    uint32_t last = FIRST_SNAPSHOT;
    do {
        kvspace_resource_t resource;
        uint8_t buffer[160];
        uint64_t length;
        CHECK(!kvspaceReadResource(space, PATH("/series"), &resource, buffer, sizeof buffer, &length));
        uint32_t number;
        memcpy(&number, resource.identity.allocation.data, sizeof number);
        CHECK(number >= last && number <= LAST_SNAPSHOT);
        CHECK(resource.storage == (number % 2 ? KVSPACE_STORAGE_NETWORK : KVSPACE_STORAGE_DEVICE_MEMORY));
        CHECK(resource.attributes.length == 7 && !memcmp((uint8_t *)resource.attributes.data + 3, &number, sizeof number));
        CHECK(resource.descriptor.length == 96);
        for (unsigned index = 0; index < 96; ++index)
            CHECK(((const uint8_t *)resource.descriptor.data)[index] == (uint8_t)number);
        last = number;
    } while (last < LAST_SNAPSHOT);
    wait_for_child(child, 0);
    CHECK(!kvspaceFree(space, PATH("/series")));
    for (unsigned count = FIRST_SNAPSHOT; count <= LAST_SNAPSHOT; ++count) {
        uint32_t number = next_release(space, device);
        CHECK(number >= FIRST_SNAPSHOT && number <= LAST_SNAPSHOT);
        acknowledge(space, device, number);
    }
    check_empty(space, device);
}

static void test_pending_work(void *space) {
    enum { FIRST = 10000, LIVE = 4096 };
    char path[64];
    CHECK(!kvspaceMakeIndex(space, PATH("/live/")));
    kvspace_anchor_t anchor;
    CHECK(!kvspaceAnchorOf(space, PATH("/live/"), &anchor));
    uint64_t offset;
    CHECK(!kvspaceRealloc(space, PATH("/live/plain"), 8, 0, &offset));
    for (uint32_t index = 0; index < LIVE; ++index) {
        snprintf(path, sizeof path, "/live/@uint32:%u", index);
        publish(space, path, FIRST + index);
    }
    check_empty(space, device);
    CHECK(kvspaceTestPendingVisits() == 0);
    unsigned attempts = provider->attempts;
    CHECK(!kvspaceRegisterResourceExtension(space, network, release_allocation, provider));
    for (unsigned index = 0; index < LIVE; ++index) {
        uint64_t resolved;
        CHECK(!kvspaceResolveOffset(space, "plain", 5, &anchor, KVSPACE_TEXT_STRICT, &resolved) && resolved == offset);
        CHECK(!kvspaceResolveOffset(space, PATH("/live/plain"), &resolved) && resolved == offset);
    }
    CHECK(!kvspaceUnregisterResourceExtension(space, network) && provider->attempts == attempts);
    CHECK(!kvspaceFree(space, PATH("/live/@uint32:0")));
    CHECK(next_release(space, device) == FIRST && kvspaceTestPendingVisits() == 1);
    acknowledge(space, device, FIRST);
    check_empty(space, device);
    CHECK(kvspaceTestPendingVisits() == 0);
    CHECK(!kvspaceDeleteTree(space, PATH("/live/")));
    for (unsigned index = 1; index < LIVE; ++index) {
        uint32_t number = next_release(space, device);
        CHECK(number > FIRST && number < FIRST + LIVE && kvspaceTestPendingVisits() == 1);
        acknowledge(space, device, number);
    }
    check_empty(space, device);
}

int main(void) {
    char directory[] = "/tmp/kvspace-resource-XXXXXX";
    CHECK(mkdtemp(directory));
    snprintf(address, sizeof address, "shm://%s/space", directory);
    kvspaceTestSetDataSize(2097152);
    provider = mmap(NULL, sizeof *provider, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(provider != MAP_FAILED);
    test_processes();
    void *space = connect_space();
    test_pending_work(space);
    test_concurrent_snapshots(space);
    test_capacity(space);
    test_extensions(space);
    test_writer_exit(space);
    test_directories(space);
    test_copy(space);
    test_bind_and_replace(space);
    check_empty(space, device);
    check_empty(space, network);
    kvspaceClose(space);
    CHECK(!munmap(provider, sizeof *provider));
    char path[320];
    const char *suffixes[] = {".values.head", ".values.body", ""};
    for (size_t index = 0; index < 3; ++index) {
        snprintf(path, sizeof path, "%s%s", address + 6, suffixes[index]);
        CHECK(!unlink(path));
    }
    CHECK(!rmdir(directory));
    puts("resource bindings, crash recovery and local extensions ok");
    return 0;
}
#endif
