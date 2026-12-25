/* SPDX-License-Identifier: MIT
 * Included by Pixman after pixman-private.h. The caller passes rectangles
 * clipped by Pixman, with the operator already simplified for opaque inputs. */
#ifndef PINECONE_NATIVE_RASTER_H
#define PINECONE_NATIVE_RASTER_H
#include "raster-abi.h"
#include <unistd.h>

static int pc_raster_available;
static int pc_raster_nearest_available;
static int pc_raster_bilinear_available;

static inline uintptr_t pc_raster_tile(uintptr_t dst, uintptr_t src, uintptr_t mask,
                                       unsigned count, uintptr_t flags,
                                       size_t dst_pitch, size_t src_pitch, size_t mask_pitch)
{
    register uintptr_t x0 __asm__("x0") = dst;
    register uintptr_t x1 __asm__("x1") = src;
    register uintptr_t x2 __asm__("x2") = mask;
    register uintptr_t x3 __asm__("x3") = count;
    register uintptr_t x4 __asm__("x4") = flags;
    register uintptr_t x5 __asm__("x5") = dst_pitch;
    register uintptr_t x6 __asm__("x6") = src_pitch;
    register uintptr_t x7 __asm__("x7") = mask_pitch;
    register uintptr_t x8 __asm__("x8") = PC_RASTER_ABI;
    __asm__ volatile("svc %9" : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4),
                       "r"(x5), "r"(x6), "r"(x7), "r"(x8),
                       "i"(PC_RASTER_SVC) : "memory", "cc");
    return x0;
}

static void pc_raster_init(void)
{
    /* Older runtimes return ENOSYS. Full-system guests use the DRM bridge. */
    pc_raster_available = access("/.uml-lower", F_OK) == 0 &&
        access("/dev/ubda", F_OK) == 0 &&
        pc_raster_tile(0, 0, 0, 0, 0, 0, 0, 0) == PC_RASTER_ABI;
    pc_raster_nearest_available = pc_raster_available &&
        pc_raster_tile(0, 0, 0, 0, PC_RASTER_NEAREST, 0, 0, 0) == PC_RASTER_ABI;
    pc_raster_bilinear_available = pc_raster_available && BILINEAR_INTERPOLATION_BITS == 7 &&
        pc_raster_tile(0, 0, 0, 0, PC_RASTER_BILINEAR, 0, 0, 0) == PC_RASTER_ABI;
}

static int pc_raster_box(uintptr_t dst, size_t dst_pitch,
                         uintptr_t src, size_t src_pitch,
                         uintptr_t mask, size_t mask_pitch,
                         int width, int height, unsigned flags)
{
    size_t row_bytes = (size_t)width * 4;
    size_t last = (size_t)height - 1;
    uintptr_t dst_end;
    if (width < 16 || height <= 0 || (int64_t)width * height < 256 ||
        dst_pitch > UINT32_MAX || src_pitch > UINT32_MAX || mask_pitch > UINT32_MAX)
        return 0;

    /* Fall back before any writes if storage might alias across tiles.
     * Constant colors and constant opacity have a zero pitch. */
    if (dst_pitch < row_bytes || (src_pitch && src_pitch < row_bytes) ||
        (mask_pitch && mask_pitch < (size_t)width))
        return 0;
    dst_end = dst + last * dst_pitch + row_bytes;
    if ((src_pitch && src < dst_end && dst < src + last * src_pitch + row_bytes) ||
        (mask_pitch && mask < dst_end && dst < mask + last * mask_pitch + width))
        return 0;

    for (unsigned y = 0; y < (unsigned)height; ) {
        unsigned rows = (unsigned)height - y;
        if (rows > PC_RASTER_ROWS) rows = PC_RASTER_ROWS;
        for (unsigned x = 0; x < (unsigned)width; ) {
            unsigned count = (unsigned)width - x;
            if (count > PC_RASTER_MAX) count = PC_RASTER_MAX;
            pc_raster_tile(dst + (size_t)x * 4, src + (src_pitch ? (size_t)x * 4 : 0),
                           mask + (mask_pitch ? x : 0), count,
                           flags | ((uintptr_t)(rows - 1) << 32), dst_pitch, src_pitch, mask_pitch);
            x += count;
        }
        dst += dst_pitch * rows;
        src += src_pitch * rows;
        mask += mask_pitch * rows;
        y += rows;
    }
    return 1;
}

static int pc_raster_bits(const pixman_image_t *image, int x, int y,
                          int w, int h, int bytes, uintptr_t *address, size_t *pitch)
{
    if (image->type != BITS || !image->bits.bits || image->bits.rowstride <= 0 ||
        x < 0 || y < 0 || x > image->bits.width - w || y > image->bits.height - h)
        return 0;
    *pitch = (size_t)image->bits.rowstride * 4;
    *address = (uintptr_t)image->bits.bits + (size_t)y * *pitch + (size_t)x * bytes;
    return 1;
}

#include "pinecone-scale.h"

static int pc_raster_composite(const pixman_composite_info_t *info)
{
    const unsigned sampling = FAST_PATH_STANDARD_FLAGS | FAST_PATH_ID_TRANSFORM |
                              FAST_PATH_NEAREST_FILTER;
    const pixman_image_t *dest = info->dest_image, *source = info->src_image;
    const pixman_image_t *mask = info->mask_image;
    int w = info->width, h = info->height;
    uintptr_t dst, src = 0, alpha = 255;
    size_t dst_pitch, src_pitch = 0, mask_pitch = 0;
    unsigned flags = info->op == PIXMAN_OP_OVER ? PC_RASTER_OVER : 0;
    if (!pc_raster_available || w < 16 || h <= 0 ||
        (info->op != PIXMAN_OP_SRC && info->op != PIXMAN_OP_OVER && info->op != PIXMAN_OP_CLEAR) ||
        (info->dest_flags & FAST_PATH_STD_DEST_FLAGS) != FAST_PATH_STD_DEST_FLAGS ||
        !pc_raster_bits(dest, info->dest_x, info->dest_y, w, h, 4, &dst, &dst_pitch) ||
        (dest->bits.format != PIXMAN_a8r8g8b8 && dest->bits.format != PIXMAN_x8r8g8b8) ||
        dest->bits.dither != PIXMAN_DITHER_NONE)
        return 0;

    if (info->op == PIXMAN_OP_CLEAR) {
        flags = PC_RASTER_SOLID;
        mask = NULL;
    } else if (source->type == SOLID && !source->common.alpha_map) {
        flags |= PC_RASTER_SOLID;
        src = source->solid.color_32;
    } else {
        if (source->type != BITS)
            return 0;
        if (source->bits.format == PIXMAN_x8r8g8b8)
            flags |= PC_RASTER_XRGB;
        else if (source->bits.format != PIXMAN_a8r8g8b8)
            return 0;
        if ((info->src_flags & sampling) != sampling) {
            const unsigned scale = FAST_PATH_STANDARD_FLAGS | FAST_PATH_SCALE_TRANSFORM;
            if ((info->src_flags & scale) != scale ||
                !source->common.transform || !source->bits.bits || source->bits.rowstride <= 0 ||
                (mask && (mask->type != SOLID || mask->common.component_alpha || mask->common.alpha_map)))
                return 0;
            if ((info->src_flags & FAST_PATH_NEAREST_FILTER) && pc_raster_nearest_available)
                flags |= PC_RASTER_NEAREST;
            else if ((info->src_flags & FAST_PATH_BILINEAR_FILTER) && pc_raster_bilinear_available)
                flags |= PC_RASTER_BILINEAR;
            else
                return 0;
            return pc_raster_scale(dst, dst_pitch, (uintptr_t)source->bits.bits,
                                     (size_t)source->bits.rowstride * 4,
                                     source->bits.width, source->bits.height,
                                     info->src_x, info->src_y, w, h, source->common.transform,
                                     flags, mask ? mask->solid.color_32 >> 24 : 255);
        }
        if (!pc_raster_bits(source, info->src_x, info->src_y, w, h, 4, &src, &src_pitch))
            return 0;
    }

    if (mask) {
        if (mask->common.component_alpha || mask->common.alpha_map)
            return 0;
        if (mask->type == SOLID) {
            alpha = mask->solid.color_32 >> 24;
        } else {
            if ((info->mask_flags & sampling) != sampling ||
                !pc_raster_bits(mask, info->mask_x, info->mask_y, w, h, 1, &alpha, &mask_pitch) ||
                mask->bits.format != PIXMAN_a8)
                return 0;
            flags |= PC_RASTER_MASK;
        }
    }
    return pc_raster_box(dst, dst_pitch, src, src_pitch, alpha, mask_pitch, w, h, flags);
}

static int pc_raster_fill(uint32_t *bits, int stride, int bpp, int x, int y,
                          int width, int height, uint32_t filler)
{
    if (!pc_raster_available || !bits || bpp != 32 || x < 0 || y < 0 ||
        stride <= 0 || width <= 0 || x > stride - width)
        return 0;
    return pc_raster_box((uintptr_t)bits + ((size_t)y * stride + x) * 4,
                         (size_t)stride * 4, filler, 0, 255, 0, width, height, PC_RASTER_SOLID);
}
#endif
