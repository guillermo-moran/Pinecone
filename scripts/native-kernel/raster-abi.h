/* SPDX-License-Identifier: MIT */
#ifndef PINECONE_RASTER_ABI_H
#define PINECONE_RASTER_ABI_H

/* Private AArch64 EL0 operation. One synchronous, restartable tile.
 * X0 destination, X1 source address or ARGB color, X2 A8 address or
 * constant opacity, X3 width, X4 flags | ((rows - 1) << 32),
 * X5/X6/X7 destination/source/mask pitch in bytes, X8 versioned signature.
 * A zero-length probe returns the signature in X0 without touching memory.
 * All addresses are guest virtual addresses. */
#define PC_RASTER_SVC 0x5043
#define PC_RASTER_ABI 0x50495802u
#define PC_RASTER_MAX 1024u
#define PC_RASTER_ROWS 16u
#define PC_RASTER_SOLID 1u
#define PC_RASTER_MASK 2u
#define PC_RASTER_OVER 4u
#define PC_RASTER_XRGB 8u
/* Probe separately with zero width and one filter flag. Older hosts reject it.
 * X1 points to the first sampled pixel. X2 holds opacity in bits 0..7
 * and the 16-bit fractional x/y phases in bits 16..31 and 32..47.
 * X7 holds unsigned 16.16 x/y steps in its low/high halves. */
#define PC_RASTER_NEAREST 16u
#define PC_RASTER_BILINEAR 32u
#define PC_RASTER_FLAGS (PC_RASTER_SOLID | PC_RASTER_MASK | PC_RASTER_OVER | PC_RASTER_XRGB | PC_RASTER_NEAREST | PC_RASTER_BILINEAR)

#endif
