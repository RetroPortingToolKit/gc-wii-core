/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef GC_WII_DISC_SOURCE_H
#define GC_WII_DISC_SOURCE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One drive thread per source. Offsets address the original logical disc,
 * independent of its container. Read must fill the entire range or fail.
 * A null close callback means the backing object is borrowed. */
typedef struct GcnDiscSource {
    void* context;
    uint64_t size;
    bool (*read)(void* context, uint64_t offset, void* output, size_t length);
    void (*close)(void* context);
} GcnDiscSource;

static inline bool gcn_disc_read(const GcnDiscSource* source, uint64_t offset,
                                 void* output, size_t length) {
    return source && source->read && offset <= source->size && length <= source->size - offset &&
           (!length || (output && source->read(source->context, offset, output, length)));
}

static inline void gcn_disc_close(GcnDiscSource* source) {
    if (source->close) source->close(source->context);
    source->context = NULL;
    source->size = 0;
    source->read = NULL;
    source->close = NULL;
}
#endif
