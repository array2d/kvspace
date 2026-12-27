#include "kvspace_key.h"

static const uint8_t scalar_width[] = {0, 1, 1, 2, 4, 8, 1, 2, 4, 8, 1, 1, 2, 2, 4, 8, 16};
_Static_assert(sizeof(scalar_width) == KVSPACE_FLOAT128_E15M112 + 1, "key type widths");

static unsigned payload_size(kvspace_key_type_t type) {
    unsigned count = kvspaceArrayCount(type);
    return count > KVSPACE_ARRAY_MAX_COUNT ? 0 : scalar_width[kvspaceElementType(type)] * (count ? count : 1);
}

static bool reserved_name(const kvspace_segment_t *part) {
    static const char reserved[] = ".kvspace-meta";
    return part->type == KVSPACE_STRING && part->length == sizeof reserved - 1 &&
           !memcmp(part->data, reserved, sizeof reserved - 1);
}
static int validate_segment(const kvspace_segment_t *part) {
    if (!part->data || !part->length || part->directory > 1)
        return KVSPACE_INVALID;
    if (part->type == KVSPACE_STRING) {
        if (part->length > KEY_REGION_RESERVE)
            return KVSPACE_BACKEND;
        if (memchr(part->data, 0, part->length) || memchr(part->data, SEPARATOR, part->length))
            return KVSPACE_INVALID;
        return KVSPACE_OK;
    }
    if (part->length != payload_size(part->type))
        return KVSPACE_INVALID;
    if (kvspaceElementType(part->type) == KVSPACE_BOOL) {
        const uint8_t *bytes = part->data;
        for (unsigned index = 0; index < part->length; ++index)
            if (bytes[index] > 1)
                return KVSPACE_INVALID;
    }
    return KVSPACE_OK;
}

enum { LAST_SCALAR = KVSPACE_FLOAT128_E15M112, SHORT_LIMIT = 127 - LAST_SCALAR };
static const uint8_t binary_root[] = {0x80, 0};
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

static int read_segment(const uint8_t *data, uint64_t size, bool root,
                        uint64_t *position, kvspace_segment_t *part) {
    uint64_t start = *position;
    uint8_t header = data[(*position)++];
    unsigned code = header & 127;
    uint64_t length = 0;
    if (!code) {
        uint8_t byte;
        unsigned shift = 0;
        do {
            if (*position == size)
                return KVSPACE_INVALID;
            byte = data[(*position)++];
            if (shift == 63 && byte != 1)
                return KVSPACE_INVALID;
            length |= (uint64_t)(byte & 127) << shift;
            shift += 7;
        } while (byte & 128);
        if (!byte)
            return KVSPACE_INVALID;
        if (length <= KVSPACE_ARRAY_MAX_COUNT) {
            if (*position == size)
                return KVSPACE_INVALID;
            kvspace_key_type_t element = data[(*position)++];
            code = kvspaceArrayType(element, length);
            if (code == KVSPACE_TYPE_INVALID)
                return KVSPACE_INVALID;
            length *= scalar_width[element];
        } else if (length <= SHORT_LIMIT)
            return KVSPACE_INVALID;
    } else if (code > LAST_SCALAR) {
        length = code - LAST_SCALAR;
        code = KVSPACE_STRING;
    } else
        length = scalar_width[code];
    if (length > size - *position)
        return KVSPACE_INVALID;
    *part = (kvspace_segment_t){data + *position, length, code, header >> 7};
    *position += length;
    if ((!part->directory && *position != size) || (!start && root && reserved_name(part)))
        return KVSPACE_INVALID;
    return validate_segment(part);
}

static int decode_segments(const uint8_t *key, uint64_t length, const kvspace_anchor_t *anchor,
                           kvspace_segment_t *segments, uint64_t capacity, uint64_t *count) {
    if (length && !key)
        return KVSPACE_INVALID;
    *count = 0;
    if (!length)
        return anchor ? KVSPACE_OK : KVSPACE_INVALID;
    if (length == sizeof binary_root && !memcmp(key, binary_root, sizeof binary_root))
        return anchor ? KVSPACE_INVALID : KVSPACE_OK;
    for (uint64_t position = 0; position < length;) {
        kvspace_segment_t part;
        int status = read_segment(key, length, at_root(anchor), &position, &part);
        if (status)
            return status;
        if (*count < capacity)
            segments[*count] = part;
        ++*count;
    }
    return KVSPACE_OK;
}

KVSPACE_PUBLIC int kvspaceKeyDecode(const void *key, uint64_t length, const kvspace_anchor_t *anchor,
                                    kvspace_key_format_t format, kvspace_segment_t *segments,
                                    uint64_t capacity, uint64_t *out_count) {
    if (format != KVSPACE_KEY_BINARY)
        return KVSPACE_INVALID;
    int status = decode_segments(key, length, anchor, NULL, 0, out_count);
    if (status || !segments)
        return status;
    if (*out_count > capacity)
        return KVSPACE_CAPACITY;
    return decode_segments(key, length, anchor, segments, capacity, out_count);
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

static void print_element(writer_t *writer, kvspace_key_type_t type, const uint8_t *bytes) {
    unsigned width = scalar_width[type];
    if (type == KVSPACE_BOOL) {
        append(writer, *bytes ? "true" : "false", *bytes ? 4 : 5);
    } else if (type >= KVSPACE_FLOAT8_E4M3) {
        append(writer, "0x", 2);
        for (unsigned index = width; index; --index) {
            uint8_t byte = bytes[index - 1];
            char pair[] = {hexadecimal[byte >> 4], hexadecimal[byte & 15]};
            append(writer, pair, 2);
        }
    } else {
        bool negative = type <= KVSPACE_INT64 && (bytes[width - 1] & 128);
        uint64_t value = negative ? UINT64_MAX : 0;
        for (unsigned index = width; index; --index)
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

static void print_typed(writer_t *writer, const kvspace_segment_t *part, bool display) {
    kvspace_key_type_t element = kvspaceElementType(part->type);
    uint8_t count = kvspaceArrayCount(part->type);
    bool brackets = display && count;
    if (brackets)
        append(writer, "[", 1);
    else {
        append(writer, "@", 1);
        if (count) {
            append(writer, "[", 1);
            print_element(writer, KVSPACE_UINT8, &count);
            append(writer, "]", 1);
        }
        append(writer, type_names[element], strlen(type_names[element]));
        append(writer, ":", 1);
    }
    const uint8_t *bytes = part->data;
    for (unsigned offset = 0; offset < part->length; offset += scalar_width[element]) {
        if (offset)
            append(writer, ",", 1);
        print_element(writer, element, bytes + offset);
    }
    if (brackets)
        append(writer, "]", 1);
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

static bool parse_element(unsigned type, const uint8_t *text, uint64_t length, uint8_t *bytes) {
    unsigned width = scalar_width[type];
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

static bool parse_type(kvspace_segment_t *part) {
    const uint8_t *name = (const uint8_t *)part->data + 1;
    const uint8_t *end = name + (part->length - 1);
    const uint8_t *colon = memchr(name, ':', end - name);
    if (!colon)
        return false;
    uint8_t count = 0;
    if (*name == '[') {
        const uint8_t *close = memchr(name, ']', colon - name);
        if (!close || !parse_element(KVSPACE_UINT8, name + 1, close - name - 1, &count) || !count)
            return false;
        name = close + 1;
    }
    size_t size = colon - name;
    unsigned element = KVSPACE_BOOL;
    while (element <= LAST_SCALAR && (strlen(type_names[element]) != size || memcmp(name, type_names[element], size)))
        ++element;
    if (element > LAST_SCALAR)
        return false;
    part->type = count ? kvspaceArrayType(element, count) : element;
    part->data = colon + 1;
    part->length = end - (colon + 1);
    return part->type != KVSPACE_TYPE_INVALID;
}

static bool parse_elements(kvspace_segment_t *part, uint8_t *bytes) {
    const uint8_t *text = part->data, *end = text + part->length;
    kvspace_key_type_t element = kvspaceElementType(part->type);
    unsigned width = scalar_width[element];
    part->data = bytes;
    part->length = payload_size(part->type);
    for (unsigned offset = 0; offset < part->length; offset += width) {
        const uint8_t *stop = offset + width == part->length ? end : memchr(text, ',', end - text);
        if (!stop || !parse_element(element, text, stop - text, bytes + offset))
            return false;
        text = stop + (stop != end);
    }
    return true;
}

static bool parse_escaped_string(kvspace_segment_t *part, uint8_t *scratch) {
    const uint8_t *text = part->data;
    uint64_t length = 0;
    for (uint64_t index = 0; index < part->length; ++index) {
        if (text[index] == '%') {
            if (part->length - index < 3 || !parse_byte(text + index + 1, scratch + length) ||
                !scratch[length] || scratch[length] == SEPARATOR)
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

static int parse_text(path_input_t *input, const uint8_t *text, uint64_t length, bool strict) {
    if (!text || (length && *text == SEPARATOR) == (input->path.anchor != NULL))
        return KVSPACE_INVALID;
    uint64_t capacity = sizeof input->local / sizeof *input->local;
    kvspace_segment_t *segments = input->local;
    uint64_t required = 0;
    for (uint64_t start = !input->path.anchor; start < length;) {
        const uint8_t *name = text + start;
        const uint8_t *separator = memchr(name, SEPARATOR, length - start);
        uint64_t size = separator ? (uint64_t)(separator - name) : length - start;
        if (!size || memchr(name, 0, size))
            return KVSPACE_INVALID;
        if (size > KEY_REGION_RESERVE)
            return KVSPACE_BACKEND;
        kvspace_segment_t part = {name, size, KVSPACE_STRING, separator != NULL};
        if (strict) {
            uint64_t bytes = 0;
            if (*name == '@') {
                if (!parse_type(&part))
                    return KVSPACE_INVALID;
                bytes = payload_size(part.type);
            } else if (memchr(name, '%', size))
                bytes = size;
            else if (literal_end(name, size, 0) != size)
                return KVSPACE_INVALID;
            if (bytes > SIZE_MAX - required)
                return KVSPACE_CAPACITY;
            required += bytes;
        }
        if (input->path.count == capacity) {
            if (capacity > SIZE_MAX / sizeof *segments / 2)
                return KVSPACE_CAPACITY;
            capacity *= 2;
            bool local = segments == input->local;
            segments = realloc(input->allocated_segments, capacity * sizeof *segments);
            if (!segments)
                return KVSPACE_BACKEND;
            if (local)
                memcpy(segments, input->local, sizeof input->local);
            input->allocated_segments = segments;
        }
        segments[input->path.count++] = part;
        start += size + (separator != NULL);
    }
    input->path.segments = segments;
    if (!required)
        return KVSPACE_OK;
    uint8_t *scratch = input->text;
    if (required > sizeof input->text) {
        input->allocated_text = scratch = malloc(required);
        if (!scratch)
            return KVSPACE_BACKEND;
    }
    for (uint64_t index = 0; index < input->path.count; ++index) {
        kvspace_segment_t *part = segments + index;
        if (part->type == KVSPACE_STRING && !memchr(part->data, '%', part->length))
            continue;
        if (part->type == KVSPACE_STRING ? !parse_escaped_string(part, scratch) : !parse_elements(part, scratch))
            return KVSPACE_INVALID;
        scratch += part->length;
    }
    return KVSPACE_OK;
}

static int split_binary(path_input_t *input, const uint8_t *key, uint64_t length) {
    uint64_t capacity = sizeof input->local / sizeof *input->local;
    int status = decode_segments(key, length, input->path.anchor, input->local, capacity, &input->path.count);
    if (status || input->path.count <= capacity)
        return status;
    uint64_t count = input->path.count;
    if (count > SIZE_MAX / sizeof *input->local)
        return KVSPACE_CAPACITY;
    input->allocated_segments = malloc(count * sizeof *input->local);
    if (!input->allocated_segments)
        return KVSPACE_BACKEND;
    input->path.segments = input->allocated_segments;
    return decode_segments(key, length, input->path.anchor, input->allocated_segments, count, &input->path.count);
}

int open_path(path_input_t *input, const void *key, uint64_t length,
              const kvspace_anchor_t *anchor, kvspace_key_format_t format) {
    input->allocated_segments = NULL;
    input->allocated_text = NULL;
    input->path = (segment_path_t){.segments = input->local, .anchor = anchor};
    switch (format) {
    case KVSPACE_KEY_BINARY:
        return split_binary(input, key, length);
    case KVSPACE_KEY_SEGMENTS: {
        const kvspace_segment_t *segments = key;
        if ((length && !segments) || length > SIZE_MAX / sizeof *segments)
            return KVSPACE_INVALID;
        for (uint64_t index = 0; index < length; ++index) {
            const kvspace_segment_t *part = segments + index;
            int status = validate_segment(part);
            if (status)
                return status;
            if (!part->directory && index + 1 < length)
                return KVSPACE_INVALID;
        }
        input->path = (segment_path_t){segments, length, anchor};
        break;
    }
    case KVSPACE_TEXT_LITERAL:
    case KVSPACE_TEXT_STRICT: {
        int status = parse_text(input, key, length, format == KVSPACE_TEXT_STRICT);
        if (status)
            return status;
        break;
    }
    default:
        return KVSPACE_INVALID;
    }
    return input->path.count && at_root(anchor) && reserved_name(input->path.segments)
               ? KVSPACE_INVALID : KVSPACE_OK;
}

static int write_segment(writer_t *writer, const kvspace_segment_t *part) {
    uint8_t code = part->type;
    if (!code && part->length <= SHORT_LIMIT)
        code = LAST_SCALAR + part->length;
    uint8_t header[11];
    unsigned size = 1;
    header[0] = code;
    if (kvspaceArrayCount(part->type)) {
        array_header(header, part->type);
        size = ARRAY_HEADER_SIZE;
    } else if (!code) {
        uint64_t length = part->length;
        while (length >= 128) {
            header[size++] = 128 | (length & 127);
            length >>= 7;
        }
        header[size++] = length;
    }
    header[0] |= part->directory << 7;
    if (writer->length > SIZE_MAX - part->length - size)
        return KVSPACE_CAPACITY;
    append(writer, header, size);
    append(writer, part->data, part->length);
    return KVSPACE_OK;
}

KVSPACE_PUBLIC int kvspaceKeyEncode(const void *key, uint64_t length, const kvspace_anchor_t *anchor,
                                    kvspace_key_format_t format, uint8_t *data, uint64_t capacity, uint64_t *out_length) {
    path_input_t input;
    int status = open_path(&input, key, length, anchor, format);
    for (unsigned pass = 0; !status && pass < 2; ++pass) {
        writer_t writer = {pass ? data : NULL, 0};
        if (!anchor && !input.path.count)
            append(&writer, binary_root, sizeof binary_root);
        for (uint64_t index = 0; !status && index < input.path.count; ++index)
            status = write_segment(&writer, input.path.segments + index);
        if (status)
            break;
        *out_length = writer.length;
        if (!data)
            break;
        if (writer.length > capacity)
            status = KVSPACE_CAPACITY;
    }
    close_path(&input);
    return status;
}

KVSPACE_PUBLIC int kvspaceKeyToText(const void *key, uint64_t length, const kvspace_anchor_t *anchor,
                                    kvspace_key_format_t format, kvspace_key_format_t output_format,
                                    char *text, uint64_t capacity, uint64_t *out_length) {
    if (output_format != KVSPACE_TEXT_LITERAL && output_format != KVSPACE_TEXT_STRICT && output_format != KVSPACE_TEXT_PRINT)
        return KVSPACE_INVALID;
    path_input_t input;
    int status = open_path(&input, key, length, anchor, format);
    for (unsigned pass = 0; !status && pass < 2; ++pass) {
        writer_t writer = {pass ? (uint8_t *)text : NULL, 0};
        if (!anchor)
            append(&writer, KVSPACE_DIR_INDEX_SUF, 1);
        for (uint64_t index = 0; index < input.path.count; ++index) {
            const kvspace_segment_t *part = input.path.segments + index;
            if (output_format == KVSPACE_TEXT_LITERAL) {
                if (part->type != KVSPACE_STRING) {
                    status = KVSPACE_INVALID;
                    break;
                }
                append(&writer, part->data, part->length);
            } else if (part->type == KVSPACE_STRING)
                print_string(&writer, part->data, part->length);
            else
                print_typed(&writer, part, output_format == KVSPACE_TEXT_PRINT);
            if (part->directory)
                append(&writer, KVSPACE_DIR_INDEX_SUF, 1);
        }
        if (status)
            break;
        *out_length = writer.length;
        if (!text)
            break;
        if (capacity <= *out_length)
            status = KVSPACE_CAPACITY;
    }
    if (!status && text)
        text[*out_length] = 0;
    close_path(&input);
    return status;
}
