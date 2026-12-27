#define _GNU_SOURCE
#include "test_public_io.h"
#include "test_wire.h"
#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define VALUE_REGION_SIZE (8UL * 64 * 64 * 64 * 64)
static int failures;
#define CHECK(cond,...) \
    do { \
        if (!(cond)) { \
            ++failures; \
            fprintf(stderr, "  FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__); \
            fprintf(stderr, "\n"); \
        } \
    } while (0)
static int resolve(void *kv, const char *key, uint64_t *offset) {
    return kvspaceResolveOffset(kv, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, offset);
}
static int wire_same(void *kv, const char *key, const uint8_t *expected,
                     uint32_t expected_len) {
    uint8_t *base = t_data_base(kv);
    uint64_t offset = 0;
    if (!base || resolve(kv, key, &offset) != KVSPACE_OK)
        return 0;
    const kvspaceXvalueHead *head =
        (const kvspaceXvalueHead *)(const void *)(base + offset);
    return kvspaceXvalueHeadLen(head) == expected_len &&
           memcmp(base + offset + KVSPACE_XVALUE_HEAD_LEN, expected,
                  expected_len) == 0;
}
static int attr_same(void *kv, const char *key, const uint8_t *expected,
                     uint16_t expected_len) {
    uint8_t *base = t_data_base(kv);
    uint64_t offset = 0;
    if (!base || resolve(kv, key, &offset) != KVSPACE_OK)
        return 0;
    const uint8_t *wire = base + offset;
    const kvspaceXvalueHead *head =
        (const kvspaceXvalueHead *)(const void *)wire;
    const uint8_t *data = NULL;
    uint16_t data_len = 0;
    if (kvspaceXvalueGetAttr(wire, kvspaceXvalueHeadTotalLen(head), 1, &data,
                             &data_len) != 0)
        return 0;
    return data_len == expected_len &&
           memcmp(data, expected, expected_len) == 0;
}
static int list_name_present(const char *buffer, uint64_t length,
                             const char *name) {
    uint64_t at = 0;
    while (at < length) {
        const char *current = buffer + at;
        size_t current_len = strlen(current);
        if (strcmp(current, name) == 0)
            return 1;
        at += current_len + 1;
    }
    return 0;
}
static int install_scalar(void *kv, const char *key, const uint8_t *raw,
                          uint32_t raw_len, const char *langtype,
                          uint64_t *out_offset) {
    uint8_t *wire = NULL;
    uint64_t wire_len = 0;
    if (kvspace_test_wire_scalar(raw, raw_len, langtype, &wire, &wire_len) != 0)
        return -1;
    int rc = t_set_wire(kv, key, wire, (int32_t)wire_len);
    free(wire);
    if (rc != 0)
        return -1;
    return resolve(kv, key, out_offset) == KVSPACE_OK ? 0 : -1;
}
static int install_ptr(void *kv, const char *key, const char *target,
                       uint64_t *out_offset) {
    uint8_t *wire = NULL;
    uint64_t wire_len = 0;
    if (kvspace_test_wire_ptr((const uint8_t *)target,
                              (uint32_t)strlen(target), "int32", &wire,
                              &wire_len) != 0)
        return -1;
    int rc = t_set_wire(kv, key, wire, (int32_t)wire_len);
    free(wire);
    if (rc != 0)
        return -1;
    return resolve(kv, key, out_offset) == KVSPACE_OK ? 0 : -1;
}
static int install_ext(void *kv, const char *key, const char *locator,
                      uint64_t *out_offset) {
    uint8_t *wire = NULL;
    uint64_t wire_len = 0;
    if (kvspace_test_wire_ext((const uint8_t *)locator,
                              (uint32_t)strlen(locator), "int32", &wire,
                              &wire_len) != 0)
        return -1;
    int rc = t_set_wire(kv, key, wire, (int32_t)wire_len);
    free(wire);
    if (rc != 0)
        return -1;
    return resolve(kv, key, out_offset) == KVSPACE_OK ? 0 : -1;
}
int main(void) {
    char dir[] = "/tmp/kvspace-storage-boundary-XXXXXX";
    if (!mkdtemp(dir))
        return 2;
    char path[180];
    snprintf(path, sizeof path, "%s/db", dir);
    void *kv = t_open(path, VALUE_REGION_SIZE);
    CHECK(kv != NULL, "open %s", path);
    if (!kv)
        return 2;
    uint8_t *base = t_data_base(kv);
    CHECK(base != NULL, "in-process address is NULL");
    if (!base) {
        t_close(kv);
        return 2;
    }
    uint8_t target_body[4] = {0xaa, 0xbb, 0xcc, 0xdd};
    uint64_t target_offset = 0;
    CHECK(install_scalar(kv, "/target", target_body, sizeof target_body,
                         "int32", &target_offset) == 0,"install /target");
    uint64_t ptr_offset = 0;
    CHECK(install_ptr(kv, "/ptr", "/target", &ptr_offset) == 0,"install /ptr");
    CHECK(ptr_offset != target_offset,
          "resolve /ptr must return its own offset (%llu != %llu)",
          (unsigned long long)ptr_offset, (unsigned long long)target_offset);
    CHECK(wire_same(kv, "/ptr", (const uint8_t *)"/target", 7),
          "/ptr body must remain the target path text");
    CHECK(attr_same(kv, "/ptr", (const uint8_t *)"*int32", 6),
          "/ptr attr must carry the pointer prefix");
    uint64_t ext_offset = 0;
    CHECK(install_ext(kv, "/ext", "/target", &ext_offset) == 0,"install /ext");
    CHECK(ext_offset != target_offset,
          "resolve /ext must return its own offset (%llu != %llu)",
          (unsigned long long)ext_offset, (unsigned long long)target_offset);
    CHECK(wire_same(kv, "/ext", (const uint8_t *)"/target", 7),
          "/ext body must remain the locator text");
    CHECK(attr_same(kv, "/ext", (const uint8_t *)"@int32", 6),
          "/ext attr must carry the extension prefix");
    CHECK(kvspaceDeleteTree(kv, "/ptr", 4, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID, "reject leaf as tree");
    CHECK(kvspaceFree(kv, "/ptr", 4, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,"free /ptr");
    uint64_t ignored = 0;
    CHECK(resolve(kv, "/ptr", &ignored) == KVSPACE_MISSING,
          "/ptr must be gone after free");
    CHECK(resolve(kv, "/target", &ignored) == KVSPACE_OK &&
              ignored == target_offset,
          "/target must survive freeing a pointer to it");
    CHECK(wire_same(kv, "/target", target_body, sizeof target_body),
          "/target body changed after freeing /ptr");
    CHECK(kvspaceCopy(kv, "/ext", 4, NULL, KVSPACE_TEXT_LITERAL, "/ext2", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,"cp /ext -> /ext2");
    uint64_t ext2_offset = 0;
    CHECK(resolve(kv, "/ext2", &ext2_offset) == KVSPACE_OK,
          "/ext2 missing after cp");
    CHECK(ext2_offset != target_offset,
          "cp must copy bytes, not follow the extension (%llu == %llu)",
          (unsigned long long)ext2_offset, (unsigned long long)target_offset);
    CHECK(wire_same(kv, "/ext2", (const uint8_t *)"/target", 7),
          "/ext2 body differs from locator");
    CHECK(attr_same(kv, "/ext2", (const uint8_t *)"@int32", 6),
          "/ext2 attr differs from extension prefix");
    CHECK(resolve(kv, "/ext", &ignored) == KVSPACE_OK && ignored == ext_offset,
          "cp must leave /ext untouched");
    CHECK(wire_same(kv, "/ext", (const uint8_t *)"/target", 7),
          "cp changed /ext body");
    CHECK(wire_same(kv, "/target", target_body, sizeof target_body),
          "cp changed /target body");
    {
        static const char *invalid_keys[] = {
            "abc",       "abc/def",    "abc/",        "/a//b",
            "/.kvspace-meta",
            "/.kvspace-meta/x",
        };
        for (size_t i = 0;
             i < sizeof invalid_keys / sizeof invalid_keys[0]; i++) {
            uint64_t offset = 777;
            int rc = kvspaceRealloc(kv, invalid_keys[i], strlen(invalid_keys[i]), NULL, KVSPACE_TEXT_LITERAL, 1, 0, &offset);
            CHECK(rc == KVSPACE_INVALID, "key \"%s\" rc=%d expected INVALID",
                  invalid_keys[i], rc);
            CHECK(offset == 0, "key \"%s\" must leave out_offset zero (got %llu)",
                  invalid_keys[i], (unsigned long long)offset);
        }
        uint64_t meta_offset = 0;
        CHECK(kvspaceRealloc(kv, "/.kvspace-meta.x", 16, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &meta_offset) == KVSPACE_OK,"/.kvspace-meta.x must be writable");
        CHECK(resolve(kv, "/.kvspace-meta.x", &ignored) == KVSPACE_OK,
              "/.kvspace-meta.x must resolve after write");
        CHECK(kvspaceDeleteTree(kv, "", 0, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "deltree empty key must be INVALID");
        CHECK(kvspaceDeleteTree(kv, "abc/def", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "deltree relative key must be INVALID");
        CHECK(kvspaceDeleteTree(kv, "/a//b", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "deltree adjacent separators must be INVALID");
        CHECK(resolve(kv, "/target", &ignored) == KVSPACE_OK &&
                  ignored == target_offset,
              "/target must survive rejected deltree calls");
        CHECK(kvspaceCopy(kv, "/missing-source", 15, NULL, KVSPACE_TEXT_LITERAL, "/cp-dst", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_MISSING,
              "cp missing source must return MISSING");
        CHECK(kvspaceCopy(kv, "bad/src", 7, NULL, KVSPACE_TEXT_LITERAL, "/cp-dst", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "cp invalid source must return INVALID");
        CHECK(kvspaceCopy(kv, "/target", 7, NULL, KVSPACE_TEXT_LITERAL, "bad/dst", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "cp invalid destination must return INVALID");
    }
    {
        uint64_t offset = 0;
        CHECK(kvspaceRealloc(kv, "/k/aa/f", 7, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &offset) ==
                  KVSPACE_OK,"seed /k/aa/f");
        CHECK(kvspaceRealloc(kv, "/k/z/q", 6, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &offset) ==
                  KVSPACE_OK,"seed /k/z/q");
        int64_t count = -1;
        uint64_t max_len = 0;
        CHECK(kvspaceListLength(kv, "/k/", 3, NULL, KVSPACE_TEXT_LITERAL, &count, &max_len) ==
                  KVSPACE_OK,"listlen /k/");
        CHECK(count == 2, "listlen /k/ count %lld != 2", (long long)count);
        CHECK(max_len == 3, "listlen /k/ max_len %u != 3", (unsigned)max_len);
        uint64_t length = 0;
        uint64_t raw_count = 0;
        uint64_t generation = 0;
        CHECK(kvspaceList(kv, "/k/", 3, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &length, &raw_count, &generation) == KVSPACE_OK,"list probe /k/");
        CHECK(count == (int64_t)raw_count,
              "listlen count %lld != raw list count %u", (long long)count,
              (unsigned)raw_count);
        char *buffer = malloc(length ? length : 1);
        CHECK(buffer != NULL, "list buffer alloc");
        if (buffer) {
            CHECK(kvspaceList(kv, "/k/", 3, NULL, KVSPACE_TEXT_LITERAL, buffer, length, &length, &raw_count, &generation) == KVSPACE_OK,"list fetch /k/");
            CHECK(raw_count == 2, "raw list /k/ count %u != 2",
                  (unsigned)raw_count);
            CHECK(list_name_present(buffer, length, "aa/"),
                  "list /k/ missing \"aa/\"");
            CHECK(list_name_present(buffer, length, "z/"),
                  "list /k/ missing \"z/\"");
            free(buffer);
        }
        count = -1;
        max_len = 0;
        CHECK(kvspaceListLength(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL, &count, &max_len) ==
                  KVSPACE_OK,"listlen /k/aa/");
        CHECK(count == 1, "listlen /k/aa/ count %lld != 1", (long long)count);
        CHECK(max_len == 1, "listlen /k/aa/ max_len %u != 1", (unsigned)max_len);
        length = 0;
        raw_count = 0;
        generation = 0;
        CHECK(kvspaceList(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL, NULL, 0, &length, &raw_count, &generation) == KVSPACE_OK,"list probe /k/aa/");
        CHECK(count == (int64_t)raw_count,
              "listlen /k/aa/ count %lld != raw list count %u",
              (long long)count, (unsigned)raw_count);
        buffer = malloc(length ? length : 1);
        CHECK(buffer != NULL, "list buffer alloc /k/aa/");
        if (buffer) {
            CHECK(kvspaceList(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL, buffer, length, &length, &raw_count, &generation) == KVSPACE_OK,"list fetch /k/aa/");
            CHECK(raw_count == 1, "raw list /k/aa/ count %u != 1",
                  (unsigned)raw_count);
            CHECK(list_name_present(buffer, length, "f"),
                  "list /k/aa/ missing \"f\"");
            free(buffer);
        }
        CHECK(kvspaceMakeIndex(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "mkindex /k/aa/");
        CHECK(kvspaceFree(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_HAS_CHILDREN,
              "free non-empty index must return HAS_CHILDREN");
        CHECK(kvspaceCopyTree(kv, "/k/", 3, NULL, KVSPACE_TEXT_LITERAL, "/k_copy/", 8, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "cpdir /k/ -> /k_copy/");
        CHECK(resolve(kv, "/k_copy/aa/f", &ignored) == KVSPACE_OK,
              "cpdir must copy subtree /k_copy/aa/f");
        CHECK(resolve(kv, "/k_copy/z/q", &ignored) == KVSPACE_OK,
              "cpdir must copy / subtree /k_copy/z/q");
        CHECK(kvspaceCopyTree(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL, "/k_nested/", 10, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK,
              "cpdir index /k/aa/ -> /k_nested/");
        CHECK(resolve(kv, "/k_nested/f", &ignored) == KVSPACE_OK,
              "cpdir index must produce /k_nested/f");
        CHECK(kvspaceCopyTree(kv, "/k/z/", 5, NULL, KVSPACE_TEXT_LITERAL, "/k/", 3, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "cpdir child -> ancestor must be INVALID");
        CHECK(kvspaceCopyTree(kv, "/k/", 3, NULL, KVSPACE_TEXT_LITERAL, "/k/z/", 5, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID,
              "cpdir ancestor -> child must be INVALID");
        CHECK(resolve(kv, "/k/z/q", &ignored) == KVSPACE_OK &&
                  resolve(kv, "/k/aa/f", &ignored) == KVSPACE_OK,
              "/k/ subtree must survive rejected overlapping cpdir");
        CHECK(kvspaceRealloc(kv, "/k/aa·f", 8, NULL, KVSPACE_TEXT_LITERAL, 1, 0, &offset) == KVSPACE_OK,
              "seed sibling with shared prefix");
        CHECK(kvspaceMakeIndex(kv, "/k/aa·", 7, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_INVALID, "index must end in slash");
        CHECK(kvspaceCopyTree(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL, "/copy/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "copy subtree");
        CHECK(resolve(kv, "/copy/f", &ignored) == KVSPACE_OK &&
              resolve(kv, "/copy·f", &ignored) == KVSPACE_MISSING, "copy crossed path boundary");
        CHECK(kvspaceDeleteTree(kv, "/k/aa/", 6, NULL, KVSPACE_TEXT_LITERAL) == KVSPACE_OK, "delete subtree");
        CHECK(resolve(kv, "/k/aa/f", &ignored) == KVSPACE_MISSING &&
              resolve(kv, "/k/aa·f", &ignored) == KVSPACE_OK, "delete crossed path boundary");
    }
    t_close(kv);
    char command[256];
    snprintf(command, sizeof command, "rm -rf '%s'", dir);
    if (system(command) != 0)
        fprintf(stderr, "cleanup failed\n");
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("storage_boundary: all checks passed\n");
    return 0;
}
