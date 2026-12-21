#undef NDEBUG
#include "kvspace_test_hooks.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static void verify_member(void *store, const char *directory, const kvspace_anchor_t *anchor,
                          const char *suffix, int expected, uint64_t offset) {
    char path[2048];
    assert(snprintf(path, sizeof path, "%s%s", directory, suffix) < (int)sizeof path);
    uint64_t absolute = UINT64_MAX, relative = UINT64_MAX;
    assert(kvspaceResolveOffset(store, KVSPACE_LITERAL(path, NULL), &absolute) == expected);
    assert(kvspaceResolveOffset(store, KVSPACE_LITERAL(suffix, anchor), &relative) == expected);
    assert(absolute == offset && relative == offset);
}
static void reject(void *store, const kvspace_anchor_t *anchor, const char *suffix, int expected) {
    uint64_t offset = UINT64_MAX;
    assert(kvspaceRealloc(store, KVSPACE_LITERAL(suffix, anchor), 16, 0, &offset) == expected && !offset);
    assert(kvspaceFree(store, KVSPACE_LITERAL(suffix, anchor)) == expected);
}
static void promote(void *store, const char *directory, const kvspace_anchor_t *anchor) {
    uint64_t offsets[64];
    for (int number = 0; number < 64; number++) {
        char suffix[] = {(char)('A' + number), 'x', 0};
        assert(!kvspaceRealloc(store, KVSPACE_LITERAL(suffix, anchor), 8, 0, &offsets[number]));
    }
    kvspace_anchor_t current;
    assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL(directory, NULL), &current));
    assert(current.node_offset == anchor->node_offset);
    assert(kvspaceFree(store, KVSPACE_LITERAL("", anchor)) == KVSPACE_HAS_CHILDREN);
    for (int number = 0; number < 64; number++) {
        char suffix[] = {(char)('A' + number), 'x', 0};
        verify_member(store, directory, anchor, suffix, KVSPACE_OK, offsets[number]);
        assert(!kvspaceFree(store, KVSPACE_LITERAL(suffix, anchor)));
        assert(kvspaceFree(store, KVSPACE_LITERAL(suffix, anchor)) == KVSPACE_MISSING);
    }
}
static void test_name_reuse(void *store, const char *address) {
    char names[2][4097];
    for (int index = 0; index < 2; ++index) {
        memset(names[index], 'a' + index, sizeof names[index] - 1);
        names[index][sizeof names[index] - 1] = 0;
    }
    kvspace_anchor_t directory;
    assert(!kvspaceMakeIndex(store, KVSPACE_LITERAL("/loop/", NULL)));
    assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL("/loop/", NULL), &directory));
    int ready[2];
    assert(!pipe(ready));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(ready[0]);
        void *other = kvspaceConnect(address);
        assert(other && write(ready[1], "r", 1) == 1);
        close(ready[1]);
        char name[sizeof names[0]];
        for (unsigned round = 0; round < 10000; ++round) {
            uint64_t bytes, count, offset;
            assert(!kvspaceList(other, KVSPACE_LITERAL("/loop/", NULL), name, sizeof name, &bytes, &count, NULL));
            assert(count <= 1 && bytes == count * sizeof name);
            if (count)
                assert(!memcmp(name, names[0], bytes) || !memcmp(name, names[1], bytes));
            int status = kvspaceResolveOffset(other, KVSPACE_LITERAL(names[round % 2], &directory), &offset);
            assert(status == KVSPACE_OK || status == KVSPACE_MISSING);
        }
        kvspaceClose(other);
        _exit(0);
    }
    close(ready[1]);
    char signal;
    assert(read(ready[0], &signal, 1) == 1);
    close(ready[0]);
    for (unsigned round = 0; round < 5000; ++round) {
        uint64_t offset;
        assert(!kvspaceRealloc(store, KVSPACE_LITERAL(names[round % 2], &directory), 8, 0, &offset));
        assert(!kvspaceFree(store, KVSPACE_LITERAL(names[round % 2], &directory)));
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!kvspaceFree(store, KVSPACE_LITERAL("/loop/", NULL)));
}
static void test_copy_failure(void *store) {
    uint64_t keep, offset;
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("/safe/keep", NULL), 8, 0, &keep));
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("/big/first", NULL), 8, 0, &offset));
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("/big/value", NULL), 1300000, 0, &offset));
    assert(kvspaceCopyTree(store, KVSPACE_LITERAL("/big", NULL), KVSPACE_LITERAL("/safe", NULL)) == KVSPACE_BACKEND);
    assert(kvspaceTestNameReferences(store, "first") == 1);
    assert(kvspaceTestNameReferences(store, "value") == 1);
    assert(!kvspaceResolveOffset(store, KVSPACE_LITERAL("/safe/keep", NULL), &offset) && offset == keep);
    assert(kvspaceResolveOffset(store, KVSPACE_LITERAL("/safe/first", NULL), &offset) == KVSPACE_MISSING);
    assert(kvspaceResolveOffset(store, KVSPACE_LITERAL("/safe/value", NULL), &offset) == KVSPACE_MISSING);
    assert(!kvspaceDeleteTree(store, KVSPACE_LITERAL("/big", NULL)));
    assert(!kvspaceDeleteTree(store, KVSPACE_LITERAL("/safe", NULL)));
}
static void test_name_exhaustion(const char *address) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        void *store = kvspaceConnect(address);
        assert(store);
        struct rlimit limit;
        assert(!getrlimit(RLIMIT_FSIZE, &limit));
        limit.rlim_cur = 65u << 20;
        assert(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
        assert(!setrlimit(RLIMIT_FSIZE, &limit));
        size_t length = 1u << 20;
        char *key = malloc(length + 2);
        assert(key);
        memset(key, 'x', length + 1);
        key[0] = '/';
        key[length + 1] = 0;
        uint64_t offset;
        int number = 0;
        for (; number < 65; ++number) {
            key[1] = 'A' + number;
            int status = kvspaceRealloc(store, KVSPACE_LITERAL(key, NULL), 1, 0, &offset);
            if (status == KVSPACE_BACKEND)
                break;
            assert(!status);
        }
        assert(number > 0 && number < 65 && !offset);
        assert(kvspaceResolveOffset(store, KVSPACE_LITERAL(key, NULL), &offset) == KVSPACE_MISSING);
        assert(!kvspaceRealloc(store, KVSPACE_LITERAL("/short", NULL), 8, 0, &offset));
        key[1] = 'A';
        assert(!kvspaceMakeIndex(store, KVSPACE_LITERAL("/duplicate/", NULL)));
        kvspace_anchor_t duplicate;
        assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL("/duplicate/", NULL), &duplicate));
        assert(!kvspaceRealloc(store, KVSPACE_LITERAL(key + 1, &duplicate), 1, 0, &offset));
        assert(kvspaceTestNameReferences(store, key + 1) == 2);
        assert(!kvspaceFree(store, KVSPACE_LITERAL(key, NULL)));
        assert(kvspaceTestNameReferences(store, key + 1) == 1);
        assert(!kvspaceResolveOffset(store, KVSPACE_LITERAL(key + 1, &duplicate), &offset));
        assert(!kvspaceFree(store, KVSPACE_LITERAL(key + 1, &duplicate)));
        assert(!kvspaceTestNameReferences(store, key + 1));
        key[1] = 'A' + number;
        assert(!kvspaceRealloc(store, KVSPACE_LITERAL(key, NULL), 1, 0, &offset));
        assert(!kvspaceResolveOffset(store, KVSPACE_LITERAL(key, NULL), &offset));
        assert(!kvspaceDeleteTree(store, KVSPACE_LITERAL("/", NULL)));
        free(key);
        kvspaceClose(store);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}
int main(void) {
    char directory[] = "/tmp/kvspace-anchor-write-XXXXXX", address[256], path[256];
    assert(mkdtemp(directory));
    snprintf(address, sizeof address, "shm://%s/store", directory);
    kvspaceTestSetDataSize(1u << 21);
    void *store = kvspaceConnect(address);
    assert(store && !kvspaceMakeIndex(store, KVSPACE_LITERAL("/", NULL)));
    kvspace_anchor_t root, anchor;
    assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL("/", NULL), &root));
    promote(store, "/", &root);
    reject(store, &root, ".kvspace-meta/blocked", KVSPACE_INVALID);
    assert(!kvspaceMakeIndex(store, KVSPACE_LITERAL("/frameX/", NULL)));
    assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL("/frameX/", NULL), &anchor));
    assert(!kvspaceMakeIndex(store, KVSPACE_LITERAL("/frameY/", NULL)));
    kvspace_anchor_t replaced;
    assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL("/frameY/", NULL), &replaced));
    assert(!kvspaceCopyTree(store, KVSPACE_LITERAL("/frameX/", NULL), KVSPACE_LITERAL("/frameY/", NULL)));
    reject(store, &replaced, "name", KVSPACE_ANCHOR_INVALID);
    promote(store, "/frameX/", &anchor);
    assert(!kvspaceFree(store, KVSPACE_LITERAL("", &anchor)));
    uint64_t offset, previous;
    kvspace_anchor_t expired = anchor;
    reject(store, &expired, "", KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceMakeIndex(store, KVSPACE_LITERAL("/frameX/", NULL)));
    assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL("/frameX/", NULL), &anchor));
    assert(anchor.node_offset == expired.node_offset && anchor.epoch != expired.epoch);
    reject(store, &expired, "name", KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("name", &anchor), 8, 0, &offset));
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("", &anchor), 512, 0, &previous));
    verify_member(store, "/frameX/", &anchor, "", KVSPACE_OK, previous);
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("name", &anchor), 4, 0, &previous) && previous == offset);
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("name", &anchor), 600, 8, &offset) && previous != offset);
    assert(kvspaceRealloc(store, KVSPACE_LITERAL("name", &anchor), 1u << 22, 0, &previous) == KVSPACE_BACKEND);
    assert(previous == 0);
    verify_member(store, "/frameX/", &anchor, "name", KVSPACE_OK, offset);
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("name/child", &anchor), 8, 0, &offset));
    assert(!kvspaceFree(store, KVSPACE_LITERAL("name", &anchor)));
    verify_member(store, "/frameX/", &anchor, "name/child", KVSPACE_OK, offset);
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("sub/", &anchor), 0, 0, &offset));
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("sub/value", &anchor), 8, 0, &offset));
    assert(kvspaceFree(store, KVSPACE_LITERAL("sub/", &anchor)) == KVSPACE_HAS_CHILDREN);
    assert(!kvspaceFree(store, KVSPACE_LITERAL("sub/value", &anchor)));
    assert(!kvspaceFree(store, KVSPACE_LITERAL("sub/", &anchor)));
    reject(store, &anchor, "/x", KVSPACE_INVALID);
    reject(store, &anchor, "x//y", KVSPACE_INVALID);
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("·name", &anchor), 8, 0, &offset));
    verify_member(store, "/frameX/", &anchor, "·name", KVSPACE_OK, offset);
    assert(!kvspaceFree(store, KVSPACE_LITERAL("·name", &anchor)));
    kvspace_anchor_t invalid = anchor;
    invalid.node_offset++;
    reject(store, &invalid, "name", KVSPACE_ANCHOR_INVALID);
    invalid = anchor;
    invalid.flags = 0;
    reject(store, &invalid, "name", KVSPACE_ANCHOR_INVALID);
    char long_name[1025];
    memset(long_name, 'x', sizeof long_name);
    long_name[1024 - anchor.depth] = 0;
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL(long_name, &anchor), 1, 0, &offset));
    verify_member(store, "/frameX/", &anchor, long_name, KVSPACE_OK, offset);
    long_name[1023 - anchor.depth] = 0;
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL(long_name, &anchor), 1, 0, &offset));
    verify_member(store, "/frameX/", &anchor, long_name, KVSPACE_OK, offset);
    assert(!kvspaceDeleteTree(store, KVSPACE_LITERAL("/frameX/", NULL)));
    expired = anchor;
    assert(kvspaceResolveOffset(store, KVSPACE_LITERAL(long_name, &expired), &offset) == KVSPACE_ANCHOR_INVALID && !offset);
    assert(!kvspaceMakeIndex(store, KVSPACE_LITERAL("/frameX/", NULL)));
    assert(!kvspaceAnchorOf(store, KVSPACE_LITERAL("/frameX/", NULL), &anchor));
    assert(!kvspaceRealloc(store, KVSPACE_LITERAL("/frameY/new", NULL), 8, 0, &offset));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        void *other = kvspaceConnect(address);
        assert(other);
        reject(other, &expired, "new", KVSPACE_ANCHOR_INVALID);
        assert(!kvspaceRealloc(other, KVSPACE_LITERAL("new", &anchor), 8, 0, &offset));
        assert(kvspaceTestNameReferences(other, "new") == 2);
        assert(!kvspaceFree(other, KVSPACE_LITERAL("new", &anchor)));
        assert(kvspaceTestNameReferences(other, "new") == 1);
        assert(!kvspaceRealloc(other, KVSPACE_LITERAL("new", &anchor), 32, 0, &offset));
        kvspaceClose(other);
        kvspaceClose(store);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!kvspaceResolveOffset(store, KVSPACE_LITERAL("/frameX/new", NULL), &offset));
    verify_member(store, "/frameX/", &anchor, "new", KVSPACE_OK, offset);
    assert(kvspaceTestNameReferences(store, "new") == 2);
    assert(!kvspaceFree(store, KVSPACE_LITERAL("new", &anchor)));
    assert(!kvspaceResolveOffset(store, KVSPACE_LITERAL("/frameY/new", NULL), &offset));
    assert(!kvspaceFree(store, KVSPACE_LITERAL("/frameY/new", NULL)));
    assert(!kvspaceTestNameReferences(store, "new"));
    assert(!kvspaceFree(store, KVSPACE_LITERAL("/frameY/", NULL)));
    assert(!kvspaceFree(store, KVSPACE_LITERAL("/frameX/", NULL)));
    assert(!kvspaceFree(store, KVSPACE_LITERAL("", &root)));
    reject(store, &root, "x", KVSPACE_ANCHOR_INVALID);
    test_name_reuse(store, address);
    test_copy_failure(store);
    test_name_exhaustion(address);
    kvspaceClose(store);
    const char *files[] = {"store", "store.values.head", "store.values.body"};
    for (int index = 0; index < 3; index++) {
        snprintf(path, sizeof path, "%s/%s", directory, files[index]);
        assert(!unlink(path));
    }
    assert(!rmdir(directory));
}
