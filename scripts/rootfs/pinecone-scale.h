/* SPDX-License-Identifier: MIT */
#ifndef PINECONE_SCALE_H
#define PINECONE_SCALE_H

/* Use Pixman's transformed pixel center and nearest-neighbor tie rule.
 * Each tile carries the fractional phases left over from the original
 * rectangle, including when the damage region starts mid-surface. */
static int pc_raster_scale(uintptr_t dst, size_t dst_pitch, uintptr_t src, size_t pitch,
                           int width, int height, int src_x, int src_y, int w, int h,
                           const pixman_transform_t *transform, unsigned flags, uint8_t opacity)
{
    const int extra = (flags & PC_RASTER_BILINEAR) != 0;
    const int bias = extra ? pixman_fixed_1 / 2 : pixman_fixed_e;
    const int32_t dx = transform->matrix[0][0], dy = transform->matrix[1][1];
    pixman_vector_t v;
    int64_t x0, y0, x1, y1;
    int cols, rows;
    uint64_t steps;
    if (src_x < INT16_MIN || src_x > INT16_MAX || src_y < INT16_MIN || src_y > INT16_MAX ||
        w <= 0 || w > (int)PC_RASTER_MAX || h <= 0 || (int64_t)w * h < 256 ||
        dst_pitch < (size_t)w * 4 || dst_pitch > UINT32_MAX ||
        pitch < (size_t)width * 4 || pitch > UINT32_MAX)
        return 0;

    v.vector[0] = src_x * pixman_fixed_1 + pixman_fixed_1 / 2;
    v.vector[1] = src_y * pixman_fixed_1 + pixman_fixed_1 / 2;
    v.vector[2] = pixman_fixed_1;
    if (dx <= 0 || dy <= 0 || !pixman_transform_point_3d(transform, &v) ||
        v.vector[0] < bias || v.vector[1] < bias)
        return 0;

    x0 = v.vector[0] - bias;
    y0 = v.vector[1] - bias;
    x1 = x0 + (int64_t)(w - 1) * dx;
    y1 = y0 + (int64_t)(h - 1) * dy;
    if (x1 > INT32_MAX || y1 > INT32_MAX)
        return 0;
    /* Leave edge extension to Pixman when a bilinear tap would
     * sample outside the image. */
    cols = (x1 >> 16) - (x0 >> 16) + 1 + extra;
    rows = (y1 >> 16) - (y0 >> 16) + 1 + extra;
    if (cols > (int)PC_RASTER_MAX || (x1 >> 16) + extra >= width || (y1 >> 16) + extra >= height)
        return 0;
    src += (y0 >> 16) * pitch + (x0 >> 16) * 4;

    /* Reject aliasing across tiles before modifying even the first row. */
    if (src < dst + (h - 1) * dst_pitch + w * 4 &&
        dst < src + (rows - 1) * pitch + cols * 4)
        return 0;

    steps = ((uint64_t)dy << 32) | (uint32_t)dx;
    for (int y = 0; y < h; ) {
        unsigned n = h - y;
        const uint64_t sy = (y0 & 0xffff) + (uint64_t)y * dy;
        const uint64_t phases = ((sy & 0xffff) << 32) | ((x0 & 0xffff) << 16);
        if (n > PC_RASTER_ROWS) n = PC_RASTER_ROWS;
        pc_raster_tile(dst + y * dst_pitch, src + (sy >> 16) * pitch,
                       phases | opacity, w, flags |
                       ((uint64_t)(n - 1) << 32), dst_pitch, pitch, steps);
        y += n;
    }
    return 1;
}

#endif
