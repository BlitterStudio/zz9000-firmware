/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Feeding an image to the loader the way the services do: one LOAD_CHUNK at
 * a time, in file order, each run again while the loader answers
 * ZZAPP_LOADER_IN_PROGRESS (the passes that allocate the image frames and
 * copy the head bytes).
 */
#ifndef ZZAPP_TEST_LOADER_FEED_H
#define ZZAPP_TEST_LOADER_FEED_H

#include <stdint.h>

#include "aar/app.h"
#include "zzapp_runtime.h"

/* One LOAD_CHUNK to completion: AAR_OK or the loader's refusal. */
static inline int test_loader_chunk(uint32_t file_off, const void *src,
                                    uint32_t len)
{
    int rc;

    do {
        rc = zzapp_loader_chunk(file_off, src, len);
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    return rc;
}

/* All of the file in chunks of ZZAPP_CHUNK_MAX: AAR_OK or the first
 * refusal. */
static inline int test_loader_feed(const uint8_t *image, uint32_t bytes)
{
    uint32_t off;

    for (off = 0U; off < bytes;) {
        uint32_t chunk = bytes - off < ZZAPP_CHUNK_MAX ? bytes - off :
                         ZZAPP_CHUNK_MAX;
        int rc = test_loader_chunk(off, image + off, chunk);

        if (rc != AAR_OK)
            return rc;
        off += chunk;
    }
    return AAR_OK;
}

#endif
