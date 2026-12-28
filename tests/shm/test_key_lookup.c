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
    int rc = kvspaceResolveOffset(h, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &off);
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
    int rc = kvspaceResolveOffset(h, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL, &off);
    int valid = expect_valid_suffix(suffix, anchor->depth);
    suffix_checked++;
    if (!valid) {
        uint64_t rejected = UINT64_MAX;
        CHECK(kvspaceRealloc(h, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL, 8, 0, &rejected) == KVSPACE_INVALID && rejected == 0,
              "invalid anchored allocation");
        CHECK(kvspaceFree(h, suffix, strlen(suffix), anchor, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID, "invalid anchored free");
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
        assert(!kvspaceRealloc(h, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, 1, 0, &written));
        assert(!kvspaceResolveOffset(h, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &found) && written == found);
        assert(!kvspaceFree(h, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL));
    }
    uint64_t off = 0;
    static const char *const invalid_keys[] = {"", "a", "a/b", "//", "/a//b",
                                               "/.kvspace-meta", "/.kvspace-meta/x"};
    for (size_t i = 0; i < sizeof invalid_keys / sizeof invalid_keys[0]; i++) {
        CHECK(kvspaceRealloc(h, invalid_keys[i], strlen(invalid_keys[i]), NULL, KVSPACE_TEXT_LITERAL, 1, 0, &off) == KVSPACE_INVALID,
              "非法 key #%zu 写入必须 INVALID", i);
        CHECK(kvspaceFree(h, invalid_keys[i], strlen(invalid_keys[i]), NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "非法 key #%zu 删除必须 INVALID", i);
        CHECK(kvspaceResolveOffset(h, invalid_keys[i], strlen(invalid_keys[i]), NULL, KVSPACE_TEXT_LITERAL, &off) == KVSPACE_INVALID,
              "非法 key #%zu 解析必须 INVALID", i);
    }
    static const char *const valid_keys[] = {"/v", "/v/a", "/v··m", "/v/a·/b", "/v/·b",
                                             "/.kvspace-metax", "/.kvspace-meta·x", "/中文/字段"};
    for (size_t i = 0; i < sizeof valid_keys / sizeof valid_keys[0]; i++) {
        uint64_t written = 0, found = 0;
        CHECK(kvspaceResolveOffset(h, valid_keys[i], strlen(valid_keys[i]), NULL, KVSPACE_TEXT_LITERAL, &found) == KVSPACE_MISSING,
              "合法 key #%zu 写入前必须 MISSING", i);
        CHECK(kvspaceRealloc(h, valid_keys[i], strlen(valid_keys[i]), NULL, KVSPACE_TEXT_LITERAL, 4, 0, &written) == KVSPACE_OK,
              "合法 key #%zu 必须可写", i);
        CHECK(kvspaceResolveOffset(h, valid_keys[i], strlen(valid_keys[i]), NULL, KVSPACE_TEXT_LITERAL, &found) == KVSPACE_OK && found == written,
              "合法 key #%zu 必须解析到写入偏移", i);
    }
    for (size_t i = sizeof valid_keys / sizeof valid_keys[0]; i-- > 0;) {
        uint64_t found = 0;
        CHECK(kvspaceFree(h, valid_keys[i], strlen(valid_keys[i]), NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "合法 key #%zu 必须可删", i);
        CHECK(kvspaceResolveOffset(h, valid_keys[i], strlen(valid_keys[i]), NULL, KVSPACE_TEXT_LITERAL, &found) == KVSPACE_MISSING,
              "合法 key #%zu 删除后必须 MISSING", i);
    }
}
static void test_suffix_validity(void *h) {
    static const unsigned char alphabet[] = {'/', 0xC2, 0xB7, 'a'};
    kvspace_anchor_t root_anchor = {0}, nested_anchor = {0};
    CHECK(kvspaceMakeIndex(h, "/", 1, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "mkindex /");
    CHECK(kvspaceMakeIndex(h, "/s/", 3, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "mkindex /s/");
    int root_rc = kvspaceAnchorOf(h, "/", 1, NULL, KVSPACE_TEXT_LITERAL, &root_anchor);
    int nested_rc = kvspaceAnchorOf(h, "/s/", 3, NULL, KVSPACE_TEXT_LITERAL, &nested_anchor);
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
        CHECK(kvspaceRealloc(h, keys[i], strlen(keys[i]), NULL, KVSPACE_TEXT_LITERAL, (uint64_t)(1 + i % 5), 0, &offsets[i]) == KVSPACE_OK,
              "realloc %s", keys[i]);
    }
    int wrong = 0;
    for (int i = 0; i < KEYS; i++) {
        uint64_t found = 0;
        if (kvspaceResolveOffset(h, keys[i], strlen(keys[i]), NULL, KVSPACE_TEXT_LITERAL, &found) != KVSPACE_OK || found != offsets[i])
            wrong++;
    }
    CHECK(wrong == 0, "%d 个 key 解析结果与写入偏移不符", wrong);
    for (int i = 0; i < KEYS; i += 2)
        CHECK(kvspaceFree(h, keys[i], strlen(keys[i]), NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "free %s", keys[i]);
    wrong = 0;
    for (int i = 0; i < KEYS; i++) {
        uint64_t found = 0;
        int rc = kvspaceResolveOffset(h, keys[i], strlen(keys[i]), NULL, KVSPACE_TEXT_LITERAL, &found);
        if (i % 2 == 0 ? rc != KVSPACE_MISSING : (rc != KVSPACE_OK || found != offsets[i]))
            wrong++;
    }
    CHECK(wrong == 0, "删除一半后 %d 个 key 解析结果不符", wrong);
    char prefix_only[72];
    snprintf(prefix_only, sizeof prefix_only, "/t/1/n");
    uint64_t found = 0;
    CHECK(kvspaceResolveOffset(h, prefix_only, strlen(prefix_only), NULL, KVSPACE_TEXT_LITERAL, &found) == KVSPACE_MISSING,
          "只是别的 key 的前缀、自身无值的路径必须 MISSING");
}
static const unsigned widths[] = {1,1,1,2,4,8,1,2,4,8,1,1,2,2,4,8,16};
static void test_typed_paths(void *store, const char *address) {
    uint32_t previous_references = kvspaceTestNameReferences(store, "1");
    uint8_t payload[16] = {0};
    kvspace_segment_t parts[] = {
        {"vthread", 7, KVSPACE_STRING, 1},
        {payload, 1, KVSPACE_BOOL, 0},
    };
    kvspace_anchor_t anchor;
    assert(!kvspaceMakeIndex(store, parts, 1, NULL, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceAnchorOf(store, "/vthread/", 9, NULL, KVSPACE_TEXT_LITERAL, &anchor));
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
            assert(!kvspaceRealloc(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, 8, 0, offsets + count));
            assert(!kvspaceResolveOffset(store, parts, 2, NULL, KVSPACE_KEY_SEGMENTS, &offset) && offset == offsets[count]);
            ++count;
        }
    }
    assert(kvspaceTestNameReferences(store, "1") == previous_references + 1);
    uint32_t floating[] = {0x3f800000, 0x7f800000, 0xff800000, 0x7fc00001, 0x7fc00002};
    for (unsigned index = 0; index < sizeof floating / sizeof *floating; ++index) {
        parts[1] = (kvspace_segment_t){floating + index, 4, KVSPACE_FLOAT32_E8M23, 0};
        assert(!kvspaceRealloc(store, parts, 2, NULL, KVSPACE_KEY_SEGMENTS, 8, 0, offsets + count++));
    }
    uint64_t identifier = UINT64_C(4294967343);
    parts[1] = (kvspace_segment_t){&identifier, 8, KVSPACE_UINT64, 1};
    assert(!kvspaceMakeIndex(store, parts, 2, NULL, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceResolveOffset(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, offsets + count++));
    kvspace_anchor_t thread;
    assert(!kvspaceAnchorOf(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, &thread));
    assert(!kvspaceRealloc(store, "state", 5, &thread, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(kvspaceFree(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS) == KVSPACE_HAS_CHILDREN);
    assert(kvspaceResolveOffset(store, "/vthread/4294967343/state", 25, NULL, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_MISSING);
    assert(!kvspaceResolveOffset(store, "/vthread/1", 10, NULL, KVSPACE_TEXT_LITERAL, &offset) && offset == offsets[0]);
    kvspace_listing_t listing = {0};
    assert(!kvspaceListMembers(store, parts, 1, NULL, KVSPACE_KEY_SEGMENTS, &listing));
    assert(listing.count == count && listing.maximum == 16);
    uint64_t length;
    assert(kvspaceList(store, "/vthread/", 9, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &length, NULL, NULL) == KVSPACE_INVALID);
    listing.members = calloc(count, sizeof *listing.members);
    listing.data = malloc(listing.bytes);
    listing.data_capacity = listing.bytes;
    listing.member_capacity = count - 1;
    assert(kvspaceListMembers(store, parts, 1, NULL, KVSPACE_KEY_SEGMENTS, &listing) == KVSPACE_CAPACITY && listing.count == count);
    assert(!listing.members[0].data);
    listing.member_capacity++;
    assert(!kvspaceListMembers(store, parts, 1, NULL, KVSPACE_KEY_SEGMENTS, &listing));
    assert(!kvspaceCopyTree(store, "/vthread/", 9, NULL, KVSPACE_TEXT_LITERAL, "/copy/", 6, NULL, KVSPACE_TEXT_LITERAL));
    kvspace_anchor_t replica;
    assert(!kvspaceAnchorOf(store, "/copy/", 6, NULL, KVSPACE_TEXT_LITERAL, &replica));
    for (uint64_t index = 0; index < count; ++index) {
        assert(!kvspaceResolveOffset(store, listing.members + index, 1, &anchor, KVSPACE_KEY_SEGMENTS, &offset) && offset == offsets[index]);
        assert(!kvspaceResolveOffset(store, listing.members + index, 1, &replica, KVSPACE_KEY_SEGMENTS, &offset) && offset != offsets[index]);
        if (listing.members[index].directory)
            assert(!kvspaceDeleteTree(store, listing.members + index, 1, &replica, KVSPACE_KEY_SEGMENTS));
        else
            assert(!kvspaceFree(store, listing.members + index, 1, &replica, KVSPACE_KEY_SEGMENTS));
        assert(kvspaceResolveOffset(store, listing.members + index, 1, &replica, KVSPACE_KEY_SEGMENTS, &offset) == KVSPACE_MISSING);
    }
    free(listing.members);
    free(listing.data);
    void *other = kvspaceConnect(address);
    assert(other && kvspaceXvalueInProcessAddress(store) != kvspaceXvalueInProcessAddress(other));
    assert(!kvspaceResolveOffset(other, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, &offset) && offset == offsets[count - 1]);
    kvspace_segment_t duplicate = {"branch", 6, KVSPACE_STRING, 1};
    assert(!kvspaceCopyTree(other, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, &duplicate, 1, NULL, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceResolveOffset(store, "/branch/state", 13, NULL, KVSPACE_TEXT_LITERAL, &offset));
    assert(!kvspaceCopy(store, &duplicate, 1, NULL, KVSPACE_KEY_SEGMENTS, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceDeleteTree(other, parts, 2, NULL, KVSPACE_KEY_SEGMENTS));
    assert(kvspaceResolveOffset(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, &offset) == KVSPACE_MISSING);
    assert(kvspaceRealloc(store, "state", 5, &thread, KVSPACE_TEXT_LITERAL, 8, 0, &offset) == KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceMakeIndex(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS));
    assert(kvspaceRealloc(store, "state", 5, &thread, KVSPACE_TEXT_LITERAL, 8, 0, &offset) == KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceDeleteTree(store, parts, 1, NULL, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceDeleteTree(store, &duplicate, 1, NULL, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceDeleteTree(store, "/copy/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceTestNameReferences(store, "1") == previous_references);
    kvspaceClose(other);
    uint8_t invalid = 2;
    parts[1] = (kvspace_segment_t){&invalid, 1, KVSPACE_BOOL, 0};
    assert(kvspaceRealloc(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, 8, 0, &offset) == KVSPACE_INVALID && !offset);
    parts[1].type = KVSPACE_FLOAT64_E11M52;
    assert(kvspaceFree(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS) == KVSPACE_INVALID);
    parts[1] = (kvspace_segment_t){"a/b", 3, KVSPACE_STRING, 0};
    assert(kvspaceResolveOffset(store, parts + 1, 1, &anchor, KVSPACE_KEY_SEGMENTS, &offset) == KVSPACE_INVALID);
    parts[0].directory = 0;
    assert(kvspaceResolveOffset(store, parts, 2, NULL, KVSPACE_KEY_SEGMENTS, &offset) == KVSPACE_INVALID);
}
static void test_directory_identity(void *store, const char *address) {
    const char *names[] = {"@uint32:3", "%40uint32:3", "%2540uint32:3", "[0,-1]", "@[2]int32:0,-1",
                           "@[2]int32:0,-1/", "@[2]int32:-1,0", "@[2]int64:0,-1", "@[8]uint8:0,0,0,0,255,255,255,255"};
    enum { count = sizeof names / sizeof names[0] };
    const char directory[] = "/identity/";
    kvspace_anchor_t parent;
    assert(!kvspaceMakeIndex(store, directory, sizeof directory - 1, NULL, KVSPACE_TEXT_STRICT));
    assert(!kvspaceAnchorOf(store, directory, sizeof directory - 1, NULL, KVSPACE_TEXT_STRICT, &parent));
    uint64_t offsets[count], found;
    for (unsigned index = 0; index < count; ++index) {
        assert(!kvspaceRealloc(store, names[index], strlen(names[index]), &parent, KVSPACE_TEXT_STRICT,
                               sizeof index, 0, offsets + index));
        memcpy(kvspaceXvalueInProcessAddress(store) + offsets[index] + KVSPACE_XVALUE_HEAD_LEN, &index, sizeof index);
    }
    void *reader = kvspaceConnect(address);
    assert(reader);
    kvspace_segment_t members[count];
    uint8_t payload[256];
    kvspace_listing_t listing = {.members = members, .member_capacity = count,
                                 .data = payload, .data_capacity = sizeof payload};
    assert(!kvspaceListMembers(reader, NULL, 0, &parent, KVSPACE_KEY_SEGMENTS, &listing));
    assert(listing.count == count);
    unsigned seen = 0;
    for (unsigned index = 0; index < count; ++index) {
        assert(!kvspaceResolveOffset(reader, members + index, 1, &parent, KVSPACE_KEY_SEGMENTS, &found));
        unsigned identifier;
        memcpy(&identifier, kvspaceXvalueInProcessAddress(reader) + found + KVSPACE_XVALUE_HEAD_LEN, sizeof identifier);
        assert(identifier < count && found == offsets[identifier]);
        char text[64];
        uint64_t length;
        assert(!kvspaceKeyToText(members + index, 1, &parent, KVSPACE_KEY_SEGMENTS, KVSPACE_TEXT_STRICT,
                                  text, sizeof text, &length));
        assert(length == strlen(names[identifier]) && !memcmp(text, names[identifier], length));
        seen |= 1u << identifier;
    }
    assert(seen == (1u << count) - 1);
    assert(!kvspaceDeleteTree(store, NULL, 0, &parent, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceRealloc(store, "/a/b", 4, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &found));
    assert(!kvspaceListMembers(reader, "/a/", 3, NULL, KVSPACE_TEXT_LITERAL, &listing));
    assert(listing.count == 1 && members[0].length == 1 && !memcmp(members[0].data, "b", 1));
    assert(kvspaceAnchorOf(reader, "/a/", 3, NULL, KVSPACE_TEXT_LITERAL, &parent) == KVSPACE_MISSING);
    assert(!kvspaceRealloc(store, "/a", 2, NULL, KVSPACE_TEXT_LITERAL, 1, 0, offsets));
    assert(!kvspaceListMembers(reader, "/", 1, NULL, KVSPACE_TEXT_LITERAL, &listing));
    assert(listing.count == 2 && members[0].directory != members[1].directory);
    for (unsigned index = 0; index < listing.count; ++index) {
        int expected = members[index].directory ? KVSPACE_MISSING : KVSPACE_OK;
        assert(kvspaceResolveOffset(reader, members + index, 1, NULL, KVSPACE_KEY_SEGMENTS, &found) == expected);
    }
    assert(!kvspaceMakeIndex(store, "/a/", 3, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(reader, "/a/", 3, NULL, KVSPACE_TEXT_LITERAL, &parent));
    assert(!kvspaceResolveOffset(reader, NULL, 0, &parent, KVSPACE_KEY_SEGMENTS, &found) && found != offsets[0]);
    assert(!kvspaceDeleteTree(store, "/a/", 3, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceFree(store, "/a", 2, NULL, KVSPACE_TEXT_LITERAL));
    kvspaceClose(reader);
}
static void test_array_segments(void *store) {
    kvspace_anchor_t origin, replica;
    assert(!kvspaceMakeIndex(store, "/arrays/", 8, NULL, KVSPACE_TEXT_STRICT));
    assert(!kvspaceAnchorOf(store, "/arrays/", 8, NULL, KVSPACE_TEXT_STRICT, &origin));
    uint8_t payload[96] = {0}, encoded[99], restored[99];
    char text[320];
    uint64_t offsets[180], count = 0, offset, length, size, members;
    for (unsigned element = KVSPACE_BOOL; element <= KVSPACE_FLOAT64_E11M52; ++element) {
        for (unsigned amount = 1; amount <= 12; ++amount) {
            kvspace_segment_t part = {payload, widths[element] * amount, kvspaceArrayType(element, amount), 0};
            assert(kvspaceArrayCount(part.type) == amount && kvspaceElementType(part.type) == element);
            assert(!kvspaceKeyEncode(&part, 1, &origin, KVSPACE_KEY_SEGMENTS, encoded, sizeof encoded, &size));
            assert(size == part.length + 3 && !encoded[0] && encoded[1] == amount && encoded[2] == element);
            assert(!kvspaceKeyToText(encoded, size, &origin, KVSPACE_KEY_BINARY, KVSPACE_TEXT_STRICT, text, sizeof text, &length));
            assert(!kvspaceKeyEncode(text, length, &origin, KVSPACE_TEXT_STRICT, restored, sizeof restored, &members));
            assert(members == size && !memcmp(encoded, restored, size));
            assert(!kvspaceRealloc(store, &part, 1, &origin, KVSPACE_KEY_SEGMENTS, 1, 0, offsets + count));
            assert(!kvspaceResolveOffset(store, encoded, size, &origin, KVSPACE_KEY_BINARY, &offset) && offset == offsets[count]);
            assert(!kvspaceResolveOffset(store, text, length, &origin, KVSPACE_TEXT_STRICT, &offset) && offset == offsets[count]);
            assert(kvspaceTestSharedNameReferences(store, encoded, size) == 1);
            ++count;
        }
    }
    kvspace_listing_t listing = {0};
    assert(!kvspaceListMembers(store, NULL, 0, &origin, KVSPACE_KEY_SEGMENTS, &listing));
    assert(listing.count == 180 && listing.count == count && listing.maximum == sizeof payload);
    listing.members = calloc(count, sizeof *listing.members);
    listing.member_capacity = count;
    listing.data = malloc(listing.bytes);
    listing.data_capacity = listing.bytes;
    assert(!kvspaceListMembers(store, "/arrays/", 8, NULL, KVSPACE_TEXT_STRICT, &listing));
    assert(!kvspaceCopyTree(store, NULL, 0, &origin, KVSPACE_KEY_SEGMENTS, "/replica/", 9, NULL, KVSPACE_TEXT_STRICT));
    assert(!kvspaceAnchorOf(store, "/replica/", 9, NULL, KVSPACE_TEXT_STRICT, &replica));
    for (unsigned index = 0; index < count; ++index) {
        kvspace_segment_t *part = listing.members + index;
        assert(!part->directory && part->type == kvspaceArrayType(1 + index / 12, 1 + index % 12));
        assert(part->length == widths[1 + index / 12] * (1 + index % 12) && !memcmp(part->data, payload, part->length));
        assert(!kvspaceKeyEncode(part, 1, &origin, KVSPACE_KEY_SEGMENTS, encoded, sizeof encoded, &size));
        assert(kvspaceTestSharedNameReferences(store, encoded, size) == 2);
        assert(!kvspaceFree(store, part, 1, &origin, KVSPACE_KEY_SEGMENTS));
        assert(kvspaceTestSharedNameReferences(store, encoded, size) == 1);
        assert(!kvspaceResolveOffset(store, part, 1, &replica, KVSPACE_KEY_SEGMENTS, &offset) && offset != offsets[index]);
        assert(!kvspaceFree(store, encoded, size, &replica, KVSPACE_KEY_BINARY));
        assert(!kvspaceTestSharedNameReferences(store, encoded, size));
    }
    free(listing.members);
    free(listing.data);
    assert(!kvspaceFree(store, NULL, 0, &origin, KVSPACE_KEY_SEGMENTS));
    assert(!kvspaceFree(store, NULL, 0, &replica, KVSPACE_KEY_SEGMENTS));
}
static void test_invalid_arrays(void *store) {
    static const char *const invalid[] = {
        "/reject/@[0]int32:", "/reject/@[0]int32:1", "/reject/@[13]uint8:0,0,0,0,0,0,0,0,0,0,0,0,0",
        "/reject/@[02]int8:0,0", "/reject/@[]int8:1",
        "/reject/@[2]int8:0", "/reject/@[1]int8:0,1", "/reject/@[2]int8:1,", "/reject/@[2]uint8:,1",
        "/reject/@[2]bool:true,2", "/reject/@[2]int8:1,true", "/reject/@[2]uint8:1,@int8:2",
        "/reject/@[2]int8:1,128", "/reject/@[2]string:a,b", "/reject/@[2][1]int8:1,2",
        "/reject/@[1]float128.e15m112:0x00000000000000000000000000000000"
    };
    uint64_t offset;
    assert(kvspaceRealloc(store, "/reject/[0,1]", 13, NULL, KVSPACE_TEXT_PRINT, 0, 0, &offset) == KVSPACE_INVALID && !offset);
    for (unsigned index = 0; index < sizeof invalid / sizeof *invalid; ++index)
        assert(kvspaceRealloc(store, invalid[index], strlen(invalid[index]), NULL, KVSPACE_TEXT_STRICT, 0, 0, &offset) == KVSPACE_INVALID && !offset);
    uint8_t bytes[16] = {1, 0, 2};
    kvspace_segment_t path[] = {{"reject", 6, KVSPACE_STRING, 1}, {bytes, 1, KVSPACE_BOOL, 0}};
    kvspace_key_type_t types[] = {kvspaceArrayType(KVSPACE_INT8, 0), kvspaceArrayType(KVSPACE_INT8, 13),
        kvspaceArrayType(KVSPACE_STRING, 1), kvspaceArrayType(KVSPACE_FLOAT128_E15M112, 1),
        kvspaceArrayType(kvspaceArrayType(KVSPACE_INT8, 2), 1), 0x20, 0xd1, 0x124};
    for (unsigned index = 0; index < sizeof types / sizeof *types; ++index) {
        path[1].type = types[index];
        assert(kvspaceRealloc(store, path, 2, NULL, KVSPACE_KEY_SEGMENTS, 0, 0, &offset) == KVSPACE_INVALID && !offset);
    }
    path[1].type = kvspaceArrayType(KVSPACE_BOOL, 3);
    for (unsigned length = 2; length <= 4; ++length) {
        path[1].length = length;
        assert(kvspaceRealloc(store, path, 2, NULL, KVSPACE_KEY_SEGMENTS, 0, 0, &offset) == KVSPACE_INVALID && !offset);
    }
    const uint8_t corrupt[][6] = {{0,0,2,0}, {0,13,2,0}, {0,1,0,0}, {0,1,16,0}, {0,1,17,0},
                                  {0,3,1,1,0,2}, {0,2,4,0}, {0,1,2,0,17,'x'}, {0,129,0,2,1}};
    for (unsigned index = 0; index < sizeof corrupt / sizeof *corrupt; ++index) {
        uint8_t key[13] = {0x96,'r','e','j','e','c','t'};
        memcpy(key + 7, corrupt[index], sizeof corrupt[index]);
        assert(kvspaceRealloc(store, key, sizeof key, NULL, KVSPACE_KEY_BINARY, 0, 0, &offset) == KVSPACE_INVALID && !offset);
    }
    assert(!kvspaceTestNameReferences(store, "reject"));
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
            assert(!kvspaceRealloc(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, 8, 0, offsets + byte));
            assert(kvspaceTestNameReferences(store, key + 1) == 1);
        }
        for (unsigned index = 0; index < 256; ++index) {
            unsigned byte = (index * 53 + 71) & 255;
            if (byte == '/')
                continue;
            key[7] = (char)byte;
            assert(!kvspaceResolveOffset(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &offset) && offset == offsets[byte]);
            assert(kvspaceTestNameReferences(store, key + 1) == 1);
            assert(!kvspaceFree(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL));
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
        assert(!kvspaceRealloc(store, long_key, strlen(long_key), NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    }
    long_key[512] = 'y';
    assert(!kvspaceRealloc(store, long_key, strlen(long_key), NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(kvspaceTestNameReferences(store, long_key + 1) == 1);
    long_key[512] = 'x';
    long_key[128] = 0;
    assert(!kvspaceRealloc(store, long_key, strlen(long_key), NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(kvspaceTestNameReferences(store, long_key + 1) == 1);
    long_key[128] = 'x';
    for (unsigned index = 0; index < 12; ++index) {
        long_key[length + 1] = 'a' + index;
        assert(kvspaceTestNameReferences(store, long_key + 1) == 1);
        assert(!kvspaceFree(store, long_key, strlen(long_key), NULL, KVSPACE_TEXT_LITERAL));
    }
    assert(!kvspaceDeleteTree(store, "/", 1, NULL, KVSPACE_TEXT_LITERAL));
    free(long_key);
}
static void test_shared_names(void *store, const char *address) {
    const char *member = "shared-member-name-longer-than-sixteen-bytes";
    char key[160];
    uint64_t first, second, offset;
    assert(!kvspaceRealloc(store, "/left/dup", 9, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &first));
    assert(!kvspaceMakeIndex(store, "/left/dup/", 10, NULL, KVSPACE_TEXT_LITERAL));
    int64_t entries;
    uint64_t maximum, bytes;
    assert(!kvspaceListLength(store, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL, &entries, &maximum) && entries == 2 && maximum == 4);
    assert(!kvspaceList(store, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL, key, sizeof key, &bytes, NULL, NULL));
    assert(bytes == 9 && !memcmp(key, "dup\0dup/", bytes));
    assert(kvspaceTestNameReferences(store, "dup") == 1);
    assert(!kvspaceRealloc(store, "/right/dup", 10, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &second) && second != first);
    assert(kvspaceTestNameReferences(store, "dup") == 2);
    kvspace_anchor_t left;
    assert(!kvspaceAnchorOf(store, "/left/dup/", 10, NULL, KVSPACE_TEXT_LITERAL, &left));
    assert(!kvspaceRealloc(store, member, strlen(member), &left, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(!kvspaceRealloc(store, member, strlen(member), &left, KVSPACE_TEXT_LITERAL, 80, 0, &offset));
    assert(kvspaceTestNameReferences(store, member) == 1);
    assert(!kvspaceCopyTree(store, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL, "/replica/", 9, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceTestNameReferences(store, member) == 2);
    assert(!kvspaceCopyTree(store, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL, "/replica/", 9, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceTestNameReferences(store, member) == 2);
    assert(kvspaceTestNameReferences(store, "dup") == 3);
    for (unsigned index = 0; index < 512; ++index) {
        snprintf(key, sizeof key, "/many/%u/%s", index, member);
        assert(!kvspaceRealloc(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    }
    assert(kvspaceTestNameReferences(store, member) == 514);
    void *other = kvspaceConnect(address);
    assert(other && kvspaceTestNameReferences(other, member) == 514);
    assert(!kvspaceDeleteTree(other, "/many/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceDeleteTree(other, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceTestNameReferences(store, member) == 1);
    assert(kvspaceTestNameReferences(store, "dup") == 2);
    snprintf(key, sizeof key, "/replica/dup/%s", member);
    assert(!kvspaceResolveOffset(other, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &offset));
    assert(!kvspaceDeleteTree(other, "/replica/", 9, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceTestNameReferences(store, member) == 0);
    assert(!kvspaceResolveOffset(other, "/right/dup", 10, NULL, KVSPACE_TEXT_LITERAL, &offset) && offset == second);
    assert(!kvspaceFree(other, "/right/dup", 10, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceTestNameReferences(store, "dup"));
    assert(kvspaceRealloc(other, member, strlen(member), &left, KVSPACE_TEXT_LITERAL, 8, 0, &offset) == KVSPACE_ANCHOR_INVALID);
    assert(kvspaceFree(store, member, strlen(member), &left, KVSPACE_TEXT_LITERAL) == KVSPACE_ANCHOR_INVALID);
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
    assert(!kvspaceMakeIndex(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL));
    kvspace_anchor_t anchor;
    assert(!kvspaceAnchorOf(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &anchor) && anchor.depth == length + 7);
    assert(!kvspaceRealloc(store, "item", 4, &anchor, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    strcpy(key + length + 7, "item");
    assert(!kvspaceResolveOffset(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &found) && found == offset);
    assert(!kvspaceRealloc(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, 1024, 8, &found) && found != offset);
    assert(!kvspaceList(store, "/long/", 6, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &bytes, &count, NULL));
    assert(bytes == length + 2 && count == 1);
    char *name = malloc(bytes);
    assert(name && !kvspaceList(store, "/long/", 6, NULL, KVSPACE_TEXT_LITERAL, name, bytes, &bytes, &count, NULL));
    assert(!memcmp(name, key + 6, length + 1) && name[length + 1] == 0);
    free(name);
    assert(!kvspaceCopyTree(store, "/long/", 6, NULL, KVSPACE_TEXT_LITERAL, "/twin/", 6, NULL, KVSPACE_TEXT_LITERAL));
    key[length + 6] = 0;
    assert(kvspaceTestNameReferences(store, key + 6) == 2);
    key[length + 6] = '/';
    memcpy(key, "/twin/", 6);
    assert(!kvspaceResolveOffset(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &offset));
    assert(!kvspaceFree(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceDeleteTree(store, "/twin/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceDeleteTree(store, "/long/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceResolveOffset(store, "item", 4, &anchor, KVSPACE_TEXT_LITERAL, &offset) == KVSPACE_ANCHOR_INVALID);
    memcpy(key, "/deep/", 6);
    for (size_t index = 0; index < 65536; ++index)
        memcpy(key + 6 + 2 * index, "n/", 2);
    strcpy(key + 6 + 2 * 65536, "leaf");
    assert(!kvspaceRealloc(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, 8, 0, &offset));
    assert(kvspaceTestNameReferences(store, "n") == 65536);
    assert(!kvspaceResolveOffset(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &found) && found == offset);
    assert(!kvspaceCopyTree(store, "/deep/", 6, NULL, KVSPACE_TEXT_LITERAL, "/twin/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceTestNameReferences(store, "n") == 131072);
    memcpy(key, "/twin/", 6);
    assert(!kvspaceResolveOffset(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, &found) && found != offset);
    assert(!kvspaceFree(store, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceDeleteTree(store, "/deep/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceTestNameReferences(store, "n"));
    assert(kvspaceCopyTree(store, "/missing/child", 14, NULL, KVSPACE_TEXT_LITERAL, "/", 1, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID);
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
        "/@[2]int32:0,-1/@[1]bool:false/@[3]uint8:1,0,47/",
        "/@[2]int64:-9223372036854775808,9223372036854775807/@[2]uint64:18446744073709551615,0",
        "/@[12]int64:0,0,0,0,0,0,0,0,0,0,0,0/@[12]uint64:0,0,0,0,0,0,0,0,0,0,0,0/%40array",
        "/@[2]float32.e8m23:0x00000000,0x80000000/@[2]float64.e11m52:0x7FF8000000000001,0x7FF8000000000002",
        "/%40bool:true/%25/%01%7F%FE/栈/é/%ED%A0%80/"
    };
    uint8_t data[512], copy[512];
    char text[512];
    uint64_t length, key_length, encoded_length, segment_count;
    kvspace_segment_t segments[8];
    for (size_t index = 0; index < sizeof samples / sizeof *samples; ++index) {
        const char *sample = samples[index];
        size_t size = strlen(sample);
        assert(!kvspaceKeyEncode(sample, size, NULL, KVSPACE_TEXT_STRICT, NULL, 0, &key_length));
        uint64_t required = key_length;
        assert(required > 0);
        data[0] = 42;
        assert(kvspaceKeyEncode(sample, size, NULL, KVSPACE_TEXT_STRICT, data, required - 1, &key_length) == KVSPACE_CAPACITY);
        assert(data[0] == 42 && key_length == required);
        assert(!kvspaceKeyEncode(sample, size, NULL, KVSPACE_TEXT_STRICT, data, required, &key_length));
        assert(!kvspaceKeyToText(data, key_length, NULL, KVSPACE_KEY_BINARY, KVSPACE_TEXT_STRICT, NULL, 0, &length) && length == size);
        text[0] = 'x';
        assert(kvspaceKeyToText(data, key_length, NULL, KVSPACE_KEY_BINARY, KVSPACE_TEXT_STRICT, text, size, &length) == KVSPACE_CAPACITY && text[0] == 'x');
        assert(!kvspaceKeyToText(data, key_length, NULL, KVSPACE_KEY_BINARY, KVSPACE_TEXT_STRICT, text, size + 1, &length) && !strcmp(text, sample));
        assert(!kvspaceKeyDecode(data, key_length, NULL, KVSPACE_KEY_BINARY, NULL, 0, &segment_count));
        if (segment_count) {
            segments[0].length = 99;
            assert(kvspaceKeyDecode(data, key_length, NULL, KVSPACE_KEY_BINARY, segments, segment_count - 1, &segment_count) == KVSPACE_CAPACITY);
            assert(segments[0].length == 99);
        }
        assert(!kvspaceKeyDecode(data, key_length, NULL, KVSPACE_KEY_BINARY, segments, 8, &segment_count));
        assert(!kvspaceKeyEncode(segments, segment_count, NULL, KVSPACE_KEY_SEGMENTS, NULL, 0, &encoded_length) && encoded_length == required);
        assert(!kvspaceKeyEncode(segments, segment_count, NULL, KVSPACE_KEY_SEGMENTS, copy, required, &encoded_length) && !memcmp(data, copy, required));
    }
    static const char *const invalid[] = {
        "", "relative", "//", "/a//", "/.kvspace-meta/x", "/@string:1", "/@bytes:01", "/@bool:1",
        "/@uint8:256", "/@uint8:-1", "/@int16:01", "/@int8:-0", "/@int8:-", "/@int32:+1", "/@int32:",
        "/@int64:9223372036854775808", "/@int64:-9223372036854775809", "/@uint64:18446744073709551616",
        "/@float32.e8m23:0x800", "/@float8.e4m3:0xff", "/%", "/%F", "/%00", "/%2F", "/%41", "/a%40",
        "/%C3%A9", "/\xC3%A9", "/%C3\xA9", "/\xFF", "/\n", "/%ff"
    };
    for (size_t index = 0; index < sizeof invalid / sizeof *invalid; ++index)
        assert(kvspaceKeyEncode(invalid[index], strlen(invalid[index]), NULL, KVSPACE_TEXT_STRICT, data, sizeof data, &key_length) == KVSPACE_INVALID);
    assert(kvspaceKeyEncode("/a\0b", 4, NULL, KVSPACE_TEXT_LITERAL, data, sizeof data, &key_length) == KVSPACE_INVALID);
    static const uint8_t malformed[][11] = {
        {0}, {0x80}, {0x80,0,17,'a'}, {0x91,'a',0x80,0},
        {1,2}, {9,47}, {17,47}, {17,0}, {17,'a',17,'b'}, {0,1,'a'}, {0,128},
        {0,240,0}, {0,255,255,255,255,255,255,255,255,255,2}, {0,128,128,128,128,128,128,128,128,128,128}
    };
    const uint64_t sizes[] = {0,1,4,4,2,2,2,2,4,3,2,3,11,11};
    for (size_t index = 0; index < sizeof sizes / sizeof *sizes; ++index) {
        assert(kvspaceKeyDecode(malformed[index], sizes[index], NULL, KVSPACE_KEY_BINARY, segments, 8, &segment_count) == KVSPACE_INVALID);
        assert(kvspaceKeyToText(malformed[index], sizes[index], NULL, KVSPACE_KEY_BINARY, KVSPACE_TEXT_STRICT, text, sizeof text, &length) == KVSPACE_INVALID);
    }
    memset(text, 'a', sizeof text);
    text[0] = '/';
    for (size_t size = 111; size <= 128; ++size) {
        assert(!kvspaceKeyEncode(text, size + 1, NULL, KVSPACE_TEXT_LITERAL, data, sizeof data, &key_length));
        assert(key_length == size + 1 + (size > 111) + (size >= 128));
        assert(data[0] == (size == 111 ? 127 : 0));
        assert(!kvspaceKeyDecode(data, key_length, NULL, KVSPACE_KEY_BINARY, segments, 8, &segment_count) && segments[0].length == size);
    }
    text[113] = '/';
    assert(!kvspaceKeyEncode(text, 114, NULL, KVSPACE_TEXT_LITERAL, data, sizeof data, &key_length));
    assert(key_length == 114 && data[0] == 0x80 && data[1] == 0x70);
    assert(!kvspaceKeyDecode(data, key_length, NULL, KVSPACE_KEY_BINARY, segments, 8, &segment_count));
    assert(segment_count == 1 && segments[0].directory && segments[0].length == 112 && !memcmp(segments[0].data, text + 1, 112));
}

static void test_binary_root(void *store) {
    const uint8_t root[] = {0x80, 0};
    uint8_t encoded[2];
    uint64_t length, count, offset, found;
    assert(!kvspaceKeyDecode(root, sizeof root, NULL, KVSPACE_KEY_BINARY, NULL, 0, &count) && !count);
    const void *keys[] = {"/", "/", NULL, root};
    const uint64_t lengths[] = {1, 1, 0, sizeof root};
    const kvspace_key_format_t formats[] = {KVSPACE_TEXT_STRICT, KVSPACE_TEXT_LITERAL, KVSPACE_KEY_SEGMENTS, KVSPACE_KEY_BINARY};
    for (size_t index = 0; index < sizeof formats / sizeof *formats; ++index) {
        assert(!kvspaceKeyEncode(keys[index], lengths[index], NULL, formats[index], NULL, 0, &length) && length == sizeof root);
        memset(encoded, 42, sizeof encoded);
        assert(kvspaceKeyEncode(keys[index], lengths[index], NULL, formats[index], encoded, 1, &length) == KVSPACE_CAPACITY);
        assert(length == sizeof root && encoded[0] == 42 && encoded[1] == 42);
        assert(!kvspaceKeyEncode(keys[index], lengths[index], NULL, formats[index], encoded, sizeof encoded, &length));
        assert(length == sizeof root && !memcmp(encoded, root, length));
    }
    kvspace_anchor_t absolute, binary;
    assert(!kvspaceResolveOffset(store, "/", 1, NULL, KVSPACE_TEXT_STRICT, &offset));
    assert(!kvspaceResolveOffset(store, root, sizeof root, NULL, KVSPACE_KEY_BINARY, &found) && found == offset);
    assert(kvspaceResolveOffset(store, NULL, 0, NULL, KVSPACE_KEY_BINARY, &found) == KVSPACE_INVALID);
    assert(!kvspaceAnchorOf(store, "/", 1, NULL, KVSPACE_TEXT_STRICT, &absolute));
    assert(!kvspaceAnchorOf(store, root, sizeof root, NULL, KVSPACE_KEY_BINARY, &binary));
    assert(binary.node_offset == absolute.node_offset && binary.epoch == absolute.epoch);
    assert(binary.depth == absolute.depth && binary.flags == absolute.flags);
    assert(!kvspaceKeyEncode(NULL, 0, &binary, KVSPACE_KEY_SEGMENTS, NULL, 0, &length) && !length);
    assert(!kvspaceResolveOffset(store, NULL, 0, &binary, KVSPACE_KEY_BINARY, &found) && found == offset);
    assert(kvspaceResolveOffset(store, root, sizeof root, &binary, KVSPACE_KEY_BINARY, &found) == KVSPACE_INVALID);
}

static void test_binary_operations(void *store) {
    uint8_t data[128], suffix[64];
    char text[128];
    uint64_t length, offset, found;
    kvspace_anchor_t anchor, current;
    uint64_t key_length, member_length, segment_count;
    const uint8_t truncated[] = {0x93, 'n', 'e', 'w', 9, 47};
    assert(kvspaceRealloc(store, truncated, sizeof truncated, NULL, KVSPACE_KEY_BINARY, 8, 0, &offset) == KVSPACE_INVALID && !offset);
    assert(kvspaceResolveOffset(store, truncated, sizeof truncated, NULL, KVSPACE_KEY_BINARY, &offset) == KVSPACE_INVALID && !offset);
    assert(!kvspaceTestNameReferences(store, "new"));
    const char *name = "/@uint8:47/";
    assert(!kvspaceKeyEncode(name, strlen(name), NULL, KVSPACE_TEXT_LITERAL, data, sizeof data, &key_length));
    assert(!kvspaceKeyToText(data, key_length, NULL, KVSPACE_KEY_BINARY, KVSPACE_TEXT_STRICT, text, sizeof text, &length) && !strcmp(text, "/%40uint8:47/"));
    assert(!kvspaceKeyToText(data, key_length, NULL, KVSPACE_KEY_BINARY, KVSPACE_TEXT_LITERAL, text, sizeof text, &length) && !strcmp(text, name));
    assert(!kvspaceRealloc(store, data, key_length, NULL, KVSPACE_KEY_BINARY, 1, 0, &offset));
    assert(!kvspaceResolveOffset(store, name, strlen(name), NULL, KVSPACE_TEXT_LITERAL, &found) && offset == found);
    assert(!kvspaceKeyEncode(name, strlen(name), NULL, KVSPACE_TEXT_STRICT, data, sizeof data, &key_length));
    assert(key_length == 2 && data[0] == 0x86 && data[1] == 47);
    assert(kvspaceKeyToText(data, key_length, NULL, KVSPACE_KEY_BINARY, KVSPACE_TEXT_LITERAL, text, sizeof text, &length) == KVSPACE_INVALID);
    assert(!kvspaceRealloc(store, data, key_length, NULL, KVSPACE_KEY_BINARY, 1, 0, &found) && found != offset);
    assert(!kvspaceAnchorOf(store, data, key_length, NULL, KVSPACE_KEY_BINARY, &anchor));
    assert(kvspaceKeyDecode("\x80\0", 2, &anchor, KVSPACE_KEY_BINARY, NULL, 0, &segment_count) == KVSPACE_INVALID);
    assert(!kvspaceKeyEncode("", 0, &anchor, KVSPACE_TEXT_STRICT, NULL, 0, &member_length));
    assert(!member_length);
    assert(!kvspaceResolveOffset(store, suffix, member_length, &anchor, KVSPACE_KEY_BINARY, &offset) && found == offset);
    assert(!kvspaceKeyToText(suffix, member_length, &anchor, KVSPACE_KEY_BINARY, KVSPACE_TEXT_STRICT, text, sizeof text, &length) && !length && !text[0]);
    assert(kvspaceKeyEncode("/", 1, &anchor, KVSPACE_TEXT_STRICT, suffix, sizeof suffix, &member_length) == KVSPACE_INVALID);
    const char *relative = "a/b/c/d/e/f/g/h/@uint64:47";
    assert(!kvspaceKeyEncode(relative, strlen(relative), &anchor, KVSPACE_TEXT_STRICT, suffix, sizeof suffix, &member_length));
    assert(!kvspaceRealloc(store, suffix, member_length, &anchor, KVSPACE_KEY_BINARY, 12, 3, &offset));
    kvspace_segment_t segments[9];
    assert(!kvspaceKeyDecode(suffix, member_length, &anchor, KVSPACE_KEY_BINARY, segments, 9, &segment_count) && segment_count == 9);
    assert(!kvspaceResolveOffset(store, segments, segment_count, &anchor, KVSPACE_KEY_SEGMENTS, &found) && found == offset);
    assert(!kvspaceFree(store, suffix, member_length, &anchor, KVSPACE_KEY_BINARY));
    data[0] = 6;
    assert(!kvspaceRealloc(store, data, key_length, NULL, KVSPACE_KEY_BINARY, 16, 0, &offset));
    data[0] = 0x86;
    assert(!kvspaceFree(store, data, key_length, NULL, KVSPACE_KEY_BINARY));
    assert(!kvspaceRealloc(store, data, key_length, NULL, KVSPACE_KEY_BINARY, 1, 0, &found));
    assert(!kvspaceAnchorOf(store, data, key_length, NULL, KVSPACE_KEY_BINARY, &current));
    assert(current.node_offset == anchor.node_offset && current.epoch != anchor.epoch);
    assert(kvspaceResolveOffset(store, NULL, 0, &anchor, KVSPACE_KEY_BINARY, &found) == KVSPACE_ANCHOR_INVALID && !found);
    assert(kvspaceResolveOffset(store, suffix, member_length, &anchor, KVSPACE_KEY_BINARY, &found) == KVSPACE_ANCHOR_INVALID && !found);
    assert(kvspaceRealloc(store, suffix, member_length, &anchor, KVSPACE_KEY_BINARY, 1, 0, &found) == KVSPACE_ANCHOR_INVALID && !found);
    assert(kvspaceFree(store, suffix, member_length, &anchor, KVSPACE_KEY_BINARY) == KVSPACE_ANCHOR_INVALID);
    assert(kvspaceAnchorOf(store, NULL, 0, &anchor, KVSPACE_KEY_BINARY, &current) == KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceFree(store, data, key_length, NULL, KVSPACE_KEY_BINARY));
    data[0] = 6;
    assert(!kvspaceResolveOffset(store, data, key_length, NULL, KVSPACE_KEY_BINARY, &found) && found == offset);
    assert(!kvspaceFree(store, data, key_length, NULL, KVSPACE_KEY_BINARY));
    assert(!kvspaceFree(store, name, strlen(name), NULL, KVSPACE_TEXT_LITERAL));
}

static void test_key_formats(void *store) {
    const char raw[] = {'/', 'a', 'b', 'c'};
    uint64_t stored, resolved;
    assert(!kvspaceRealloc(store, raw, 3, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &stored));
    assert(!kvspaceResolveOffset(store, "/ab", 3, NULL, KVSPACE_TEXT_STRICT, &resolved) && resolved == stored);
    assert(kvspaceResolveOffset(store, raw, 4, NULL, KVSPACE_TEXT_LITERAL, &resolved) == KVSPACE_MISSING);
    assert(!kvspaceFree(store, raw, 3, NULL, KVSPACE_TEXT_LITERAL));
    uint64_t segments;
    assert(kvspaceKeyDecode(raw, 3, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &segments) == KVSPACE_INVALID);
    kvspace_anchor_t left, right;
    assert(!kvspaceMakeIndex(store, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceMakeIndex(store, "/right/", 7, NULL, KVSPACE_TEXT_LITERAL));
    assert(!kvspaceAnchorOf(store, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL, &left));
    assert(!kvspaceAnchorOf(store, "/right/", 7, NULL, KVSPACE_TEXT_LITERAL, &right));
    kvspace_segment_t segment = {"@a", 2, KVSPACE_STRING, 1};
    const uint8_t binary[] = {0x92, '@', 'a'};
    const void *keys[] = {binary, &segment, "@a/", "%40a/"};
    const uint64_t lengths[] = {sizeof binary, 1, 3, 5};
    const kvspace_key_format_t formats[] = {
        KVSPACE_KEY_BINARY, KVSPACE_KEY_SEGMENTS, KVSPACE_TEXT_LITERAL, KVSPACE_TEXT_STRICT
    };
    uint64_t offset, found, length, maximum;
    int64_t count;
    char names[8];
    assert(kvspaceRealloc(store, "a", 1, &left, 0, 1, 0, &offset) == KVSPACE_INVALID && !offset);
    for (size_t index = 0; index < sizeof formats / sizeof *formats; ++index) {
        assert(!kvspaceMakeIndex(store, keys[index], lengths[index], &left, formats[index]));
        assert(!kvspaceRealloc(store, keys[index], lengths[index], &left, formats[index], 8, 1, &offset));
        assert(!kvspaceResolveOffset(store, keys[index], lengths[index], &left, formats[index], &found) && found == offset);
        kvspace_anchor_t directory;
        assert(!kvspaceAnchorOf(store, keys[index], lengths[index], &left, formats[index], &directory));
        assert(!kvspaceRealloc(store, "name", 4, &directory, KVSPACE_TEXT_LITERAL, 8, 0, &found));
        assert(!kvspaceListLength(store, keys[index], lengths[index], &left, formats[index], &count, &maximum) && count == 1 && maximum == 4);
        assert(!kvspaceList(store, keys[index], lengths[index], &left, formats[index], names, sizeof names, &length, NULL, NULL));
        assert(length == 5 && !strcmp(names, "name"));
        kvspace_listing_t listing = {0};
        assert(!kvspaceListMembers(store, keys[index], lengths[index], &left, formats[index], &listing) && listing.count == 1);
        assert(kvspaceCopyTree(store, keys[index], lengths[index], &left, formats[index], "a", 1, &left, 0) == KVSPACE_INVALID);
        for (size_t target = 0; target < sizeof formats / sizeof *formats; ++target) {
            assert(!kvspaceCopy(store, keys[index], lengths[index], &left, formats[index], keys[target], lengths[target], &right, formats[target]));
            assert(!kvspaceResolveOffset(store, keys[target], lengths[target], &right, formats[target], &found) && found != offset);
            assert(!kvspaceFree(store, keys[target], lengths[target], &right, formats[target]));
            assert(!kvspaceCopyTree(store, keys[index], lengths[index], &left, formats[index], keys[target], lengths[target], &right, formats[target]));
            assert(!kvspaceResolveOffset(store, "@a/name", 7, &right, KVSPACE_TEXT_LITERAL, &found));
            assert(!kvspaceDeleteTree(store, keys[target], lengths[target], &right, formats[target]));
        }
        assert(!kvspaceDeleteTree(store, keys[index], lengths[index], &left, formats[index]));
    }
    const char number[] = "@uint8:47/";
    assert(!kvspaceMakeIndex(store, number, sizeof number - 1, &left, KVSPACE_TEXT_STRICT));
    assert(kvspaceResolveOffset(store, number, strlen(number), &left, KVSPACE_TEXT_LITERAL, &found) == KVSPACE_MISSING);
    assert(!kvspaceAnchorOf(store, number, sizeof number - 1, &left, KVSPACE_TEXT_STRICT, &right));
    assert(!kvspaceDeleteTree(store, "/left/", 6, NULL, KVSPACE_TEXT_LITERAL));
    assert(kvspaceResolveOffset(store, number, sizeof number - 1, &left, KVSPACE_TEXT_STRICT, &found) == KVSPACE_ANCHOR_INVALID);
    assert(kvspaceMakeIndex(store, "new/", 4, &right, KVSPACE_TEXT_LITERAL) == KVSPACE_ANCHOR_INVALID);
    assert(!kvspaceDeleteTree(store, "/right/", 7, NULL, KVSPACE_TEXT_LITERAL));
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
    test_binary_root(h);
    test_directory_identity(h, dsn);
    test_invalid_arrays(h);
    test_array_segments(h);
    test_binary_operations(h);
    test_key_formats(h);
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
