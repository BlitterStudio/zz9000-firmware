/*
 * Frame sequences through mw_ctx as the guest library sends them: clear, a
 * textured quad, finish, read pixels, present, repeated.  Every frame must
 * read back the frame just drawn, whatever the buffer count and whichever
 * buffer the guest reads.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mw_parse.h"
#include "mw_ctx.h"
#include "mw_host.h"
#include "mw_types.h"

#define SIZE 32
#define GL_FRONT 0x0404U
#define GL_BACK 0x0405U

typedef struct {
    uint8_t b[8192];
    uint32_t len;
    uint32_t count;
} pk;

static void pk_init(pk *p)
{
    memset(p->b, 0, 16);
    mw_put_be32(p->b, MW_MAGIC);
    mw_put_be32(p->b + 4, MW_VERSION);
    p->len = 16;
    p->count = 0;
}

static uint8_t *pk_begin(pk *p, uint32_t op, uint32_t payload)
{
    uint8_t *q = p->b + p->len;

    assert(p->len + 8 + payload <= sizeof(p->b));
    memset(q, 0, 8 + payload);
    mw_put_be32(q, op);
    mw_put_be32(q + 4, payload);
    p->len += 8 + payload;
    p->count++;
    return q + 8;
}

static void pk_submit(mw_ctx *c, pk *p)
{
    mw_put_be32(p->b + 8, p->len);
    mw_put_be32(p->b + 12, p->count);
    uint32_t failed = 0;
    uint32_t status = mw_host_submit_report(c, p->b, p->len, &failed);

    if (status != MW_STATUS_OK) {
        fprintf(stderr, "submit failed: status %08x opcode %u\n", status, failed);
        abort();
    }
}

static void pk_state1(pk *p, uint32_t key, uint32_t value)
{
    uint8_t *q = pk_begin(p, MW_STATE, 12);

    mw_put_be32(q, key);
    mw_put_be32(q + 4, 1);
    mw_put_be32(q + 8, value);
}

static void pk_target(pk *p, uint32_t buffers)
{
    uint8_t *q = pk_begin(p, MW_TARGET, 24);

    mw_put_be32(q, SIZE);
    mw_put_be32(q + 4, SIZE);
    mw_put_be32(q + 8, buffers);
    mw_put_be32(q + 12, 16);
    mw_put_be32(q + 16, SIZE);
    mw_put_be32(q + 20, SIZE);
}

static void pk_clear_blue(pk *p)
{
    uint8_t *q = pk_begin(p, MW_CLEAR, 24);

    mw_put_be32(q, 3);
    mw_put_bef(q + 4, 0.0f);
    mw_put_bef(q + 8, 0.0f);
    mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f);
    mw_put_bef(q + 20, 1.0f);
}

static void pk_param(pk *p, uint32_t name, uint32_t pname, uint32_t value)
{
    uint8_t *q = pk_begin(p, MW_TEXTURE_PARAM, 12);

    mw_put_be32(q, name);
    mw_put_be32(q + 4, pname);
    mw_put_be32(q + 8, value);
}

/* A 2x1 texture, black then white, nearest filtered, GL_REPLACE on unit 0. */
static void pk_texture(pk *p)
{
    static const uint8_t texels[8] = { 0, 0, 0, 255, 255, 255, 255, 255 };
    uint8_t *q = pk_begin(p, MW_TEXTURE_IMAGE_RAW, 56 + sizeof(texels));

    mw_put_be32(q, 7);
    mw_put_be32(q + 8, 0x1908);
    mw_put_be32(q + 12, 2);
    mw_put_be32(q + 16, 1);
    mw_put_be32(q + 20, 0x1908);
    mw_put_be32(q + 24, 0x1401);
    mw_put_be32(q + 28, 1);
    mw_put_be32(q + 52, sizeof(texels));
    memcpy(q + 56, texels, sizeof(texels));
    pk_param(p, 7, 0x2801, 0x2600);
    pk_param(p, 7, 0x2800, 0x2600);
    q = pk_begin(p, MW_STATE, 8 + 16);
    mw_put_be32(q, MW_TEXTURE_STAGE);
    mw_put_be32(q + 4, 4);
    mw_put_be32(q + 8, 0);
    mw_put_be32(q + 12, 7);
    mw_put_be32(q + 16, 1);
    mw_put_be32(q + 20, MW_GL_REPLACE);
}

/* Two triangles covering the target; texture S is constant at s. */
static void pk_quad(pk *p, float s)
{
    static const float corner[6][2] = {
        { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, -1 }, { 1, 1 }, { -1, 1 }
    };
    uint32_t words = 3 + 2;
    uint32_t consts = 4 + 4 + 3;
    uint8_t *q = pk_begin(p, MW_DRAW_PACKED, 12 + 4 * (consts + 6 * words));
    unsigned i, k;

    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 6);
    mw_put_be32(q + 8, (1U << MW_PACK_POSITION) | (1U << MW_PACK_TEX0));
    q += 12;
    for (i = 0; i < 4; ++i, q += 4)
        mw_put_bef(q, 1.0f);
    for (i = 0; i < 4; ++i, q += 4)
        mw_put_bef(q, i == 3 ? 1.0f : 0.0f);
    for (i = 0; i < 3; ++i, q += 4)
        mw_put_bef(q, i == 2 ? 1.0f : 0.0f);
    for (k = 0; k < 6; ++k) {
        mw_put_bef(q, corner[k][0]);
        mw_put_bef(q + 4, corner[k][1]);
        mw_put_bef(q + 8, 0.0f);
        mw_put_bef(q + 12, s);
        mw_put_bef(q + 16, 0.5f);
        q += 20;
    }
}

static void read_centre(mw_ctx *c, uint8_t px[4])
{
    uint8_t request[24];
    uint32_t reply_bytes = 0;

    memset(request, 0, sizeof(request));
    mw_put_be32(request, MW_READ_PIXELS);
    mw_put_be32(request + 4, 0x1908);
    mw_put_be32(request + 8, SIZE / 2);
    mw_put_be32(request + 12, SIZE / 2);
    mw_put_be32(request + 16, 1);
    mw_put_be32(request + 20, 1);
    assert(mw_host_request(c, request, sizeof(request), px, 4, &reply_bytes) ==
           MW_STATUS_OK);
    assert(reply_bytes == 4);
}

/* Draw frames in the order of the guest's probe: the centre texel is black,
 * white, white, black.  Each frame is cleared blue, drawn, read back, then
 * presented. */
static void run_frames(uint32_t buffers, uint32_t read_buffer, uint32_t draw_buffer,
                       const char *what)
{
    static const float s[4] = { 0.25f, 0.75f, 0.75f, 0.25f };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    pk p;
    unsigned frame;

    assert(c != NULL);
    pk_init(&p);
    pk_target(&p, buffers);
    pk_state1(&p, MW_DRAW_BUFFER, draw_buffer);
    pk_state1(&p, MW_READ_BUFFER, read_buffer);
    pk_texture(&p);
    pk_submit(c, &p);
    for (frame = 0; frame < 4; ++frame) {
        uint8_t px[4];
        uint8_t want = s[frame] > 0.5f ? 255 : 0;

        pk_init(&p);
        pk_clear_blue(&p);
        pk_quad(&p, s[frame]);
        mw_put_be32(pk_begin(&p, MW_SYNC, 4), 1);
        pk_submit(c, &p);
        read_centre(c, px);
        if (px[0] != want || px[1] != want || px[2] != want) {
            fprintf(stderr, "%s: frame %u reads (%u,%u,%u), expected %u\n", what,
                    frame + 1U, px[0], px[1], px[2], want);
            abort();
        }
        pk_init(&p);
        pk_begin(&p, MW_PRESENT, 0);
        pk_submit(c, &p);
    }
    mw_host_destroy(c);
    printf("PASS: %s\n", what);
}

int main(void)
{
    /* What the library sends for a windowed or default context: one buffer,
     * draw GL_FRONT, read GL_FRONT. */
    run_frames(1, GL_FRONT, GL_FRONT, "single buffer, read front");
    run_frames(1, GL_BACK, GL_BACK, "single buffer, read back");
    run_frames(2, GL_BACK, GL_BACK, "double buffer, read back");
    run_frames(3, GL_BACK, GL_BACK, "triple buffer, read back");
    return 0;
}
