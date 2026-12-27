#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <xil_types.h>
#include "memorymap.h"
#include "zz_video_modes.h"
#include "gfx.h"
#include "video.h"
#include "overlay.h"
#include "sdk_palette.h"
#include "sdk_aperture_layout.h"
#include "xil_printf.h"
#include "xtime_l.h"

/* Time the ARM spends in each blitter operation, for measurements.
 * blitter_stats_control(0x5354) clears the counters and starts them,
 * 0x5355 prints them on the UART and stops them. */
static struct {
    uint32_t count;
    uint32_t max_ticks;
    uint64_t ticks;
    uint64_t area;      /* width times height, where the operation has them */
} blit_stats[OP_NUM];
static int blit_stats_on;
static XTime blit_stats_since;

static void blitter_dma_op_exec(struct ZZ_VIDEO_STATE* vs, uint16_t zdata, struct GFXData *data);

/* Experiment: fills, copies, inverts and lines are drawn after the Amiga's
 * register write has been acknowledged, from a copy of their descriptor, so
 * the 68k prepares its next call while the ARM draws. The next request to
 * the ARM waits until the drawing is done, which keeps the order. The driver
 * must then wait in WaitBlitter before the 68k touches a bitmap itself, so
 * this is off unless blitter_stats_control(0x5356) turns it on (0x5357: off). */
static int blit_async_on;
static uint16_t blit_deferred_op;
static struct GFXData blit_deferred_data;

int blitter_stats_control(uint16_t zdata)
{
    XTime now;
    unsigned op;
    uint64_t total = 0;

    if (zdata == 0x5356 || zdata == 0x5357) {
        blit_async_on = (zdata == 0x5356);
        return 1;
    }
    if (zdata != 0x5354 && zdata != 0x5355)
        return 0;
    XTime_GetTime(&now);
    if (zdata == 0x5355 && blit_stats_on) {
        for (op = 0; op < OP_NUM; op++) {
            uint64_t tenths;

            if (!blit_stats[op].count)
                continue;
            total += blit_stats[op].ticks;
            tenths = blit_stats[op].ticks * 10U / (COUNTS_PER_SECOND / 1000000U) / blit_stats[op].count;
            printf("[blit] op=%u n=%lu mean_us=%lu.%lu max_us=%lu mean_px=%lu\n", op,
                   (unsigned long)blit_stats[op].count, (unsigned long)(tenths / 10U),
                   (unsigned long)(tenths % 10U),
                   (unsigned long)(blit_stats[op].max_ticks / (COUNTS_PER_SECOND / 1000000U)),
                   (unsigned long)(blit_stats[op].area / blit_stats[op].count));
        }
        printf("[blit] wall_us=%lu arm_us=%lu\n",
               (unsigned long)((now - blit_stats_since) / (COUNTS_PER_SECOND / 1000000U)),
               (unsigned long)(total / (COUNTS_PER_SECOND / 1000000U)));
    }
    memset(blit_stats, 0, sizeof(blit_stats));
    blit_stats_since = now;
    blit_stats_on = (zdata == 0x5354);
    return 1;
}

static void blitter_dma_op_timed(struct ZZ_VIDEO_STATE* vs, uint16_t zdata, struct GFXData *data)
{
    XTime t0, t1;
    uint32_t ticks;

    if (!blit_stats_on || zdata >= OP_NUM) {
        blitter_dma_op_exec(vs, zdata, data);
        return;
    }
    XTime_GetTime(&t0);
    blitter_dma_op_exec(vs, zdata, data);
    XTime_GetTime(&t1);
    ticks = (uint32_t)(t1 - t0);
    blit_stats[zdata].count++;
    blit_stats[zdata].ticks += ticks;
    if (ticks > blit_stats[zdata].max_ticks)
        blit_stats[zdata].max_ticks = ticks;
    if (zdata == OP_FILLRECT || zdata == OP_COPYRECT || zdata == OP_COPYRECT_NOMASK ||
        zdata == OP_RECT_TEMPLATE || zdata == OP_RECT_PATTERN || zdata == OP_INVERTRECT ||
        zdata == OP_P2C || zdata == OP_P2D)
        blit_stats[zdata].area += (uint32_t)data->x[1] * data->y[1];
}

void handle_blitter_dma_op(struct ZZ_VIDEO_STATE* vs, uint16_t zdata)
{
    u32 gfxdata = sdk_aperture_gfxdata_address(Z3_SCRATCH_ADDR);

    if (gfxdata == 0U)
        return;
    blitter_dma_op_timed(vs, zdata, (struct GFXData *)gfxdata);
}

/* Take the operation for blitter_dma_op_run_deferred(), if it is one that
 * needs nothing but its descriptor. */
int blitter_dma_op_defer(uint16_t zdata)
{
    u32 gfxdata = sdk_aperture_gfxdata_address(Z3_SCRATCH_ADDR);

    if (!blit_async_on || gfxdata == 0U || blit_deferred_op != OP_NONE)
        return 0;
    switch (zdata) {
        case OP_FILLRECT:
        case OP_COPYRECT:
        case OP_COPYRECT_NOMASK:
        case OP_INVERTRECT:
        case OP_DRAWLINE:
            break;
        default:
            return 0;
    }
    memcpy(&blit_deferred_data, (const void *)gfxdata, offsetof(struct GFXData, clut1));
    blit_deferred_op = zdata;
    return 1;
}

void blitter_dma_op_run_deferred(struct ZZ_VIDEO_STATE* vs)
{
    if (blit_deferred_op == OP_NONE)
        return;
    blitter_dma_op_timed(vs, blit_deferred_op, &blit_deferred_data);
    blit_deferred_op = OP_NONE;
}

static void blitter_dma_op_exec(struct ZZ_VIDEO_STATE* vs, uint16_t zdata, struct GFXData *data)
{
    switch(zdata) {
        case OP_DRAWLINE:
            SWAP16(data->x[0]);		SWAP16(data->x[1]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);
            SWAP16(data->user[0]);	SWAP16(data->user[1]);
            SWAP16(data->user[3]);

            SWAP16(data->pitch[0]);
            SWAP32(data->offset[0]);

            set_fb_words((uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                    data->pitch[0]);

            if (line_uses_solid_path(data->user[1], data->mask,
                    data->u8_user[GFXDATA_U8_DRAWMODE]))
                draw_line_solid(data->x[0], data->y[0], data->x[1], data->y[1],
                        data->user[0], (int16_t)data->user[3], data->rgb[0],
                        data->u8_user[GFXDATA_U8_COLORMODE]);
            else
                /* The line pattern offset comes from the dedicated u8_user byte
                 * (a single byte, so no byte order to reconcile). The driver
                 * also packs it into user[2] for firmware that reads the word
                 * form, but that field is deliberately NOT SWAP16'd here and is
                 * unused on this path. */
                draw_line(data->x[0], data->y[0], data->x[1], data->y[1],
                        data->user[0], (int16_t)data->user[3], data->user[1],
                        data->u8_user[GFXDATA_U8_LINE_PATTERN_OFFSET], data->rgb[0], data->rgb[1],
                        data->u8_user[GFXDATA_U8_COLORMODE], data->mask, data->u8_user[GFXDATA_U8_DRAWMODE]);

            break;

        case OP_FILLRECT:
            SWAP16(data->x[0]);		SWAP16(data->x[1]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);

            SWAP16(data->pitch[0]);
            SWAP32(data->offset[0]);

            set_fb_words((uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                    data->pitch[0]);

            if (data->mask == 0xFF)
                fill_rect_solid(data->x[0], data->y[0], data->x[1], data->y[1],
                        data->rgb[0], data->u8_user[GFXDATA_U8_COLORMODE]);
            else
                fill_rect(data->x[0], data->y[0], data->x[1], data->y[1], data->rgb[0],
                        data->u8_user[GFXDATA_U8_COLORMODE], data->mask);
            break;

        case OP_COPYRECT:
        case OP_COPYRECT_NOMASK:
        case OP_COPYRECT_TRANSPARENT:
            SWAP16(data->x[0]);		SWAP16(data->x[1]);		SWAP16(data->x[2]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);		SWAP16(data->y[2]);

            SWAP16(data->pitch[0]);		SWAP16(data->pitch[1]);
            SWAP32(data->offset[0]);	SWAP32(data->offset[1]);

            set_fb_words((uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                    data->pitch[0]);

            switch (zdata) {
            case 3: // Regular BlitRect
                if (data->mask == 0xFF || (data->mask != 0xFF && data->u8_user[GFXDATA_U8_COLORMODE] != MNTVA_COLOR_8BIT))
                    copy_rect_nomask(data->x[0], data->y[0], data->x[1], data->y[1], data->x[2],
                                    data->y[2], data->u8_user[GFXDATA_U8_COLORMODE],
                                    (uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                                    data->pitch[0], MINTERM_SRC);
                else
                    copy_rect(data->x[0], data->y[0], data->x[1], data->y[1], data->x[2],
                            data->y[2], data->u8_user[GFXDATA_U8_COLORMODE],
                            (uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                            data->pitch[0], data->mask);
                break;
            case 4: // BlitRectNoMaskComplete
                copy_rect_nomask(data->x[0], data->y[0], data->x[1], data->y[1], data->x[2],
                                data->y[2], data->u8_user[GFXDATA_U8_COLORMODE],
                                (uint32_t*) ((u32)vs->framebuffer + data->offset[1]),
                                data->pitch[1], data->minterm);
                break;
            case OP_COPYRECT_TRANSPARENT:
                /* rgb[0] is a pen like OP_FILLRECT's, so not swapped. */
                copy_rect_transparent(data->x[0], data->y[0], data->x[1], data->y[1], data->x[2],
                                data->y[2], data->u8_user[GFXDATA_U8_COLORMODE],
                                (uint32_t*) ((u32)vs->framebuffer + data->offset[1]),
                                data->pitch[1], data->rgb[0]);
                break;
            }
            break;

        case OP_RECT_PATTERN:
        case OP_RECT_TEMPLATE: {
            SWAP16(data->x[0]);		SWAP16(data->x[1]);		SWAP16(data->x[2]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);		SWAP16(data->y[2]);

            SWAP16(data->pitch[0]);		SWAP16(data->pitch[1]);
            SWAP32(data->offset[0]);	SWAP32(data->offset[1]);

            uint8_t* tmpl_data = (uint8_t*) ((u32)vs->framebuffer
                    + data->offset[1]);
            set_fb_bytes((uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                    data->pitch[0]);


            uint8_t bpp = 2 * data->u8_user[GFXDATA_U8_COLORMODE];
            if (bpp == 0)
                bpp = 1;
            uint16_t loop_rows = 0;

            if (zdata == OP_RECT_PATTERN) {
                SWAP16(data->user[0]);

                loop_rows = data->user[0];

                pattern_fill_rect(data->u8_user[GFXDATA_U8_COLORMODE],
                        data->x[0], data->y[0], data->x[1], data->y[1],
                        data->u8_user[GFXDATA_U8_DRAWMODE], data->mask,
                        data->rgb[0], data->rgb[1], data->x[2], data->y[2],
                        tmpl_data, 16, loop_rows);
            }
            else {
                template_fill_rect(data->u8_user[GFXDATA_U8_COLORMODE], data->x[0],
                        data->y[0], data->x[1], data->y[1], data->u8_user[GFXDATA_U8_DRAWMODE], data->mask,
                        data->rgb[0], data->rgb[1], data->x[2], data->y[2], tmpl_data,
                        data->pitch[1]);
            }

            break;
        }

        case OP_P2C:
        case OP_P2D:
        case OP_P2D_MASK: {
            SWAP16(data->x[0]);		SWAP16(data->x[1]);		SWAP16(data->x[2]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);		SWAP16(data->y[2]);

            SWAP16(data->pitch[0]);		SWAP16(data->pitch[1]);
            SWAP32(data->offset[0]);	SWAP32(data->offset[1]);

            SWAP16(data->user[0]);
            SWAP16(data->user[1]);

            uint8_t* bmp_data = (uint8_t*) ((u32)vs->framebuffer
                    + data->offset[1]);

            set_fb_words((uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                    data->pitch[0]);

            if (zdata == OP_P2C) {
                p2c_rect(data->x[0], 0, data->x[1], data->y[1], data->x[2],
                        data->y[2], data->minterm, data->user[1], data->mask,
                        data->user[0], data->pitch[1], bmp_data);
            }
            else if (zdata == OP_P2D_MASK) {
                p2d_rect_masked(data->x[0], 0, data->x[1], data->y[1], data->x[2],
                        data->y[2], data->minterm, data->user[1], data->mask, data->user[0],
                        data->rgb[0], data->pitch[1], bmp_data, data->u8_user[GFXDATA_U8_COLORMODE]);
            }
            else {
                p2d_rect(data->x[0], 0, data->x[1], data->y[1], data->x[2],
                        data->y[2], data->minterm, data->user[1], data->mask, data->user[0],
                        data->rgb[0], data->pitch[1], bmp_data, data->u8_user[GFXDATA_U8_COLORMODE]);
            }
            break;
        }

        case OP_WRITE_YUV: {
            SWAP16(data->x[0]);		SWAP16(data->x[1]);		SWAP16(data->x[2]);
            SWAP16(data->y[1]);		SWAP16(data->y[2]);

            SWAP16(data->pitch[0]);		SWAP16(data->pitch[1]);
            SWAP32(data->offset[0]);	SWAP32(data->offset[1]);

            uint8_t* yuv_data = (uint8_t*) ((u32)vs->framebuffer
                    + data->offset[1]);

            set_fb_words((uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                    data->pitch[0]);

            yuv422_to_rgb_rect((int16_t)data->x[0], (int16_t)data->x[1],
                    (int16_t)data->y[1], (int16_t)data->x[2], (int16_t)data->y[2],
                    data->u8_user[GFXDATA_U8_YUV_VARIANT],
                    data->u8_user[GFXDATA_U8_COLORMODE],
                    data->pitch[1], yuv_data);
            break;
        }

        case OP_VIDEO_OVERLAY: {
            SWAP16(data->x[0]);		SWAP16(data->x[1]);		SWAP16(data->x[2]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);		SWAP16(data->y[2]);
            SWAP16(data->pitch[1]);
            SWAP16(data->user[0]);
            SWAP32(data->offset[1]);
            SWAP32(data->u32_user[2]);	SWAP32(data->u32_user[3]);
            /* u32_user[1] (color key) deliberately NOT swapped: it uses
             * the pen convention, see overlay_handle_op */

            overlay_handle_op(vs, data);
            break;
        }

        case OP_INVERTRECT:
            SWAP16(data->x[0]);		SWAP16(data->x[1]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);

            SWAP16(data->pitch[0]);
            SWAP32(data->offset[0]);

            set_fb_words((uint32_t*) ((u32)vs->framebuffer + data->offset[0]),
                    data->pitch[0]);
            invert_rect(data->x[0], data->y[0], data->x[1], data->y[1],
                    data->mask, data->u8_user[GFXDATA_U8_COLORMODE]);
            break;

        case OP_SPRITE_XY:
            SWAP16(data->x[0]);     SWAP16(data->y[0]);

            vs->sprite_x_base = (int16_t)data->x[0];
            vs->sprite_y_base = (int16_t)data->y[0];

            update_hw_sprite_pos();
            break;

        case OP_SPRITE_CLUT_BITMAP:
        case OP_SPRITE_BITMAP: {
            SWAP16(data->x[0]);		SWAP16(data->x[1]);
            SWAP16(data->y[0]);		SWAP16(data->y[1]);

            SWAP32(data->offset[1]);

            uint8_t* bmp_data;

            if (zdata == OP_SPRITE_BITMAP)
                bmp_data = (uint8_t*) ((u32)vs->framebuffer + data->offset[1]);
            else
                bmp_data = (uint8_t*) ((u32) ADDR_ADJ + data->offset[1]);

            clear_hw_sprite();

            int double_sprite = (data->x[1] >> 8) & 1;
            int hires_sprite = (data->y[1] >> 8) & 1;

            vs->sprite_x_offset = (int16_t)data->x[0];
            vs->sprite_y_offset = (int16_t)data->y[0];
            vs->sprite_width  = data->x[1];
            if (zdata == OP_SPRITE_CLUT_BITMAP) {
            	vs->sprite_x_offset = -(vs->sprite_x_offset);
            	vs->sprite_y_offset = -(vs->sprite_y_offset);
            }
            vs->sprite_height = data->y[1];

            if (zdata == OP_SPRITE_BITMAP) {
                update_hw_sprite(bmp_data, double_sprite, hires_sprite);
            }
            else {
                //printf("Making a %dx%d cursor (%i %i)\n", sprite_width, sprite_height, sprite_x_offset, sprite_y_offset);
                update_hw_sprite_clut(bmp_data, data->clut1,
                		vs->sprite_width, vs->sprite_height, data->u8offset);
            }
            update_hw_sprite_pos();
            break;
        }
        case OP_SPRITE_COLOR: {
            vs->sprite_colors[data->u8offset] = data->rgb[0];
            if (data->u8offset != 0 && vs->sprite_colors[data->u8offset] == 0xff00ff)
            	vs->sprite_colors[data->u8offset] = 0xfe00fe;
            break;
        }

        case OP_PAN:
            SWAP32(data->offset[0]);
            SWAP16(data->x[0]);
            SWAP16(data->y[0]);
            SWAP16(data->x[1]);

            vs->sprite_x_offset = (int16_t)data->x[0];
            vs->sprite_y_offset = (int16_t)data->y[0];

            vs->framebuffer_pan_width = data->x[1];
            u32 framebuffer_color_format = data->u8_user[GFXDATA_U8_COLORMODE];
            vs->framebuffer_pan_offset = data->offset[0] + (((int16_t)data->x[0]) << data->u8_user[GFXDATA_U8_COLORMODE]);
            vs->framebuffer_pan_offset += (((int16_t)data->y[0]) * (vs->framebuffer_pan_width << framebuffer_color_format));
            vs->host_pan_offset = vs->framebuffer_pan_offset;
            vs->host_pan_width = vs->framebuffer_pan_width;
            break;

        case OP_SET_SPLIT_POS:
            SWAP16(data->y[0]);
            SWAP32(data->offset[0]);
            vs->bgbuf_offset = data->offset[0];

            vs->split_request_pos = data->y[0];
            break;

        case OP_SET_PALETTE: {
            SWAP16(data->user[0]);
            SWAP16(data->user[1]);
            uint16_t start = data->user[0];
            uint16_t count = data->user[1];
            uint8_t secondary = data->u8_user[0];
            uint16_t op = secondary ? MNTVF_OP_PALETTE_HI : MNTVF_OP_PALETTE;

            if (count > 256) count = 256;

            for (uint16_t i = 0; i < count; i++) {
                uint32_t idx = (start + i) & 0xFF;
                uint32_t r = data->clut1[i * 3];
                uint32_t g = data->clut1[i * 3 + 1];
                uint32_t b = data->clut1[i * 3 + 2];
                uint32_t xrgb = (idx << 24) | (r << 16) | (g << 8) | b;
                video_formatter_write(xrgb, op);
                /* Shadow the primary CLUT so SDK_OP_QUERY_PALETTE has
                 * something to read: the hardware registers are write-only. */
                if (!secondary)
                    sdk_palette_set(idx, xrgb);
            }
            break;
        }

        default:
            break;
    }
}
