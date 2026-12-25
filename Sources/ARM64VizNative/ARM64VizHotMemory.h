/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_HOT_MEMORY_H
#define ARM64VIZ_HOT_MEMORY_H
#include "ARM64VizSparseRAM.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Native-bound hit-only transfers. No callback, refill, guest fault, or output
 * mutation occurs on a miss. The owning execution gate and current RAM epoch
 * must protect the descriptor. Unaligned/cross-page accesses use the retained
 * instruction handler so its complete validation/fault ordering stays intact. */
int avz_native_sparse_ram_read_pair_hit(AVZNativeSparseRAM *, uint64_t address,
    uint8_t width, uint64_t *first, uint64_t *second);
int avz_native_sparse_ram_write_pair_hit(AVZNativeSparseRAM *, uint64_t address,
    uint8_t width, uint64_t first, uint64_t second);
/* Address arithmetic only; callers constrain extension to the architectural
 * register-offset memory encodings UXTW/UXTX/SXTW/SXTX. Invalid forms do not
 * change the output. Unsigned shifts preserve modulo-64-bit address arithmetic. */
static inline int avz_native_hot_register_offset(uint64_t value,
    uint8_t extension, uint8_t shift, uint64_t *offset) {
    if (!offset || shift >= 64)
        return 0;
    switch (extension) {
    case 2: value &= UINT64_C(0xffffffff); break;
    case 3: case 7: break;
    case 6:
        value &= UINT64_C(0xffffffff);
        if (value & UINT64_C(0x80000000))
            value |= UINT64_C(0xffffffff00000000);
        break;
    default: return 0;
    }
    *offset = value << shift;
    return 1;
}
#ifdef __cplusplus
}
#endif
#endif
