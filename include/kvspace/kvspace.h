#ifndef KVSPACE_KVSPACE_H
#define KVSPACE_KVSPACE_H 
#include <errno.h>
#include <stdint.h>
#include <string.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct kvspace_anchor {
    uint64_t node_offset;
    uint64_t epoch;
    uint64_t depth;
    uint32_t flags;
} kvspace_anchor_t;
#define KVSPACE_ANCHOR_FLAG_INDEX UINT32_C(1)
enum {
    KVSPACE_OK = 0,
    KVSPACE_INVALID = -EINVAL,
    KVSPACE_MISSING = -ENOENT,
    KVSPACE_ANCHOR_INVALID = -ESTALE,
    KVSPACE_CAPACITY = -ENOBUFS,
    KVSPACE_NOT_INDEX = -ENOTDIR,
    KVSPACE_HAS_CHILDREN = -ENOTEMPTY,
    KVSPACE_BACKEND = -EIO
};
typedef enum {
    KVSPACE_STRING, KVSPACE_BOOL,
    KVSPACE_INT8, KVSPACE_INT16, KVSPACE_INT32, KVSPACE_INT64,
    KVSPACE_UINT8, KVSPACE_UINT16, KVSPACE_UINT32, KVSPACE_UINT64,
    KVSPACE_FLOAT8_E4M3, KVSPACE_FLOAT8_E5M2, KVSPACE_FLOAT16_E5M10, KVSPACE_FLOAT16_E8M7,
    KVSPACE_FLOAT32_E8M23, KVSPACE_FLOAT64_E11M52, KVSPACE_FLOAT128_E15M112
} kvspace_key_type_t;
typedef struct {
    const void *data;
    uint64_t length;
    kvspace_key_type_t type;
    uint32_t directory;
} kvspace_segment_t;
typedef enum {
    KVSPACE_KEY_BINARY = 1, KVSPACE_KEY_SEGMENTS, KVSPACE_TEXT_LITERAL, KVSPACE_TEXT_STRICT
} kvspace_key_format_t;
typedef struct {
    union {
        const uint8_t *data;
        const char *text;
        const kvspace_segment_t *segments;
    };
    union {
        uint64_t length;
        uint64_t count;
    };
    const kvspace_anchor_t *anchor;
    kvspace_key_format_t format;
} kvspace_key_t;
static inline kvspace_key_t kvspaceLiteralKey(const char *text, const kvspace_anchor_t *anchor) {
    kvspace_key_t key;
    key.text = text;
    key.length = strlen(text);
    key.anchor = anchor;
    key.format = KVSPACE_TEXT_LITERAL;
    return key;
}
#ifndef __cplusplus
#define KVSPACE_LITERAL(text, anchor) ((const kvspace_key_t[]){kvspaceLiteralKey((text), (anchor))})
#endif
typedef struct {
    kvspace_segment_t *members;
    uint64_t member_capacity;
    void *data;
    uint64_t data_capacity;
    uint64_t count, bytes, maximum, generation;
} kvspace_listing_t;
int kvspaceKeyEncode(const kvspace_key_t *source, uint8_t *data, uint64_t capacity, kvspace_key_t *key);
int kvspaceKeyDecode(const kvspace_key_t *key, kvspace_segment_t *segments, uint64_t capacity, kvspace_key_t *path);
int kvspaceKeyToText(const kvspace_key_t *key, kvspace_key_format_t format,
                     char *text, uint64_t capacity, uint64_t *length);
void *kvspaceConnect(const char *dsn);
void kvspaceClose(void *h);
uint8_t *kvspaceXvalueInProcessAddress(void *handle);
int kvspaceResolveOffset(void *handle, const kvspace_key_t *key, uint64_t *out_offset);
#if defined(KVSPACE_WARN_UNANCHORED_KEY) && KVSPACE_WARN_UNANCHORED_KEY
#define KVSPACE_ANCHOR_WARNING "kvspaceResolveOffset starts at the root. For repeated lookups use kvspaceAnchorOf and a relative key [-Wunanchored-key]"
#if defined(__clang__)
int kvspaceResolveOffset(void *handle, const kvspace_key_t *key, uint64_t *out_offset)
    __attribute__((diagnose_if(key && key->anchor == 0, KVSPACE_ANCHOR_WARNING, "warning")));
#elif defined(__GNUC__)
#define KVSPACE_STRINGIFY_LABEL(label) #label
#define KVSPACE_LABEL(label) KVSPACE_STRINGIFY_LABEL(label)
extern __typeof__(kvspaceResolveOffset) kvspaceResolveFromRoot
    __asm__(KVSPACE_LABEL(__USER_LABEL_PREFIX__) "kvspaceResolveOffset")
    __attribute__((warning(KVSPACE_ANCHOR_WARNING)));
#undef KVSPACE_LABEL
#undef KVSPACE_STRINGIFY_LABEL
#define kvspaceResolveOffset(handle, key, offset) \
    (__builtin_constant_p((key)->anchor == 0) && (key)->anchor == 0 \
        ? kvspaceResolveFromRoot((handle), (key), (offset)) \
        : kvspaceResolveOffset((handle), (key), (offset)))
#endif
#undef KVSPACE_ANCHOR_WARNING
#endif
int kvspaceAnchorOf(void *handle, const kvspace_key_t *key, kvspace_anchor_t *out_anchor);
int kvspaceRealloc(void *handle, const kvspace_key_t *key, uint64_t body_length,
                   uint64_t attribute_length, uint64_t *out_offset);
int kvspaceFree(void *handle, const kvspace_key_t *key);
int kvspaceMakeIndex(void *handle, const kvspace_key_t *key);
int kvspaceDeleteTree(void *handle, const kvspace_key_t *key);
int kvspaceCopy(void *handle, const kvspace_key_t *source, const kvspace_key_t *destination);
int kvspaceCopyTree(void *handle, const kvspace_key_t *source, const kvspace_key_t *destination);
int kvspaceListMembers(void *handle, const kvspace_key_t *key, kvspace_listing_t *listing);
int kvspaceListLength(void *handle, const kvspace_key_t *key, int64_t *out_count, uint64_t *out_max_name_length);
int kvspaceList(void *handle, const kvspace_key_t *key, char *out_names, uint64_t out_capacity,
                uint64_t *out_length, uint64_t *out_count, uint64_t *out_generation);
#ifdef __cplusplus
}
#endif
#endif
