#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kvspace_xvalue_internal.h"
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
void release_value_allocation(kvspace_t *store, uint64_t offset) {
#if defined(__linux__)
    uint64_t size = nestedslotboxmalloc_allocated_size(store->region_header.base, offset);
    if (size >= MINIMUM_HOLE_PUNCH_SIZE) {
        uint64_t page_size = (uint64_t)sysconf(_SC_PAGESIZE);
        uint64_t page_start = (offset + page_size - 1) & ~(page_size - 1), page_end = (offset + size) & ~(page_size - 1);
        if (page_end > page_start)
            (void)fallocate(store->region_data.file_descriptor,
                            FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            (off_t)page_start, (off_t)(page_end - page_start));
    }
#endif
    nestedslotboxmalloc_free(store->region_header.base, offset);
}
void storage_write_head(uint8_t *destination, uint64_t body_length,
                               uint64_t attribute_length) {
    kvspaceXvalueHead header;
    memset(&header, 0, sizeof header);
    kvspaceXvalueHeadSetLen(&header, body_length);
    kvspaceXvalueHeadSetAttrsLen(&header, (uint16_t)attribute_length);
    memcpy(destination, &header, sizeof header);
}
