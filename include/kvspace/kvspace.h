#ifndef KVSPACE_KVSPACE_H
#define KVSPACE_KVSPACE_H 
#include <errno.h>
#include <stdint.h>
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
typedef struct {
    const kvspace_segment_t *segments;
    uint64_t count;
    const kvspace_anchor_t *anchor;
} kvspace_path_t;
typedef struct {
    kvspace_segment_t *members;
    uint64_t member_capacity;
    void *data;
    uint64_t data_capacity;
    uint64_t count, bytes, maximum, generation;
} kvspace_listing_t;
typedef struct {
    const uint8_t *data;
    uint64_t length;
    const kvspace_anchor_t *anchor;
} kvspace_key_t;
typedef enum {
    KVSPACE_TEXT_LITERAL, KVSPACE_TEXT_STRICT
} kvspace_text_format_t;
int kvspaceKeyEncode(const kvspace_path_t *path, uint8_t *data, uint64_t capacity, kvspace_key_t *key);
int kvspaceKeyDecode(const kvspace_key_t *key, kvspace_segment_t *segments, uint64_t capacity, kvspace_path_t *path);
int kvspaceKeyFromText(const char *text, uint64_t length, kvspace_text_format_t format,
                       const kvspace_anchor_t *anchor, uint8_t *data, uint64_t capacity, kvspace_key_t *key);
int kvspaceKeyToText(const kvspace_key_t *key, kvspace_text_format_t format,
                     char *text, uint64_t capacity, uint64_t *length);
int kvspaceKeyResolveOffset(void *handle, const kvspace_key_t *key, uint64_t *out_offset);
int kvspaceKeyAnchorOf(void *handle, const kvspace_key_t *key, kvspace_anchor_t *out_anchor);
int kvspaceKeyRealloc(void *handle, const kvspace_key_t *key, uint64_t body_length,
                      uint64_t attribute_length, uint64_t *out_offset);
int kvspaceKeyFree(void *handle, const kvspace_key_t *key);
int kvspacePathResolveOffset(void *handle, const kvspace_path_t *path, uint64_t *out_offset);
int kvspacePathAnchorOf(void *handle, const kvspace_path_t *path, kvspace_anchor_t *out_anchor);
int kvspacePathRealloc(void *handle, const kvspace_path_t *path, uint64_t body_length,
                       uint64_t attribute_length, uint64_t *out_offset);
int kvspacePathFree(void *handle, const kvspace_path_t *path);
int kvspacePathMakeIndex(void *handle, const kvspace_path_t *path);
int kvspacePathDeleteTree(void *handle, const kvspace_path_t *path);
int kvspacePathCopy(void *handle, const kvspace_path_t *source, const kvspace_path_t *destination);
int kvspacePathCopyTree(void *handle, const kvspace_path_t *source, const kvspace_path_t *destination);
int kvspacePathList(void *handle, const kvspace_path_t *path, kvspace_listing_t *listing);
void *kvspaceConnect(const char *dsn);
void kvspaceClose(void *h);
uint8_t *kvspaceXvalueInProcessAddress(void *handle);
int kvspaceResolveOffset(void *handle, const char *key,
                         const kvspace_anchor_t *anchor,
                         uint64_t *out_value_offset);
#if defined(KVSPACE_WARN_UNANCHORED_KEY) && KVSPACE_WARN_UNANCHORED_KEY
#define KVSPACE_ANCHOR_WARNING "kvspaceResolveOffset starts at the root. For repeated lookups use kvspaceAnchorOf and a relative key [-Wunanchored-key]"
#if defined(__clang__)
int kvspaceResolveOffset(void *handle, const char *key, const kvspace_anchor_t *anchor, uint64_t *out_value_offset)
    __attribute__((diagnose_if(anchor == 0, KVSPACE_ANCHOR_WARNING, "warning")));
#elif defined(__GNUC__)
#define KVSPACE_STRINGIFY_LABEL(label) #label
#define KVSPACE_LABEL(label) KVSPACE_STRINGIFY_LABEL(label)
extern __typeof__(kvspaceResolveOffset) kvspaceResolveFromRoot
    __asm__(KVSPACE_LABEL(__USER_LABEL_PREFIX__) "kvspaceResolveOffset")
    __attribute__((warning(KVSPACE_ANCHOR_WARNING)));
#undef KVSPACE_LABEL
#undef KVSPACE_STRINGIFY_LABEL
#define kvspaceResolveOffset(handle, key, anchor, offset) \
    (__builtin_constant_p((anchor) == 0) && (anchor) == 0 \
        ? kvspaceResolveFromRoot((handle), (key), (anchor), (offset)) \
        : kvspaceResolveOffset((handle), (key), (anchor), (offset)))
#endif
#undef KVSPACE_ANCHOR_WARNING
#endif
int kvspaceAnchorOf(void *handle, const char *directory_key,
                    kvspace_anchor_t *out_anchor);
int kvspaceRealloc(void *handle, const char *key, const kvspace_anchor_t *anchor,
                   uint64_t body_length, uint64_t attr_length, uint64_t *out_value_offset);
int kvspaceFree(void *handle, const char *key, const kvspace_anchor_t *anchor);
int kvspaceCp(void *handle, const char *old_key, const char *new_key);
int kvspaceMkindex(void *handle, const char *key);
int kvspaceDeltree(void *handle, const char *key);
int kvspaceCpdir(void *handle, const char *source_key,
                 const char *destination_key);
int kvspaceListlen(void *handle, const char *key, int64_t *out_count,
                   uint64_t *out_max_name_length);
int kvspaceList(void *handle, const char *key, char *out_names,
                uint64_t out_capacity, uint64_t *out_length,
                uint64_t *out_count, uint64_t *out_generation);
#ifdef __cplusplus
}
#endif
#endif
