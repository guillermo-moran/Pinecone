#ifndef ARM64VIZ_DEVICES_H
#define ARM64VIZ_DEVICES_H

#include <stddef.h>
#include <stdint.h>
#include "ARM64VizVirGL.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AVZFileBlockStorage AVZFileBlockStorage;

typedef struct {
    void *base;
    size_t length;
} AVZBlockIOSegment;

int64_t avz_block_io_preadv(
    int file_descriptor,
    const AVZBlockIOSegment *segments,
    size_t segment_count,
    uint64_t offset
);
int64_t avz_block_io_pwritev(
    int file_descriptor,
    const AVZBlockIOSegment *segments,
    size_t segment_count,
    uint64_t offset
);

AVZFileBlockStorage *avz_file_block_storage_open(
    const char *path,
    int32_t *error_code
);
void avz_file_block_storage_close(AVZFileBlockStorage *storage);
uint64_t avz_file_block_storage_size(
    const AVZFileBlockStorage *storage
);
int64_t avz_file_block_storage_readv(
    AVZFileBlockStorage *storage,
    const AVZBlockIOSegment *segments,
    size_t segment_count,
    uint64_t offset
);
int64_t avz_file_block_storage_writev(
    AVZFileBlockStorage *storage,
    const AVZBlockIOSegment *segments,
    size_t segment_count,
    uint64_t offset
);
int32_t avz_file_block_storage_zero(
    AVZFileBlockStorage *storage,
    uint64_t offset,
    uint64_t byte_count
);
int32_t avz_file_block_storage_flush(AVZFileBlockStorage *storage);

enum {
    AVZ_FRAMEBUFFER_MAX_DAMAGE_RECTS = 512
};

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} AVZFramebufferDamageRect;

typedef struct AVZFramebufferSurface AVZFramebufferSurface;

AVZFramebufferSurface *avz_framebuffer_surface_create(size_t byte_count);
void avz_framebuffer_surface_destroy(AVZFramebufferSurface *surface);
uint8_t *avz_framebuffer_surface_bytes(AVZFramebufferSurface *surface);
size_t avz_framebuffer_surface_byte_count(const AVZFramebufferSurface *surface);
size_t avz_framebuffer_surface_allocation_size(const AVZFramebufferSurface *surface);
void avz_framebuffer_surface_clear(AVZFramebufferSurface *surface);

int avz_framebuffer_normalize_bgra8(
    uint8_t *pixels,
    size_t stride,
    size_t width,
    size_t height,
    uint32_t format
);

int avz_framebuffer_copy_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t width,
    size_t height
);

int avz_framebuffer_source_over_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t width,
    size_t height
);

int avz_framebuffer_scale_copy_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    size_t source_width,
    size_t source_height,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t destination_width,
    size_t destination_height
);

int avz_framebuffer_scale_source_over_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    size_t source_width,
    size_t source_height,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t destination_width,
    size_t destination_height
);

int avz_framebuffer_bilinear_scale_copy_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    size_t source_width,
    size_t source_height,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t destination_width,
    size_t destination_height
);

int avz_framebuffer_bilinear_scale_source_over_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    size_t source_width,
    size_t source_height,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t destination_width,
    size_t destination_height
);

int avz_framebuffer_fill_bgra8(
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t width,
    size_t height,
    uint32_t premultiplied_bgra
);

int avz_framebuffer_fill_over_bgra8(
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t width,
    size_t height,
    uint32_t premultiplied_bgra
);

int avz_framebuffer_masked_composite_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    size_t source_width,
    size_t source_height,
    const uint8_t *mask,
    size_t mask_stride,
    uint8_t solid_mask_alpha,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t destination_width,
    size_t destination_height,
    uint32_t premultiplied_bgra,
    uint32_t operation,
    int bilinear_filtering
);

int avz_framebuffer_composite_bgra8(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    size_t source_width,
    size_t source_height,
    const uint8_t *mask,
    size_t mask_stride,
    uint8_t solid_mask_alpha,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t destination_width,
    size_t destination_height,
    uint32_t premultiplied_bgra,
    uint32_t blend_operator,
    int source_is_solid,
    int bilinear_filtering,
    int component_alpha_mask,
    int mask_is_packed_a8,
    int source_is_packed_a8,
    int destination_is_packed_a8
);

size_t avz_framebuffer_commit_dirty_tiles(
    const uint8_t *source,
    size_t source_stride,
    size_t source_x,
    size_t source_y,
    uint8_t *destination,
    size_t destination_stride,
    size_t destination_x,
    size_t destination_y,
    size_t width,
    size_t height,
    size_t tile_width,
    size_t tile_height,
    AVZFramebufferDamageRect *damage_rects,
    size_t damage_capacity,
    size_t *changed_byte_count
);

#ifdef __cplusplus
}
#endif

#endif
