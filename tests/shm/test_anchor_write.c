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
    assert(kvspaceResolveOffset(store, path, strlen(path), NULL, KVSPACE_TEXT_LITERAL, &absolute) == expected);
    assert(kvspaceResolveOffset(store, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL, &relative) == expected);
    assert(absolute == offset && relative == offset);
}
static void reject(void *store, const kvspace_anchor_t *anchor, const char *suffix, int expected) {
    uint64_t offset = UINT64_MAX;
    assert(kvspaceRealloc(store, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL, 16, 0, &offset) == expected && !offset);
    assert(kvspaceFree(store, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL) == expected);
}
static void promote(void *store, const char *directory, const kvspace_anchor_t *anchor) {
    uint64_t offsets[64];
    for (int number = 0; number < 64; number++) {
        char suffix[] = {(char)('A' + number), 'x', 0};
        assert(!kvspaceRealloc(store, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offsets[number]));
    }
    kvspace_anchor_t current;
    assert(!kvspaceAnchorOf(store, directory, strlen(directory), NULL, KVSPACE_TEXT_LITERAL, &current));
    assert(current.node_offset == anchor->node_offset);
    for (int number = 0; number < 64; number++) {
        char suffix[] = {(char)('A' + number), 'x', 0};
        verify_member(store, directory, anchor, suffix, KVSPACE_OK, offsets[number]);
        assert(!kvspaceFree(store, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL));
        assert(kvspaceFree(store, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL) == KVSPACE_MISSING);
    }
}
static void test_name_reuse(void *store, const char *address) {
    char names[2][4097];
    for (int index = 0; index < 2; ++index) {
        memset(names[index], 'a' + index, sizeof names[index] - 1);
        names[index][sizeof names[index] - 1] = 0;
    }
    kvspace_anchor_t directory;
    assert(!kvspaceMakeIndex(store, "/loop/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(store, "/loop/", 6, NULL, KVSPACE_TEXT_LITERAL, &directory));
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
            assert(!kvspaceList(other, "/loop/", 6, NULL, KVSPACE_TEXT_LITERAL, name, sizeof name, &bytes, &count, NULL));
            assert(count <= 1 && bytes == count * sizeof name);
            if (count)
                assert(!memcmp(name, names[0], bytes) || !memcmp(name, names[1], bytes));
            int status = kvspaceResolveOffset(other, names[round % 2], strlen(names[round % 2]), &directory, KVSPACE_TEXT_LITERAL, &offset);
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
        assert(!kvspaceRealloc(store, names[round % 2], strlen(names[round % 2]), &directory, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
        assert(!kvspaceFree(store, names[round % 2], strlen(names[round % 2]), &directory, KVSPACE_TEXT_LITERAL));
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!kvspaceFree(store, "/loop/", 6, NULL, KVSPACE_TEXT_LITERAL));
}
static void test_copy_failure(void *store) {
    uint64_t keep, offset;
    assert(!kvspaceRealloc(store, "/safe/keep", 10, NULL, KVSPACE_TEXT_LITERAL, 8, 0, &keep));
    assert(!kvspaceRealloc(store, "/big/first", 10, NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(!kvspaceRealloc(store, "/big/value", 10, NULL, KVSPACE_TEXT_LITERAL, 1300000, 0, &offset));
    assert(kvspaceCopyTree(store, "/big/", 5, NULL, KVSPACE_TEXT_LITERAL, "/safe/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_BACKEND);
    assert(kvspaceTestNameReferences(store, "first") == 1);
    assert(kvspaceTestNameReferences(store, "value") == 1);
    assert(!kvspaceResolveOffset(store, "/safe/keep", 10, NULL, KVSPACE_TEXT_LITERAL, &offset) && offset == keep);
    assert(kvspaceResolveOffset(store, "/safe/first", 11, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_MISSING);
    assert(kvspaceResolveOffset(store, "/safe/value", 11, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_MISSING);
    assert(!kvspaceDeleteTree(store, "/big/", 5, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceDeleteTree(store, "/safe/", 6, NULL, KVSPACE_TEXT_LITERAL));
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
            int status = kvspaceRealloc(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, 1, 0, &offset);
            if (status == KVSPACE_BACKEND)
                break;
            assert(!status);
        }
        assert(number > 0 && number < 65 && !offset);
        assert(kvspaceResolveOffset(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_MISSING);
        assert(!kvspaceRealloc(store, "/short", 6, NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
        key[1] = 'A';
        assert(!kvspaceMakeIndex(store, "/duplicate/", 11, NULL, KVSPACE_TEXT_LITERAL));
        kvspace_anchor_t duplicate;
        assert(!kvspaceAnchorOf(store, "/duplicate/", 11, NULL, KVSPACE_TEXT_LITERAL, &duplicate));
        assert(!kvspaceRealloc(store, key + 1, strlen(key + 1), &duplicate, KVSPACE_TEXT_LITERAL, 1, 0, &offset));
        assert(kvspaceTestNameReferences(store, key + 1) == 2);
        assert(!kvspaceFree(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL));
        assert(kvspaceTestNameReferences(store, key + 1) == 1);
        assert(!kvspaceResolveOffset(store, key + 1, strlen(key + 1), &duplicate, KVSPACE_TEXT_LITERAL, &offset));
        assert(!kvspaceFree(store, key + 1, strlen(key + 1), &duplicate, KVSPACE_TEXT_LITERAL));
        assert(!kvspaceTestNameReferences(store, key + 1));
        key[1] = 'A' + number;
        assert(!kvspaceRealloc(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, 1, 0, &offset));
        assert(!kvspaceResolveOffset(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &offset));
        assert(!kvspaceDeleteTree(store, "/", 1, NULL, KVSPACE_TEXT_LITERAL));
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
    assert(store);
    kvspace_anchor_t root, anchor;
    assert(!kvspaceAnchorOf(store, "/", 1, NULL, KVSPACE_TEXT_LITERAL, &root));
    promote(store, "/", &root);
    assert(!kvspaceFree(store, "", 0, &root, KVSPACE_TEXT_LITERAL));
    reject(store, &root, ".kvspace-meta/blocked", KVSPACE_INVALID);
    assert(!kvspaceMakeIndex(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL, &anchor));
    assert(!kvspaceMakeIndex(store, "/frameY/", 8, NULL, KVSPACE_TEXT_LITERAL));
    kvspace_anchor_t replaced;
    assert(!kvspaceAnchorOf(store, "/frameY/", 8, NULL, KVSPACE_TEXT_LITERAL, &replaced));
    assert(!kvspaceCopyTree(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL, "/frameY/", 8, NULL, KVSPACE_TEXT_LITERAL));
    reject(store, &replaced, "name", KVSPACE_ANCHOR_INVALID);
    promote(store, "/frameX/", &anchor);
    assert(!kvspaceFree(store, "", 0, &anchor, KVSPACE_TEXT_LITERAL));
    uint64_t offset, previous;
    kvspace_anchor_t expired = anchor;
    reject(store, &expired, "", KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceMakeIndex(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL, &anchor));
    assert(anchor.node_offset == expired.node_offset && anchor.epoch != expired.epoch);
    reject(store, &expired, "name", KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceRealloc(store, "name", 4, &anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(kvspaceFree(store, "", 0, &anchor, KVSPACE_TEXT_LITERAL) == KVSPACE_HAS_CHILDREN);
    assert(!kvspaceRealloc(store, "", 0, &anchor, KVSPACE_TEXT_LITERAL, 512, 0, &previous));
    verify_member(store, "/frameX/", &anchor, "", KVSPACE_OK, previous);
    assert(!kvspaceRealloc(store, "name", 4, &anchor, KVSPACE_TEXT_LITERAL, 4, 0, &previous) && previous == offset);
    assert(!kvspaceRealloc(store, "name", 4, &anchor, KVSPACE_TEXT_LITERAL, 600, 8, &offset) && previous != offset);
    assert(kvspaceRealloc(store, "name", 4, &anchor, KVSPACE_TEXT_LITERAL, 1u << 22, 0, &previous) == KVSPACE_BACKEND);
    assert(previous == 0);
    verify_member(store, "/frameX/", &anchor, "name", KVSPACE_OK, offset);
    assert(!kvspaceRealloc(store, "name/child", 10, &anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(!kvspaceFree(store, "name", 4, &anchor, KVSPACE_TEXT_LITERAL));
    verify_member(store, "/frameX/", &anchor, "name/child", KVSPACE_OK, offset);
    assert(!kvspaceRealloc(store, "sub/", 4, &anchor, KVSPACE_TEXT_LITERAL, 0, 0, &offset));
    assert(!kvspaceRealloc(store, "sub/value", 9, &anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(kvspaceFree(store, "sub/", 4, &anchor, KVSPACE_TEXT_LITERAL) == KVSPACE_HAS_CHILDREN);
    assert(!kvspaceFree(store, "sub/value", 9, &anchor, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceFree(store, "sub/", 4, &anchor, KVSPACE_TEXT_LITERAL));
    reject(store, &anchor, "/x", KVSPACE_INVALID);
    reject(store, &anchor, "x//y", KVSPACE_INVALID);
    assert(!kvspaceRealloc(store, "·name", 6, &anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    verify_member(store, "/frameX/", &anchor, "·name", KVSPACE_OK, offset);
    assert(!kvspaceFree(store, "·name", 6, &anchor, KVSPACE_TEXT_LITERAL));
    kvspace_anchor_t invalid = anchor;
    invalid.node_offset++;
    reject(store, &invalid, "name", KVSPACE_ANCHOR_INVALID);
    invalid = anchor;
    invalid.flags = 0;
    reject(store, &invalid, "name", KVSPACE_ANCHOR_INVALID);
    char long_name[1025];
    memset(long_name, 'x', sizeof long_name);
    long_name[1024 - anchor.depth] = 0;
    assert(!kvspaceRealloc(store, long_name, strlen(long_name), &anchor, KVSPACE_TEXT_LITERAL, 1, 0, &offset));
    verify_member(store, "/frameX/", &anchor, long_name, KVSPACE_OK, offset);
    long_name[1023 - anchor.depth] = 0;
    assert(!kvspaceRealloc(store, long_name, strlen(long_name), &anchor, KVSPACE_TEXT_LITERAL, 1, 0, &offset));
    verify_member(store, "/frameX/", &anchor, long_name, KVSPACE_OK, offset);
    assert(!kvspaceDeleteTree(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL));
    expired = anchor;
    assert(kvspaceResolveOffset(store, long_name, strlen(long_name), &expired, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_ANCHOR_INVALID && !offset);
    assert(!kvspaceMakeIndex(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(store, "/frameX/", 8, NULL, KVSPACE_TEXT_LITERAL, &anchor));
    assert(!kvspaceRealloc(store, "/frameY/new", 11, NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        void *other = kvspaceConnect(address);
        assert(other);
        reject(other, &expired, "new", KVSPACE_ANCHOR_INVALID);
        assert(!kvspaceRealloc(other, "new", 3, &anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
        assert(kvspaceTestNameReferences(other, "new") == 2);
        assert(!kvspaceFree(other, "new", 3, &anchor, KVSPACE_TEXT_LITERAL));
        assert(kvspaceTestNameReferences(other, "new") == 1);
        assert(!kvspaceRealloc(other, "new", 3, &anchor, KVSPACE_TEXT_LITERAL, 32, 0, &offset));
        kvspaceClose(other);
        kvspaceClose(store);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(!kvspaceResolveOffset(store, "/frameX/new", 11, NULL, KVSPACE_TEXT_LITERAL, &offset));
    verify_member(store, "/frameX/", &anchor, "new", KVSPACE_OK, offset);
    assert(kvspaceTestNameReferences(store, "new") == 2);
    assert(!kvspaceFree(store, "new", 3, &anchor, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceResolveOffset(store, "/frameY/new", 11, NULL, KVSPACE_TEXT_LITERAL, &offset));
    assert(!kvspaceFree(store, "/frameY/new", 11, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceTestNameReferences(store, "new"));
    assert(!kvspaceFree(store, "", 0, &root, KVSPACE_TEXT_LITERAL));
    reject(store, &anchor, "x", KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceTestNameReferences(store, "frameX") && !kvspaceTestNameReferences(store, "frameY"));
    assert(!kvspaceRealloc(store, "x", 1, &root, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    verify_member(store, "/", &root, "x", KVSPACE_OK, offset);
    assert(!kvspaceFree(store, "x", 1, &root, KVSPACE_TEXT_LITERAL));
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
