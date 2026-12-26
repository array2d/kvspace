#define _GNU_SOURCE
#include "test_public_io.h"
#include "test_wire.h"
#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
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
typedef struct {
    const char *langtype;
    uint32_t body_len;
    uint16_t attrs_len;
    uint64_t total;
} layout_case_t;
static const layout_case_t layout_cases[] = {
    {"bool", 1, 7, 24},    {"int8", 1, 7, 24},    {"int16", 2, 8, 26},
    {"int32", 4, 8, 28},   {"int64", 8, 8, 32},   {"uint8", 1, 8, 25},
    {"uint16", 2, 9, 27},  {"uint32", 4, 9, 29},  {"uint64", 8, 9, 33},
    {"float32", 4, 10, 30}, {"float64", 8, 10, 34},
};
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
    return kvspaceResolveOffset(kv, key, strlen(key), NULL, KVSPACE_TEXT_LITERAL, out_offset) ==
                   KVSPACE_OK
               ? 0
               : -1;
}
static void check_attr_record(const uint8_t *wire, uint64_t total,
                              const char *langtype) {
    const kvspaceXvalueHead *head =
        (const kvspaceXvalueHead *)(const void *)wire;
    uint64_t body_len = kvspaceXvalueHeadLen(head);
    uint64_t attrs_len = kvspaceXvalueHeadAttrsLen(head);
    const uint8_t *record = wire + KVSPACE_XVALUE_HEAD_LEN + body_len;
    CHECK(attrs_len >= 3, "attr region shorter than a record (%llu)",
          (unsigned long long)attrs_len);
    if (attrs_len < 3)
        return;
    uint16_t record_data_len =
        (uint16_t)((uint16_t)record[1] | ((uint16_t)record[2] << 8));
    size_t langtype_len = strlen(langtype);
    CHECK(record[0] == 1u, "attr tag %u != 1", (unsigned)record[0]);
    CHECK(record_data_len == langtype_len,
          "attr record length %u != langtype length %zu", record_data_len,
          langtype_len);
    CHECK((uint64_t)3 + record_data_len == attrs_len,
          "attr region holds more than one record (%llu != %llu)",
          (unsigned long long)(3 + record_data_len),
          (unsigned long long)attrs_len);
    CHECK(memcmp(record + 3, langtype, langtype_len) == 0,
          "attr data differs from langtype text");
    const uint8_t *data = NULL;
    uint16_t data_len = 0;
    CHECK(kvspaceXvalueGetAttr(wire, total, 1, &data, &data_len) == 0,
          "kvspaceXvalueGetAttr(tag=1) failed");
    if (data)
        CHECK(data_len == langtype_len &&
                  memcmp(data, langtype, langtype_len) == 0,
              "getAttr data differs from langtype text");
}
static void check_invalid_header(uint8_t *wire, uint64_t capacity) {
    kvspaceXvalueHead *head = (kvspaceXvalueHead *)wire;
    uint64_t length;
    CHECK(kvspaceXvalueHeadStorage(head) == -1 && !kvspaceXvalueHeadTotalLen(head) &&
          !kvspaceXvalueHeadAttrs(wire), "accepted invalid header");
    CHECK(kvspaceXvalueGetAttr(wire, capacity, 1, NULL, NULL) == -1 &&
          kvspaceXvalueSetAttr(wire, capacity, 1, NULL, 0, &length) == -1 &&
          kvspaceXvalueHeadEffectiveLen(wire, capacity, &length) == -1,
          "accepted attributes on invalid header");
}
static void check_storage_format(void) {
    _Alignas(kvspaceXvalueHead) uint8_t wire[64] = {0};
    kvspaceXvalueHead *head = (kvspaceXvalueHead *)wire;
    head->bodylen = 3;
    uint64_t length;
    CHECK(sizeof(*head) == 16 && offsetof(kvspaceXvalueHead, bodylen) == 0 &&
          offsetof(kvspaceXvalueHead, attrslen) == 8 && offsetof(kvspaceXvalueHead, storage) == 10 &&
          offsetof(kvspaceXvalueHead, padding) == 11 && sizeof(head->padding) == 5,
          "unexpected storage layout");
    for (unsigned storage = 0; storage <= 6; ++storage) {
        CHECK(!kvspaceXvalueHeadSetStorage(head, storage) && wire[10] == storage &&
              kvspaceXvalueHeadStorage(head) == (int)storage, "storage %u round trip", storage);
        CHECK(!kvspaceXvalueSetAttr(wire, sizeof wire, 1, (const uint8_t *)"a", 1, &length) &&
              length == 23 && kvspaceXvalueHeadAttrs(wire) == wire + 19, "attr start");
        CHECK(!kvspaceXvalueSetAttr(wire, sizeof wire, 1, (const uint8_t *)"abc", 3, &length) &&
              length == 25 && head->storage == storage, "attr replacement");
        CHECK(!kvspaceXvalueHeadEffectiveLen(wire, length, &length) && length == 3, "handle length");
        CHECK(!kvspaceXvalueSetAttr(wire, sizeof wire, 1, NULL, 0, &length) &&
              length == 19 && head->storage == storage, "attr removal");
    }
    CHECK(!kvspaceXvalueSetAttr(wire, sizeof wire, 1, (const uint8_t *)"a", 1, &length), "seed attr");
    for (unsigned storage = 7; storage <= UINT8_MAX; ++storage) {
        CHECK(kvspaceXvalueHeadSetStorage(head, storage) == -1 && head->storage == 6,
              "invalid storage %u changed header", storage);
        head->storage = (uint8_t)storage;
        check_invalid_header(wire, sizeof wire);
        head->storage = 6;
    }
    for (size_t index = 11; index < 16; ++index) {
        wire[index] = 1;
        check_invalid_header(wire, sizeof wire);
        CHECK(kvspaceXvalueHeadSetStorage(head, 0) == -1, "accepted padding at %zu", index);
        wire[index] = 0;
    }
}
static void check_handle_copy(void *store) {
    uint8_t handle[96];
    for (size_t index = 0; index < sizeof handle; ++index)
        handle[index] = (uint8_t)index;
    uint8_t *wire;
    uint64_t length;
    if (kvspace_test_wire_build(handle, sizeof handle, 0, "[96]uint8", &wire, &length)) {
        CHECK(0, "build handle");
        return;
    }
    CHECK(!kvspaceXvalueHeadSetStorage((kvspaceXvalueHead *)wire, KVSPACE_STORAGE_DEVICE_MEMORY),
          "set device storage");
    CHECK(!t_set_wire(store, "/source/handle", wire, (int32_t)length) &&
          !t_cp(store, "/source/handle", "/copy") && !t_cptree(store, "/source/", "/tree/"),
          "copy handle");
    uint8_t *source = t_get_wire(store, "/source/handle", 0, NULL);
    uint8_t *copy = t_get_wire(store, "/copy", 0, NULL);
    uint8_t *tree = t_get_wire(store, "/tree/handle", 0, NULL);
    CHECK(source && copy && tree && source != copy && source != tree &&
          !memcmp(wire, copy, length) && !memcmp(wire, tree, length), "copy changed handle");
    if (source && copy && tree) {
        check_attr_record(copy, length, "[96]uint8");
        source[10] = 7;
        CHECK(t_cp(store, "/source/handle", "/copy") && t_cptree(store, "/source/", "/tree/"),
              "copied invalid storage");
        CHECK(t_get_wire(store, "/copy", 0, NULL) == copy && t_get_wire(store, "/tree/handle", 0, NULL) == tree &&
              !memcmp(wire, copy, length) && !memcmp(wire, tree, length), "failed copy changed destination");
        source[10] = KVSPACE_STORAGE_DEVICE_MEMORY;
        uint64_t offset;
        CHECK(!t_realloc(store, "/source/handle", 8, 0, &offset) && t_data_base(store) + offset == source &&
              source[10] == KVSPACE_STORAGE_INLINE, "in-place resize inherited storage");
        CHECK(!kvspaceXvalueHeadSetStorage((kvspaceXvalueHead *)source, KVSPACE_STORAGE_HOST_MEMORY) &&
              !t_realloc(store, "/source/handle", 4096, 0, &offset) && t_data_base(store) + offset != source &&
              t_data_base(store)[offset + 10] == KVSPACE_STORAGE_INLINE, "moved value inherited storage");
    }
    free(wire);
}
static void check_handle_reopen(const char *path) {
    pid_t child = fork();
    if (child == 0) {
        void *store = t_open(path, VALUE_REGION_SIZE);
        if (!store)
            _exit(2);
        int32_t length;
        uint8_t *wire = t_get_wire(store, "/tree/handle", 0, &length);
        if (!wire || length != 124 || wire[10] != 3)
            _exit(3);
        for (unsigned index = 0; index < 96; ++index)
            if (wire[16 + index] != index)
                _exit(4);
        check_attr_record(wire, length, "[96]uint8");
        t_close(store);
        _exit(failures != 0);
    }
    int status;
    CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0, "child could not reopen handle");
}
int main(void) {
    char dir[] = "/tmp/kvspace-xvalue-layout-XXXXXX";
    if (!mkdtemp(dir))
        return 2;
    char path[160];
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
    check_storage_format();
    check_handle_copy(kv);
    for (size_t i = 0; i < sizeof layout_cases / sizeof layout_cases[0]; i++) {
        const layout_case_t *c = &layout_cases[i];
        uint8_t raw[8];
        for (uint32_t j = 0; j < c->body_len; j++)
            raw[j] = (uint8_t)(0x10u + i + j);
        char key[64];
        snprintf(key, sizeof key, "/layout/%s", c->langtype);
        uint64_t offset = 0;
        CHECK(install_scalar(kv, key, raw, c->body_len, c->langtype,
                             &offset) == 0,
              "%s: install failed", c->langtype);
        CHECK(offset % 8 == 0, "%s: offset %llu not 8-byte aligned",
              c->langtype, (unsigned long long)offset);
        if (offset % 8 != 0)
            continue;
        const uint8_t *wire = base + offset;
        const kvspaceXvalueHead *head =
            (const kvspaceXvalueHead *)(const void *)wire;
        CHECK(kvspaceXvalueHeadLen(head) == c->body_len,
              "%s: bodylen %llu != %u", c->langtype,
              (unsigned long long)kvspaceXvalueHeadLen(head), c->body_len);
        CHECK(kvspaceXvalueHeadAttrsLen(head) == c->attrs_len,
              "%s: attrslen %u != %u", c->langtype,
              (unsigned)kvspaceXvalueHeadAttrsLen(head), c->attrs_len);
        CHECK(kvspaceXvalueHeadTotalLen(head) == c->total,
              "%s: total %llu != %llu", c->langtype,
              (unsigned long long)kvspaceXvalueHeadTotalLen(head),
              (unsigned long long)c->total);
        CHECK(kvspaceXvalueHeadPaddingIsZero(head),
              "%s: head padding is not zero", c->langtype);
        CHECK(memcmp(wire + KVSPACE_XVALUE_HEAD_LEN, raw, c->body_len) == 0,
              "%s: body bytes differ after resolve", c->langtype);
        check_attr_record(wire, c->total, c->langtype);
    }
    {
        uint8_t raw16[2] = {0x21, 0x22};
        uint8_t raw32[4] = {0x31, 0x32, 0x33, 0x34};
        uint64_t first = 0;
        uint64_t second = 0;
        CHECK(install_scalar(kv, "/cap/inplace", raw16, sizeof raw16, "int16",
                             &first) == 0,
              "cap/inplace int16 install failed");
        CHECK(install_scalar(kv, "/cap/inplace", raw32, sizeof raw32, "int32",
                             &second) == 0,
              "cap/inplace int32 install failed");
        CHECK(first == second,
              "int16 -> int32 within capacity must keep offset (%llu != %llu)",
              (unsigned long long)first, (unsigned long long)second);
        const kvspaceXvalueHead *head =
            (const kvspaceXvalueHead *)(const void *)(base + second);
        CHECK(kvspaceXvalueHeadLen(head) == sizeof raw32,
              "inplace bodylen %llu", (unsigned long long)kvspaceXvalueHeadLen(head));
        CHECK(memcmp(base + second + KVSPACE_XVALUE_HEAD_LEN, raw32,
                     sizeof raw32) == 0,
              "inplace body bytes differ");
    }
    {
        uint8_t raw64[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        uint8_t raw15[15];
        uint8_t raw16[16];
        memset(raw15, 0x41, sizeof raw15);
        memset(raw16, 0x42, sizeof raw16);
        uint64_t int64_offset = 0;
        uint64_t uint64_offset = 0;
        CHECK(install_scalar(kv, "/cap/grow", raw64, sizeof raw64, "int64",
                             &int64_offset) == 0,
              "cap/grow int64 install failed");
        const kvspaceXvalueHead *head =
            (const kvspaceXvalueHead *)(const void *)(base + int64_offset);
        CHECK(kvspaceXvalueHeadTotalLen(head) == 32,
              "int64 total %llu != 32",
              (unsigned long long)kvspaceXvalueHeadTotalLen(head));
        CHECK(install_scalar(kv, "/cap/grow", raw64, sizeof raw64, "uint64",
                             &uint64_offset) == 0,
              "cap/grow uint64 install failed");
        CHECK(uint64_offset != int64_offset,
              "int64 -> uint64 must move (%llu == %llu)",
              (unsigned long long)int64_offset,
              (unsigned long long)uint64_offset);
        head = (const kvspaceXvalueHead *)(const void *)(base + uint64_offset);
        CHECK(kvspaceXvalueHeadTotalLen(head) == 33,
              "uint64 total %llu != 33",
              (unsigned long long)kvspaceXvalueHeadTotalLen(head));
        uint8_t *wire40 = NULL;
        uint64_t wire40_len = 0;
        CHECK(kvspace_test_wire_build(raw15, sizeof raw15, 0, "uint64",
                                      &wire40, &wire40_len) == 0 &&
                  wire40_len == 40,
              "40-byte wire build failed (len %llu)",
              (unsigned long long)wire40_len);
        uint64_t at40 = 0;
        CHECK(wire40 && t_set_wire(kv, "/cap/grow", wire40,
                                   (int32_t)wire40_len) == 0,
              "40-byte write failed");
        free(wire40);
        CHECK(kvspaceResolveOffset(kv, "/cap/grow", 9, NULL, KVSPACE_TEXT_LITERAL, &at40) ==
                      KVSPACE_OK &&
                  at40 == uint64_offset,
              "40-byte write must stay at capacity boundary offset %llu",
              (unsigned long long)uint64_offset);
        uint8_t *wire41 = NULL;
        uint64_t wire41_len = 0;
        CHECK(kvspace_test_wire_build(raw16, sizeof raw16, 0, "uint64",
                                      &wire41, &wire41_len) == 0 &&
                  wire41_len == 41,
              "41-byte wire build failed (len %llu)",
              (unsigned long long)wire41_len);
        uint64_t at41 = 0;
        CHECK(wire41 && t_set_wire(kv, "/cap/grow", wire41,
                                   (int32_t)wire41_len) == 0,
              "41-byte write failed");
        free(wire41);
        CHECK(kvspaceResolveOffset(kv, "/cap/grow", 9, NULL, KVSPACE_TEXT_LITERAL, &at41) ==
                      KVSPACE_OK &&
                  at41 != at40,
              "41-byte write must move past 40-byte capacity");
        uint64_t resolved = 0;
        CHECK(kvspaceResolveOffset(kv, "/cap/grow", 9, NULL, KVSPACE_TEXT_LITERAL, &resolved) ==
                  KVSPACE_OK,
              "resolve /cap/grow failed");
        head = (const kvspaceXvalueHead *)(const void *)(base + resolved);
        CHECK(kvspaceXvalueHeadTotalLen(head) == 41,
              "final total %llu != 41",
              (unsigned long long)kvspaceXvalueHeadTotalLen(head));
    }
    {
        uint8_t retired_wire[64] = {0};
        kvspaceXvalueHead *retired_head = (kvspaceXvalueHead *)(void *)retired_wire;
        kvspaceXvalueHeadSetLen(retired_head, 0);
        kvspaceXvalueHeadSetAttrsLen(retired_head, 8);
        retired_wire[16] = 1u;
        retired_wire[17] = 1u;
        retired_wire[18] = 0u;
        retired_wire[19] = 'a';
        retired_wire[20] = KVSPACE_XVALUE_ATTR_TAG_RETIRED_REALLEN;
        retired_wire[21] = 1u;
        retired_wire[22] = 0u;
        retired_wire[23] = 'x';
        uint64_t new_length = 0;
        uint64_t effective = 0;
        const uint8_t *attr_ptr = NULL;
        uint16_t attr_len = 0;
        CHECK(kvspaceXvalueGetAttr(retired_wire, sizeof retired_wire, 1u,
                                   &attr_ptr, &attr_len) == -1,
              "GetAttr must reject wire containing retired tag 2");
        CHECK(kvspaceXvalueSetAttr(retired_wire, sizeof retired_wire, 1u,
                                   (const uint8_t *)"b", 1u, &new_length) == -1,
              "SetAttr must reject wire containing retired tag 2");
        CHECK(kvspaceXvalueHeadEffectiveLen(retired_wire, sizeof retired_wire,
                                            &effective) == -1,
              "EffectiveLen must reject wire containing retired tag 2");
        kvspaceXvalueHeadSetAttrsLen(retired_head, 5);
        CHECK(kvspaceXvalueGetAttr(retired_wire, sizeof retired_wire, 1u,
                                   &attr_ptr, &attr_len) == -1,
              "GetAttr must reject trailing truncated TLV bytes");
        CHECK(kvspaceXvalueSetAttr(retired_wire, sizeof retired_wire, 3u,
                                   (const uint8_t *)"c", 1u, &new_length) == -1,
              "SetAttr must reject trailing truncated TLV bytes");
        CHECK(kvspaceXvalueHeadEffectiveLen(retired_wire, sizeof retired_wire,
                                            &effective) == -1,
              "EffectiveLen must reject trailing truncated TLV bytes");
    }
    t_close(kv);
    check_handle_reopen(path);
    char command[256];
    snprintf(command, sizeof command, "rm -rf '%s'", dir);
    if (system(command) != 0)
        fprintf(stderr, "cleanup failed\n");
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("xvalue_layout: all checks passed\n");
    return 0;
}
