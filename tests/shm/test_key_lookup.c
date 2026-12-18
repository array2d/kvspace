#define _GNU_SOURCE
#include "kvspace_test_hooks.h"
#include "kvspace/kvspace.h"
#include "kvspace/kvspace_xvalue.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int failures;
#define CHECK(cond,...) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__); \
            fprintf(stderr, "\n"); \
            ++failures; \
        } \
    } while (0)
#define KEY_LIMIT 1024
static const char meta_root[] = "/.kvspace-meta";
static const char *const adjacent_pairs[] = {"//", "/\xC2\xB7", "\xC2\xB7/",
                                             "\xC2\xB7\xC2\xB7"};
static int expect_valid(const char *key) {
    size_t length = strlen(key);
    if (length == 0 || length >= KEY_LIMIT || key[0] != '/')
        return 0;
    for (size_t i = 0; i < sizeof adjacent_pairs / sizeof adjacent_pairs[0]; i++)
        if (strstr(key, adjacent_pairs[i]))
            return 0;
    size_t root_length = sizeof meta_root - 1;
    if (strncmp(key, meta_root, root_length) == 0 &&
        (key[root_length] == 0 || key[root_length] == '/'))
        return 0;
    return 1;
}
static int expect_valid_suffix(const char *suffix, size_t anchor_depth) {
    size_t length = strlen(suffix);
    if (anchor_depth + length >= KEY_LIMIT)
        return 0;
    if (suffix[0] == '/' || strncmp(suffix, "\xC2\xB7", 2) == 0)
        return 0;
    for (size_t i = 0; i < sizeof adjacent_pairs / sizeof adjacent_pairs[0]; i++)
        if (strstr(suffix, adjacent_pairs[i]))
            return 0;
    size_t name_length = sizeof meta_root - 2;
    if (anchor_depth == 1 && strncmp(suffix, meta_root + 1, name_length) == 0 &&
        (suffix[name_length] == 0 || suffix[name_length] == '/'))
        return 0;
    return 1;
}
static void show_bytes(const char *text) {
    size_t length = strlen(text);
    fprintf(stderr, "  len=%zu bytes=", length);
    for (size_t i = 0; i < length && i < 48; i++)
        fprintf(stderr, "%02x ", (unsigned char)text[i]);
    fprintf(stderr, "\n");
}
static unsigned long long root_checked, suffix_checked;
static void check_root_key(void *h, const char *text) {
    size_t length = strlen(text);
    char *key = malloc(length + 1);
    memcpy(key, text, length + 1);
    uint64_t off = 1;
    int rc = kvspaceResolveOffset(h, key, NULL, &off);
    int valid = expect_valid(key);
    root_checked++;
    if ((rc != KVSPACE_INVALID) != valid) {
        CHECK(0, "root key 合法性判定不符：期望 %s，rc=%d", valid ? "合法" : "非法", rc);
        show_bytes(key);
    } else if (valid && rc != KVSPACE_OK && rc != KVSPACE_MISSING) {
        CHECK(0, "合法 key 的解析只能是 OK 或 MISSING，rc=%d", rc);
        show_bytes(key);
    }
    free(key);
}
static void check_suffix(void *h, const kvspace_anchor_t *anchor, const char *text) {
    size_t length = strlen(text);
    char *suffix = malloc(length + 1);
    memcpy(suffix, text, length + 1);
    uint64_t off = 1;
    int rc = kvspaceResolveOffset(h, suffix, anchor, &off);
    int valid = expect_valid_suffix(suffix, anchor->depth);
    suffix_checked++;
    if (!valid) {
        uint64_t rejected = UINT64_MAX;
        CHECK(kvspaceRealloc(h, suffix, anchor, 8, 0, &rejected) == KVSPACE_INVALID && rejected == 0,
              "invalid anchored allocation");
        CHECK(kvspaceFree(h, suffix, anchor) == KVSPACE_INVALID, "invalid anchored free");
    }
    if ((rc != KVSPACE_INVALID) != valid) {
        CHECK(0, "anchor(depth=%u) 后缀合法性判定不符：期望 %s，rc=%d", anchor->depth,
              valid ? "合法" : "非法", rc);
        show_bytes(suffix);
    }
    free(suffix);
}
static void for_each_text(const unsigned char *alphabet, int symbols, int max_length,
                          void (*visit)(void *, const kvspace_anchor_t *, const char *),
                          void *h, const kvspace_anchor_t *anchor) {
    char text[16];
    int digit[16];
    for (int length = 0; length <= max_length; length++) {
        memset(digit, 0, sizeof digit);
        for (;;) {
            for (int i = 0; i < length; i++)
                text[i] = (char)alphabet[digit[i]];
            text[length] = 0;
            visit(h, anchor, text);
            int position = 0;
            while (position < length && ++digit[position] == symbols)
                digit[position++] = 0;
            if (position == length)
                break;
        }
    }
}
static void visit_root(void *h, const kvspace_anchor_t *anchor, const char *text) {
    (void)anchor;
    check_root_key(h, text);
}
static void visit_suffix(void *h, const kvspace_anchor_t *anchor, const char *text) {
    check_suffix(h, anchor, text);
}
static void fill_key(char *key, size_t length) {
    memset(key, 'a', length);
    key[0] = '/';
    key[length] = 0;
}
static void test_key_validity(void *h) {
    static const unsigned char alphabet[] = {'/', 0xC2, 0xB7, 'a'};
    for_each_text(alphabet, 4, 8, visit_root, h, NULL);
    static const char *const tails[] = {"", "/", "/x", "\xC2\xB7", "\xC2\xB7x", "x",
                                        "//", "/\xC2\xB7", "-x", "/x/"};
    char key[KEY_LIMIT + 64];
    for (size_t prefix = 1; prefix <= sizeof meta_root - 1; prefix++)
        for (size_t t = 0; t < sizeof tails / sizeof tails[0]; t++) {
            memcpy(key, meta_root, prefix);
            strcpy(key + prefix, tails[t]);
            check_root_key(h, key);
        }
    for (size_t length = KEY_LIMIT - 4; length <= KEY_LIMIT + 4; length++) {
        fill_key(key, length);
        check_root_key(h, key);
        fill_key(key, length);
        key[length - 1] = '/';
        check_root_key(h, key);
        fill_key(key, length);
        memcpy(key + length - 2, "\xC2\xB7", 2);
        check_root_key(h, key);
        fill_key(key, length);
        key[length - 1] = (char)0xC2;
        check_root_key(h, key);
        fill_key(key, length);
        memcpy(key + length - 2, "//", 2);
        check_root_key(h, key);
    }
    fill_key(key, KEY_LIMIT - 1);
    uint64_t off = 0;
    CHECK(kvspaceRealloc(h, key, NULL, 1, 0, &off) == KVSPACE_OK, "长度 %d 的 key 必须可写", KEY_LIMIT - 1);
    CHECK(kvspaceResolveOffset(h, key, NULL, &off) == KVSPACE_OK, "长度 %d 的 key 必须可解析", KEY_LIMIT - 1);
    CHECK(kvspaceFree(h, key, NULL) == KVSPACE_OK, "长度 %d 的 key 必须可删", KEY_LIMIT - 1);
    fill_key(key, KEY_LIMIT);
    CHECK(kvspaceRealloc(h, key, NULL, 1, 0, &off) == KVSPACE_INVALID, "长度 %d 的 key 写入必须 INVALID", KEY_LIMIT);
    CHECK(kvspaceFree(h, key, NULL) == KVSPACE_INVALID, "长度 %d 的 key 删除必须 INVALID", KEY_LIMIT);
    static const char *const invalid_keys[] = {"", "a", "a/b", "//", "/a//b", "/a/\xC2\xB7" "b",
                                               "/a\xC2\xB7\xC2\xB7" "b", "\xC2\xB7" "a",
                                               "/.kvspace-meta", "/.kvspace-meta/x"};
    for (size_t i = 0; i < sizeof invalid_keys / sizeof invalid_keys[0]; i++) {
        CHECK(kvspaceRealloc(h, invalid_keys[i], NULL, 1, 0, &off) == KVSPACE_INVALID,
              "非法 key #%zu 写入必须 INVALID", i);
        CHECK(kvspaceFree(h, invalid_keys[i], NULL) == KVSPACE_INVALID,
              "非法 key #%zu 删除必须 INVALID", i);
        CHECK(kvspaceResolveOffset(h, invalid_keys[i], NULL, &off) == KVSPACE_INVALID,
              "非法 key #%zu 解析必须 INVALID", i);
    }
    static const char *const valid_keys[] = {"/v", "/v/a", "/v\xC2\xB7" "m", "/v/a\xC2\xB7" "m/b",
                                             "/.kvspace-metax", "/.kvspace-meta\xC2\xB7" "x",
                                             "/v/\xC2" "a", "/v/\xB7" "a"};
    for (size_t i = 0; i < sizeof valid_keys / sizeof valid_keys[0]; i++) {
        uint64_t written = 0, found = 0;
        CHECK(kvspaceResolveOffset(h, valid_keys[i], NULL, &found) == KVSPACE_MISSING,
              "合法 key #%zu 写入前必须 MISSING", i);
        CHECK(kvspaceRealloc(h, valid_keys[i], NULL, 4, 0, &written) == KVSPACE_OK,
              "合法 key #%zu 必须可写", i);
        CHECK(kvspaceResolveOffset(h, valid_keys[i], NULL, &found) == KVSPACE_OK && found == written,
              "合法 key #%zu 必须解析到写入偏移", i);
    }
    for (size_t i = sizeof valid_keys / sizeof valid_keys[0]; i-- > 0;) {
        uint64_t found = 0;
        CHECK(kvspaceFree(h, valid_keys[i], NULL) == KVSPACE_OK, "合法 key #%zu 必须可删", i);
        CHECK(kvspaceResolveOffset(h, valid_keys[i], NULL, &found) == KVSPACE_MISSING,
              "合法 key #%zu 删除后必须 MISSING", i);
    }
}
static void test_suffix_validity(void *h) {
    static const unsigned char alphabet[] = {'/', 0xC2, 0xB7, 'a'};
    kvspace_anchor_t root_anchor = {0}, nested_anchor = {0};
    CHECK(kvspaceMkindex(h, "/") == KVSPACE_OK, "mkindex /");
    CHECK(kvspaceMkindex(h, "/s/") == KVSPACE_OK, "mkindex /s/");
    int root_rc = kvspaceAnchorOf(h, "/", &root_anchor);
    int nested_rc = kvspaceAnchorOf(h, "/s/", &nested_anchor);
    CHECK(root_rc == KVSPACE_OK && root_anchor.depth == 1 && root_anchor.node_offset != 0,
          "根 anchor：rc=%d depth=%u", root_rc, root_anchor.depth);
    CHECK(nested_rc == KVSPACE_OK && nested_anchor.depth == 3 && nested_anchor.node_offset != 0,
          "/s/ anchor：rc=%d depth=%u", nested_rc, nested_anchor.depth);
    if (root_rc != KVSPACE_OK || nested_rc != KVSPACE_OK)
        return;
    for_each_text(alphabet, 4, 7, visit_suffix, h, &root_anchor);
    for_each_text(alphabet, 4, 7, visit_suffix, h, &nested_anchor);
    static const char *const tails[] = {"", "/", "/x", "\xC2\xB7", "\xC2\xB7x", "x", "//"};
    char suffix[KEY_LIMIT + 64];
    for (size_t prefix = 1; prefix <= sizeof meta_root - 2; prefix++)
        for (size_t t = 0; t < sizeof tails / sizeof tails[0]; t++) {
            memcpy(suffix, meta_root + 1, prefix);
            strcpy(suffix + prefix, tails[t]);
            check_suffix(h, &root_anchor, suffix);
            check_suffix(h, &nested_anchor, suffix);
        }
    for (size_t length = KEY_LIMIT - 6; length <= KEY_LIMIT + 2; length++) {
        memset(suffix, 'a', length);
        suffix[length] = 0;
        check_suffix(h, &root_anchor, suffix);
        check_suffix(h, &nested_anchor, suffix);
        memcpy(suffix + length - 2, "\xC2\xB7", 2);
        check_suffix(h, &root_anchor, suffix);
        check_suffix(h, &nested_anchor, suffix);
    }
}
static void add_children(void *h, const char *directory, int first, int last) {
    static const char skipped[] = "/sx";
    char key[64];
    int ordinal = 0;
    for (int byte = '!'; byte <= '~' && ordinal < last; byte++) {
        if (strchr(skipped, byte))
            continue;
        if (ordinal++ < first)
            continue;
        uint64_t off = 0;
        snprintf(key, sizeof key, "%s%c", directory, byte);
        CHECK(kvspaceRealloc(h, key, NULL, 1, 0, &off) == KVSPACE_OK, "realloc %s", key);
    }
    CHECK(ordinal == last, "首字节各不相同的子项不够：%d/%d", ordinal, last);
}
static void test_walk_from_moved_node(void *h) {
    kvspace_t *store = (kvspace_t *)h;
    uint64_t x_off = 0, y_off = 0, found = 0;
    int moved = -1;
    CHECK(kvspaceMkindex(h, "/d/") == KVSPACE_OK, "mkindex /d/");
    CHECK(kvspaceRealloc(h, "/d/x", NULL, 8, 0, &x_off) == KVSPACE_OK, "realloc /d/x");
    CHECK(kvspaceRealloc(h, "/d/sub/deep/y", NULL, 8, 0, &y_off) == KVSPACE_OK, "realloc /d/sub/deep/y");
    kvspace_anchor_t anchor = {0};
    CHECK(kvspaceAnchorOf(h, "/d/", &anchor) == KVSPACE_OK, "anchor_of /d/");
    int rc = kvspaceTestArtWalkFromNode(store, anchor.node_offset, "x", &found, &moved);
    CHECK(rc == KVSPACE_OK && found == x_off && moved == 0,
          "增长前从节点起走：rc=%d off=%llu（期望 %llu）moved=%d", rc,
          (unsigned long long)found, (unsigned long long)x_off, moved);
    static const int grow_to[] = {6, 20, 60};
    int children = 0;
    for (size_t step = 0; step < sizeof grow_to / sizeof grow_to[0]; step++) {
        add_children(h, "/d/", children, grow_to[step]);
        children = grow_to[step];
        rc = kvspaceTestArtWalkFromNode(store, anchor.node_offset, "x", &found, &moved);
        CHECK(moved == 1, "子项到 %d 个后旧节点必须已是 MOVED，否则本测试没有测到搬迁", children);
        CHECK(rc == KVSPACE_OK && found == x_off,
              "从 MOVED 节点起走必须跟到新节点（%d 个子项）：rc=%d off=%llu（期望 %llu）",
              children, rc, (unsigned long long)found, (unsigned long long)x_off);
        rc = kvspaceTestArtWalkFromNode(store, anchor.node_offset, "sub/deep/y", &found, &moved);
        CHECK(rc == KVSPACE_OK && found == y_off,
              "从 MOVED 节点起走多级后缀（%d 个子项）：rc=%d off=%llu（期望 %llu）",
              children, rc, (unsigned long long)found, (unsigned long long)y_off);
        rc = kvspaceTestArtWalkFromNode(store, anchor.node_offset, "absent", &found, &moved);
        CHECK(rc == KVSPACE_MISSING && found == 0,
              "从 MOVED 节点起走不存在的后缀必须 MISSING（%d 个子项）：rc=%d", children, rc);
        rc = kvspaceResolveOffset(h, "x", &anchor, &found);
        CHECK(rc == KVSPACE_OK && found == x_off, "旧 anchor 解析（%d 个子项）：rc=%d", children, rc);
        rc = kvspaceResolveOffset(h, "/d/x", NULL, &found);
        CHECK(rc == KVSPACE_OK && found == x_off, "全路径解析（%d 个子项）：rc=%d", children, rc);
    }
    rc = kvspaceTestArtWalkFromNode(store, 0, "x", &found, &moved);
    CHECK(rc == KVSPACE_ANCHOR_INVALID, "偏移 0 不是节点，必须 ANCHOR_INVALID：rc=%d", rc);
}
static void test_lookup_matches_writes(void *h) {
    enum { KEYS = 3000 };
    static char keys[KEYS][72];
    static uint64_t offsets[KEYS];
    static const char *const separators[] = {"/", "\xC2\xB7"};
    for (int i = 0; i < KEYS; i++) {
        snprintf(keys[i], sizeof keys[i], "/t/%d%sn%d%sleaf-%d", i % 7, separators[i % 2],
                 (i / 7) % 61, separators[(i / 3) % 2], i);
        CHECK(kvspaceRealloc(h, keys[i], NULL, (uint64_t)(1 + i % 5), 0, &offsets[i]) == KVSPACE_OK,
              "realloc %s", keys[i]);
    }
    int wrong = 0;
    for (int i = 0; i < KEYS; i++) {
        uint64_t found = 0;
        if (kvspaceResolveOffset(h, keys[i], NULL, &found) != KVSPACE_OK || found != offsets[i])
            wrong++;
    }
    CHECK(wrong == 0, "%d 个 key 解析结果与写入偏移不符", wrong);
    for (int i = 0; i < KEYS; i += 2)
        CHECK(kvspaceFree(h, keys[i], NULL) == KVSPACE_OK, "free %s", keys[i]);
    wrong = 0;
    for (int i = 0; i < KEYS; i++) {
        uint64_t found = 0;
        int rc = kvspaceResolveOffset(h, keys[i], NULL, &found);
        if (i % 2 == 0 ? rc != KVSPACE_MISSING : (rc != KVSPACE_OK || found != offsets[i]))
            wrong++;
    }
    CHECK(wrong == 0, "删除一半后 %d 个 key 解析结果不符", wrong);
    char prefix_only[72];
    snprintf(prefix_only, sizeof prefix_only, "/t/1/n");
    uint64_t found = 0;
    CHECK(kvspaceResolveOffset(h, prefix_only, NULL, &found) == KVSPACE_MISSING,
          "只是别的 key 的前缀、自身无值的路径必须 MISSING");
}
int main(void) {
    char path[] = "/tmp/kvspace-key-lookup-XXXXXX";
    char *dir = mkdtemp(path);
    if (!dir) {
        perror("mkdtemp");
        return 1;
    }
    char dsn[512];
    snprintf(dsn, sizeof dsn, "shm://%s/db", dir);
    void *h = kvspaceConnect(dsn);
    if (!h) {
        fprintf(stderr, "FAIL: connect %s\n", dsn);
        return 1;
    }
    test_key_validity(h);
    test_suffix_validity(h);
    test_walk_from_moved_node(h);
    test_lookup_matches_writes(h);
    kvspaceClose(h);
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "warning: cleanup %s failed\n", dir);
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("key_lookup: all checks passed (%llu root keys, %llu anchor suffixes)\n",
           root_checked, suffix_checked);
    return 0;
}
