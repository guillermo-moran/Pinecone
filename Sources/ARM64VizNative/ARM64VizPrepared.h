#ifndef ARM64VIZ_PREPARED_H
#define ARM64VIZ_PREPARED_H

#include "ARM64VizNative.h"

/* Private preparation of cached C operands, never public/raw decoder output.
 * ADD/SUB immediate does not use width or immediate2 architecturally. Keep
 * kind/flags/bits unchanged for semantic recognizers and diagnostics. */
#define AVZ_PREPARED_ARITHMETIC UINT8_C(0x80)
static inline void avz_native_prepare_instruction(AVZNativeInstruction *op) {
    if (op->kind == AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE &&
        op->flags < 2 && op->rn < 31 && op->rd < 31 &&
        (op->bits == 32 || op->bits == 64)) {
        op->width = AVZ_PREPARED_ARITHMETIC | (op->bits == 32);
        op->immediate2 = op->flags ? -op->immediate : op->immediate;
    }
}

#ifdef __cplusplus
extern "C" {
#endif
/* Private benchmark diagnostic: changes clear the cache and retire old traces. */
void avz_native_block_cache_set_prepared_handlers(AVZNativeBlockCache *cache, int enabled);
int avz_native_block_cache_prepared_handlers_enabled(const AVZNativeBlockCache *cache);
#ifdef __cplusplus
}
#endif
#endif
