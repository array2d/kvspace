#undef NDEBUG
#include "kvspace_test_hooks.h"
#include <assert.h>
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
    assert(!kvspaceRealloc(store, "sub/", &anchor, 0, 0, &offset));
    assert(!kvspaceRealloc(store, "sub/value", &anchor, 8, 0, &offset));
    assert(kvspaceFree(store, "sub/", &anchor) == KVSPACE_HAS_CHILDREN);
    assert(!kvspaceFree(store, "sub/value", &anchor));
    assert(!kvspaceFree(store, "sub/", &anchor));
    reject(store, &anchor, "/x", KVSPACE_INVALID);
    reject(store, &anchor, "x//y", KVSPACE_INVALID);
    assert(!kvspaceRealloc(store, "·name", &anchor, 8, 0, &offset));
    verify_member(store, "/frameX/", &anchor, "·name", KVSPACE_OK, offset);
    assert(!kvspaceFree(store, "·name", &anchor));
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
    kvspaceClose(store);
    const char *files[] = {"store", "store.values.head", "store.values.body"};
    for (int index = 0; index < 3; index++) {
        snprintf(path, sizeof path, "%s/%s", directory, files[index]);
        assert(!unlink(path));
    }
    assert(!rmdir(directory));
}
