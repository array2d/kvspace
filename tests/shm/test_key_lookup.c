#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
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
#define BOUNDARY_SAMPLE 1024
static const char meta_root[] = "/.kvspace-meta";
static int expect_valid(const char *key) {
    size_t length = strlen(key);
    if (length == 0 || key[0] != '/')
        return 0;
    if (strstr(key, "//"))
        return 0;
    size_t root_length = sizeof meta_root - 1;
    if (strncmp(key, meta_root, root_length) == 0 &&
        (key[root_length] == 0 || key[root_length] == '/'))
        return 0;
    return 1;
}
static int expect_valid_suffix(const char *suffix, size_t anchor_depth) {
    if (suffix[0] == '/' || strstr(suffix, "//"))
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
        CHECK(0, "anchor(depth=%llu) 后缀合法性判定不符：期望 %s，rc=%d", (unsigned long long)anchor->depth,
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
    static const char *const tails[] = {"", "/", "/x", "é", "éx", "x",
                                        "//", "/é", "-x", "/x/"};
    char key[BOUNDARY_SAMPLE + 64];
    for (size_t prefix = 1; prefix <= sizeof meta_root - 1; prefix++)
        for (size_t t = 0; t < sizeof tails / sizeof tails[0]; t++) {
            memcpy(key, meta_root, prefix);
            strcpy(key + prefix, tails[t]);
            check_root_key(h, key);
        }
    for (size_t length = BOUNDARY_SAMPLE - 4; length <= BOUNDARY_SAMPLE + 4; length++) {
        fill_key(key, length);
        check_root_key(h, key);
        fill_key(key, length);
        key[length - 1] = '/';
        check_root_key(h, key);
        fill_key(key, length);
        memcpy(key + length - 2, "é", 2);
        check_root_key(h, key);
        fill_key(key, length);
        key[length - 1] = (char)0xC2;
        check_root_key(h, key);
        fill_key(key, length);
        memcpy(key + length - 2, "//", 2);
        check_root_key(h, key);
    }
    for (size_t length = BOUNDARY_SAMPLE - 1; length <= BOUNDARY_SAMPLE + 1; ++length) {
        uint64_t written, found;
        fill_key(key, length);
        assert(!kvspaceRealloc(h, key, NULL, 1, 0, &written));
        assert(!kvspaceResolveOffset(h, key, NULL, &found) && written == found);
        assert(!kvspaceFree(h, key, NULL));
    }
    uint64_t off = 0;
    static const char *const invalid_keys[] = {"", "a", "a/b", "//", "/a//b",
                                               "/.kvspace-meta", "/.kvspace-meta/x"};
    for (size_t i = 0; i < sizeof invalid_keys / sizeof invalid_keys[0]; i++) {
        CHECK(kvspaceRealloc(h, invalid_keys[i], NULL, 1, 0, &off) == KVSPACE_INVALID,
              "非法 key #%zu 写入必须 INVALID", i);
        CHECK(kvspaceFree(h, invalid_keys[i], NULL) == KVSPACE_INVALID,
              "非法 key #%zu 删除必须 INVALID", i);
        CHECK(kvspaceResolveOffset(h, invalid_keys[i], NULL, &off) == KVSPACE_INVALID,
              "非法 key #%zu 解析必须 INVALID", i);
    }
    static const char *const valid_keys[] = {"/v", "/v/a", "/v··m", "/v/a·/b", "/v/·b",
                                             "/.kvspace-metax", "/.kvspace-meta·x", "/中文/字段"};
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
          "根 anchor：rc=%d depth=%llu", root_rc, (unsigned long long)root_anchor.depth);
    CHECK(nested_rc == KVSPACE_OK && nested_anchor.depth == 3 && nested_anchor.node_offset != 0,
          "/s/ anchor：rc=%d depth=%llu", nested_rc, (unsigned long long)nested_anchor.depth);
    if (root_rc != KVSPACE_OK || nested_rc != KVSPACE_OK)
        return;
    for_each_text(alphabet, 4, 7, visit_suffix, h, &root_anchor);
    for_each_text(alphabet, 4, 7, visit_suffix, h, &nested_anchor);
    static const char *const tails[] = {"", "/", "/x", "é", "éx", "x", "//"};
    char suffix[BOUNDARY_SAMPLE + 64];
    for (size_t prefix = 1; prefix <= sizeof meta_root - 2; prefix++)
        for (size_t t = 0; t < sizeof tails / sizeof tails[0]; t++) {
            memcpy(suffix, meta_root + 1, prefix);
            strcpy(suffix + prefix, tails[t]);
            check_suffix(h, &root_anchor, suffix);
            check_suffix(h, &nested_anchor, suffix);
        }
    for (size_t length = BOUNDARY_SAMPLE - 6; length <= BOUNDARY_SAMPLE + 2; length++) {
        memset(suffix, 'a', length);
        suffix[length] = 0;
        check_suffix(h, &root_anchor, suffix);
        check_suffix(h, &nested_anchor, suffix);
        memcpy(suffix + length - 2, "é", 2);
        check_suffix(h, &root_anchor, suffix);
        check_suffix(h, &nested_anchor, suffix);
    }
}
static void test_lookup_matches_writes(void *h) {
    enum { KEYS = 3000 };
    static char keys[KEYS][72];
    static uint64_t offsets[KEYS];
    for (int i = 0; i < KEYS; i++) {
        snprintf(keys[i], sizeof keys[i], "/t/%d/n%d/leaf-%d", i % 7, (i / 7) % 61, i);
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
static void test_typed_paths(void *store, const char *address) {
    uint32_t previous_references = kvspaceTestNameReferences(store, "1");
    uint8_t payload[16] = {0};
    kvspace_segment_t parts[] = {
        {"vthread", 7, KVSPACE_STRING, 1},
        {payload, 1, KVSPACE_BOOL, 0},
    };
    kvspace_path_t parent = {parts, 1, NULL};
    kvspace_path_t absolute = {parts, 2, NULL};
    kvspace_anchor_t anchor;
    assert(!kvspacePathMakeIndex(store, &parent));
    assert(!kvspaceAnchorOf(store, "/vthread/", &anchor));
    kvspace_path_t relative = {parts + 1, 1, &anchor};
    const unsigned widths[] = {1,1,1,2,4,8,1,2,4,8,1,1,2,2,4,8,16};
    uint64_t offsets[128], count = 0, offset;
    for (unsigned type = KVSPACE_STRING; type <= KVSPACE_FLOAT128_E15M112; ++type) {
        parts[1].type = type;
        parts[1].length = widths[type];
        unsigned variants = type == KVSPACE_STRING ? 1 : type == KVSPACE_BOOL ? 2 : 6;
        for (unsigned variant = 0; variant < variants; ++variant) {
            memset(payload, 0, sizeof payload);
            if (type == KVSPACE_STRING)
                payload[0] = '1';
            else if (variant == 1)
                payload[0] = 1;
            else if (variant == 2)
                payload[0] = 0x2f;
            else if (variant == 3)
                payload[widths[type] - 1] = 128;
            else if (variant >= 4) {
                memset(payload, 255, widths[type]);
                if (variant == 5)
                    payload[widths[type] - 1] = 127;
            }
            assert(!kvspacePathRealloc(store, &relative, 8, 0, offsets + count));
            assert(!kvspacePathResolveOffset(store, &absolute, &offset) && offset == offsets[count]);
            ++count;
        }
    }
    assert(kvspaceTestNameReferences(store, "1") == previous_references + 1);
    uint32_t floating[] = {0x3f800000, 0x7f800000, 0xff800000, 0x7fc00001, 0x7fc00002};
    for (unsigned index = 0; index < sizeof floating / sizeof *floating; ++index) {
        parts[1] = (kvspace_segment_t){floating + index, 4, KVSPACE_FLOAT32_E8M23, 0};
        assert(!kvspacePathRealloc(store, &absolute, 8, 0, offsets + count++));
    }
    uint64_t identifier = UINT64_C(4294967343);
    parts[1] = (kvspace_segment_t){&identifier, 8, KVSPACE_UINT64, 1};
    assert(!kvspacePathMakeIndex(store, &absolute));
    assert(!kvspacePathResolveOffset(store, &relative, offsets + count++));
    kvspace_anchor_t thread;
    assert(!kvspacePathAnchorOf(store, &relative, &thread));
    assert(!kvspaceRealloc(store, "state", &thread, 8, 0, &offset));
    assert(kvspacePathFree(store, &relative) == KVSPACE_HAS_CHILDREN);
    assert(kvspaceResolveOffset(store, "/vthread/4294967343/state", NULL, &offset) == KVSPACE_MISSING);
    assert(!kvspaceResolveOffset(store, "/vthread/1", NULL, &offset) && offset == offsets[0]);
    kvspace_listing_t listing = {0};
    assert(!kvspacePathList(store, &parent, &listing));
    assert(listing.count == count && listing.maximum == 16);
    uint64_t length;
    assert(kvspaceList(store, "/vthread/", NULL, 0, &length, NULL, NULL) == KVSPACE_INVALID);
    listing.members = calloc(count, sizeof *listing.members);
    listing.data = malloc(listing.bytes);
    listing.data_capacity = listing.bytes;
    listing.member_capacity = count - 1;
    assert(kvspacePathList(store, &parent, &listing) == KVSPACE_CAPACITY && listing.count == count);
    assert(!listing.members[0].data);
    listing.member_capacity++;
    assert(!kvspacePathList(store, &parent, &listing));
    assert(!kvspaceCpdir(store, "/vthread/", "/copy/"));
    kvspace_anchor_t replica;
    assert(!kvspaceAnchorOf(store, "/copy/", &replica));
    for (uint64_t index = 0; index < count; ++index) {
        kvspace_path_t key = {listing.members + index, 1, &anchor};
        assert(!kvspacePathResolveOffset(store, &key, &offset) && offset == offsets[index]);
        key.anchor = &replica;
        assert(!kvspacePathResolveOffset(store, &key, &offset) && offset != offsets[index]);
        if (listing.members[index].directory)
            assert(!kvspacePathDeleteTree(store, &key));
        else
            assert(!kvspacePathFree(store, &key));
        assert(kvspacePathResolveOffset(store, &key, &offset) == KVSPACE_MISSING);
    }
    free(listing.members);
    free(listing.data);
    void *other = kvspaceConnect(address);
    assert(other && kvspaceXvalueInProcessAddress(store) != kvspaceXvalueInProcessAddress(other));
    assert(!kvspacePathResolveOffset(other, &relative, &offset) && offset == offsets[count - 1]);
    kvspace_segment_t duplicate = {"branch", 6, KVSPACE_STRING, 1};
    kvspace_path_t destination = {&duplicate, 1, NULL};
    assert(!kvspacePathCopyTree(other, &relative, &destination));
    assert(!kvspaceResolveOffset(store, "/branch/state", NULL, &offset));
    assert(!kvspacePathCopy(store, &destination, &relative));
    assert(!kvspacePathDeleteTree(other, &absolute));
    assert(kvspacePathResolveOffset(store, &relative, &offset) == KVSPACE_MISSING);
    assert(kvspaceRealloc(store, "state", &thread, 8, 0, &offset) == KVSPACE_ANCHOR_INVALID);
    assert(!kvspacePathMakeIndex(store, &relative));
    assert(kvspaceRealloc(store, "state", &thread, 8, 0, &offset) == KVSPACE_ANCHOR_INVALID);
    assert(!kvspacePathDeleteTree(store, &parent));
    assert(!kvspacePathDeleteTree(store, &destination));
    assert(!kvspaceDeltree(store, "/copy"));
    assert(kvspaceTestNameReferences(store, "1") == previous_references);
    kvspaceClose(other);
    uint8_t invalid = 2;
    parts[1] = (kvspace_segment_t){&invalid, 1, KVSPACE_BOOL, 0};
    assert(kvspacePathRealloc(store, &relative, 8, 0, &offset) == KVSPACE_INVALID && !offset);
    parts[1].type = KVSPACE_FLOAT64_E11M52;
    assert(kvspacePathFree(store, &relative) == KVSPACE_INVALID);
    parts[1] = (kvspace_segment_t){"a/b", 3, KVSPACE_STRING, 0};
    assert(kvspacePathResolveOffset(store, &relative, &offset) == KVSPACE_INVALID);
    parts[0].directory = 0;
    assert(kvspacePathResolveOffset(store, &absolute, &offset) == KVSPACE_INVALID);
}
static void test_name_tree(void *store) {
    char key[32] = "/prefix";
    uint64_t offsets[256], offset;
    for (unsigned round = 0; round < 2; ++round) {
        for (unsigned index = 0; index < 256; ++index) {
            unsigned byte = (index * 137) & 255;
            if (byte == '/')
                continue;
            key[7] = (char)byte;
            assert(!kvspaceRealloc(store, key, NULL, 8, 0, offsets + byte));
            assert(kvspaceTestNameReferences(store, key + 1) == 1);
        }
        for (unsigned index = 0; index < 256; ++index) {
            unsigned byte = (index * 53 + 71) & 255;
            if (byte == '/')
                continue;
            key[7] = (char)byte;
            assert(!kvspaceResolveOffset(store, key, NULL, &offset) && offset == offsets[byte]);
            assert(kvspaceTestNameReferences(store, key + 1) == 1);
            assert(!kvspaceFree(store, key, NULL));
            assert(!kvspaceTestNameReferences(store, key + 1));
        }
    }
    size_t length = 65537;
    char *long_key = malloc(length + 3);
    assert(long_key);
    long_key[0] = '/';
    memset(long_key + 1, 'x', length);
    long_key[length + 2] = 0;
    for (unsigned index = 0; index < 12; ++index) {
        long_key[length + 1] = 'a' + index;
        assert(!kvspaceRealloc(store, long_key, NULL, 8, 0, &offset));
    }
    long_key[512] = 'y';
    assert(!kvspaceRealloc(store, long_key, NULL, 8, 0, &offset));
    assert(kvspaceTestNameReferences(store, long_key + 1) == 1);
    long_key[512] = 'x';
    long_key[128] = 0;
    assert(!kvspaceRealloc(store, long_key, NULL, 8, 0, &offset));
    assert(kvspaceTestNameReferences(store, long_key + 1) == 1);
    long_key[128] = 'x';
    for (unsigned index = 0; index < 12; ++index) {
        long_key[length + 1] = 'a' + index;
        assert(kvspaceTestNameReferences(store, long_key + 1) == 1);
        assert(!kvspaceFree(store, long_key, NULL));
    }
    assert(!kvspaceDeltree(store, "/"));
    free(long_key);
}
static void test_shared_names(void *store, const char *address) {
    const char *member = "shared-member-name-longer-than-sixteen-bytes";
    char key[160];
    uint64_t first, second, offset;
    assert(!kvspaceRealloc(store, "/left/dup", NULL, 1, 0, &first));
    assert(!kvspaceMkindex(store, "/left/dup/"));
    int64_t entries;
    uint64_t maximum, bytes;
    assert(!kvspaceListlen(store, "/left/", &entries, &maximum) && entries == 2 && maximum == 4);
    assert(!kvspaceList(store, "/left/", key, sizeof key, &bytes, NULL, NULL));
    assert(bytes == 9 && !memcmp(key, "dup\0dup/", bytes));
    assert(kvspaceTestNameReferences(store, "dup") == 1);
    assert(!kvspaceRealloc(store, "/right/dup", NULL, 1, 0, &second) && second != first);
    assert(kvspaceTestNameReferences(store, "dup") == 2);
    kvspace_anchor_t left;
    assert(!kvspaceAnchorOf(store, "/left/dup/", &left));
    assert(!kvspaceRealloc(store, member, &left, 8, 0, &offset));
    assert(!kvspaceRealloc(store, member, &left, 80, 0, &offset));
    assert(kvspaceTestNameReferences(store, member) == 1);
    assert(!kvspaceCpdir(store, "/left/", "/replica/"));
    assert(kvspaceTestNameReferences(store, member) == 2);
    assert(!kvspaceCpdir(store, "/left/", "/replica/"));
    assert(kvspaceTestNameReferences(store, member) == 2);
    assert(kvspaceTestNameReferences(store, "dup") == 3);
    for (unsigned index = 0; index < 512; ++index) {
        snprintf(key, sizeof key, "/many/%u/%s", index, member);
        assert(!kvspaceRealloc(store, key, NULL, 8, 0, &offset));
    }
    assert(kvspaceTestNameReferences(store, member) == 514);
    void *other = kvspaceConnect(address);
    assert(other && kvspaceTestNameReferences(other, member) == 514);
    assert(!kvspaceDeltree(other, "/many/"));
    assert(!kvspaceDeltree(other, "/left/"));
    assert(kvspaceTestNameReferences(store, member) == 1);
    assert(kvspaceTestNameReferences(store, "dup") == 2);
    snprintf(key, sizeof key, "/replica/dup/%s", member);
    assert(!kvspaceResolveOffset(other, key, NULL, &offset));
    assert(!kvspaceDeltree(other, "/replica/"));
    assert(kvspaceTestNameReferences(store, member) == 0);
    assert(!kvspaceResolveOffset(other, "/right/dup", NULL, &offset) && offset == second);
    assert(!kvspaceFree(other, "/right/dup", NULL));
    assert(!kvspaceTestNameReferences(store, "dup"));
    assert(kvspaceRealloc(other, member, &left, 8, 0, &offset) == KVSPACE_ANCHOR_INVALID);
    assert(kvspaceFree(store, member, &left) == KVSPACE_ANCHOR_INVALID);
    assert(kvspaceTestNameReferences(other, member) == 0);
    kvspaceClose(other);
}
static void test_long_paths(void *store) {
    size_t length = 1u << 20;
    char *key = malloc(length + 32);
    assert(key);
    memcpy(key, "/long/", 6);
    memset(key + 6, 's', length);
    strcpy(key + 6 + length, "/");
    uint64_t offset, found, bytes, count;
    assert(!kvspaceMkindex(store, key));
    kvspace_anchor_t anchor;
    assert(!kvspaceAnchorOf(store, key, &anchor) && anchor.depth == length + 7);
    assert(!kvspaceRealloc(store, "item", &anchor, 8, 0, &offset));
    strcpy(key + length + 7, "item");
    assert(!kvspaceResolveOffset(store, key, NULL, &found) && found == offset);
    assert(!kvspaceRealloc(store, key, NULL, 1024, 8, &found) && found != offset);
    assert(!kvspaceList(store, "/long/", NULL, 0, &bytes, &count, NULL));
    assert(bytes == length + 2 && count == 1);
    char *name = malloc(bytes);
    assert(name && !kvspaceList(store, "/long/", name, bytes, &bytes, &count, NULL));
    assert(!memcmp(name, key + 6, length + 1) && name[length + 1] == 0);
    free(name);
    assert(!kvspaceCpdir(store, "/long", "/twin"));
    key[length + 6] = 0;
    assert(kvspaceTestNameReferences(store, key + 6) == 2);
    key[length + 6] = '/';
    memcpy(key, "/twin/", 6);
    assert(!kvspaceResolveOffset(store, key, NULL, &offset));
    assert(!kvspaceFree(store, key, NULL));
    assert(!kvspaceDeltree(store, "/twin/"));
    assert(!kvspaceDeltree(store, "/long/"));
    assert(kvspaceResolveOffset(store, "item", &anchor, &offset) == KVSPACE_ANCHOR_INVALID);
    memcpy(key, "/deep/", 6);
    for (size_t index = 0; index < 65536; ++index)
        memcpy(key + 6 + 2 * index, "n/", 2);
    strcpy(key + 6 + 2 * 65536, "leaf");
    assert(!kvspaceRealloc(store, key, NULL, 8, 0, &offset));
    assert(kvspaceTestNameReferences(store, "n") == 65536);
    assert(!kvspaceResolveOffset(store, key, NULL, &found) && found == offset);
    assert(!kvspaceCpdir(store, "/deep/", "/twin/"));
    assert(kvspaceTestNameReferences(store, "n") == 131072);
    memcpy(key, "/twin/", 6);
    assert(!kvspaceResolveOffset(store, key, NULL, &found) && found != offset);
    assert(!kvspaceFree(store, key, NULL));
    assert(!kvspaceDeltree(store, "/deep/"));
    assert(!kvspaceTestNameReferences(store, "n"));
    assert(kvspaceCpdir(store, "/missing/child", "/") == KVSPACE_INVALID);
    free(key);
}
static void test_encoding(void) {
    static const char *const samples[] = {
        "/", "/47/", "/@bool:false/@bool:true", "/@int8:-128/@int16:32767/@int32:-2147483648",
        "/@int64:-9223372036854775808/@int64:9223372036854775807",
        "/@uint8:47/@uint16:65535/@uint32:4294967295/@uint64:18446744073709551615/",
        "/@float8.e4m3:0xFF/@float8.e5m2:0x00/@float16.e5m10:0x8000/@float16.e8m7:0x7FC1",
        "/@float32.e8m23:0x80000000/@float64.e11m52:0x7FF8000000000001",
        "/@float128.e15m112:0x000102030405060708090A0B0C0D0E0F",
        "/%40bool:true/%25/%01%7F%FE/栈/é/%ED%A0%80/"
    };
    uint8_t data[512], copy[512];
    char text[512];
    uint64_t length;
    kvspace_key_t key, encoded;
    kvspace_segment_t segments[8];
    kvspace_path_t path;
    for (size_t index = 0; index < sizeof samples / sizeof *samples; ++index) {
        const char *sample = samples[index];
        size_t size = strlen(sample);
        assert(!kvspaceKeyFromText(sample, size, KVSPACE_TEXT_STRICT, NULL, NULL, 0, &key));
        assert(!key.data && !key.anchor);
        uint64_t required = key.length;
        if (required) {
            data[0] = 42;
            assert(kvspaceKeyFromText(sample, size, KVSPACE_TEXT_STRICT, NULL, data, required - 1, &key) == KVSPACE_CAPACITY);
            assert(data[0] == 42 && key.length == required && !key.data);
        }
        assert(!kvspaceKeyFromText(sample, size, KVSPACE_TEXT_STRICT, NULL, data, required, &key));
        assert(!kvspaceKeyToText(&key, KVSPACE_TEXT_STRICT, NULL, 0, &length) && length == size);
        text[0] = 'x';
        assert(kvspaceKeyToText(&key, KVSPACE_TEXT_STRICT, text, size, &length) == KVSPACE_CAPACITY && text[0] == 'x');
        assert(!kvspaceKeyToText(&key, KVSPACE_TEXT_STRICT, text, size + 1, &length) && !strcmp(text, sample));
        assert(!kvspaceKeyDecode(&key, NULL, 0, &path));
        if (path.count) {
            segments[0].length = 99;
            assert(kvspaceKeyDecode(&key, segments, path.count - 1, &path) == KVSPACE_CAPACITY);
            assert(!path.segments && segments[0].length == 99);
        }
        assert(!kvspaceKeyDecode(&key, segments, 8, &path));
        assert(!kvspaceKeyEncode(&path, NULL, 0, &encoded) && encoded.length == required);
        assert(!kvspaceKeyEncode(&path, copy, required, &encoded) && !memcmp(data, copy, required));
    }
    static const char *const invalid[] = {
        "", "relative", "//", "/a//", "/.kvspace-meta/x", "/@string:1", "/@bytes:01", "/@bool:1",
        "/@uint8:256", "/@uint8:-1", "/@int16:01", "/@int8:-0", "/@int8:-", "/@int32:+1", "/@int32:",
        "/@int64:9223372036854775808", "/@int64:-9223372036854775809", "/@uint64:18446744073709551616",
        "/@float32.e8m23:0x800", "/@float8.e4m3:0xff", "/%", "/%F", "/%00", "/%2F", "/%41", "/a%40",
        "/%C3%A9", "/\xC3%A9", "/%C3\xA9", "/\xFF", "/\n", "/%ff"
    };
    for (size_t index = 0; index < sizeof invalid / sizeof *invalid; ++index)
        assert(kvspaceKeyFromText(invalid[index], strlen(invalid[index]), KVSPACE_TEXT_STRICT,
                                  NULL, data, sizeof data, &key) == KVSPACE_INVALID);
    assert(kvspaceKeyFromText("/a\0b", 4, KVSPACE_TEXT_LITERAL, NULL, data, sizeof data, &key) == KVSPACE_INVALID);
    static const uint8_t malformed[][11] = {
        {1,2}, {9,47}, {17,47}, {17,0}, {17,'a',17,'b'}, {0,1,'a'}, {0,128},
        {0,240,0}, {0,255,255,255,255,255,255,255,255,255,2}, {0,128,128,128,128,128,128,128,128,128,128}
    };
    const uint64_t sizes[] = {2,2,2,2,4,3,2,3,11,11};
    for (size_t index = 0; index < sizeof sizes / sizeof *sizes; ++index) {
        key = (kvspace_key_t){malformed[index], sizes[index], NULL};
        assert(kvspaceKeyDecode(&key, segments, 8, &path) == KVSPACE_INVALID);
        assert(kvspaceKeyToText(&key, KVSPACE_TEXT_STRICT, text, sizeof text, &length) == KVSPACE_INVALID);
    }
    memset(text, 'a', sizeof text);
    text[0] = '/';
    for (size_t size = 111; size <= 128; ++size) {
        assert(!kvspaceKeyFromText(text, size + 1, KVSPACE_TEXT_LITERAL, NULL, data, sizeof data, &key));
        assert(key.length == size + 1 + (size > 111) + (size >= 128));
        assert(data[0] == (size == 111 ? 127 : 0));
        assert(!kvspaceKeyDecode(&key, segments, 8, &path) && segments[0].length == size);
    }
}

static void test_binary_operations(void *store) {
    uint8_t data[128], suffix[64];
    char text[128];
    uint64_t length, offset, found;
    kvspace_anchor_t anchor, current;
    kvspace_key_t key, member;
    const uint8_t truncated[] = {0x93, 'n', 'e', 'w', 9, 47};
    key = (kvspace_key_t){truncated, sizeof truncated, NULL};
    assert(kvspaceKeyRealloc(store, &key, 8, 0, &offset) == KVSPACE_INVALID && !offset);
    assert(kvspaceKeyResolveOffset(store, &key, &offset) == KVSPACE_INVALID && !offset);
    assert(!kvspaceTestNameReferences(store, "new"));
    const char *name = "/@uint8:47/";
    assert(!kvspaceKeyFromText(name, strlen(name), KVSPACE_TEXT_LITERAL, NULL, data, sizeof data, &key));
    assert(!kvspaceKeyToText(&key, KVSPACE_TEXT_STRICT, text, sizeof text, &length) && !strcmp(text, "/%40uint8:47/"));
    assert(!kvspaceKeyToText(&key, KVSPACE_TEXT_LITERAL, text, sizeof text, &length) && !strcmp(text, name));
    assert(!kvspaceKeyRealloc(store, &key, 1, 0, &offset));
    assert(!kvspaceResolveOffset(store, name, NULL, &found) && offset == found);
    assert(!kvspaceKeyFromText(name, strlen(name), KVSPACE_TEXT_STRICT, NULL, data, sizeof data, &key));
    assert(key.length == 2 && data[0] == 0x86 && data[1] == 47);
    assert(kvspaceKeyToText(&key, KVSPACE_TEXT_LITERAL, text, sizeof text, &length) == KVSPACE_INVALID);
    assert(!kvspaceKeyRealloc(store, &key, 1, 0, &found) && found != offset);
    assert(!kvspaceKeyAnchorOf(store, &key, &anchor));
    assert(!kvspaceKeyFromText("", 0, KVSPACE_TEXT_STRICT, &anchor, NULL, 0, &member));
    assert(member.anchor == &anchor && !member.length);
    assert(!kvspaceKeyResolveOffset(store, &member, &offset) && found == offset);
    assert(!kvspaceKeyToText(&member, KVSPACE_TEXT_STRICT, text, sizeof text, &length) && !length && !text[0]);
    assert(kvspaceKeyFromText("/", 1, KVSPACE_TEXT_STRICT, &anchor, suffix, sizeof suffix, &member) == KVSPACE_INVALID);
    const char *relative = "a/b/c/d/e/f/g/h/@uint64:47";
    assert(!kvspaceKeyFromText(relative, strlen(relative), KVSPACE_TEXT_STRICT, &anchor, suffix, sizeof suffix, &member));
    assert(!kvspaceKeyRealloc(store, &member, 12, 3, &offset));
    kvspace_segment_t segments[9];
    kvspace_path_t path;
    assert(!kvspaceKeyDecode(&member, segments, 9, &path) && path.count == 9 && path.anchor == &anchor);
    assert(!kvspacePathResolveOffset(store, &path, &found) && found == offset);
    assert(!kvspaceKeyFree(store, &member));
    data[0] = 6;
    assert(!kvspaceKeyRealloc(store, &key, 16, 0, &offset));
    data[0] = 0x86;
    assert(!kvspaceKeyFree(store, &key));
    assert(!kvspaceKeyRealloc(store, &key, 1, 0, &found));
    assert(!kvspaceKeyAnchorOf(store, &key, &current));
    assert(current.node_offset == anchor.node_offset && current.epoch != anchor.epoch);
    assert(kvspaceKeyResolveOffset(store, &member, &found) == KVSPACE_ANCHOR_INVALID && !found);
    assert(kvspaceKeyRealloc(store, &member, 1, 0, &found) == KVSPACE_ANCHOR_INVALID && !found);
    assert(kvspaceKeyFree(store, &member) == KVSPACE_ANCHOR_INVALID);
    member = (kvspace_key_t){NULL, 0, &anchor};
    assert(kvspaceKeyAnchorOf(store, &member, &current) == KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceKeyFree(store, &key));
    data[0] = 6;
    assert(!kvspaceKeyResolveOffset(store, &key, &found) && found == offset);
    assert(!kvspaceKeyFree(store, &key));
    assert(!kvspaceFree(store, name, NULL));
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
    test_encoding();
    test_binary_operations(h);
    test_name_tree(h);
    test_key_validity(h);
    test_suffix_validity(h);
    test_lookup_matches_writes(h);
    test_typed_paths(h, dsn);
    test_shared_names(h, dsn);
    test_long_paths(h);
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
