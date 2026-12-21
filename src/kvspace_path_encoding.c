#include "kvspace_key.h"
#include <stdlib.h>

enum { LAST_SCALAR = KVSPACE_FLOAT128_E15M112, SHORT_LIMIT = 127 - LAST_SCALAR };
static const char *const type_names[] = {
    "", "bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64",
    "float8.e4m3", "float8.e5m2", "float16.e5m10", "float16.e8m7", "float32.e8m23",
    "float64.e11m52", "float128.e15m112"
};
_Static_assert(LAST_SCALAR == 16 && sizeof type_names / sizeof *type_names == 17, "binary path codes");
static const char hexadecimal[] = "0123456789ABCDEF";

typedef struct {
    uint8_t *data;
    uint64_t length;
} writer_t;

static void append(writer_t *writer, const void *bytes, uint64_t length) {
    if (writer->data)
        memcpy(writer->data + writer->length, bytes, length);
    writer->length += length;
}

static bool at_root(const kvspace_anchor_t *anchor) {
    return !anchor || anchor->depth == 1;
}

static int write_segment(writer_t *writer, const kvspace_segment_t *part, bool root) {
    int status = validate_segment(part);
    if (status)
        return status;
    if (root && reserved_name(part))
        return KVSPACE_INVALID;
    uint8_t code = part->type;
    if (!code && part->length <= SHORT_LIMIT)
        code = LAST_SCALAR + part->length;
    uint8_t header[11] = {code | (part->directory << 7)};
    unsigned size = 1;
    if (!code) {
        uint64_t length = part->length;
        while (length >= 128) {
            header[size++] = 128 | (length & 127);
            length >>= 7;
        }
        header[size++] = length;
    }
    if (writer->length > SIZE_MAX - part->length - size)
        return KVSPACE_CAPACITY;
    append(writer, header, size);
    append(writer, part->data, part->length);
    return KVSPACE_OK;
}

KVSPACE_PUBLIC int kvspaceKeyEncode(const kvspace_path_t *path, uint8_t *data, uint64_t capacity, kvspace_key_t *key) {
    if (!path || (path->count && !path->segments) || path->count > SIZE_MAX / sizeof(kvspace_segment_t))
        return KVSPACE_INVALID;
    for (unsigned pass = 0; pass < 2; ++pass) {
        writer_t writer = {pass ? data : NULL, 0};
        for (uint64_t index = 0; index < path->count; ++index) {
            const kvspace_segment_t *part = path->segments + index;
            if (!part->directory && index + 1 < path->count)
                return KVSPACE_INVALID;
            int status = write_segment(&writer, part, !index && at_root(path->anchor));
            if (status)
                return status;
        }
        *key = (kvspace_key_t){writer.data, writer.length, path->anchor};
        if (!data || writer.length > capacity)
            return data ? KVSPACE_CAPACITY : KVSPACE_OK;
    }
    return KVSPACE_OK;
}

static int read_segment(const kvspace_key_t *key, uint64_t *position, kvspace_segment_t *part) {
    uint64_t start = *position;
    uint8_t header = key->data[(*position)++];
    unsigned code = header & 127;
    uint64_t length = 0;
    if (!code) {
        uint8_t byte;
        unsigned shift = 0;
        do {
            if (*position == key->length)
                return KVSPACE_INVALID;
            byte = key->data[(*position)++];
            if (shift == 63 && byte != 1)
                return KVSPACE_INVALID;
            length |= (uint64_t)(byte & 127) << shift;
            shift += 7;
        } while (byte & 128);
        if (!byte || length <= SHORT_LIMIT)
            return KVSPACE_INVALID;
    } else if (code > LAST_SCALAR) {
        length = code - LAST_SCALAR;
        code = KVSPACE_STRING;
    } else
        length = scalar_width[code];
    if (length > key->length - *position)
        return KVSPACE_INVALID;
    *part = (kvspace_segment_t){key->data + *position, length, code, header >> 7};
    *position += length;
    if ((!part->directory && *position != key->length) || (!start && at_root(key->anchor) && reserved_name(part)))
        return KVSPACE_INVALID;
    return validate_segment(part);
}

int decode_segments(const kvspace_key_t *key, kvspace_segment_t *segments, uint64_t capacity, uint64_t *count) {
    if (!key || (key->length && !key->data))
        return KVSPACE_INVALID;
    *count = 0;
    for (uint64_t position = 0; position < key->length;) {
        kvspace_segment_t part;
        int status = read_segment(key, &position, &part);
        if (status)
            return status;
        if (*count < capacity)
            segments[*count] = part;
        ++*count;
    }
    return KVSPACE_OK;
}

KVSPACE_PUBLIC int kvspaceKeyDecode(const kvspace_key_t *key, kvspace_segment_t *segments,
                                    uint64_t capacity, kvspace_path_t *path) {
    uint64_t count;
    int status = decode_segments(key, NULL, 0, &count);
    if (status)
        return status;
    *path = (kvspace_path_t){NULL, count, key->anchor};
    if (!segments)
        return KVSPACE_OK;
    if (count > capacity)
        return KVSPACE_CAPACITY;
    path->segments = segments;
    return decode_segments(key, segments, capacity, &count);
}

static unsigned literal_size(const uint8_t *data, uint64_t remaining, bool first) {
    uint8_t byte = data[0];
    if (byte < 128)
        return byte >= 32 && byte != 127 && byte != '%' && !(first && byte == '@');
    if (byte < 0xC2 || byte > 0xF4)
        return 0;
    unsigned size = byte < 0xE0 ? 2 : byte < 0xF0 ? 3 : 4;
    if (remaining < size)
        return 0;
    for (unsigned index = 1; index < size; ++index)
        if ((data[index] & 0xC0) != 0x80)
            return 0;
    if ((byte == 0xE0 && data[1] < 0xA0) || (byte == 0xED && data[1] >= 0xA0) ||
        (byte == 0xF0 && data[1] < 0x90) || (byte == 0xF4 && data[1] >= 0x90))
        return 0;
    return size;
}

static uint64_t literal_end(const uint8_t *data, uint64_t length, uint64_t index) {
    while (index < length) {
        unsigned size = literal_size(data + index, length - index, !index);
        if (!size)
            break;
        index += size;
    }
    return index;
}

static void print_string(writer_t *writer, const uint8_t *data, uint64_t length) {
    for (uint64_t index = 0; index < length;) {
        uint64_t end = literal_end(data, length, index);
        append(writer, data + index, end - index);
        if (end == length)
            break;
        uint8_t byte = data[end];
        char escaped[] = {'%', hexadecimal[byte >> 4], hexadecimal[byte & 15]};
        append(writer, escaped, 3);
        index = end + 1;
    }
}

static void print_scalar(writer_t *writer, const kvspace_segment_t *part) {
    const uint8_t *bytes = part->data;
    const char *name = type_names[part->type];
    append(writer, "@", 1);
    append(writer, name, strlen(name));
    append(writer, ":", 1);
    if (part->type == KVSPACE_BOOL) {
        append(writer, *bytes ? "true" : "false", *bytes ? 4 : 5);
    } else if (part->type >= KVSPACE_FLOAT8_E4M3) {
        append(writer, "0x", 2);
        for (unsigned index = part->length; index; --index) {
            uint8_t byte = bytes[index - 1];
            char pair[] = {hexadecimal[byte >> 4], hexadecimal[byte & 15]};
            append(writer, pair, 2);
        }
    } else {
        bool negative = part->type <= KVSPACE_INT64 && (bytes[part->length - 1] & 128);
        uint64_t value = negative ? UINT64_MAX : 0;
        for (unsigned index = part->length; index; --index)
            value = (value << 8) | bytes[index - 1];
        if (negative) {
            append(writer, "-", 1);
            value = 0 - value;
        }
        char digits[20];
        unsigned start = sizeof digits;
        do {
            digits[--start] = '0' + value % 10;
            value /= 10;
        } while (value);
        append(writer, digits + start, sizeof digits - start);
    }
}

KVSPACE_PUBLIC int kvspaceKeyToText(const kvspace_key_t *key, kvspace_text_format_t format,
                                    char *text, uint64_t capacity, uint64_t *length) {
    if (!key || (key->length && !key->data) || (unsigned)format > KVSPACE_TEXT_STRICT)
        return KVSPACE_INVALID;
    for (unsigned pass = 0; pass < 2; ++pass) {
        writer_t writer = {pass ? (uint8_t *)text : NULL, 0};
        if (!key->anchor)
            append(&writer, KVSPACE_DIR_INDEX_SUF, 1);
        for (uint64_t position = 0; position < key->length;) {
            kvspace_segment_t part;
            int status = read_segment(key, &position, &part);
            if (status)
                return status;
            if (format == KVSPACE_TEXT_LITERAL) {
                if (part.type != KVSPACE_STRING)
                    return KVSPACE_INVALID;
                append(&writer, part.data, part.length);
            } else if (part.type == KVSPACE_STRING)
                print_string(&writer, part.data, part.length);
            else
                print_scalar(&writer, &part);
            if (part.directory)
                append(&writer, KVSPACE_DIR_INDEX_SUF, 1);
        }
        *length = writer.length;
        if (!text || capacity <= *length)
            return text ? KVSPACE_CAPACITY : KVSPACE_OK;
    }
    text[*length] = 0;
    return KVSPACE_OK;
}

static int hex_digit(uint8_t byte) {
    if (byte >= '0' && byte <= '9')
        return byte - '0';
    if (byte >= 'A' && byte <= 'F')
        return byte - 'A' + 10;
    return -1;
}

static bool parse_byte(const uint8_t *text, uint8_t *result) {
    int high = hex_digit(text[0]), low = hex_digit(text[1]);
    if (high < 0 || low < 0)
        return false;
    *result = high * 16 + low;
    return true;
}

static bool parse_scalar(kvspace_segment_t *part, uint8_t *bytes) {
    const uint8_t *name = (const uint8_t *)part->data + 1;
    const uint8_t *colon = memchr(name, ':', part->length - 1);
    if (!colon)
        return false;
    size_t size = colon - name;
    unsigned type = KVSPACE_BOOL;
    while (type <= LAST_SCALAR && (strlen(type_names[type]) != size || memcmp(name, type_names[type], size)))
        ++type;
    if (type > LAST_SCALAR)
        return false;
    const uint8_t *text = colon + 1;
    uint64_t length = part->length - size - 2;
    unsigned width = scalar_width[type];
    *part = (kvspace_segment_t){bytes, width, type, part->directory};
    if (type == KVSPACE_BOOL) {
        *bytes = length == 4 && !memcmp(text, "true", 4);
        return *bytes || (length == 5 && !memcmp(text, "false", 5));
    }
    if (type >= KVSPACE_FLOAT8_E4M3) {
        if (length != 2 + width * 2 || memcmp(text, "0x", 2))
            return false;
        for (unsigned index = 0; index < width; ++index)
            if (!parse_byte(text + 2 + index * 2, bytes + width - 1 - index))
                return false;
        return true;
    }
    bool signed_type = type <= KVSPACE_INT64;
    bool negative = signed_type && length && *text == '-';
    uint64_t limit = UINT64_MAX >> (64 - width * 8 + signed_type);
    limit += negative;
    if (length == negative || (text[negative] == '0' && length != 1))
        return false;
    uint64_t value = 0;
    for (uint64_t index = negative; index < length; ++index) {
        unsigned digit = text[index] - '0';
        if (digit > 9 || value > (limit - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    if (negative)
        value = 0 - value;
    for (unsigned index = 0; index < width; ++index) {
        bytes[index] = value;
        value >>= 8;
    }
    return true;
}

static bool parse_string(kvspace_segment_t *part, uint8_t *scratch) {
    const uint8_t *text = part->data;
    if (!scratch || !memchr(text, '%', part->length))
        return literal_end(text, part->length, 0) == part->length;
    uint64_t length = 0;
    for (uint64_t index = 0; index < part->length; ++index) {
        if (text[index] == '%') {
            if (part->length - index < 3 || !parse_byte(text + index + 1, scratch + length))
                return false;
            index += 2;
        } else
            scratch[length] = text[index];
        ++length;
    }
    part->data = scratch;
    part->length = length;
    for (uint64_t index = 0; index < length;) {
        uint64_t end = literal_end(scratch, length, index);
        if (memcmp(text, scratch + index, end - index))
            return false;
        text += end - index;
        if (end == length)
            break;
        if (*text != '%')
            return false;
        text += 3;
        index = end + 1;
    }
    return true;
}

static int parse_text(writer_t *writer, const uint8_t *text, uint64_t length, kvspace_text_format_t format,
                      const kvspace_anchor_t *anchor, uint8_t *scratch) {
    for (uint64_t start = !anchor; start < length;) {
        const uint8_t *name = text + start;
        const uint8_t *separator = memchr(name, SEPARATOR, length - start);
        uint64_t size = separator ? (uint64_t)(separator - name) : length - start;
        if (!size)
            return KVSPACE_INVALID;
        kvspace_segment_t part = {name, size, KVSPACE_STRING, separator != NULL};
        uint8_t scalar[16];
        if (format == KVSPACE_TEXT_STRICT) {
            if (*name == '@' ? !parse_scalar(&part, scalar) : !parse_string(&part, scratch))
                return KVSPACE_INVALID;
        }
        int status = write_segment(writer, &part, start == !anchor && at_root(anchor));
        if (status)
            return status;
        start += size + (separator != NULL);
    }
    return KVSPACE_OK;
}

KVSPACE_PUBLIC int kvspaceKeyFromText(const char *text, uint64_t length, kvspace_text_format_t format,
                                      const kvspace_anchor_t *anchor, uint8_t *data, uint64_t capacity,
                                      kvspace_key_t *key) {
    if (!text || (unsigned)format > KVSPACE_TEXT_STRICT || (length && *text == SEPARATOR) == (anchor != NULL))
        return KVSPACE_INVALID;
    uint8_t *scratch = NULL;
    if (format == KVSPACE_TEXT_STRICT && memchr(text, '%', length)) {
        scratch = malloc(length);
        if (!scratch)
            return KVSPACE_BACKEND;
    }
    writer_t writer = {0};
    int status = parse_text(&writer, (const uint8_t *)text, length, format, anchor, scratch);
    if (!status) {
        *key = (kvspace_key_t){NULL, writer.length, anchor};
        if (data && capacity < writer.length)
            status = KVSPACE_CAPACITY;
        else if (data) {
            writer = (writer_t){data, 0};
            status = parse_text(&writer, (const uint8_t *)text, length, format, anchor, scratch);
            key->data = data;
        }
    }
    free(scratch);
    return status;
}
