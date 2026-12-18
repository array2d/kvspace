#undef NDEBUG
#include "kvspace_test_hooks.h"
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void verify_member(void *store, const char *directory, const kvspace_anchor_t *anchor,
                          const char *suffix, int expected, uint64_t offset) {
    char path[1024];
    assert(snprintf(path, sizeof path, "%s%s", directory, suffix) < (int)sizeof path);
    uint64_t absolute = UINT64_MAX, relative = UINT64_MAX;
    assert(kvspaceResolveOffset(store, path, NULL, &absolute) == expected);
    assert(kvspaceResolveOffset(store, suffix, anchor, &relative) == expected);
    assert(absolute == offset && relative == offset);
}
static void reject(void *store, const kvspace_anchor_t *anchor, const char *suffix, int expected) {
    uint64_t offset = UINT64_MAX;
    assert(kvspaceRealloc(store, suffix, anchor, 16, 0, &offset) == expected && !offset);
    assert(kvspaceFree(store, suffix, anchor) == expected);
}
static void promote(void *store, const char *directory, const kvspace_anchor_t *anchor) {
    uint64_t offsets[64];
    for (int number = 0; number < 64; number++) {
        char suffix[] = {(char)('A' + number), 'x', 0};
        assert(!kvspaceRealloc(store, suffix, anchor, 8, 0, &offsets[number]));
    }
    kvspace_anchor_t current;
    assert(!kvspaceAnchorOf(store, directory, &current));
    assert(current.node_offset != anchor->node_offset);
    assert(kvspaceFree(store, "", anchor) == KVSPACE_HAS_CHILDREN);
    for (int number = 0; number < 64; number++) {
        char suffix[] = {(char)('A' + number), 'x', 0};
        verify_member(store, directory, anchor, suffix, KVSPACE_OK, offsets[number]);
        assert(!kvspaceFree(store, suffix, anchor));
        assert(kvspaceFree(store, suffix, anchor) == KVSPACE_MISSING);
    }
}
static int entered[2], resume_operation[2], contended[2];
static atomic_bool observed_contention;
static kvspace_anchor_t directory_anchor;

static void signal_event(int channel[2]) {
    assert(write(channel[1], "!", 1) == 1);
}
static void wait_event(int channel[2]) {
    char event;
    assert(read(channel[0], &event, 1) == 1 && event == '!');
}
static _Atomic(const char *) paused_key;
static void pause_operation(const char *key) {
    if (!key) {
        if (!atomic_exchange(&observed_contention, true))
            signal_event(contended);
        return;
    }
    const char *target = atomic_load(&paused_key);
    if (target && !strcmp(key, target) && atomic_exchange(&paused_key, NULL)) {
        signal_event(entered);
        wait_event(resume_operation);
    }
}
static void *resize_member(void *store) {
    uint64_t offset;
    assert(!kvspaceRealloc(store, "4", &directory_anchor, 600, 0, &offset));
    return NULL;
}
static void *resolve_member(void *store) {
    uint64_t offset;
    assert(!kvspaceResolveOffset(store, "4", &directory_anchor, &offset));
    verify_member(store, "/1/2/3/", &directory_anchor, "4", KVSPACE_OK, offset);
    return NULL;
}
static void *delete_parent(void *store) {
    assert(!kvspaceDeltree(store, "/1/2/"));
    return NULL;
}
static void *list_members(void *store) {
    int64_t count;
    uint32_t maximum;
    assert(!kvspaceListlen(store, "/1/2/3/", &count, &maximum) && count == 2 && maximum == 1);
    return NULL;
}
static void verify_shared_readers(void *store) {
    pthread_t reader, writer;
    atomic_store(&observed_contention, false);
    atomic_store(&paused_key, "/1/2/3/");
    kvspaceTestIndexOperationProbe(pause_operation);
    assert(!pthread_create(&reader, NULL, list_members, store));
    wait_event(entered);
    char names[4];
    uint32_t length, count;
    assert(!kvspaceList(store, "/1/2/3/", names, sizeof names, &length, &count, NULL));
    assert(count == 2 && length == 4);
    resolve_member(store);
    assert(!kvspaceCp(store, "/1/2/3/4", "/copied"));
    assert(!kvspaceCpdir(store, "/1/2/3/", "/copied-tree/"));
    assert(!pthread_create(&writer, NULL, resize_member, store));
    wait_event(contended);
    signal_event(resume_operation);
    assert(!pthread_join(reader, NULL) && !pthread_join(writer, NULL));
    kvspaceTestIndexOperationProbe(NULL);
    assert(!kvspaceCp(store, "/1/2/3/4", "/1/2/3/4"));
    assert(!kvspaceCpdir(store, "/1/2/3/", "/1/2/30/"));
    uint64_t offset;
    assert(!kvspaceResolveOffset(store, "/1/2/30/4", NULL, &offset));
}
static void verify_owner_exit(void *store, const char *address, bool reading) {
    uint64_t offset;
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        kvspaceClose(store);
        void *other = kvspaceConnect(address);
        assert(other);
        atomic_store(&paused_key, reading ? "/1/2/3/" : "4");
        kvspaceTestIndexOperationProbe(pause_operation);
        if (reading)
            list_members(other);
        else
            resize_member(other);
        _exit(1);
    }
    wait_event(entered);
    if (reading)
        list_members(store);
    else
        assert(!kvspaceRealloc(store, "5", &directory_anchor, 16, 0, &offset));
    assert(!kill(child, SIGKILL));
    int status;
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
    assert(!kvspaceRealloc(store, "/1/2/3/4", NULL, 32, 0, &offset));
    verify_member(store, "/1/2/3/", &directory_anchor, "4", KVSPACE_OK, offset);
}
static void verify_parallel_access(void *store, const char *address) {
    uint64_t offset;
    assert(!kvspaceMkindex(store, "/1/2/3/"));
    assert(!kvspaceAnchorOf(store, "/1/2/3/", &directory_anchor));
    assert(!kvspaceRealloc(store, "4", &directory_anchor, 16, 0, &offset));
    assert(!kvspaceRealloc(store, "5", &directory_anchor, 16, 0, &offset));
    assert(!pipe(entered) && !pipe(resume_operation) && !pipe(contended));
    atomic_store(&paused_key, "4");
    kvspaceTestIndexOperationProbe(pause_operation);
    pthread_t writer, deleting;
    assert(!pthread_create(&writer, NULL, resize_member, store));
    wait_event(entered);
    assert(!kvspaceRealloc(store, "/1/2/3/5", NULL, 600, 0, &offset));
    verify_member(store, "/1/2/3/", &directory_anchor, "5", KVSPACE_OK, offset);
    pthread_t reader;
    assert(!pthread_create(&reader, NULL, resolve_member, store));
    wait_event(contended);
    signal_event(resume_operation);
    assert(!pthread_join(writer, NULL) && !pthread_join(reader, NULL));
    atomic_store(&observed_contention, false);
    atomic_store(&paused_key, "4");
    assert(!pthread_create(&writer, NULL, resize_member, store));
    wait_event(entered);
    assert(!pthread_create(&deleting, NULL, delete_parent, store));
    wait_event(contended);
    assert(!kvspaceRealloc(store, "/unrelated", NULL, 8, 0, &offset));
    signal_event(resume_operation);
    assert(!pthread_join(writer, NULL) && !pthread_join(deleting, NULL));
    verify_member(store, "/1/2/3/", &directory_anchor, "4", KVSPACE_MISSING, 0);
    verify_member(store, "/1/2/3/", &directory_anchor, "5", KVSPACE_MISSING, 0);
    kvspaceTestIndexOperationProbe(NULL);
    assert(!kvspaceRealloc(store, "4", &directory_anchor, 16, 0, &offset));
    verify_owner_exit(store, address, false);
    verify_shared_readers(store);
    verify_owner_exit(store, address, true);
    assert(!kvspaceDeltree(store, "/1/2/"));
    for (int side = 0; side < 2; side++) {
        close(entered[side]);
        close(resume_operation[side]);
        close(contended[side]);
    }
}
typedef struct {
    void *store;
    int number;
    kvspace_anchor_t directory;
} concurrent_insert_t;
static void *insert_members(void *argument) {
    concurrent_insert_t *request = argument;
    for (int index = 0; index < 128; index++) {
        char path[128];
        snprintf(path, sizeof path, "/parallel/%ccommon-prefix-%d/%d", 'A' + index % 64, index, request->number);
        const char *key = request->number % 2 ? path : path + strlen("/parallel/");
        const kvspace_anchor_t *anchor = request->number % 2 ? NULL : &request->directory;
        uint64_t offset, resolved;
        assert(!kvspaceRealloc(request->store, key, anchor, 16, 0, &offset));
        assert(!kvspaceResolveOffset(request->store, path, NULL, &resolved) && resolved == offset);
    }
    return NULL;
}
static void verify_concurrent_insertion(void *store) {
    enum { writers = 8 };
    pthread_t threads[writers];
    concurrent_insert_t requests[writers];
    kvspace_anchor_t anchor;
    assert(!kvspaceMkindex(store, "/parallel/"));
    assert(!kvspaceAnchorOf(store, "/parallel/", &anchor));
    for (int number = 0; number < writers; number++) {
        requests[number] = (concurrent_insert_t){store, number, anchor};
        assert(!pthread_create(&threads[number], NULL, insert_members, &requests[number]));
    }
    for (int number = 0; number < writers; number++)
        assert(!pthread_join(threads[number], NULL));
    assert(!kvspaceCpdir(store, "/parallel/", "/replica/"));
    assert(!kvspaceDeltree(store, "/parallel/"));
    for (int index = 0; index < 128; index++) {
        char path[128];
        snprintf(path, sizeof path, "/replica/%ccommon-prefix-%d/", 'A' + index % 64, index);
        int64_t count;
        uint32_t maximum;
        assert(!kvspaceListlen(store, path, &count, &maximum) && count == writers);
    }
    assert(!kvspaceDeltree(store, "/replica/"));
}
int main(void) {
    char directory[] = "/tmp/kvspace-anchor-write-XXXXXX", address[256], path[256];
    assert(mkdtemp(directory));
    snprintf(address, sizeof address, "shm://%s/store", directory);
    kvspaceTestSetDataSize(1u << 21);
    void *store = kvspaceConnect(address);
    assert(store && !kvspaceMkindex(store, "/"));
    kvspace_anchor_t root, anchor;
    assert(!kvspaceAnchorOf(store, "/", &root));
    promote(store, "/", &root);
    reject(store, &root, ".kvspace-meta/blocked", KVSPACE_INVALID);
    assert(!kvspaceMkindex(store, "/frameX/"));
    assert(!kvspaceAnchorOf(store, "/frameX/", &anchor));
    assert(!kvspaceMkindex(store, "/frameY/"));
    promote(store, "/frameX/", &anchor);
    assert(!kvspaceFree(store, "", &anchor));
    verify_member(store, "/frameX/", &anchor, "", KVSPACE_MISSING, 0);
    uint64_t offset, previous;
    assert(!kvspaceRealloc(store, "name", &anchor, 8, 0, &offset));
    verify_member(store, "/frameX/", &anchor, "", KVSPACE_MISSING, 0);
    assert(!kvspaceRealloc(store, "", &anchor, 0, 0, &previous));
    verify_member(store, "/frameX/", &anchor, "", KVSPACE_OK, previous);
    assert(!kvspaceRealloc(store, "name", &anchor, 4, 0, &previous) && previous == offset);
    assert(!kvspaceRealloc(store, "name", &anchor, 600, 8, &offset) && previous != offset);
    assert(kvspaceRealloc(store, "name", &anchor, 1u << 22, 0, &previous) == KVSPACE_BACKEND);
    assert(previous == 0);
    verify_member(store, "/frameX/", &anchor, "name", KVSPACE_OK, offset);
    assert(!kvspaceRealloc(store, "name/child", &anchor, 8, 0, &offset));
    assert(!kvspaceFree(store, "name", &anchor));
    verify_member(store, "/frameX/", &anchor, "name/child", KVSPACE_OK, offset);
    assert(!kvspaceRealloc(store, "sub·", &anchor, 0, 0, &offset));
    assert(!kvspaceRealloc(store, "sub·value", &anchor, 8, 0, &offset));
    assert(kvspaceFree(store, "sub·", &anchor) == KVSPACE_HAS_CHILDREN);
    assert(!kvspaceFree(store, "sub·value", &anchor));
    assert(!kvspaceFree(store, "sub·", &anchor));
    reject(store, &anchor, "/x", KVSPACE_INVALID);
    reject(store, &anchor, "·x", KVSPACE_INVALID);
    reject(store, &anchor, "x/·y", KVSPACE_INVALID);
    kvspace_anchor_t invalid = anchor;
    invalid.node_offset++;
    reject(store, &invalid, "name", KVSPACE_ANCHOR_INVALID);
    invalid = anchor;
    invalid.flags = 0;
    reject(store, &invalid, "name", KVSPACE_ANCHOR_INVALID);
    char long_name[1025];
    memset(long_name, 'x', sizeof long_name);
    long_name[1024 - anchor.depth] = 0;
    reject(store, &anchor, long_name, KVSPACE_INVALID);
    long_name[1023 - anchor.depth] = 0;
    assert(!kvspaceRealloc(store, long_name, &anchor, 1, 0, &offset));
    verify_member(store, "/frameX/", &anchor, long_name, KVSPACE_OK, offset);
    assert(!kvspaceDeltree(store, "/frameX/"));
    verify_member(store, "/frameX/", &anchor, long_name, KVSPACE_MISSING, 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        void *other = kvspaceConnect(address);
        assert(other && !kvspaceRealloc(other, "new", &anchor, 8, 0, &offset));
        assert(!kvspaceFree(other, "new", &anchor));
        assert(!kvspaceRealloc(other, "new", &anchor, 32, 0, &offset));
        kvspaceClose(other);
        kvspaceClose(store);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!kvspaceResolveOffset(store, "/frameX/new", NULL, &offset));
    verify_member(store, "/frameX/", &anchor, "new", KVSPACE_OK, offset);
    assert(!kvspaceFree(store, "new", &anchor));
    assert(!kvspaceFree(store, "/frameY/", NULL));
    assert(!kvspaceFree(store, "", &root));
    verify_parallel_access(store, address);
    verify_concurrent_insertion(store);
    kvspaceClose(store);
    const char *files[] = {"store", "store.values.head", "store.values.body"};
    for (int index = 0; index < 3; index++) {
        snprintf(path, sizeof path, "%s/%s", directory, files[index]);
        assert(!unlink(path));
    }
    assert(!rmdir(directory));
}
