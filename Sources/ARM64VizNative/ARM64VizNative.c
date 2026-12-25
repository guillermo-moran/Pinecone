#include "ARM64VizCompactInternal.h"
#include "ARM64VizNativeGuard.h"
#include "ARM64VizHotMemory.h"
#include "ARM64VizFixedLoop.h"
#include "ARM64VizFixedLoop.inc"
#include "ARM64VizBlockStorage.h"
#include "ARM64VizNative.h"
#include "ARM64VizPrepared.h"
#include "ARM64VizCrypto.h"
#include "ARM64VizGuestMemoryInternal.h"

#include "ace/ace_plan.h"
_Static_assert(ACE_TOKEN_COUNT < 128, "ACE dictionary must fit per-token counters");
#include <stdio.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

/* Native-kernel embeddings may explicitly bind the host FP environment.
 * Full-system/default callers keep their existing software state semantics. */
static uint64_t avz_native_cpu_fpsr(const AVZNativeCPU *cpu) {
    if (!cpu->native_fp_environment) return cpu->fpsr;
    uint64_t native = 0;
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, fpsr" : "=r"(native) :: "memory");
#endif
    return (cpu->fpsr | native) & AVZ_NATIVE_FPSR_ENVIRONMENT_MASK;
}

static void avz_native_cpu_write_fpcr(AVZNativeCPU *cpu, uint64_t value) {
    if (cpu->native_fp_environment) {
        value &= AVZ_NATIVE_FPCR_ENVIRONMENT_MASK;
#if defined(__aarch64__)
        __asm__ volatile("msr fpcr, %0\n\tisb" :: "r"(value) : "memory");
#endif
    }
    cpu->fpcr = value;
}

static void avz_native_cpu_write_fpsr(AVZNativeCPU *cpu, uint64_t value) {
    if (cpu->native_fp_environment) {
        value &= AVZ_NATIVE_FPSR_ENVIRONMENT_MASK;
#if defined(__aarch64__)
        __asm__ volatile("msr fpsr, %0" :: "r"(value) : "memory");
#endif
    }
    cpu->fpsr = value;
}

static uint64_t mask_for_bits(unsigned bits) {
    if (bits == 0u) {
        return 0;
    }
    return bits >= 64u ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
}

static uint64_t sign_bit_for_bits(unsigned bits) {
    if (bits == 0u) {
        return 0;
    }
    return UINT64_C(1) << ((bits >= 64u ? 64u : bits) - 1u);
}

static int64_t sign_extend_u64(uint64_t value, unsigned bits) {
    if (bits == 0u) {
        return 0;
    }
    if (bits >= 64u) {
        return (int64_t)value;
    }
    uint64_t sign_bit = sign_bit_for_bits(bits);
    uint64_t mask = mask_for_bits(bits);
    uint64_t extended = (value & mask) ^ sign_bit;
    return (int64_t)(extended - sign_bit);
}

static int64_t decode_scaled_signed_immediate(
    uint64_t encoded,
    unsigned bits,
    int64_t scale
) {
    return sign_extend_u64(encoded, bits) * scale;
}

static uint64_t add_signed_offset(uint64_t base, int64_t offset) {
    return base + (uint64_t)offset;
}

static uint64_t read_register(const AVZNativeCPU *cpu, unsigned index) {
    return index == 31 ? 0 : cpu->x[index];
}

static uint8_t popcount_u8(uint8_t value) {
    value = (uint8_t)(value - ((value >> 1) & 0x55u));
    value = (uint8_t)((value & 0x33u) + ((value >> 2) & 0x33u));
    return (uint8_t)((value + (value >> 4)) & 0x0fu);
}

static uint64_t read_base_register(const AVZNativeCPU *cpu, unsigned index) {
    return index == 31 ? cpu->sp : cpu->x[index];
}

static void write_register(AVZNativeCPU *cpu, unsigned index, uint64_t value) {
    if (index != 31) {
        cpu->x[index] = value;
    }
}

static void write_base_register(AVZNativeCPU *cpu, unsigned index, uint64_t value) {
    if (index == 31) {
        cpu->sp = value;
    } else {
        cpu->x[index] = value;
    }
}

static void clear_exclusive_reservation(AVZNativeCPU *cpu) {
    cpu->exclusive_address = 0;
    cpu->exclusive_generation = 0;
    cpu->exclusive_size = 0;
    cpu->exclusive_valid = 0;
}

enum {
    AVZ_NATIVE_MEMORY_DISPATCH_FAILED = 0,
    /* A callback or miss path may have changed code or translation state. */
    AVZ_NATIVE_MEMORY_DISPATCH_CALLBACK_REQUIRED = 1,
    /* Direct, observer-free RAM read; no external code ran. */
    AVZ_NATIVE_MEMORY_DISPATCH_HOT_RAM = 2
};

#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline int avz_native_dispatch_memory_read(
    AVZNativeMemoryReadCallback read_memory,
    int uses_fast_memory_context,
    void *memory_context,
    uint64_t address,
    uint8_t width,
    uint64_t *value
) {
    if (__builtin_expect(uses_fast_memory_context != 0, 1)) {
        if (avz_native_fast_memory_try_read_hot(
                memory_context, address, width, value)) {
            return AVZ_NATIVE_MEMORY_DISPATCH_HOT_RAM;
        }
        return avz_native_fast_memory_read(
            memory_context, address, width, value)
            ? AVZ_NATIVE_MEMORY_DISPATCH_CALLBACK_REQUIRED
            : AVZ_NATIVE_MEMORY_DISPATCH_FAILED;
    }
    return read_memory != NULL &&
        read_memory(memory_context, address, width, value)
        ? AVZ_NATIVE_MEMORY_DISPATCH_CALLBACK_REQUIRED
        : AVZ_NATIVE_MEMORY_DISPATCH_FAILED;
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline int avz_native_dispatch_memory_write(
    AVZNativeMemoryWriteCallback write_memory,
    int uses_fast_memory_context,
    void *memory_context,
    uint64_t address,
    uint8_t width,
    uint64_t value
) {
    if (__builtin_expect(uses_fast_memory_context != 0, 1)) {
        if (avz_native_fast_memory_try_write_hot(
                memory_context, address, width, value)) {
            return 1;
        }
        return avz_native_fast_memory_write(
            memory_context, address, width, value);
    }
    return write_memory != NULL &&
        write_memory(memory_context, address, width, value);
}

static uint64_t read_vector_element(const AVZNativeCPU *cpu, unsigned vector, unsigned lane, unsigned element_bits) {
    unsigned bit_offset = lane * element_bits;
    uint64_t lane_mask = mask_for_bits(element_bits);
    if (bit_offset < 64) {
        return (cpu->v[vector].low >> bit_offset) & lane_mask;
    }
    return (cpu->v[vector].high >> (bit_offset - 64)) & lane_mask;
}

static uint32_t fp16_to_fp32_bits(uint16_t source) {
    uint32_t sign = ((uint32_t)source & UINT32_C(0x8000)) << 16;
    uint32_t exponent = ((uint32_t)source >> 10) & UINT32_C(0x1f);
    uint32_t fraction = (uint32_t)source & UINT32_C(0x03ff);

    if (exponent == 0) {
        if (fraction == 0) {
            return sign;
        }
        int unbiased_exponent = -14;
        while ((fraction & UINT32_C(0x0400)) == 0) {
            fraction <<= 1;
            unbiased_exponent--;
        }
        fraction &= UINT32_C(0x03ff);
        return sign |
            ((uint32_t)(unbiased_exponent + 127) << 23) |
            (fraction << 13);
    }
    if (exponent == UINT32_C(0x1f)) {
        return sign | UINT32_C(0x7f800000) | (fraction << 13);
    }
    return sign | ((exponent + UINT32_C(112)) << 23) | (fraction << 13);
}

static uint16_t fp32_to_fp16_bits(uint32_t source) {
    uint16_t sign = (uint16_t)((source >> 16) & UINT32_C(0x8000));
    uint32_t exponent = (source >> 23) & UINT32_C(0xff);
    uint32_t fraction = source & UINT32_C(0x007fffff);

    if (exponent == UINT32_C(0xff)) {
        if (fraction == 0u) {
            return (uint16_t)(sign | UINT16_C(0x7c00));
        }
        uint16_t payload = (uint16_t)(fraction >> 13);
        return (uint16_t)(sign | UINT16_C(0x7c00) |
            (payload != 0u ? payload : UINT16_C(1)));
    }
    if (exponent == 0u) {
        return sign;
    }

    int unbiased_exponent = (int)exponent - 127;
    if (unbiased_exponent > 15) {
        return (uint16_t)(sign | UINT16_C(0x7c00));
    }
    if (unbiased_exponent >= -14) {
        uint32_t half_exponent = (uint32_t)(unbiased_exponent + 15);
        uint32_t half_fraction = fraction >> 13;
        uint32_t remainder = fraction & UINT32_C(0x1fff);
        if (remainder > UINT32_C(0x1000) ||
            (remainder == UINT32_C(0x1000) && (half_fraction & 1u) != 0u)) {
            half_fraction++;
            if (half_fraction == UINT32_C(0x0400)) {
                half_fraction = 0;
                half_exponent++;
                if (half_exponent >= UINT32_C(0x1f)) {
                    return (uint16_t)(sign | UINT16_C(0x7c00));
                }
            }
        }
        return (uint16_t)(sign | (uint16_t)(half_exponent << 10) |
            (uint16_t)half_fraction);
    }

    uint32_t significand = fraction | UINT32_C(0x00800000);
    unsigned shift = (unsigned)(-14 - unbiased_exponent) + 13u;
    if (shift >= 32u) {
        return sign;
    }
    uint32_t half_fraction = significand >> shift;
    uint32_t remainder_mask = (UINT32_C(1) << shift) - 1u;
    uint32_t remainder = significand & remainder_mask;
    uint32_t halfway = UINT32_C(1) << (shift - 1u);
    if (remainder > halfway ||
        (remainder == halfway && (half_fraction & 1u) != 0u)) {
        half_fraction++;
    }
    return (uint16_t)(sign | (uint16_t)half_fraction);
}

static uint64_t vector_element_to_general(
    const AVZNativeCPU *cpu, const AVZNativeInstruction *instruction
) {
    uint64_t value = read_vector_element(
        cpu, instruction->rn, instruction->condition, instruction->bits);
    if ((instruction->flags & 1u) != 0u) {
        value = (uint64_t)sign_extend_u64(value, instruction->bits);
        if ((instruction->flags & 2u) == 0u) {
            value &= UINT64_C(0xffffffff);
        }
    }
    return value;
}

static void write_vector_element(
    AVZNativeVectorRegister *vector,
    unsigned lane,
    unsigned element_bits,
    uint64_t value
) {
    unsigned bit_offset = lane * element_bits;
    uint64_t lane_mask = mask_for_bits(element_bits);
    uint64_t masked_value = value & lane_mask;

    if (bit_offset < 64) {
        uint64_t shifted_mask = lane_mask << bit_offset;
        vector->low = (vector->low & ~shifted_mask) | (masked_value << bit_offset);
    } else {
        unsigned high_offset = bit_offset - 64;
        uint64_t shifted_mask = lane_mask << high_offset;
        vector->high = (vector->high & ~shifted_mask) | (masked_value << high_offset);
    }
}

static void carryless_multiply_u64(
    uint64_t lhs,
    uint64_t rhs,
    uint64_t *low_out,
    uint64_t *high_out
) {
    uint64_t low = 0;
    uint64_t high = 0;
    for (unsigned bit = 0; bit < 64u; bit++) {
        if (((rhs >> bit) & 1u) == 0u) {
            continue;
        }
        low ^= lhs << bit;
        if (bit != 0u) {
            high ^= lhs >> (64u - bit);
        }
    }
    *low_out = low;
    *high_out = high;
}

static int execute_simd_sha256(AVZNativeCPU *cpu, const AVZNativeInstruction *instruction) {
    if (instruction->flags > 3u) return 0;
    uint32_t dst[4], n[4], m[4];
    memcpy(dst, &cpu->v[instruction->rd], 16);
    memcpy(n, &cpu->v[instruction->rn], 16);
    memcpy(m, &cpu->v[instruction->rm], 16);
    avz_sha256(dst, n, m, instruction->flags);
    memcpy(&cpu->v[instruction->rd], dst, 16);
    return 1;
}

static int execute_simd_polynomial_multiply(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    if ((instruction->flags & 32u) == 0u ||
        (instruction->bits != 8u && instruction->bits != 64u)) {
        return 0;
    }

    unsigned source_bits = instruction->bits;
    unsigned source_lane_base = (instruction->flags & 1u) != 0u
        ? 64u / source_bits
        : 0u;
    if (source_bits == 64u) {
        uint64_t low;
        uint64_t high;
        carryless_multiply_u64(
            read_vector_element(cpu, instruction->rn, source_lane_base, 64u),
            read_vector_element(cpu, instruction->rm, source_lane_base, 64u),
            &low,
            &high
        );
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){low, high};
        return 1;
    }

    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < 8u; lane++) {
        uint64_t low;
        uint64_t high;
        carryless_multiply_u64(
            read_vector_element(cpu, instruction->rn, source_lane_base + lane, 8u),
            read_vector_element(cpu, instruction->rm, source_lane_base + lane, 8u),
            &low,
            &high
        );
        write_vector_element(&result, lane, 16u, low);
    }
    cpu->v[instruction->rd] = result;
    return 1;
}

#if defined(__aarch64__) && defined(__ARM_NEON)
static int pack_four_interleaved_vectors_neon(
    const AVZNativeVectorRegister *vectors,
    unsigned vector_bytes,
    unsigned element_bytes,
    uint8_t *destination
) {
    if (vector_bytes == 8) {
        switch (element_bytes) {
        case 1: {
            uint8x8x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1_u8((const uint8_t *)&vectors[index]);
            }
            vst4_u8(destination, value);
            return 1;
        }
        case 2: {
            uint16x4x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1_u16((const uint16_t *)&vectors[index]);
            }
            vst4_u16((uint16_t *)destination, value);
            return 1;
        }
        case 4: {
            uint32x2x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1_u32((const uint32_t *)&vectors[index]);
            }
            vst4_u32((uint32_t *)destination, value);
            return 1;
        }
        case 8: {
            uint64x1x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1_u64((const uint64_t *)&vectors[index]);
            }
            vst4_u64((uint64_t *)destination, value);
            return 1;
        }
        default:
            return 0;
        }
    }

    if (vector_bytes == 16) {
        switch (element_bytes) {
        case 1: {
            uint8x16x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1q_u8((const uint8_t *)&vectors[index]);
            }
            vst4q_u8(destination, value);
            return 1;
        }
        case 2: {
            uint16x8x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1q_u16((const uint16_t *)&vectors[index]);
            }
            vst4q_u16((uint16_t *)destination, value);
            return 1;
        }
        case 4: {
            uint32x4x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1q_u32((const uint32_t *)&vectors[index]);
            }
            vst4q_u32((uint32_t *)destination, value);
            return 1;
        }
        case 8: {
            uint64x2x4_t value;
            for (unsigned index = 0; index < 4; index++) {
                value.val[index] = vld1q_u64((const uint64_t *)&vectors[index]);
            }
            vst4q_u64((uint64_t *)destination, value);
            return 1;
        }
        default:
            return 0;
        }
    }

    return 0;
}

static int unpack_four_interleaved_vectors_neon(
    const uint8_t *source,
    unsigned vector_bytes,
    unsigned element_bytes,
    AVZNativeVectorRegister *vectors
) {
    if (vector_bytes == 8) {
        switch (element_bytes) {
        case 1: {
            uint8x8x4_t value = vld4_u8(source);
            for (unsigned index = 0; index < 4; index++) {
                vst1_u8((uint8_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        case 2: {
            uint16x4x4_t value = vld4_u16((const uint16_t *)source);
            for (unsigned index = 0; index < 4; index++) {
                vst1_u16((uint16_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        case 4: {
            uint32x2x4_t value = vld4_u32((const uint32_t *)source);
            for (unsigned index = 0; index < 4; index++) {
                vst1_u32((uint32_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        case 8: {
            uint64x1x4_t value = vld4_u64((const uint64_t *)source);
            for (unsigned index = 0; index < 4; index++) {
                vst1_u64((uint64_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        default:
            return 0;
        }
    }

    if (vector_bytes == 16) {
        switch (element_bytes) {
        case 1: {
            uint8x16x4_t value = vld4q_u8(source);
            for (unsigned index = 0; index < 4; index++) {
                vst1q_u8((uint8_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        case 2: {
            uint16x8x4_t value = vld4q_u16((const uint16_t *)source);
            for (unsigned index = 0; index < 4; index++) {
                vst1q_u16((uint16_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        case 4: {
            uint32x4x4_t value = vld4q_u32((const uint32_t *)source);
            for (unsigned index = 0; index < 4; index++) {
                vst1q_u32((uint32_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        case 8: {
            uint64x2x4_t value = vld4q_u64((const uint64_t *)source);
            for (unsigned index = 0; index < 4; index++) {
                vst1q_u64((uint64_t *)&vectors[index], value.val[index]);
            }
            return 1;
        }
        default:
            return 0;
        }
    }

    return 0;
}
#endif

static int pack_interleaved_vectors(
    const AVZNativeVectorRegister *vectors,
    unsigned register_count,
    unsigned lane_count,
    unsigned element_bytes,
    uint8_t *destination
) {
    if (vectors == NULL || destination == NULL || register_count == 0 ||
        register_count > 4 || lane_count == 0 ||
        (element_bytes != 1 && element_bytes != 2 &&
         element_bytes != 4 && element_bytes != 8)) {
        return 0;
    }

#if defined(__aarch64__) && defined(__ARM_NEON)
    if (register_count == 4 &&
        pack_four_interleaved_vectors_neon(
            vectors,
            lane_count * element_bytes,
            element_bytes,
            destination
        )) {
        return 1;
    }
#endif

    for (unsigned lane = 0; lane < lane_count; lane++) {
        for (unsigned structure = 0; structure < register_count; structure++) {
            const uint8_t *source =
                (const uint8_t *)&vectors[structure] + lane * element_bytes;
            uint8_t *output = destination +
                ((size_t)lane * register_count + structure) * element_bytes;
            switch (element_bytes) {
            case 1:
                output[0] = source[0];
                break;
            case 2:
                memcpy(output, source, 2);
                break;
            case 4:
                memcpy(output, source, 4);
                break;
            case 8:
                memcpy(output, source, 8);
                break;
            default:
                return 0;
            }
        }
    }
    return 1;
}

static int unpack_interleaved_vectors(
    const uint8_t *source,
    unsigned register_count,
    unsigned lane_count,
    unsigned element_bytes,
    AVZNativeVectorRegister *vectors
) {
    if (source == NULL || vectors == NULL || register_count == 0 ||
        register_count > 4 || lane_count == 0 ||
        (element_bytes != 1 && element_bytes != 2 &&
         element_bytes != 4 && element_bytes != 8)) {
        return 0;
    }

#if defined(__aarch64__) && defined(__ARM_NEON)
    if (register_count == 4 &&
        unpack_four_interleaved_vectors_neon(
            source,
            lane_count * element_bytes,
            element_bytes,
            vectors
        )) {
        return 1;
    }
#endif

    for (unsigned lane = 0; lane < lane_count; lane++) {
        for (unsigned structure = 0; structure < register_count; structure++) {
            const uint8_t *input = source +
                ((size_t)lane * register_count + structure) * element_bytes;
            uint8_t *destination =
                (uint8_t *)&vectors[structure] + lane * element_bytes;
            switch (element_bytes) {
            case 1:
                destination[0] = input[0];
                break;
            case 2:
                memcpy(destination, input, 2);
                break;
            case 4:
                memcpy(destination, input, 4);
                break;
            case 8:
                memcpy(destination, input, 8);
                break;
            default:
                return 0;
            }
        }
    }
    return 1;
}

#if defined(__aarch64__) && defined(__ARM_NEON)
static int execute_simd_multiply_long_neon(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    unsigned element_bits = instruction->bits;
    int same_width = (instruction->flags & 4u) != 0u;
    int by_element = (instruction->flags & 64u) != 0u;

    if (same_width) {
        unsigned vector_bits = (instruction->flags & 8u) != 0u ? 128u : 64u;
        unsigned operation = (instruction->flags >> 4) & 3u;
        AVZNativeVectorRegister result = {0, 0};

        switch (element_bits) {
        case 8: {
            uint8x16_t lhs = vld1q_u8((const uint8_t *)&cpu->v[instruction->rn]);
            uint8x16_t rhs = by_element
                ? vdupq_n_u8((uint8_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 8
                ))
                : vld1q_u8((const uint8_t *)&cpu->v[instruction->rm]);
            uint8x16_t product = vmulq_u8(lhs, rhs);
            if (operation != 0u) {
                uint8x16_t accumulator = vld1q_u8(
                    (const uint8_t *)&cpu->v[instruction->rd]
                );
                product = operation == 1u
                    ? vaddq_u8(accumulator, product)
                    : vsubq_u8(accumulator, product);
            }
            vst1q_u8((uint8_t *)&result, product);
            break;
        }
        case 16: {
            uint16x8_t lhs = vld1q_u16((const uint16_t *)&cpu->v[instruction->rn]);
            uint16x8_t rhs = by_element
                ? vdupq_n_u16((uint16_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 16
                ))
                : vld1q_u16((const uint16_t *)&cpu->v[instruction->rm]);
            uint16x8_t product = vmulq_u16(lhs, rhs);
            if (operation != 0u) {
                uint16x8_t accumulator = vld1q_u16(
                    (const uint16_t *)&cpu->v[instruction->rd]
                );
                product = operation == 1u
                    ? vaddq_u16(accumulator, product)
                    : vsubq_u16(accumulator, product);
            }
            vst1q_u16((uint16_t *)&result, product);
            break;
        }
        case 32: {
            uint32x4_t lhs = vld1q_u32((const uint32_t *)&cpu->v[instruction->rn]);
            uint32x4_t rhs = by_element
                ? vdupq_n_u32((uint32_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 32
                ))
                : vld1q_u32((const uint32_t *)&cpu->v[instruction->rm]);
            uint32x4_t product = vmulq_u32(lhs, rhs);
            if (operation != 0u) {
                uint32x4_t accumulator = vld1q_u32(
                    (const uint32_t *)&cpu->v[instruction->rd]
                );
                product = operation == 1u
                    ? vaddq_u32(accumulator, product)
                    : vsubq_u32(accumulator, product);
            }
            vst1q_u32((uint32_t *)&result, product);
            break;
        }
        default:
            return 0;
        }

        if (vector_bits == 64u) {
            result.high = 0;
        }
        cpu->v[instruction->rd] = result;
        return 1;
    }

    unsigned source_lane_base =
        (instruction->flags & 1u) != 0u ? 64u / element_bits : 0u;
    int is_unsigned = (instruction->flags & 2u) != 0u;
    int accumulates = (instruction->flags & 8u) != 0u;
    int subtracts = (instruction->flags & 16u) != 0u;

    switch (element_bits) {
    case 8: {
        uint8x16_t lhs_full = vld1q_u8(
            (const uint8_t *)&cpu->v[instruction->rn]
        );
        uint8x8_t lhs = source_lane_base != 0u
            ? vget_high_u8(lhs_full)
            : vget_low_u8(lhs_full);
        uint16x8_t product;
        if (is_unsigned) {
            uint8x8_t rhs = by_element
                ? vdup_n_u8((uint8_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 8
                ))
                : (source_lane_base != 0u
                    ? vget_high_u8(vld1q_u8((const uint8_t *)&cpu->v[instruction->rm]))
                    : vget_low_u8(vld1q_u8((const uint8_t *)&cpu->v[instruction->rm])));
            product = vmull_u8(lhs, rhs);
        } else {
            int8x8_t rhs = by_element
                ? vdup_n_s8((int8_t)sign_extend_u64(
                    read_vector_element(
                        cpu, instruction->rm, instruction->condition, 8
                    ),
                    8
                ))
                : (source_lane_base != 0u
                    ? vget_high_s8(vld1q_s8((const int8_t *)&cpu->v[instruction->rm]))
                    : vget_low_s8(vld1q_s8((const int8_t *)&cpu->v[instruction->rm])));
            product = vreinterpretq_u16_s16(vmull_s8(vreinterpret_s8_u8(lhs), rhs));
        }
        if (accumulates) {
            uint16x8_t accumulator = vld1q_u16(
                (const uint16_t *)&cpu->v[instruction->rd]
            );
            product = subtracts
                ? vsubq_u16(accumulator, product)
                : vaddq_u16(accumulator, product);
        }
        vst1q_u16((uint16_t *)&cpu->v[instruction->rd], product);
        return 1;
    }
    case 16: {
        uint16x8_t lhs_full = vld1q_u16(
            (const uint16_t *)&cpu->v[instruction->rn]
        );
        uint16x4_t lhs = source_lane_base != 0u
            ? vget_high_u16(lhs_full)
            : vget_low_u16(lhs_full);
        uint32x4_t product;
        if (is_unsigned) {
            uint16x4_t rhs = by_element
                ? vdup_n_u16((uint16_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 16
                ))
                : (source_lane_base != 0u
                    ? vget_high_u16(vld1q_u16((const uint16_t *)&cpu->v[instruction->rm]))
                    : vget_low_u16(vld1q_u16((const uint16_t *)&cpu->v[instruction->rm])));
            product = vmull_u16(lhs, rhs);
        } else {
            int16x4_t rhs = by_element
                ? vdup_n_s16((int16_t)sign_extend_u64(
                    read_vector_element(
                        cpu, instruction->rm, instruction->condition, 16
                    ),
                    16
                ))
                : (source_lane_base != 0u
                    ? vget_high_s16(vld1q_s16((const int16_t *)&cpu->v[instruction->rm]))
                    : vget_low_s16(vld1q_s16((const int16_t *)&cpu->v[instruction->rm])));
            product = vreinterpretq_u32_s32(vmull_s16(vreinterpret_s16_u16(lhs), rhs));
        }
        if (accumulates) {
            uint32x4_t accumulator = vld1q_u32(
                (const uint32_t *)&cpu->v[instruction->rd]
            );
            product = subtracts
                ? vsubq_u32(accumulator, product)
                : vaddq_u32(accumulator, product);
        }
        vst1q_u32((uint32_t *)&cpu->v[instruction->rd], product);
        return 1;
    }
    case 32: {
        uint32x4_t lhs_full = vld1q_u32(
            (const uint32_t *)&cpu->v[instruction->rn]
        );
        uint32x2_t lhs = source_lane_base != 0u
            ? vget_high_u32(lhs_full)
            : vget_low_u32(lhs_full);
        uint64x2_t product;
        if (is_unsigned) {
            uint32x2_t rhs = by_element
                ? vdup_n_u32((uint32_t)read_vector_element(
                    cpu, instruction->rm, instruction->condition, 32
                ))
                : (source_lane_base != 0u
                    ? vget_high_u32(vld1q_u32((const uint32_t *)&cpu->v[instruction->rm]))
                    : vget_low_u32(vld1q_u32((const uint32_t *)&cpu->v[instruction->rm])));
            product = vmull_u32(lhs, rhs);
        } else {
            int32x2_t rhs = by_element
                ? vdup_n_s32((int32_t)sign_extend_u64(
                    read_vector_element(
                        cpu, instruction->rm, instruction->condition, 32
                    ),
                    32
                ))
                : (source_lane_base != 0u
                    ? vget_high_s32(vld1q_s32((const int32_t *)&cpu->v[instruction->rm]))
                    : vget_low_s32(vld1q_s32((const int32_t *)&cpu->v[instruction->rm])));
            product = vreinterpretq_u64_s64(vmull_s32(vreinterpret_s32_u32(lhs), rhs));
        }
        if (accumulates) {
            uint64x2_t accumulator = vld1q_u64(
                (const uint64_t *)&cpu->v[instruction->rd]
            );
            product = subtracts
                ? vsubq_u64(accumulator, product)
                : vaddq_u64(accumulator, product);
        }
        vst1q_u64((uint64_t *)&cpu->v[instruction->rd], product);
        return 1;
    }
    default:
        return 0;
    }
}

static int execute_simd_narrow_high_neon(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    if ((instruction->flags & 64u) != 0u) {
        return 0; /* Saturating forms update guest FPSR in the shared handler. */
    }
    unsigned source_bits = instruction->bits;
    unsigned writes_upper_half = instruction->flags & 1u;
    uint64_t narrowed = 0;

    if ((instruction->flags & 32u) != 0u) {
        switch (source_bits) {
        case 16: {
            uint8x8_t value = vmovn_u16(vld1q_u16(
                (const uint16_t *)&cpu->v[instruction->rn]
            ));
            vst1_u8((uint8_t *)&narrowed, value);
            break;
        }
        case 32: {
            uint16x4_t value = vmovn_u32(vld1q_u32(
                (const uint32_t *)&cpu->v[instruction->rn]
            ));
            vst1_u16((uint16_t *)&narrowed, value);
            break;
        }
        case 64: {
            uint32x2_t value = vmovn_u64(vld1q_u64(
                (const uint64_t *)&cpu->v[instruction->rn]
            ));
            vst1_u32((uint32_t *)&narrowed, value);
            break;
        }
        default:
            return 0;
        }
    } else if ((instruction->flags & 8u) != 0u) {
        int rounds = (instruction->flags & 16u) != 0u;
        switch (source_bits) {
        case 16: {
            uint16x8_t source = vld1q_u16(
                (const uint16_t *)&cpu->v[instruction->rn]
            );
            int16x8_t shifts = vdupq_n_s16(-(int16_t)instruction->shift_amount);
            uint16x8_t shifted = rounds
                ? vrshlq_u16(source, shifts)
                : vshlq_u16(source, shifts);
            vst1_u8((uint8_t *)&narrowed, vmovn_u16(shifted));
            break;
        }
        case 32: {
            uint32x4_t source = vld1q_u32(
                (const uint32_t *)&cpu->v[instruction->rn]
            );
            int32x4_t shifts = vdupq_n_s32(-(int32_t)instruction->shift_amount);
            uint32x4_t shifted = rounds
                ? vrshlq_u32(source, shifts)
                : vshlq_u32(source, shifts);
            vst1_u16((uint16_t *)&narrowed, vmovn_u32(shifted));
            break;
        }
        case 64: {
            uint64x2_t source = vld1q_u64(
                (const uint64_t *)&cpu->v[instruction->rn]
            );
            int64x2_t shifts = vdupq_n_s64(-(int64_t)instruction->shift_amount);
            uint64x2_t shifted = rounds
                ? vrshlq_u64(source, shifts)
                : vshlq_u64(source, shifts);
            vst1_u32((uint32_t *)&narrowed, vmovn_u64(shifted));
            break;
        }
        default:
            return 0;
        }
    } else {
        int rounds = (instruction->flags & 2u) != 0u;
        int subtracts = (instruction->flags & 4u) != 0u;
        switch (source_bits) {
        case 16: {
            uint16x8_t lhs = vld1q_u16((const uint16_t *)&cpu->v[instruction->rn]);
            uint16x8_t rhs = vld1q_u16((const uint16_t *)&cpu->v[instruction->rm]);
            uint8x8_t value = subtracts
                ? (rounds ? vrsubhn_u16(lhs, rhs) : vsubhn_u16(lhs, rhs))
                : (rounds ? vraddhn_u16(lhs, rhs) : vaddhn_u16(lhs, rhs));
            vst1_u8((uint8_t *)&narrowed, value);
            break;
        }
        case 32: {
            uint32x4_t lhs = vld1q_u32((const uint32_t *)&cpu->v[instruction->rn]);
            uint32x4_t rhs = vld1q_u32((const uint32_t *)&cpu->v[instruction->rm]);
            uint16x4_t value = subtracts
                ? (rounds ? vrsubhn_u32(lhs, rhs) : vsubhn_u32(lhs, rhs))
                : (rounds ? vraddhn_u32(lhs, rhs) : vaddhn_u32(lhs, rhs));
            vst1_u16((uint16_t *)&narrowed, value);
            break;
        }
        case 64: {
            uint64x2_t lhs = vld1q_u64((const uint64_t *)&cpu->v[instruction->rn]);
            uint64x2_t rhs = vld1q_u64((const uint64_t *)&cpu->v[instruction->rm]);
            uint32x2_t value = subtracts
                ? (rounds ? vrsubhn_u64(lhs, rhs) : vsubhn_u64(lhs, rhs))
                : (rounds ? vraddhn_u64(lhs, rhs) : vaddhn_u64(lhs, rhs));
            vst1_u32((uint32_t *)&narrowed, value);
            break;
        }
        default:
            return 0;
        }
    }

    if (writes_upper_half != 0u) {
        cpu->v[instruction->rd].high = narrowed;
    } else {
        cpu->v[instruction->rd] = (AVZNativeVectorRegister){narrowed, 0};
    }
    return 1;
}

static int execute_simd_saturating_add_subtract_neon(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    if ((instruction->flags & 8u) != 0u) {
        return 0;
    }
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0 ? 128u : 64u;
    int is_unsigned = (instruction->flags & 2u) != 0;
    int subtracts = (instruction->flags & 4u) != 0;
    uint8x16_t result;
    uint8x16_t wrapping;

    if (is_unsigned) {
        switch (element_bits) {
        case 8: {
            uint8x16_t lhs = vld1q_u8((const uint8_t *)&cpu->v[instruction->rn]);
            uint8x16_t rhs = vld1q_u8((const uint8_t *)&cpu->v[instruction->rm]);
            result = subtracts ? vqsubq_u8(lhs, rhs) : vqaddq_u8(lhs, rhs);
            wrapping = subtracts ? vsubq_u8(lhs, rhs) : vaddq_u8(lhs, rhs);
            break;
        }
        case 16: {
            uint16x8_t lhs = vld1q_u16((const uint16_t *)&cpu->v[instruction->rn]);
            uint16x8_t rhs = vld1q_u16((const uint16_t *)&cpu->v[instruction->rm]);
            result = vreinterpretq_u8_u16(
                subtracts ? vqsubq_u16(lhs, rhs) : vqaddq_u16(lhs, rhs)
            );
            wrapping = vreinterpretq_u8_u16(
                subtracts ? vsubq_u16(lhs, rhs) : vaddq_u16(lhs, rhs)
            );
            break;
        }
        case 32: {
            uint32x4_t lhs = vld1q_u32((const uint32_t *)&cpu->v[instruction->rn]);
            uint32x4_t rhs = vld1q_u32((const uint32_t *)&cpu->v[instruction->rm]);
            result = vreinterpretq_u8_u32(
                subtracts ? vqsubq_u32(lhs, rhs) : vqaddq_u32(lhs, rhs)
            );
            wrapping = vreinterpretq_u8_u32(
                subtracts ? vsubq_u32(lhs, rhs) : vaddq_u32(lhs, rhs)
            );
            break;
        }
        case 64: {
            uint64x2_t lhs = vld1q_u64((const uint64_t *)&cpu->v[instruction->rn]);
            uint64x2_t rhs = vld1q_u64((const uint64_t *)&cpu->v[instruction->rm]);
            result = vreinterpretq_u8_u64(
                subtracts ? vqsubq_u64(lhs, rhs) : vqaddq_u64(lhs, rhs)
            );
            wrapping = vreinterpretq_u8_u64(
                subtracts ? vsubq_u64(lhs, rhs) : vaddq_u64(lhs, rhs)
            );
            break;
        }
        default:
            return 0;
        }
    } else {
        switch (element_bits) {
        case 8: {
            int8x16_t lhs = vld1q_s8((const int8_t *)&cpu->v[instruction->rn]);
            int8x16_t rhs = vld1q_s8((const int8_t *)&cpu->v[instruction->rm]);
            result = vreinterpretq_u8_s8(
                subtracts ? vqsubq_s8(lhs, rhs) : vqaddq_s8(lhs, rhs)
            );
            wrapping = vreinterpretq_u8_s8(
                subtracts ? vsubq_s8(lhs, rhs) : vaddq_s8(lhs, rhs)
            );
            break;
        }
        case 16: {
            int16x8_t lhs = vld1q_s16((const int16_t *)&cpu->v[instruction->rn]);
            int16x8_t rhs = vld1q_s16((const int16_t *)&cpu->v[instruction->rm]);
            result = vreinterpretq_u8_s16(
                subtracts ? vqsubq_s16(lhs, rhs) : vqaddq_s16(lhs, rhs)
            );
            wrapping = vreinterpretq_u8_s16(
                subtracts ? vsubq_s16(lhs, rhs) : vaddq_s16(lhs, rhs)
            );
            break;
        }
        case 32: {
            int32x4_t lhs = vld1q_s32((const int32_t *)&cpu->v[instruction->rn]);
            int32x4_t rhs = vld1q_s32((const int32_t *)&cpu->v[instruction->rm]);
            result = vreinterpretq_u8_s32(
                subtracts ? vqsubq_s32(lhs, rhs) : vqaddq_s32(lhs, rhs)
            );
            wrapping = vreinterpretq_u8_s32(
                subtracts ? vsubq_s32(lhs, rhs) : vaddq_s32(lhs, rhs)
            );
            break;
        }
        case 64: {
            int64x2_t lhs = vld1q_s64((const int64_t *)&cpu->v[instruction->rn]);
            int64x2_t rhs = vld1q_s64((const int64_t *)&cpu->v[instruction->rm]);
            result = vreinterpretq_u8_s64(
                subtracts ? vqsubq_s64(lhs, rhs) : vqaddq_s64(lhs, rhs)
            );
            wrapping = vreinterpretq_u8_s64(
                subtracts ? vsubq_s64(lhs, rhs) : vaddq_s64(lhs, rhs)
            );
            break;
        }
        default:
            return 0;
        }
    }

    uint8x16_t difference = veorq_u8(result, wrapping);
    int saturated = vector_bits == 64u
        ? vmaxv_u8(vget_low_u8(difference)) != 0
        : vmaxvq_u8(difference) != 0;
    if (saturated) {
        cpu->fpsr |= UINT64_C(1) << 27;
    }
    if (vector_bits == 64u) {
        vst1_u8((uint8_t *)&cpu->v[instruction->rd], vget_low_u8(result));
        cpu->v[instruction->rd].high = 0;
    } else {
        vst1q_u8((uint8_t *)&cpu->v[instruction->rd], result);
    }
    return 1;
}

static int execute_simd_shift_right_immediate_neon(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    if ((instruction->flags & 4u) != 0u || instruction->shift_amount == 0u) {
        return 0;
    }

    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0 ? 128u : 64u;
    int is_unsigned = (instruction->flags & 2u) != 0u;
    int inserts = (instruction->flags & 8u) != 0u;
    int rounds = (instruction->flags & 16u) != 0u;
    int accumulates = (instruction->flags & 32u) != 0u;
    uint64_t element_mask = mask_for_bits(element_bits);
    uint64_t preserved_mask = instruction->shift_amount == element_bits
        ? element_mask
        : element_mask ^ (element_mask >> instruction->shift_amount);
    uint8x16_t result;

    switch (element_bits) {
    case 8: {
        uint8x16_t source = vld1q_u8((const uint8_t *)&cpu->v[instruction->rn]);
        int8x16_t shifts = vdupq_n_s8(-(int8_t)instruction->shift_amount);
        uint8x16_t value = is_unsigned
            ? (rounds ? vrshlq_u8(source, shifts) : vshlq_u8(source, shifts))
            : vreinterpretq_u8_s8(rounds
                ? vrshlq_s8(vreinterpretq_s8_u8(source), shifts)
                : vshlq_s8(vreinterpretq_s8_u8(source), shifts));
        uint8x16_t destination = vld1q_u8((const uint8_t *)&cpu->v[instruction->rd]);
        if (inserts) {
            value = vorrq_u8(
                value,
                vandq_u8(destination, vdupq_n_u8((uint8_t)preserved_mask))
            );
        } else if (accumulates) {
            value = vaddq_u8(value, destination);
        }
        result = value;
        break;
    }
    case 16: {
        uint16x8_t source = vld1q_u16((const uint16_t *)&cpu->v[instruction->rn]);
        int16x8_t shifts = vdupq_n_s16(-(int16_t)instruction->shift_amount);
        uint16x8_t value = is_unsigned
            ? (rounds ? vrshlq_u16(source, shifts) : vshlq_u16(source, shifts))
            : vreinterpretq_u16_s16(rounds
                ? vrshlq_s16(vreinterpretq_s16_u16(source), shifts)
                : vshlq_s16(vreinterpretq_s16_u16(source), shifts));
        uint16x8_t destination = vld1q_u16((const uint16_t *)&cpu->v[instruction->rd]);
        if (inserts) {
            value = vorrq_u16(
                value,
                vandq_u16(destination, vdupq_n_u16((uint16_t)preserved_mask))
            );
        } else if (accumulates) {
            value = vaddq_u16(value, destination);
        }
        result = vreinterpretq_u8_u16(value);
        break;
    }
    case 32: {
        uint32x4_t source = vld1q_u32((const uint32_t *)&cpu->v[instruction->rn]);
        int32x4_t shifts = vdupq_n_s32(-(int32_t)instruction->shift_amount);
        uint32x4_t value = is_unsigned
            ? (rounds ? vrshlq_u32(source, shifts) : vshlq_u32(source, shifts))
            : vreinterpretq_u32_s32(rounds
                ? vrshlq_s32(vreinterpretq_s32_u32(source), shifts)
                : vshlq_s32(vreinterpretq_s32_u32(source), shifts));
        uint32x4_t destination = vld1q_u32((const uint32_t *)&cpu->v[instruction->rd]);
        if (inserts) {
            value = vorrq_u32(
                value,
                vandq_u32(destination, vdupq_n_u32((uint32_t)preserved_mask))
            );
        } else if (accumulates) {
            value = vaddq_u32(value, destination);
        }
        result = vreinterpretq_u8_u32(value);
        break;
    }
    case 64: {
        uint64x2_t source = vld1q_u64((const uint64_t *)&cpu->v[instruction->rn]);
        int64x2_t shifts = vdupq_n_s64(-(int64_t)instruction->shift_amount);
        uint64x2_t value = is_unsigned
            ? (rounds ? vrshlq_u64(source, shifts) : vshlq_u64(source, shifts))
            : vreinterpretq_u64_s64(rounds
                ? vrshlq_s64(vreinterpretq_s64_u64(source), shifts)
                : vshlq_s64(vreinterpretq_s64_u64(source), shifts));
        uint64x2_t destination = vld1q_u64((const uint64_t *)&cpu->v[instruction->rd]);
        if (inserts) {
            value = vorrq_u64(
                value,
                vandq_u64(destination, vdupq_n_u64(preserved_mask))
            );
        } else if (accumulates) {
            value = vaddq_u64(value, destination);
        }
        result = vreinterpretq_u8_u64(value);
        break;
    }
    default:
        return 0;
    }

    if (vector_bits == 64u) {
        vst1_u8((uint8_t *)&cpu->v[instruction->rd], vget_low_u8(result));
        cpu->v[instruction->rd].high = 0;
    } else {
        vst1q_u8((uint8_t *)&cpu->v[instruction->rd], result);
    }
    return 1;
}
#endif

static uint64_t sign_extend_vector_element(
    const AVZNativeCPU *cpu,
    unsigned vector,
    unsigned lane,
    unsigned element_bits
) {
    return (uint64_t)sign_extend_u64(read_vector_element(cpu, vector, lane, element_bits), element_bits);
}

static AVZNativeVectorRegister duplicate_simd_element(
    uint64_t element,
    unsigned element_bits,
    int writes_full_vector
) {
    AVZNativeVectorRegister result = {0, 0};
    switch (element_bits) {
    case 8:
        result.low = (element & UINT64_C(0xff)) * UINT64_C(0x0101010101010101);
        break;
    case 16:
        result.low = (element & UINT64_C(0xffff)) * UINT64_C(0x0001000100010001);
        break;
    case 32:
        result.low = (element & UINT64_C(0xffffffff)) * UINT64_C(0x0000000100000001);
        break;
    case 64:
        result.low = element;
        break;
    default:
        break;
    }
    if (element_bits == 8 || element_bits == 16 ||
        element_bits == 32 || element_bits == 64) {
        result.high = writes_full_vector ? result.low : 0;
        return result;
    }
    if (element_bits == 0u || element_bits > 64u || (64u % element_bits) != 0u) {
        return result;
    }
    uint64_t lane_mask = mask_for_bits(element_bits);
    uint64_t masked_element = element & lane_mask;
    unsigned lane_count = 64 / element_bits;

    for (unsigned lane = 0; lane < lane_count; lane++) {
        result.low |= masked_element << (lane * element_bits);
    }
    result.high = writes_full_vector ? result.low : 0;
    return result;
}

static void execute_simd_duplicate_general(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    cpu->v[instruction->rd] = duplicate_simd_element(
        read_register(cpu, instruction->rn),
        instruction->bits,
        (instruction->flags & 1) != 0
    );
    cpu->pc += 4;
}

static void execute_simd_duplicate_vector_element(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    uint64_t element = read_vector_element(
        cpu,
        instruction->rn,
        instruction->condition,
        instruction->bits
    );
    cpu->v[instruction->rd] = (instruction->flags & 2u) != 0
        ? (AVZNativeVectorRegister){element, 0}
        : duplicate_simd_element(
            element,
            instruction->bits,
            (instruction->flags & 1u) != 0
        );
    cpu->pc += 4;
}

/* Shared by the reference executor and the direct threaded handler. */
static int execute_simd_load_store_single_structure_lane(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    int uses_fast_memory_context,
    void *memory_context
) {
    uint64_t pc = cpu->pc;
    uint64_t base = read_base_register(cpu, instruction->rn);
    unsigned count = instruction->rd;
    if (count < 1 || count > 4) {
        return 0;
    }
    if (uses_fast_memory_context &&
        !avz_flat_check_access(memory_context, base, count * instruction->width, 1)) return 0;
    AVZNativeVectorRegister vectors[4];
    for (unsigned i = 0; i < count; i++) {
        unsigned reg = (instruction->rt + i) & 31u;
        vectors[i] = cpu->v[reg];
        if ((instruction->flags & 1u) != 0) {
            uint64_t value;
            if (!avz_native_dispatch_memory_read(
                    read_memory, uses_fast_memory_context, memory_context,
                    base + i * instruction->width, instruction->width, &value)) {
                return 0;
            }
            if ((instruction->flags & 32u) != 0) {
                vectors[i] = duplicate_simd_element(
                    value, instruction->bits, (instruction->flags & 64u) != 0);
            } else {
                write_vector_element(&vectors[i], instruction->condition,
                                     instruction->bits, value);
            }
        } else {
            uint64_t value = read_vector_element(
                cpu,
                (uint8_t)reg,
                instruction->condition,
                instruction->bits
            );
            if (!avz_native_dispatch_memory_write(
                    write_memory, uses_fast_memory_context, memory_context,
                    base + i * instruction->width, instruction->width, value)) {
                return 0;
            }
            clear_exclusive_reservation(cpu);
        }
    }
    /* Publish register results and writeback only after every read succeeds. */
    if ((instruction->flags & 1u) != 0) {
        for (unsigned i = 0; i < count; i++) {
            cpu->v[(instruction->rt + i) & 31u] = vectors[i];
        }
    }
    if ((instruction->flags & 8u) != 0) {
        uint64_t increment = (instruction->flags & 16u) != 0
            ? read_register(cpu, instruction->rm)
            : count * instruction->width;
        write_base_register(cpu, instruction->rn, base + increment);
    }
    cpu->pc = pc + 4;
    return 1;
}

static int read_simd_fp_register_memory(
    AVZNativeMemoryReadCallback read_memory,
    int uses_fast_memory_context,
    void *memory_context,
    uint64_t address,
    uint8_t byte_count,
    AVZNativeVectorRegister *value_out
) {
    uint64_t low = 0;
    uint64_t high = 0;
    if (value_out == 0) {
        return 0;
    }

    switch (byte_count) {
    case 1:
    case 2:
    case 4:
        if (!avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address, byte_count, &low)) {
            return 0;
        }
        *value_out = (AVZNativeVectorRegister){low & mask_for_bits((unsigned)byte_count * 8u), 0};
        return 1;
    case 8:
        if (!avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address, 8, &low)) {
            return 0;
        }
        *value_out = (AVZNativeVectorRegister){low, 0};
        return 1;
    case 16:
        if (uses_fast_memory_context &&
            !avz_flat_check_access(memory_context, address, 16, 1)) return 0;
        if (!avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address, 8, &low) ||
            !avz_native_dispatch_memory_read(
                read_memory, uses_fast_memory_context, memory_context,
                address + 8u, 8, &high)) {
            return 0;
        }
        *value_out = (AVZNativeVectorRegister){low, high};
        return 1;
    default:
        return 0;
    }
}

static int write_simd_fp_register_memory(
    AVZNativeMemoryWriteCallback write_memory,
    int uses_fast_memory_context,
    void *memory_context,
    uint64_t address,
    uint8_t byte_count,
    AVZNativeVectorRegister value
) {
    switch (byte_count) {
    case 1:
    case 2:
    case 4:
        return avz_native_dispatch_memory_write(
            write_memory, uses_fast_memory_context, memory_context,
            address, byte_count,
            value.low & mask_for_bits((unsigned)byte_count * 8u));
    case 8:
        return avz_native_dispatch_memory_write(
            write_memory, uses_fast_memory_context, memory_context,
            address, 8, value.low);
    case 16:
        if (uses_fast_memory_context &&
            !avz_flat_check_access(memory_context, address, 16, 1)) return 0;
        return avz_native_dispatch_memory_write(
                write_memory, uses_fast_memory_context, memory_context,
                address, 8, value.low) &&
            avz_native_dispatch_memory_write(
                write_memory, uses_fast_memory_context, memory_context,
                address + 8u, 8, value.high);
    default:
        return 0;
    }
}

static int try_execute_simd_multiple_structure_bulk(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    void *memory_context
) {
    unsigned register_count = instruction->condition;
    if ((instruction->flags & 32u) == 0u ||
        register_count < 1u || register_count > 4u ||
        (instruction->width != 8u && instruction->width != 16u)) {
        return 0;
    }

    unsigned element_bytes = instruction->bits / 8u;
    unsigned lane_count = (instruction->width * 8u) / instruction->bits;
    size_t transfer_size =
        (size_t)lane_count * register_count * element_bytes;
    AVZNativeVectorRegister vectors[4] = {
        {0, 0}, {0, 0}, {0, 0}, {0, 0}
    };
    uint8_t transfer[64];
    uint64_t base = read_base_register(cpu, instruction->rn);

    if ((instruction->flags & 1u) != 0u) {
        if (read_memory != avz_native_fast_memory_read) {
            return 0;
        }
        if (!avz_native_fast_memory_read_bytes(
                memory_context, base, transfer, transfer_size
            ) ||
            !unpack_interleaved_vectors(
                transfer,
                register_count,
                lane_count,
                element_bytes,
                vectors
            )) {
            return 0;
        }
        for (unsigned structure = 0; structure < register_count; structure++) {
            cpu->v[(instruction->rt + structure) & 0x1fu] = vectors[structure];
        }
    } else {
        if (write_memory != avz_native_fast_memory_write) {
            return 0;
        }
        for (unsigned structure = 0; structure < register_count; structure++) {
            vectors[structure] =
                cpu->v[(instruction->rt + structure) & 0x1fu];
        }
        if (!pack_interleaved_vectors(
                vectors,
                register_count,
                lane_count,
                element_bytes,
                transfer
            ) ||
            !avz_native_fast_memory_write_bytes(
                memory_context, base, transfer, transfer_size
            )) {
            return 0;
        }
        clear_exclusive_reservation(cpu);
    }

    if ((instruction->flags & 8u) != 0u) {
        uint64_t increment = (instruction->flags & 16u) != 0u
            ? read_register(cpu, instruction->rm)
            : (uint64_t)instruction->width * register_count;
        write_base_register(cpu, instruction->rn, base + increment);
    }
    cpu->pc += 4;
    return 1;
}

static uint64_t masked_operand(uint64_t value, unsigned bits) {
    return bits == 64 ? value : (value & UINT64_C(0xffffffff));
}

static uint64_t rotate_right_width(uint64_t value, unsigned amount, unsigned width);
static int try_execute_store_pair_fill_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context,
    uint64_t *executed_steps
);
static int try_execute_simd_solid_fill_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context,
    uint64_t *executed_steps
);
static int try_execute_dc_zva_fill_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context,
    uint64_t *executed_steps
);
static int try_execute_kernel_segmented_symbol_type_scan_loop(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_hint,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
);
static int try_execute_pixman_source_over_prefix(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_hint,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    void *memory_context,
    uint64_t *executed_steps
);
static int try_execute_pixman_source_over_tail(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_hint,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
);

static uint64_t shifted_register_value(uint64_t value, uint8_t shift_type, uint8_t amount, unsigned bits) {
    uint64_t mask = mask_for_bits(bits);
    value &= mask;
    switch (shift_type) {
    case 0:
        return (value << amount) & mask;
    case 1:
        return amount == 0 ? value : (value >> amount);
    case 2:
        if (amount == 0) {
            return value;
        }
        if (bits == 64) {
            return (uint64_t)(((int64_t)value) >> amount) & mask;
        }
        return (uint64_t)(((int32_t)(uint32_t)value) >> amount) & mask;
    case 3:
        return rotate_right_width(value, amount, bits);
    default:
        return value;
    }
}

static uint64_t reverse_bits_width(uint64_t value, unsigned bits) {
    uint64_t result = 0;
    bits = bits > 64u ? 64u : bits;
    value &= mask_for_bits(bits);
    for (unsigned bit = 0; bit < bits; ++bit) {
        if (((value >> bit) & 1u) != 0) {
            result |= UINT64_C(1) << (bits - 1u - bit);
        }
    }
    return result & mask_for_bits(bits);
}

static uint64_t reverse_bytes_group(uint64_t value, unsigned group_bytes, unsigned bits) {
    bits = bits > 64u ? 64u : bits;
    unsigned byte_count = bits / 8u;
    uint64_t result = 0;
    if (group_bytes == 0u || byte_count == 0u || group_bytes > byte_count ||
        (byte_count % group_bytes) != 0u) {
        return value & mask_for_bits(bits);
    }
    value &= mask_for_bits(bits);
    for (unsigned byte_index = 0; byte_index < byte_count; ++byte_index) {
        unsigned group_start = (byte_index / group_bytes) * group_bytes;
        unsigned offset_in_group = byte_index - group_start;
        unsigned reversed_index = group_start + group_bytes - 1u - offset_in_group;
        uint64_t byte = (value >> (byte_index * 8u)) & UINT64_C(0xff);
        result |= byte << (reversed_index * 8u);
    }
    return result & mask_for_bits(bits);
}

static unsigned count_leading_zeros_width(uint64_t value, unsigned bits) {
    bits = bits > 64u ? 64u : bits;
    value &= mask_for_bits(bits);
    unsigned count = 0;
    for (int bit = (int)bits - 1; bit >= 0; --bit) {
        if (((value >> (unsigned)bit) & 1u) != 0) {
            break;
        }
        ++count;
    }
    return count;
}

static unsigned count_leading_sign_bits_width(uint64_t value, unsigned bits) {
    bits = bits > 64u ? 64u : bits;
    if (bits == 0u) {
        return 0u;
    }
    value &= mask_for_bits(bits);
    unsigned sign = (unsigned)((value >> (bits - 1u)) & 1u);
    unsigned count = 0;
    for (int bit = (int)bits - 2; bit >= 0; --bit) {
        if (((value >> (unsigned)bit) & 1u) != sign) {
            break;
        }
        ++count;
    }
    return count;
}

static int highest_set_bit(unsigned value) {
    for (int bit = 31; bit >= 0; --bit) {
        if ((value & (1u << bit)) != 0) {
            return bit;
        }
    }
    return -1;
}

static uint64_t rotate_right_width(uint64_t value, unsigned amount, unsigned width) {
    uint64_t mask = mask_for_bits(width);
    value &= mask;
    amount %= width;
    if (amount == 0) {
        return value;
    }
    return ((value >> amount) | (value << (width - amount))) & mask;
}

static uint32_t crc32_update(
    uint32_t accumulator,
    uint64_t value,
    unsigned byte_count,
    uint32_t polynomial
) {
    #if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    if (polynomial == UINT32_C(0xedb88320)) {
        switch (byte_count) {
        case 1: return __crc32b(accumulator, (uint8_t)value);
        case 2: return __crc32h(accumulator, (uint16_t)value);
        case 4: return __crc32w(accumulator, (uint32_t)value);
        case 8: return __crc32d(accumulator, value);
        }
    } else if (polynomial == UINT32_C(0x82f63b78)) {
        switch (byte_count) {
        case 1: return __crc32cb(accumulator, (uint8_t)value);
        case 2: return __crc32ch(accumulator, (uint16_t)value);
        case 4: return __crc32cw(accumulator, (uint32_t)value);
        case 8: return __crc32cd(accumulator, value);
        }
    }
    #endif
    uint32_t checksum = accumulator;
    for (unsigned byte_index = 0; byte_index < byte_count; byte_index++) {
        checksum ^= (uint32_t)((value >> (byte_index * 8u)) & UINT64_C(0xff));
        for (unsigned bit = 0; bit < 8u; bit++) {
            checksum = (checksum >> 1) ^ ((checksum & 1u) != 0u ? polynomial : 0u);
        }
    }
    return checksum;
}

static int decode_logical_immediate(uint8_t n, uint8_t immr, uint8_t imms, unsigned bits, uint64_t *immediate_out) {
    if ((bits == 32 && n != 0) || immediate_out == 0) {
        return 0;
    }

    unsigned encoded_length = ((unsigned)n << 6) | ((~(unsigned)imms) & 0x3f);
    int length = highest_set_bit(encoded_length);
    if (length < 1) {
        return 0;
    }

    unsigned levels = (1u << (unsigned)length) - 1u;
    if (((unsigned)imms & levels) == levels) {
        return 0;
    }

    unsigned size = 1u << (unsigned)length;
    if (size > bits) {
        return 0;
    }

    unsigned set_bits = ((unsigned)imms & levels) + 1u;
    unsigned rotate = (unsigned)immr & levels;
    uint64_t element = rotate_right_width(mask_for_bits(set_bits), rotate, size);
    uint64_t result = 0;
    for (unsigned shift = 0; shift < bits; shift += size) {
        result |= element << shift;
    }
    *immediate_out = result & mask_for_bits(bits);
    return 1;
}

static int decode_bitfield_masks(
    uint8_t n,
    uint8_t immr,
    uint8_t imms,
    unsigned bits,
    uint64_t *write_mask_out,
    uint64_t *top_mask_out
) {
    if ((bits == 32 && n != 0) || (bits == 64 && n != 1) ||
        write_mask_out == 0 || top_mask_out == 0) {
        return 0;
    }

    unsigned encoded_length = ((unsigned)n << 6) | ((~(unsigned)imms) & 0x3f);
    int length = highest_set_bit(encoded_length);
    if (length < 1) {
        return 0;
    }

    unsigned levels = (1u << (unsigned)length) - 1u;
    unsigned size = 1u << (unsigned)length;
    if (size > bits) {
        return 0;
    }

    unsigned set_bits = (unsigned)imms & levels;
    unsigned rotate = (unsigned)immr & levels;
    unsigned diff = (set_bits - rotate) & levels;
    uint64_t write_element = rotate_right_width(mask_for_bits(set_bits + 1u), rotate, size);
    uint64_t top_element = mask_for_bits(diff + 1u);
    uint64_t write_mask = 0;
    uint64_t top_mask = 0;

    for (unsigned shift = 0; shift < bits; shift += size) {
        write_mask |= write_element << shift;
        top_mask |= top_element << shift;
    }

    uint64_t register_mask = mask_for_bits(bits);
    *write_mask_out = write_mask & register_mask;
    *top_mask_out = top_mask & register_mask;
    return 1;
}

static void bitfield_insert(
    uint64_t source,
    uint8_t immr,
    uint8_t imms,
    unsigned bits,
    uint64_t *value_out,
    uint64_t *mask_out
) {
    unsigned rotate = immr;
    unsigned set_bits = imms;
    uint64_t register_mask = mask_for_bits(bits);

    if (set_bits >= rotate) {
        unsigned width = set_bits - rotate + 1u;
        uint64_t field_mask = mask_for_bits(width);
        *value_out = (source >> rotate) & field_mask;
        *mask_out = field_mask;
        return;
    }

    unsigned width = set_bits + 1u;
    unsigned lsb = bits - rotate;
    uint64_t field_mask = (mask_for_bits(width) << lsb) & register_mask;
    *value_out = ((source & mask_for_bits(width)) << lsb) & register_mask;
    *mask_out = field_mask;
}

static uint64_t signed_divide_width(uint64_t dividend, uint64_t divisor, unsigned bits) {
    if (bits == 32) {
        int32_t lhs = (int32_t)(uint32_t)dividend;
        int32_t rhs = (int32_t)(uint32_t)divisor;
        if (rhs == 0) {
            return 0;
        }
        if (lhs == INT32_MIN && rhs == -1) {
            return (uint64_t)(uint32_t)INT32_MIN;
        }
        return (uint64_t)(uint32_t)(lhs / rhs);
    }

    int64_t lhs = (int64_t)dividend;
    int64_t rhs = (int64_t)divisor;
    if (rhs == 0) {
        return 0;
    }
    if (lhs == INT64_MIN && rhs == -1) {
        return (uint64_t)INT64_MIN;
    }
    return (uint64_t)(lhs / rhs);
}

static uint64_t sign_extend_loaded(uint64_t value, unsigned bits) {
    if (bits >= 64 || (value & sign_bit_for_bits(bits)) == 0) {
        return value;
    }
    return value | ~mask_for_bits(bits);
}

static uint64_t extended_register_value(uint64_t value, uint8_t option) {
    switch (option) {
    case 0:
        return value & UINT64_C(0xff);
    case 1:
        return value & UINT64_C(0xffff);
    case 2:
        return value & UINT64_C(0xffffffff);
    case 3:
        return value;
    case 4:
        return sign_extend_loaded(value & UINT64_C(0xff), 8);
    case 5:
        return sign_extend_loaded(value & UINT64_C(0xffff), 16);
    case 6:
        return sign_extend_loaded(value & UINT64_C(0xffffffff), 32);
    case 7:
        return value;
    default:
        return value;
    }
}

static uint64_t add_with_carry_nzcv(uint64_t lhs, uint64_t rhs, int carry_in, unsigned bits, uint64_t *result_out) {
#if defined(__aarch64__)
    /* Let the host produce architectural NZCV for the common scalar widths.
     * Keep the portable oracle for other widths and noncanonical 32-bit inputs;
     * its carry calculation observes high input bits rather than truncating them.
     * NZCV is caller-clobbered host state; the virtual PSTATE remains explicit. */
    if (bits == 64 || (bits == 32 && ((lhs | rhs) >> 32) == 0)) {
        uint64_t value, flags;
        const uint64_t carry = carry_in ? UINT64_C(0x20000000) : 0;
        if (bits == 64) {
            __asm__ volatile("msr nzcv, %2\n\tadcs %0, %3, %4\n\tmrs %1, nzcv"
                : "=&r"(value), "=&r"(flags)
                : "r"(carry), "r"(lhs), "r"(rhs) : "cc");
        } else {
            __asm__ volatile("msr nzcv, %2\n\tadcs %w0, %w3, %w4\n\tmrs %1, nzcv"
                : "=&r"(value), "=&r"(flags)
                : "r"(carry), "r"(lhs), "r"(rhs) : "cc");
        }
        *result_out = value;
        return flags;
    }
#endif

    uint64_t mask = mask_for_bits(bits);
    uint64_t result = (lhs + rhs + (carry_in ? 1 : 0)) & mask;
    unsigned __int128 unsigned_sum = (unsigned __int128)lhs + (unsigned __int128)rhs + (carry_in ? 1 : 0);
    uint64_t sign = sign_bit_for_bits(bits);
    int lhs_negative = (lhs & sign) != 0;
    int rhs_negative = (rhs & sign) != 0;
    int result_negative = (result & sign) != 0;
    uint64_t flags = 0;

    if (result_negative) {
        flags |= UINT64_C(0x80000000);
    }
    if (result == 0) {
        flags |= UINT64_C(0x40000000);
    }
    if ((unsigned_sum >> bits) != 0) {
        flags |= UINT64_C(0x20000000);
    }
    if (lhs_negative == rhs_negative && lhs_negative != result_negative) {
        flags |= UINT64_C(0x10000000);
    }

    *result_out = result;
    return flags;
}

static uint64_t fp_compare_nzcv_double(double lhs, double rhs) {
    if (lhs != lhs || rhs != rhs) {
        return UINT64_C(0x30000000);
    }
    if (lhs == rhs) {
        return UINT64_C(0x60000000);
    }
    if (lhs < rhs) {
        return UINT64_C(0x80000000);
    }
    return UINT64_C(0x20000000);
}

static uint64_t fp_compare_nzcv_float(float lhs, float rhs) {
    if (lhs != lhs || rhs != rhs) {
        return UINT64_C(0x30000000);
    }
    if (lhs == rhs) {
        return UINT64_C(0x60000000);
    }
    if (lhs < rhs) {
        return UINT64_C(0x80000000);
    }
    return UINT64_C(0x20000000);
}

static uint64_t signed_integer_bits_from_fp(double value, unsigned bits) {
    if (value != value) {
        return 0;
    }
    if (bits == 32) {
        if (value >= 2147483647.0) {
            return (uint64_t)(uint32_t)INT32_MAX;
        }
        if (value <= -2147483648.0) {
            return (uint64_t)(uint32_t)INT32_MIN;
        }
        return (uint64_t)(uint32_t)(int32_t)value;
    }
    if (value >= 9223372036854775807.0) {
        return (uint64_t)INT64_MAX;
    }
    if (value <= -9223372036854775808.0) {
        return (uint64_t)INT64_MIN;
    }
    return (uint64_t)(int64_t)value;
}

static uint64_t unsigned_integer_bits_from_fp(double value, unsigned bits) {
    if (value != value || value <= 0.0) {
        return 0;
    }
    if (bits == 32) {
        if (value >= 4294967295.0) {
            return UINT64_C(0xffffffff);
        }
        return (uint64_t)(uint32_t)value;
    }
    if (value >= 18446744073709551615.0) {
        return UINT64_MAX;
    }
    return (uint64_t)value;
}

static double round_fp_to_integral(double value, unsigned mode) {
    double rounded;
    switch (mode) {
    case 0:
        rounded = trunc(value);
        break;
    case 1: {
        if (!isfinite(value)) {
            return value;
        }
        double lower = floor(value);
        double fraction = value - lower;
        if (fraction < 0.5) {
            rounded = lower;
        } else if (fraction > 0.5) {
            rounded = lower + 1.0;
        } else {
            rounded = fmod(fabs(lower), 2.0) == 0.0 ? lower : lower + 1.0;
        }
        break;
    }
    case 2:
        rounded = ceil(value);
        break;
    case 3:
        rounded = floor(value);
        break;
    case 4:
        rounded = round(value);
        break;
    default:
        return value;
    }
    return rounded == 0.0 ? copysign(0.0, value) : rounded;
}

static inline uint16_t condition_mask(uint8_t condition) {
    /* Bit NZCV is set when its four flags satisfy the encoded condition. */
    static const uint16_t masks[] = {
        0xf0f0, 0x0f0f, 0xcccc, 0x3333, /* EQ, NE, CS, CC */
        0xff00, 0x00ff, 0xaaaa, 0x5555, /* MI, PL, VS, VC */
        0x0c0c, 0xf3f3, 0xaa55, 0x55aa, /* HI, LS, GE, LT */
        0x0a05, 0xf5fa, 0xffff, 0xffff  /* GT, LE, AL, NV */
    };
    if (condition < 16) return masks[condition];
    return (condition & 1) ? UINT16_MAX : 0;
}

static inline int condition_mask_holds(uint16_t mask, uint64_t pstate) {
    return (mask >> ((pstate >> 28) & 15)) & 1;
}

static inline int condition_holds(uint8_t condition, uint64_t pstate) {
    return condition_mask_holds(condition_mask(condition), pstate);
}

static int execute_add_sub_immediate(AVZNativeCPU *cpu, uint32_t instruction) {
    uint64_t pc = cpu->pc;
    int is_64 = ((instruction >> 31) & 1) != 0;
    int subtract = ((instruction >> 30) & 1) != 0;
    int set_flags = ((instruction >> 29) & 1) != 0;
    uint64_t imm = (uint64_t)((instruction >> 10) & 0xfff);
    unsigned shift = ((instruction >> 22) & 3) == 1 ? 12 : 0;
    unsigned rn = (instruction >> 5) & 0x1f;
    unsigned rd = instruction & 0x1f;
    unsigned bits = is_64 ? 64 : 32;
    uint64_t lhs = masked_operand(read_base_register(cpu, rn), bits);
    uint64_t rhs = masked_operand(imm << shift, bits);
    uint64_t result;

    if (subtract) {
        rhs = (~rhs) & mask_for_bits(bits);
    }
    uint64_t flags = add_with_carry_nzcv(lhs, rhs, subtract ? 1 : 0, bits, &result);
    if (set_flags) {
        cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    }
    if (set_flags) {
        write_register(cpu, rd, result);
    } else {
        write_base_register(cpu, rd, result);
    }
    cpu->pc = pc + 4;
    return 1;
}

static int execute_move_wide(AVZNativeCPU *cpu, uint32_t instruction) {
    int is_64 = ((instruction >> 31) & 1) != 0;
    uint32_t opcode = (instruction >> 29) & 3;
    unsigned rd = instruction & 0x1f;
    uint32_t hw = (instruction >> 21) & 3;
    uint64_t shift = (uint64_t)hw * 16;
    uint64_t imm = (uint64_t)((instruction >> 5) & 0xffff) << shift;
    unsigned bits = is_64 ? 64 : 32;
    uint64_t mask = mask_for_bits(bits);
    uint64_t value;

    if (!is_64 && hw > 1) {
        return 0;
    }

    switch (opcode) {
    case 0:
        value = (~imm) & mask;
        break;
    case 2:
        value = imm & mask;
        break;
    case 3: {
        uint64_t current = read_register(cpu, rd);
        uint64_t field_mask = (UINT64_C(0xffff) << shift) & mask;
        value = (current & ~field_mask) | (imm & field_mask);
        value &= mask;
        break;
    }
    default:
        return 0;
    }

    write_register(cpu, rd, value);
    cpu->pc += 4;
    return 1;
}

static int execute_add_sub_shifted_register(AVZNativeCPU *cpu, uint32_t instruction) {
    int is_64 = ((instruction >> 31) & 1) != 0;
    int subtract = ((instruction >> 30) & 1) != 0;
    int set_flags = ((instruction >> 29) & 1) != 0;
    unsigned shift_type = (instruction >> 22) & 3;
    unsigned shift_amount = (instruction >> 10) & 0x3f;
    unsigned rm = (instruction >> 16) & 0x1f;
    unsigned rn = (instruction >> 5) & 0x1f;
    unsigned rd = instruction & 0x1f;
    unsigned bits = is_64 ? 64 : 32;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(cpu, rn), bits);
    uint64_t rhs = masked_operand(read_register(cpu, rm), bits);
    uint64_t result;

    if (!is_64 && shift_amount >= 32) {
        return 0;
    }

    switch (shift_type) {
    case 0:
        rhs = (rhs << shift_amount) & mask;
        break;
    case 1:
        rhs >>= shift_amount;
        break;
    case 2:
        if (shift_amount > 0) {
            if (bits == 64) {
                rhs = (uint64_t)(((int64_t)rhs) >> shift_amount);
            } else {
                rhs = (uint64_t)(((int32_t)(uint32_t)rhs) >> shift_amount);
            }
        }
        rhs &= mask;
        break;
    default:
        return 0;
    }

    if (subtract) {
        rhs = (~rhs) & mask;
    }
    uint64_t flags = add_with_carry_nzcv(lhs, rhs, subtract ? 1 : 0, bits, &result);
    if (set_flags) {
        cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    }
    write_register(cpu, rd, result);
    cpu->pc += 4;
    return 1;
}

static int is_simd_modified_immediate(uint32_t instruction) {
    /* Q and op vary; bits 31, 28:19, and 10 identify this encoding class. */
    return (instruction & UINT32_C(0x9ff80400)) == UINT32_C(0x0f000400);
}

static int decode_simd_movi_zero(uint32_t instruction) {
    if (!is_simd_modified_immediate(instruction)) {
        return 0;
    }

    uint32_t op = (instruction >> 29) & 1u;
    uint32_t cmode = (instruction >> 12) & 0xfu;
    uint32_t o2 = (instruction >> 11) & 1u;
    uint32_t imm8 = (((instruction >> 16) & 0x7u) << 5) | ((instruction >> 5) & 0x1fu);

    if (o2 != 0 || imm8 != 0) {
        return 0;
    }
    if (op == 0) {
        return (cmode <= 0xa && (cmode & 1u) == 0u) ||
            cmode == 0xc || cmode == 0xd || cmode == 0xe;
    }
    return cmode == 0xe;
}

static int decode_simd_movi_byte(uint32_t instruction, uint64_t *byte_out, int *writes_full_vector_out) {
    if (!is_simd_modified_immediate(instruction) ||
        byte_out == 0 || writes_full_vector_out == 0) {
        return 0;
    }

    uint32_t op = (instruction >> 29) & 1u;
    uint32_t cmode = (instruction >> 12) & 0xfu;
    uint32_t o2 = (instruction >> 11) & 1u;
    if (op != 0 || cmode != 0xe || o2 != 0) {
        return 0;
    }

    *byte_out = (uint64_t)((((instruction >> 16) & 0x7u) << 5) | ((instruction >> 5) & 0x1fu));
    *writes_full_vector_out = ((instruction >> 30) & 1u) != 0;
    return 1;
}

static int decode_simd_movi_word_immediate(
    uint32_t instruction,
    uint64_t *value_out,
    unsigned *element_bits_out,
    int *writes_full_vector_out
) {
    if (!is_simd_modified_immediate(instruction) || value_out == 0 ||
        element_bits_out == 0 || writes_full_vector_out == 0) {
        return 0;
    }

    uint32_t op = (instruction >> 29) & 1u;
    uint32_t cmode = (instruction >> 12) & 0xfu;
    uint32_t o2 = (instruction >> 11) & 1u;
    if (op != 0 || o2 != 0) {
        return 0;
    }

    uint32_t imm8 = (((instruction >> 16) & 0x7u) << 5) | ((instruction >> 5) & 0x1fu);
    if (cmode <= 6u && (cmode & 1u) == 0u) {
        *value_out = (uint64_t)(imm8 << ((cmode >> 1) * 8u));
        *element_bits_out = 32u;
    } else if (cmode == 8u || cmode == 10u) {
        *value_out = (uint64_t)(uint16_t)(imm8 << (cmode == 8u ? 0u : 8u));
        *element_bits_out = 16u;
    } else if (cmode == 12u || cmode == 13u) {
        unsigned shift = cmode == 12u ? 8u : 16u;
        *value_out = (uint64_t)((imm8 << shift) | ((UINT32_C(1) << shift) - 1u));
        *element_bits_out = 32u;
    } else {
        return 0;
    }
    *writes_full_vector_out = ((instruction >> 30) & 1u) != 0;
    return 1;
}

static int decode_simd_logical_word_immediate(
    uint32_t instruction,
    uint64_t *value_out,
    unsigned *element_bits_out,
    int *writes_full_vector_out,
    int *is_bic_out
) {
    if (!is_simd_modified_immediate(instruction) || value_out == 0 ||
        element_bits_out == 0 || writes_full_vector_out == 0 || is_bic_out == 0) {
        return 0;
    }

    uint32_t op = (instruction >> 29) & 1u;
    uint32_t cmode = (instruction >> 12) & 0xfu;
    uint32_t o2 = (instruction >> 11) & 1u;
    if (o2 != 0u || (cmode & 1u) == 0u || cmode > 11u) {
        return 0;
    }

    uint32_t imm8 = (((instruction >> 16) & 0x7u) << 5) | ((instruction >> 5) & 0x1fu);
    if (cmode <= 7u) {
        *value_out = (uint64_t)(imm8 << ((cmode >> 1) * 8u));
        *element_bits_out = 32u;
    } else {
        *value_out = (uint64_t)(uint16_t)(imm8 << (cmode == 9u ? 0u : 8u));
        *element_bits_out = 16u;
    }
    *writes_full_vector_out = ((instruction >> 30) & 1u) != 0u;
    *is_bic_out = op != 0u;
    return 1;
}

static uint64_t expand_simd_movi_d_immediate(uint32_t imm8) {
    uint64_t value = 0;
    for (unsigned byte = 0; byte < 8; byte++) {
        if ((imm8 & (1u << byte)) != 0) {
            value |= UINT64_C(0xff) << (byte * 8u);
        }
    }
    return value;
}

static uint64_t expand_fp_immediate_bits(uint32_t imm8, unsigned bits) {
    uint64_t immediate = (uint64_t)imm8 & UINT64_C(0xff);
    uint64_t sign = immediate >> 7;
    uint64_t repeated = (immediate >> 6) & 1u;
    uint64_t exponent_low = (immediate >> 4) & 3u;
    uint64_t fraction = immediate & 0xfu;
    if (bits == 64) {
        uint64_t exponent = ((repeated ^ 1u) << 10) |
            (repeated != 0 ? UINT64_C(0x3fc) : 0) |
            exponent_low;
        return (sign << 63) | (exponent << 52) | (fraction << 48);
    }
    if (bits == 32) {
        uint64_t exponent = ((repeated ^ 1u) << 7) |
            (repeated != 0 ? UINT64_C(0x7c) : 0) |
            exponent_low;
        return (sign << 31) | (exponent << 23) | (fraction << 19);
    }
    return 0;
}

static int decode_simd_fp_immediate(
    uint32_t instruction,
    uint64_t *value_out,
    unsigned *element_bits_out,
    int *writes_full_vector_out
) {
    if (!is_simd_modified_immediate(instruction) ||
        value_out == 0 || element_bits_out == 0 || writes_full_vector_out == 0) {
        return 0;
    }

    unsigned q = (instruction >> 30) & 1u;
    unsigned op = (instruction >> 29) & 1u;
    unsigned cmode = (instruction >> 12) & 0xfu;
    unsigned o2 = (instruction >> 11) & 1u;
    if (cmode != 0xf || o2 != 0 || (op != 0 && q == 0)) {
        return 0;
    }

    unsigned bits = op != 0 ? 64u : 32u;
    uint32_t imm8 = (((instruction >> 16) & 0x7u) << 5) | ((instruction >> 5) & 0x1fu);
    *value_out = expand_fp_immediate_bits(imm8, bits);
    *element_bits_out = bits;
    *writes_full_vector_out = q != 0;
    return 1;
}

static int decode_simd_movi_d_immediate(
    uint32_t instruction,
    uint64_t *value_out,
    int *writes_full_vector_out
) {
    if (!is_simd_modified_immediate(instruction) ||
        value_out == 0 || writes_full_vector_out == 0) {
        return 0;
    }

    uint32_t op = (instruction >> 29) & 1u;
    uint32_t cmode = (instruction >> 12) & 0xfu;
    uint32_t o2 = (instruction >> 11) & 1u;
    uint32_t imm8 = (((instruction >> 16) & 0x7u) << 5) | ((instruction >> 5) & 0x1fu);

    if (op != 1 || cmode != 0xe || o2 != 0) {
        return 0;
    }

    *value_out = expand_simd_movi_d_immediate(imm8);
    *writes_full_vector_out = ((instruction >> 30) & 1u) != 0;
    return 1;
}

static int decode_simd_mvni_immediate(
    uint32_t instruction,
    uint64_t *value_out,
    unsigned *element_bits_out,
    int *writes_full_vector_out
) {
    if (!is_simd_modified_immediate(instruction) ||
        value_out == 0 || element_bits_out == 0 || writes_full_vector_out == 0) {
        return 0;
    }

    uint32_t op = (instruction >> 29) & 1u;
    uint32_t cmode = (instruction >> 12) & 0xfu;
    uint32_t o2 = (instruction >> 11) & 1u;
    uint64_t imm8 = (uint64_t)((((instruction >> 16) & 0x7u) << 5) | ((instruction >> 5) & 0x1fu));

    if (op != 1 || o2 != 0) {
        return 0;
    }

    switch (cmode) {
    case 0x0:
    case 0x2:
    case 0x4:
    case 0x6: {
        unsigned shift = (cmode / 2u) * 8u;
        *value_out = (uint64_t)(UINT32_MAX ^ (uint32_t)(imm8 << shift));
        *element_bits_out = 32;
        break;
    }
    case 0x8:
    case 0xa: {
        unsigned shift = cmode == 0x8 ? 0 : 8;
        *value_out = (uint64_t)(UINT16_MAX ^ (uint16_t)(imm8 << shift));
        *element_bits_out = 16;
        break;
    }
    case 0xc:
    case 0xd: {
        unsigned shift = cmode == 0xc ? 8u : 16u;
        uint32_t shifted_ones = (uint32_t)(imm8 << shift) |
            ((UINT32_C(1) << shift) - 1u);
        *value_out = (uint64_t)(~shifted_ones);
        *element_bits_out = 32u;
        break;
    }
    default:
        return 0;
    }

    *writes_full_vector_out = ((instruction >> 30) & 1u) != 0;
    return 1;
}

int avz_native_decode_instruction(uint32_t instruction, AVZNativeInstruction *decoded) {
    if (decoded == 0) {
        return 0;
    }

    *decoded = (AVZNativeInstruction){
        .raw = instruction,
        .kind = 0,
        .rd = 0,
        .rn = 0,
        .rm = 0,
        .rt = 0,
        .width = 0,
        .bits = 0,
        .flags = 0,
        .condition = 0,
        .shift_type = 0,
        .shift_amount = 0,
        .immediate = 0,
        .immediate2 = 0
    };

    uint32_t sha_three_register = instruction & UINT32_C(0xffe0fc00);
    int sha_schedule0 = (instruction & UINT32_C(0xfffffc00)) == UINT32_C(0x5e282800);
    if (sha_schedule0 || sha_three_register == UINT32_C(0x5e004000) ||
        sha_three_register == UINT32_C(0x5e005000) || sha_three_register == UINT32_C(0x5e006000)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_SHA256;
        decoded->rd = instruction & 31u;
        decoded->rn = (instruction >> 5) & 31u;
        decoded->rm = sha_schedule0 ? 0 : (instruction >> 16) & 31u;
        decoded->bits = 32;
        decoded->flags = sha_schedule0 ? 2 : sha_three_register == UINT32_C(0x5e004000) ? 0 :
            sha_three_register == UINT32_C(0x5e005000) ? 1 : 3;
        return 1;
    }

    if (instruction == UINT32_C(0xd503205f) || instruction == UINT32_C(0xd503207f)) {
        decoded->kind = AVZ_NATIVE_OP_WAIT;
        decoded->flags = instruction == UINT32_C(0xd503207f) ? 1 : 0;
        return 1;
    }

    if (instruction == UINT32_C(0xd503201f) ||
        instruction == UINT32_C(0xd503209f) ||
        instruction == UINT32_C(0xd50320bf) ||
        (instruction & UINT32_C(0xfffff01f)) == UINT32_C(0xd503201f)) {
        decoded->kind = AVZ_NATIVE_OP_NOP;
        return 1;
    }

    /* CLREX clears the local exclusive monitor. Its CRm option is ignored. */
    if ((instruction & UINT32_C(0xfffff0ff)) ==
        UINT32_C(0xd503305f)) {
        decoded->kind = AVZ_NATIVE_OP_CLEAR_EXCLUSIVE;
        return 1;
    }

    if ((instruction & UINT32_C(0xfffff0ff)) == UINT32_C(0xd503309f) ||
        (instruction & UINT32_C(0xfffff0ff)) == UINT32_C(0xd50330bf) ||
        (instruction & UINT32_C(0xfffff0ff)) == UINT32_C(0xd50330df)) {
        decoded->kind = AVZ_NATIVE_OP_BARRIER;
        decoded->flags = (instruction >> 5) & 0x7;
        return 1;
    }

    if ((instruction & UINT32_C(0xfffff01f)) == UINT32_C(0xd503401f)) {
        uint8_t operation = (instruction >> 5) & 0x7;
        if (operation != 0x6 && operation != 0x7) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_PSTATE_IMMEDIATE;
        decoded->flags = operation;
        decoded->immediate = (int64_t)(((instruction >> 8) & 0xf) << 6);
        return 1;
    }

    if ((instruction & UINT32_C(0xffe0001f)) == UINT32_C(0xd4400000)) {
        decoded->kind = AVZ_NATIVE_OP_HALT;
        return 1;
    }

    if (instruction == UINT32_C(0xd69f03e0)) {
        decoded->kind = AVZ_NATIVE_OP_EXCEPTION_RETURN;
        return 1;
    }

    if ((instruction & UINT32_C(0xffe0001f)) == UINT32_C(0xd4000001) ||
        (instruction & UINT32_C(0xffe0001f)) == UINT32_C(0xd4000002) ||
        (instruction & UINT32_C(0xffe0001f)) == UINT32_C(0xd4000003) ||
        (instruction & UINT32_C(0xffe0001f)) == UINT32_C(0xd4200000)) {
        decoded->kind = AVZ_NATIVE_OP_SYNCHRONOUS_EXCEPTION;
        return 1;
    }

    if ((instruction & UINT32_C(0xfff00000)) == UINT32_C(0xd5300000)) {
        decoded->kind = AVZ_NATIVE_OP_SYSTEM_REGISTER_READ;
        decoded->rt = instruction & 0x1f;
        return 1;
    }

    if ((instruction & UINT32_C(0xfff00000)) == UINT32_C(0xd5100000)) {
        decoded->kind = AVZ_NATIVE_OP_SYSTEM_REGISTER_WRITE;
        decoded->rt = instruction & 0x1f;
        return 1;
    }

    if ((instruction & UINT32_C(0xfff80000)) == UINT32_C(0xd5080000)) {
        decoded->kind = AVZ_NATIVE_OP_SYSTEM_INSTRUCTION;
        decoded->rt = instruction & 0x1f;
        return 1;
    }

    if ((instruction & UINT32_C(0x9f000000)) == UINT32_C(0x10000000) ||
        (instruction & UINT32_C(0x9f000000)) == UINT32_C(0x90000000)) {
        int page = (instruction & UINT32_C(0x9f000000)) == UINT32_C(0x90000000);
        uint64_t immlo = (instruction >> 29) & 3;
        uint64_t immhi = (instruction >> 5) & 0x7ffff;
        int64_t offset = sign_extend_u64((immhi << 2) | immlo, 21);
        decoded->kind = AVZ_NATIVE_OP_ADR;
        decoded->rd = instruction & 0x1f;
        decoded->flags = page ? 1 : 0;
        decoded->immediate = page ? offset * INT64_C(4096) : offset;
        return 1;
    }

    if ((instruction & UINT32_C(0x7e000000)) == UINT32_C(0x34000000)) {
        decoded->kind = AVZ_NATIVE_OP_CBZ;
        decoded->rt = instruction & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->flags = ((instruction >> 24) & 1) ? 1 : 0;
        decoded->immediate = decode_scaled_signed_immediate(
            (instruction >> 5) & 0x7ffff,
            19,
            4
        );
        return 1;
    }

    if ((instruction & UINT32_C(0x7e000000)) == UINT32_C(0x36000000)) {
        decoded->kind = AVZ_NATIVE_OP_TBZ;
        decoded->rt = instruction & 0x1f;
        decoded->shift_amount = (uint8_t)((((instruction >> 31) & 1) << 5) | ((instruction >> 19) & 0x1f));
        decoded->flags = ((instruction >> 24) & 1) ? 1 : 0;
        decoded->immediate = decode_scaled_signed_immediate(
            (instruction >> 5) & 0x3fff,
            14,
            4
        );
        return 1;
    }

    if ((instruction & UINT32_C(0xff000010)) == UINT32_C(0x54000000)) {
        decoded->kind = AVZ_NATIVE_OP_BCOND;
        decoded->condition = instruction & 0xf;
        decoded->immediate = decode_scaled_signed_immediate(
            (instruction >> 5) & 0x7ffff,
            19,
            4
        );
        return 1;
    }

    if ((instruction & UINT32_C(0x3fe00c10)) == UINT32_C(0x3a400000)) {
        decoded->kind = AVZ_NATIVE_OP_CONDITIONAL_COMPARE_REGISTER;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->condition = (instruction >> 12) & 0xf;
        decoded->flags = (uint8_t)((instruction >> 30) & 1);
        decoded->immediate = (int64_t)((instruction & 0xf) << 28);
        return 1;
    }

    if ((instruction & UINT32_C(0x3fe00c10)) == UINT32_C(0x3a400800)) {
        decoded->kind = AVZ_NATIVE_OP_CONDITIONAL_COMPARE_IMMEDIATE;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->condition = (instruction >> 12) & 0xf;
        decoded->flags = (uint8_t)((instruction >> 30) & 1);
        decoded->immediate = (int64_t)((instruction >> 16) & 0x1f);
        decoded->immediate2 = (int64_t)((instruction & 0xf) << 28);
        return 1;
    }

    if ((instruction & UINT32_C(0x1fe00800)) == UINT32_C(0x1a800000)) {
        uint8_t operation = (instruction >> 10) & 3;
        if (operation > 1) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_CONDITIONAL_SELECT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->condition = (instruction >> 12) & 0xf;
        decoded->flags = (uint8_t)(operation | (((instruction >> 30) & 1) ? 4 : 0));
        return 1;
    }

    if ((instruction & UINT32_C(0x1f200000)) == UINT32_C(0x0b000000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        uint8_t shift_amount = (instruction >> 10) & 0x3f;
        if (!is_64 && shift_amount >= 32) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_ADD_SUB_SHIFTED_REGISTER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = is_64 ? 64 : 32;
        decoded->shift_type = (instruction >> 22) & 3;
        decoded->shift_amount = shift_amount;
        decoded->flags = (((instruction >> 30) & 1) ? 1 : 0) |
            (((instruction >> 29) & 1) ? 2 : 0);
        return decoded->shift_type <= 2;
    }

    if ((instruction & UINT32_C(0x1fe0fc00)) == UINT32_C(0x1a000000)) {
        decoded->kind = AVZ_NATIVE_OP_ADD_SUB_CARRY;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->flags = (uint8_t)((((instruction >> 30) & 1) ? 1 : 0) |
            (((instruction >> 29) & 1) ? 2 : 0));
        return 1;
    }

    if ((instruction & UINT32_C(0x1f000000)) == UINT32_C(0x0a000000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        uint8_t shift_amount = (instruction >> 10) & 0x3f;
        uint8_t shift_type = (instruction >> 22) & 3;
        if (!is_64 && shift_amount >= 32) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_LOGICAL_SHIFTED_REGISTER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = is_64 ? 64 : 32;
        decoded->shift_type = shift_type;
        decoded->shift_amount = shift_amount;
        decoded->flags = (uint8_t)(((instruction >> 29) & 3) |
            (((instruction >> 21) & 1) ? 4 : 0));
        return 1;
    }

    if ((instruction & UINT32_C(0x7fa00000)) == UINT32_C(0x13800000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        unsigned bits = is_64 ? 64 : 32;
        uint8_t n = (instruction >> 22) & 1;
        uint8_t lsb = (instruction >> 10) & 0x3f;
        if ((n != 0) != is_64 || lsb >= bits) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_EXTRACT_REGISTER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)bits;
        decoded->shift_amount = lsb;
        return 1;
    }

    if ((instruction & UINT32_C(0x1f800000)) == UINT32_C(0x12000000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        unsigned bits = is_64 ? 64 : 32;
        uint64_t immediate = 0;
        if (!decode_logical_immediate(
                (instruction >> 22) & 1,
                (instruction >> 16) & 0x3f,
                (instruction >> 10) & 0x3f,
                bits,
                &immediate
            )) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_LOGICAL_IMMEDIATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)bits;
        decoded->flags = (instruction >> 29) & 3;
        decoded->immediate = (int64_t)immediate;
        return 1;
    }

    if ((instruction & UINT32_C(0xfffffc1f)) == UINT32_C(0xd65f0000) ||
        (instruction & UINT32_C(0xfffffc1f)) == UINT32_C(0xd61f0000) ||
        (instruction & UINT32_C(0xfffffc1f)) == UINT32_C(0xd63f0000)) {
        decoded->kind = AVZ_NATIVE_OP_REGISTER_BRANCH;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = ((instruction & UINT32_C(0xfffffc1f)) == UINT32_C(0xd63f0000)) ? 1 : 0;
        return 1;
    }

    if ((instruction & UINT32_C(0x1f800000)) == UINT32_C(0x13000000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        unsigned bits = is_64 ? 64 : 32;
        uint8_t opcode = (instruction >> 29) & 3;
        uint8_t n = (instruction >> 22) & 1;
        uint8_t immr = (instruction >> 16) & 0x3f;
        uint8_t imms = (instruction >> 10) & 0x3f;
        uint64_t write_mask = 0;
        uint64_t top_mask = 0;
        if (opcode == 3 || !decode_bitfield_masks(n, immr, imms, bits, &write_mask, &top_mask)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_BITFIELD_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)bits;
        decoded->flags = opcode;
        decoded->shift_amount = immr;
        decoded->condition = imms;
        decoded->immediate = (int64_t)write_mask;
        decoded->immediate2 = (int64_t)top_mask;
        return 1;
    }

    if ((instruction & UINT32_C(0x5fe00000)) == UINT32_C(0x5ac00000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        uint8_t opcode = (instruction >> 10) & 0x3f;
        if (!(opcode == 0x00 || opcode == 0x01 || opcode == 0x02 ||
              (opcode == 0x03 && is_64) || opcode == 0x04 || opcode == 0x05)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_DATA_PROCESSING_ONE_SOURCE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = is_64 ? 64 : 32;
        decoded->flags = opcode;
        return 1;
    }

    if ((instruction & UINT32_C(0x7fe00000)) == UINT32_C(0x1ac00000)) {
        uint8_t opcode = (instruction >> 10) & 0x3f;
        if (!(opcode == 0x02 || opcode == 0x03 ||
              opcode == 0x08 || opcode == 0x09 || opcode == 0x0a || opcode == 0x0b ||
              (opcode >= 0x10 && opcode <= 0x17))) {
            return 0;
        }
        unsigned crc_bytes = 1u << (opcode & 3u);
        if (opcode >= 0x10 && opcode <= 0x17 &&
            ((crc_bytes == 8u) != (((instruction >> 31) & 1u) != 0u))) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_DATA_PROCESSING_TWO_SOURCE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->flags = opcode;
        return 1;
    }

    if ((instruction & UINT32_C(0x7fe00000)) == UINT32_C(0x1b000000)) {
        decoded->kind = AVZ_NATIVE_OP_MULTIPLY_ADD_SUBTRACT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->rt = (instruction >> 10) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->flags = ((instruction >> 15) & 1) ? 1 : 0;
        return 1;
    }

    if ((instruction & UINT32_C(0x7fe00000)) == UINT32_C(0x1b200000)) {
        decoded->kind = AVZ_NATIVE_OP_SIGNED_MULTIPLY_LONG_ADD_SUBTRACT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->rt = (instruction >> 10) & 0x1f;
        decoded->flags = ((instruction >> 15) & 1) ? 1 : 0;
        return 1;
    }

    if ((instruction & UINT32_C(0x7fe00000)) == UINT32_C(0x1ba00000)) {
        decoded->kind = AVZ_NATIVE_OP_UNSIGNED_MULTIPLY_LONG_ADD_SUBTRACT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->rt = (instruction >> 10) & 0x1f;
        decoded->flags = ((instruction >> 15) & 1) ? 1 : 0;
        return 1;
    }

    if ((instruction & UINT32_C(0xffe0fc00)) == UINT32_C(0x9b407c00)) {
        decoded->kind = AVZ_NATIVE_OP_SIGNED_MULTIPLY_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        return 1;
    }

    if ((instruction & UINT32_C(0xffe0fc00)) == UINT32_C(0x9bc07c00)) {
        decoded->kind = AVZ_NATIVE_OP_UNSIGNED_MULTIPLY_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        return 1;
    }

    if ((instruction & UINT32_C(0x1f200000)) == UINT32_C(0x0b200000)) {
        uint8_t shift = (instruction >> 10) & 7;
        if (shift > 4) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_ADD_SUB_EXTENDED_REGISTER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1) ? 64 : 32;
        decoded->condition = (instruction >> 13) & 7;
        decoded->shift_amount = shift;
        decoded->flags = (((instruction >> 30) & 1) ? 1 : 0) |
            (((instruction >> 29) & 1) ? 2 : 0);
        return 1;
    }

    if ((instruction & UINT32_C(0x3f000000)) == UINT32_C(0x1c000000)) {
        uint8_t opc = (instruction >> 30) & 3;
        if (opc == 3) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_LOAD_LITERAL;
        decoded->rt = instruction & 0x1f;
        decoded->immediate = decode_scaled_signed_immediate(
            (instruction >> 5) & 0x7ffff,
            19,
            4
        );
        decoded->width = (uint8_t)(4u << opc);
        decoded->bits = (uint8_t)(decoded->width * 8u);
        return 1;
    }

    if ((instruction & UINT32_C(0x3f000000)) == UINT32_C(0x18000000)) {
        decoded->kind = AVZ_NATIVE_OP_LOAD_LITERAL;
        decoded->rt = instruction & 0x1f;
        decoded->flags = (instruction >> 30) & 3;
        decoded->immediate = decode_scaled_signed_immediate(
            (instruction >> 5) & 0x7ffff,
            19,
            4
        );
        decoded->width = decoded->flags == 1 ? 8 : 4;
        decoded->bits = (uint8_t)(decoded->width * 8);
        return 1;
    }

    if ((instruction & UINT32_C(0x1f800000)) == UINT32_C(0x12800000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        uint32_t opcode = (instruction >> 29) & 3;
        uint32_t hw = (instruction >> 21) & 3;
        if ((!is_64 && hw > 1) || opcode == 1) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_MOVE_WIDE;
        decoded->rd = instruction & 0x1f;
        decoded->bits = is_64 ? 64 : 32;
        decoded->flags = (uint8_t)opcode;
        decoded->shift_amount = (uint8_t)(hw * 16);
        decoded->immediate = (int64_t)((uint64_t)((instruction >> 5) & 0xffff) << decoded->shift_amount);
        return 1;
    }

    if ((instruction & UINT32_C(0x1f000000)) == UINT32_C(0x11000000)) {
        int is_64 = ((instruction >> 31) & 1) != 0;
        uint64_t imm = (uint64_t)((instruction >> 10) & 0xfff);
        unsigned shift = ((instruction >> 22) & 3) == 1 ? 12 : 0;
        decoded->kind = AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = is_64 ? 64 : 32;
        decoded->flags = (((instruction >> 30) & 1) ? 1 : 0) |
            (((instruction >> 29) & 1) ? 2 : 0);
        decoded->immediate = (int64_t)(imm << shift);
        return 1;
    }

    switch (instruction & UINT32_C(0xffc00000)) {
    case UINT32_C(0x39000000):
    case UINT32_C(0x39400000):
    case UINT32_C(0x39800000):
    case UINT32_C(0x39c00000):
    case UINT32_C(0x79000000):
    case UINT32_C(0x79400000):
    case UINT32_C(0x79800000):
    case UINT32_C(0x79c00000):
    case UINT32_C(0xb9000000):
    case UINT32_C(0xb9400000):
    case UINT32_C(0xb9800000):
    case UINT32_C(0xf9000000):
    case UINT32_C(0xf9400000):
    case UINT32_C(0xf9800000): {
        uint32_t masked = instruction & UINT32_C(0xffc00000);
        if (masked == UINT32_C(0xf9800000)) {
            decoded->kind = AVZ_NATIVE_OP_NOP;
            return 1;
        }
        uint8_t size = (instruction >> 30) & 3;
        uint8_t width = (uint8_t)(1u << size);
        uint8_t sign_extend = 0;
        uint8_t result32 = 0;
        uint8_t is_load = ((instruction >> 22) & 1) != 0;
        uint64_t imm12 = (instruction >> 10) & 0xfff;
        switch (masked) {
        case UINT32_C(0x39800000):
        case UINT32_C(0x79800000):
        case UINT32_C(0xb9800000):
            sign_extend = 1;
            is_load = 1;
            break;
        case UINT32_C(0x39c00000):
        case UINT32_C(0x79c00000):
            sign_extend = 1;
            result32 = 1;
            is_load = 1;
            break;
        default:
            break;
        }
        decoded->kind = AVZ_NATIVE_OP_LOAD_STORE_UNSIGNED_IMMEDIATE;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = width;
        decoded->bits = (uint8_t)(width * 8);
        decoded->flags = (is_load ? 1 : 0) |
            (sign_extend ? 2 : 0) |
            (result32 ? 4 : 0);
        decoded->immediate = (int64_t)(imm12 * width);
        return 1;
    }
    default:
        break;
    }

    if ((instruction & UINT32_C(0x3b000000)) == UINT32_C(0x38000000)) {
        uint8_t vector = (instruction >> 26) & 1;
        uint8_t size = (instruction >> 30) & 3;
        uint8_t opcode = (instruction >> 22) & 3;
        uint8_t mode = (instruction >> 10) & 3;
        uint8_t scale = (uint8_t)(size | ((opcode & 2u) << 1u));
        if (vector != 0 && scale <= 4 && mode != 2) {
            int64_t imm9 = sign_extend_u64((instruction >> 12) & 0x1ff, 9);
            int64_t address_offset = imm9;
            int64_t writeback_offset = 0;
            uint8_t writeback = 0;
            if (mode == 1) {
                address_offset = 0;
                writeback_offset = imm9;
                writeback = 1;
            } else if (mode == 3) {
                writeback_offset = imm9;
                writeback = 1;
            }
            decoded->kind = AVZ_NATIVE_OP_SIMD_FP_LOAD_STORE_IMMEDIATE;
            decoded->rt = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->width = (uint8_t)(1u << scale);
            decoded->bits = (uint8_t)(decoded->width * 8u);
            decoded->flags = ((opcode & 1u) != 0 ? 1 : 0) | (writeback ? 8 : 0);
            decoded->immediate = address_offset;
            decoded->immediate2 = writeback_offset;
            return 1;
        }
    }

    /* Scalar LSE RMW operations, including relaxed/A/L/AL ordering forms. */
    if ((instruction & UINT32_C(0x3f200c00)) == UINT32_C(0x38200000)) {
        uint8_t opcode = (instruction >> 12) & 0xf;
        uint8_t operation;
        switch (opcode) {
        case 0: operation = AVZ_NATIVE_LSE_ADD; break;
        case 1: operation = AVZ_NATIVE_LSE_CLEAR; break;
        case 2: operation = AVZ_NATIVE_LSE_XOR; break;
        case 3: operation = AVZ_NATIVE_LSE_SET; break;
        case 4: operation = AVZ_NATIVE_LSE_SIGNED_MAX; break;
        case 5: operation = AVZ_NATIVE_LSE_SIGNED_MIN; break;
        case 6: operation = AVZ_NATIVE_LSE_UNSIGNED_MAX; break;
        case 7: operation = AVZ_NATIVE_LSE_UNSIGNED_MIN; break;
        case 8: operation = AVZ_NATIVE_LSE_SWAP; break;
        default: return 0;
        }
        uint8_t size = (instruction >> 30) & 3;
        decoded->kind = AVZ_NATIVE_OP_LSE_ATOMIC;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = (uint8_t)(1u << size);
        decoded->bits = (uint8_t)(decoded->width * 8u);
        decoded->condition = operation;
        decoded->flags = ((((instruction >> 23) & 1u) != 0u) ? 1u : 0u) |
            ((((instruction >> 22) & 1u) != 0u) ? 2u : 0u);
        return 1;
    }

    if (((instruction >> 26) & 1u) == 0 &&
        (instruction & UINT32_C(0x3b000000)) == UINT32_C(0x38000000) &&
        (instruction & UINT32_C(0x3b200c00)) != UINT32_C(0x38200800)) {
        uint8_t size = (instruction >> 30) & 3;
        uint8_t opcode = (instruction >> 22) & 3;
        int64_t imm9 = sign_extend_u64((instruction >> 12) & 0x1ff, 9);
        uint8_t mode = (instruction >> 10) & 3;
        uint8_t width = (uint8_t)(1u << size);
        int64_t address_offset;
        int64_t writeback_offset = 0;
        uint8_t writeback = 0;

        if (opcode == 2u && size == 3u && mode == 0u) {
            decoded->kind = AVZ_NATIVE_OP_NOP;
            return 1;
        }

        switch (mode) {
        case 0:
        case 2:
            address_offset = imm9;
            break;
        case 1:
            address_offset = 0;
            writeback_offset = imm9;
            writeback = 1;
            break;
        case 3:
            address_offset = imm9;
            writeback_offset = imm9;
            writeback = 1;
            break;
        default:
            return 0;
        }

        if (opcode == 2 && size > 2) {
            return 0;
        }
        if (opcode == 3 && size > 1) {
            return 0;
        }

        decoded->kind = AVZ_NATIVE_OP_LOAD_STORE_SIGNED_IMMEDIATE;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = width;
        decoded->bits = (uint8_t)(width * 8);
        decoded->flags = (opcode != 0 ? 1 : 0) |
            (opcode >= 2 ? 2 : 0) |
            (opcode == 3 ? 4 : 0) |
            (writeback ? 8 : 0);
        decoded->immediate = address_offset;
        decoded->immediate2 = writeback_offset;
        return 1;
    }

    if ((instruction & UINT32_C(0x3f200c00)) == UINT32_C(0x3c200800)) {
        uint8_t size = (instruction >> 30) & 3;
        uint8_t opcode = (instruction >> 22) & 3;
        uint8_t option = (instruction >> 13) & 7;
        uint8_t scale = (uint8_t)(size | ((opcode & 2u) << 1u));

        if (!(option == 2 || option == 3 || option == 6 || option == 7) || scale > 4) {
            return 0;
        }

        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_LOAD_STORE_REGISTER_OFFSET;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->width = (uint8_t)(1u << scale);
        decoded->bits = (uint8_t)(decoded->width * 8u);
        decoded->condition = option;
        decoded->shift_amount = ((instruction >> 12) & 1) ? scale : 0;
        decoded->flags = opcode & 1u;
        return 1;
    }

    if ((instruction & UINT32_C(0x3b200c00)) == UINT32_C(0x38200800)) {
        uint8_t size = (instruction >> 30) & 3;
        uint8_t opcode = (instruction >> 22) & 3;
        uint8_t option = (instruction >> 13) & 7;
        uint8_t shift = ((instruction >> 12) & 1) ? size : 0;
        uint8_t width = (uint8_t)(1u << size);

        if (!(option == 2 || option == 3 || option == 6 || option == 7)) {
            return 0;
        }
        if (opcode == 2 && size == 3) {
            decoded->kind = AVZ_NATIVE_OP_NOP;
            return 1;
        }
        if (opcode == 2 && size > 2) {
            return 0;
        }
        if (opcode == 3 && size > 1) {
            return 0;
        }

        decoded->kind = AVZ_NATIVE_OP_LOAD_STORE_REGISTER_OFFSET;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->width = width;
        decoded->bits = (uint8_t)(width * 8);
        decoded->condition = option;
        decoded->shift_amount = shift;
        decoded->flags = (opcode != 0 ? 1 : 0) |
            (opcode >= 2 ? 2 : 0) |
            (opcode == 3 ? 4 : 0);
        return 1;
    }

    if ((instruction & UINT32_C(0x3fa0fc00)) == UINT32_C(0x0880fc00)) {
        uint8_t size = (instruction >> 30) & 3;
        uint8_t rs = (instruction >> 16) & 0x1f;
        if (rs != 31) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_LOAD_ACQUIRE_STORE_RELEASE;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = (uint8_t)(1u << size);
        decoded->bits = (uint8_t)(decoded->width * 8);
        decoded->flags = ((instruction >> 22) & 1) ? 1 : 0;
        return 1;
    }

    /* CAS{A,L,AL}{B,H}: size, acquire (bit 22), and release (bit 15). */
    if ((instruction & UINT32_C(0x3fa07c00)) == UINT32_C(0x08a07c00)) {
        uint8_t size = (instruction >> 30) & 3;
        decoded->kind = AVZ_NATIVE_OP_LSE_ATOMIC;
        decoded->rd = (instruction >> 16) & 0x1f;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = (uint8_t)(1u << size);
        decoded->bits = (uint8_t)(decoded->width * 8u);
        decoded->condition = AVZ_NATIVE_LSE_COMPARE_EXCHANGE;
        decoded->flags = ((((instruction >> 22) & 1u) != 0u) ? 1u : 0u) |
            ((((instruction >> 15) & 1u) != 0u) ? 2u : 0u);
        return 1;
    }

    if ((instruction & UINT32_C(0x3fa07c00)) == UINT32_C(0x08007c00)) {
        uint8_t size = (instruction >> 30) & 3;
        uint8_t rs = (instruction >> 16) & 0x1f;
        uint8_t is_load = ((instruction >> 22) & 1) != 0;
        if (is_load && rs != 31) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_LOAD_STORE_EXCLUSIVE;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rd = rs;
        decoded->width = (uint8_t)(1u << size);
        decoded->bits = (uint8_t)(decoded->width * 8u);
        decoded->flags = (is_load ? 1u : 0u) |
            ((((instruction >> 15) & 1u) != 0u) ? 2u : 0u);
        return 1;
    }

    if ((instruction & UINT32_C(0x3fa00000)) == UINT32_C(0x08200000)) {
        uint8_t size = (instruction >> 30) & 3;
        uint8_t rs = (instruction >> 16) & 0x1f;
        uint8_t is_load = ((instruction >> 22) & 1) != 0;
        if (size < 2 || (is_load && rs != 31)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_LOAD_STORE_EXCLUSIVE_PAIR;
        decoded->rt = instruction & 0x1f;
        decoded->rd = (instruction >> 10) & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = rs;
        decoded->width = size == 2 ? 4 : 8;
        decoded->bits = (uint8_t)(decoded->width * 8u);
        decoded->flags = (is_load ? 1u : 0u) |
            ((((instruction >> 15) & 1u) != 0u) ? 2u : 0u);
        return 1;
    }

    switch (instruction & UINT32_C(0xffc00000)) {
    case UINT32_C(0x3d000000):
    case UINT32_C(0x3d400000):
    case UINT32_C(0x7d000000):
    case UINT32_C(0x7d400000):
    case UINT32_C(0xbd000000):
    case UINT32_C(0xbd400000):
    case UINT32_C(0xfd000000):
    case UINT32_C(0xfd400000):
    case UINT32_C(0x3d800000):
    case UINT32_C(0x3dc00000): {
        uint32_t masked = instruction & UINT32_C(0xffc00000);
        uint8_t width = 1;
        if (masked == UINT32_C(0x7d000000) || masked == UINT32_C(0x7d400000)) {
            width = 2;
        } else if (masked == UINT32_C(0xbd000000) || masked == UINT32_C(0xbd400000)) {
            width = 4;
        } else if (masked == UINT32_C(0xfd000000) || masked == UINT32_C(0xfd400000)) {
            width = 8;
        } else if (masked == UINT32_C(0x3d800000) || masked == UINT32_C(0x3dc00000)) {
            width = 16;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_LOAD_STORE_IMMEDIATE;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = width;
        decoded->bits = (uint8_t)(width * 8u);
        decoded->flags = (masked & UINT32_C(0x00400000)) != 0 ? 1 : 0;
        decoded->immediate = (int64_t)((uint64_t)((instruction >> 10) & 0xfff) * width);
        return 1;
    }
    default:
        break;
    }

    if ((instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x0e003c00) ||
        (instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x0e002c00)) {
        uint32_t imm5 = (instruction >> 16) & 0x1f;
        uint32_t q = (instruction >> 30) & 1u;
        unsigned signed_move = ((instruction >> 12) & 1u) == 0u;
        if (imm5 == 0) {
            return 0;
        }
        unsigned trailing = 0;
        while (((imm5 >> trailing) & 1u) == 0u) {
            trailing++;
        }
        unsigned element_bits = 8u << trailing;
        unsigned lane = imm5 >> (trailing + 1u);
        if (signed_move ? element_bits >= (q != 0u ? 64u : 32u)
                        : (element_bits > 64u || (element_bits == 64u) != (q != 0u))) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_MOVE_VECTOR_ELEMENT_TO_GENERAL;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->condition = (uint8_t)lane;
        decoded->flags = (uint8_t)(signed_move | (q << 1));
        return 1;
    }

    if ((instruction & UINT32_C(0xffe0fc00)) == UINT32_C(0x5e000400)) {
        unsigned imm5 = (instruction >> 16) & 0x1fu;
        if (imm5 == 0u) {
            return 0;
        }
        unsigned trailing = 0;
        while (((imm5 >> trailing) & 1u) == 0u) {
            trailing++;
        }
        unsigned element_bits = 8u << trailing;
        unsigned lane = imm5 >> (trailing + 1u);
        if (element_bits > 64u || lane >= 128u / element_bits) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_DUPLICATE_VECTOR_ELEMENT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->condition = (uint8_t)lane;
        decoded->flags = 2u;
        return 1;
    }

    if ((instruction & UINT32_C(0xbf20fc00)) == UINT32_C(0x0e000400)) {
        unsigned imm5 = (instruction >> 16) & 0x1fu;
        unsigned q = (instruction >> 30) & 1u;
        if (imm5 == 0) {
            return 0;
        }
        unsigned trailing = 0;
        while (((imm5 >> trailing) & 1u) == 0u) {
            trailing++;
        }
        unsigned element_bits = 8u << trailing;
        unsigned lane = imm5 >> (trailing + 1u);
        unsigned vector_bits = q != 0 ? 128u : 64u;
        if (element_bits > 64 || element_bits > vector_bits || lane >= 128u / element_bits) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_DUPLICATE_VECTOR_ELEMENT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->condition = (uint8_t)lane;
        decoded->flags = (uint8_t)q;
        return 1;
    }

    if ((instruction & UINT32_C(0xff80fc00)) == UINT32_C(0x5f005400)) {
        unsigned encoded_shift = (instruction >> 16) & 0x7fu;
        if (encoded_shift < 64u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_SCALAR_SHIFT_LEFT_IMMEDIATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = 64;
        decoded->shift_amount = (uint8_t)(encoded_shift - 64u);
        return 1;
    }

    /* immh=0 belongs to modified immediates, including ORR/BIC #imm, LSL #16. */
    if ((instruction & UINT32_C(0x00780000)) != 0u &&
        ((instruction & UINT32_C(0xbf80fc00)) == UINT32_C(0x0f005400) ||
         (instruction & UINT32_C(0xbf80fc00)) == UINT32_C(0x2f005400))) {
        unsigned encoded_shift = (instruction >> 16) & 0x7fu;
        unsigned q = (instruction >> 30) & 1u;
        if (encoded_shift < 8u) {
            return 0;
        }
        unsigned element_bits = 64u;
        if (encoded_shift < 16u) {
            element_bits = 8u;
        } else if (encoded_shift < 32u) {
            element_bits = 16u;
        } else if (encoded_shift < 64u) {
            element_bits = 32u;
        }
        if (element_bits == 64u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_SHIFT_LEFT_IMMEDIATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->shift_amount = (uint8_t)(encoded_shift - element_bits);
        decoded->flags = (uint8_t)(q |
            ((((instruction >> 29) & 1u) != 0u) ? 2u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xbf80f400)) == UINT32_C(0x0f008400)) {
        unsigned encoded_shift = (instruction >> 16) & 0x7fu;
        unsigned source_bits = 0u;
        if (encoded_shift >= 8u && encoded_shift < 16u) {
            source_bits = 16u;
        } else if (encoded_shift >= 16u && encoded_shift < 32u) {
            source_bits = 32u;
        } else if (encoded_shift >= 32u && encoded_shift < 64u) {
            source_bits = 64u;
        }
        if (source_bits != 0u) {
            decoded->kind = AVZ_NATIVE_OP_SIMD_NARROW_HIGH;
            decoded->rd = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->bits = (uint8_t)source_bits;
            decoded->shift_amount = (uint8_t)(source_bits - encoded_shift);
            decoded->flags = (uint8_t)(8u |
                ((instruction >> 30) & 1u) |
                ((((instruction >> 11) & 1u) != 0u) ? 16u : 0u));
            return 1;
        }
    }

    {
        uint32_t scalar_masked = instruction & UINT32_C(0xdf80fc00);
        uint32_t vector_masked = instruction & UINT32_C(0x9f80fc00);
        int is_scalar = scalar_masked == UINT32_C(0x5f000400) ||
            scalar_masked == UINT32_C(0x5f001400) ||
            scalar_masked == UINT32_C(0x5f002400) ||
            scalar_masked == UINT32_C(0x5f003400);
        int is_vector = vector_masked == UINT32_C(0x0f000400) ||
            vector_masked == UINT32_C(0x0f001400) ||
            vector_masked == UINT32_C(0x0f002400) ||
            vector_masked == UINT32_C(0x0f003400) ||
            vector_masked == UINT32_C(0x0f004400);
        if (is_scalar || is_vector) {
            unsigned encoded_shift = (instruction >> 16) & 0x7fu;
            unsigned element_bits = 64u;
            if (encoded_shift < 8u) {
                element_bits = 0u;
            } else if (encoded_shift < 16u) {
                element_bits = 8u;
            } else if (encoded_shift < 32u) {
                element_bits = 16u;
            } else if (encoded_shift < 64u) {
                element_bits = 32u;
            }
            unsigned q = (instruction >> 30) & 1u;
            if (element_bits != 0u &&
                (!is_scalar || element_bits == 64u) &&
                (!is_vector || element_bits != 64u || q != 0u)) {
                decoded->kind = AVZ_NATIVE_OP_SIMD_SHIFT_RIGHT_IMMEDIATE;
                decoded->rd = instruction & 0x1f;
                decoded->rn = (instruction >> 5) & 0x1f;
                decoded->bits = (uint8_t)element_bits;
                decoded->shift_amount = (uint8_t)(element_bits * 2u - encoded_shift);
                uint32_t operation = is_scalar ? scalar_masked : vector_masked;
                decoded->flags = (uint8_t)((is_vector && q != 0u ? 1u : 0u) |
                    (((instruction >> 29) & 1u) != 0 ? 2u : 0u) |
                    (is_scalar ? 4u : 0u) |
                    (operation == UINT32_C(0x0f004400) ? 8u : 0u) |
                    ((operation == UINT32_C(0x0f002400) ||
                      operation == UINT32_C(0x0f003400) ||
                      operation == UINT32_C(0x5f002400) ||
                      operation == UINT32_C(0x5f003400)) ? 16u : 0u) |
                    ((operation == UINT32_C(0x0f001400) ||
                      operation == UINT32_C(0x0f003400) ||
                      operation == UINT32_C(0x5f001400) ||
                      operation == UINT32_C(0x5f003400)) ? 32u : 0u));
                return 1;
            }
        }
    }

    if ((instruction & UINT32_C(0x9f3efc00)) == UINT32_C(0x0e30a800)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u || (size == 2u && q == 0u)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_ACROSS_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(q |
            ((((instruction >> 29) & 1u) != 0) ? 4u : 0u) |
            8u |
            ((((instruction >> 16) & 1u) != 0) ? 16u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xbf3ffc00)) == UINT32_C(0x0e31b800)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2 || (size == 2 && q == 0)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_ACROSS_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)q;
        return 1;
    }

    if ((instruction & UINT32_C(0x9f3ffc00)) == UINT32_C(0x0e303800)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u || (size == 2u && q == 0u)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_ACROSS_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(q | 2u |
            ((((instruction >> 29) & 1u) != 0) ? 4u : 0u));
        return 1;
    }

    /* S/UADDLP and S/UADALP differ only in accumulation (bit 14). */
    if ((instruction & UINT32_C(0x9f3fbc00)) == UINT32_C(0x0e202800)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_PAIRWISE_ADD_LONG;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)((((instruction >> 30) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 29) & 1u) != 0 ? 2u : 0u) |
            (((instruction >> 14) & 1u) != 0 ? 4u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xbf000000)) == UINT32_C(0x0d000000)) {
        unsigned post_index = (instruction >> 23) & 1u;
        unsigned offset_register = (instruction >> 16) & 0x1f;
        unsigned opcode = (instruction >> 13) & 7u;
        unsigned s = (instruction >> 12) & 1u;
        unsigned size = (instruction >> 10) & 3u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned structure_count = ((opcode & 1u) << 1) |
            ((instruction >> 21) & 1u);
        structure_count++;
        unsigned scale = opcode >> 1;
        unsigned replicate = scale == 3u;
        unsigned width;
        unsigned lane;

        if (!post_index && offset_register != 0) {
            return 0;
        }
        if (replicate) {
            if (((instruction >> 22) & 1u) == 0 || s != 0) {
                return 0;
            }
            width = 1u << size;
            lane = 0;
        } else if (scale == 0) {
            width = 1;
            lane = (q << 3) | (s << 2) | size;
        } else if (scale == 1 && (size & 1u) == 0) {
            width = 2;
            lane = (q << 2) | (s << 1) | (size >> 1);
        } else if (scale == 2 && size == 0) {
            width = 4;
            lane = (q << 1) | s;
        } else if (scale == 2 && size == 1 && s == 0) {
            width = 8;
            lane = q;
        } else {
            return 0;
        }

        decoded->kind = AVZ_NATIVE_OP_SIMD_LOAD_STORE_SINGLE_STRUCTURE_LANE;
        decoded->rd = (uint8_t)structure_count;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = offset_register;
        decoded->width = (uint8_t)width;
        decoded->bits = (uint8_t)(width * 8u);
        decoded->condition = (uint8_t)lane;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (replicate != 0 ? 32u : 0u) | (q != 0 ? 64u : 0u) |
            (post_index != 0 ? 8u : 0u) |
            (post_index != 0 && offset_register != 31 ? 16u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xbf200000)) == UINT32_C(0x0c000000)) {
        unsigned post_index = (instruction >> 23) & 1u;
        unsigned offset_register = (instruction >> 16) & 0x1f;
        unsigned opcode = (instruction >> 12) & 0xfu;
        unsigned register_count;

        switch (opcode) {
        case 0:
            register_count = 4;
            break;
        case 4:
            register_count = 3;
            break;
        case 8:
            register_count = 2;
            break;
        case 7:
            register_count = 1;
            break;
        case 10:
            register_count = 2;
            break;
        case 6:
            register_count = 3;
            break;
        case 2:
            register_count = 4;
            break;
        default:
            return 0;
        }
        if (!post_index && offset_register != 0) {
            return 0;
        }

        decoded->kind = AVZ_NATIVE_OP_SIMD_LOAD_STORE_MULTIPLE_STRUCTURE;
        decoded->rt = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = offset_register;
        decoded->width = ((instruction >> 30) & 1u) != 0 ? 16 : 8;
        decoded->bits = (uint8_t)(8u << ((instruction >> 10) & 3u));
        decoded->condition = (uint8_t)register_count;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (post_index != 0 ? 8u : 0u) |
            (post_index != 0 && offset_register != 31 ? 16u : 0u) |
            ((opcode == 0 || opcode == 4 || opcode == 8) ? 32u : 0u));
        return 1;
    }

    switch (instruction & UINT32_C(0xfffffc00)) {
    case UINT32_C(0x1e270000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_GENERAL_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 0;
        return 1;
    case UINT32_C(0x1e260000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_GENERAL_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 1;
        return 1;
    case UINT32_C(0x9e670000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_GENERAL_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 2;
        return 1;
    case UINT32_C(0x9e660000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_GENERAL_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 3;
        return 1;
    case UINT32_C(0x9eaf0000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_GENERAL_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 4;
        return 1;
    case UINT32_C(0x9eae0000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_GENERAL_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 5;
        return 1;
    case UINT32_C(0x1e204000):
    case UINT32_C(0x1e604000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_REGISTER_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = ((instruction >> 22) & 1) ? 1 : 0;
        return 1;
    case UINT32_C(0x1e624000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_PRECISION;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 0;
        return 1;
    case UINT32_C(0x1e22c000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_PRECISION;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 1;
        return 1;
    case UINT32_C(0x1ee24000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_PRECISION;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 2;
        return 1;
    case UINT32_C(0x1e23c000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_PRECISION;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = 3;
        return 1;
    case UINT32_C(0x1e20c000):
    case UINT32_C(0x1e60c000):
    case UINT32_C(0x1e214000):
    case UINT32_C(0x1e614000):
    case UINT32_C(0x1e21c000):
    case UINT32_C(0x1e61c000): {
        uint32_t masked = instruction & UINT32_C(0xfffffc00);
        uint8_t operation = 0;
        if (masked == UINT32_C(0x1e214000) || masked == UINT32_C(0x1e614000)) {
            operation = 1;
        } else if (masked == UINT32_C(0x1e21c000) || masked == UINT32_C(0x1e61c000)) {
            operation = 2;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_UNARY;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)(operation | (((instruction >> 22) & 1u) != 0 ? 4u : 0u));
        return 1;
    }
    case UINT32_C(0x1e244000):
    case UINT32_C(0x1e644000):
    case UINT32_C(0x1e24c000):
    case UINT32_C(0x1e64c000):
    case UINT32_C(0x1e254000):
    case UINT32_C(0x1e654000):
    case UINT32_C(0x1e25c000):
    case UINT32_C(0x1e65c000):
    case UINT32_C(0x1e264000):
    case UINT32_C(0x1e664000):
    case UINT32_C(0x1e274000):
    case UINT32_C(0x1e674000):
    case UINT32_C(0x1e27c000):
    case UINT32_C(0x1e67c000): {
        uint32_t masked = instruction & UINT32_C(0xfffffc00);
        unsigned operation;
        if (masked == UINT32_C(0x1e244000) || masked == UINT32_C(0x1e644000)) {
            operation = 1;
        } else if (masked == UINT32_C(0x1e24c000) || masked == UINT32_C(0x1e64c000)) {
            operation = 2;
        } else if (masked == UINT32_C(0x1e254000) || masked == UINT32_C(0x1e654000)) {
            operation = 3;
        } else if (masked == UINT32_C(0x1e25c000) || masked == UINT32_C(0x1e65c000)) {
            operation = 0;
        } else if (masked == UINT32_C(0x1e264000) || masked == UINT32_C(0x1e664000)) {
            operation = 4;
        } else {
            operation = 5;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_ROUND_INTEGRAL;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)(operation | (((instruction >> 22) & 1u) != 0 ? 8u : 0u));
        return 1;
    }
    case UINT32_C(0x5e21d800):
    case UINT32_C(0x5e61d800):
    case UINT32_C(0x7e21d800):
    case UINT32_C(0x7e61d800):
        decoded->kind = AVZ_NATIVE_OP_SIMD_SCALAR_SIGNED_INTEGER_TO_FP;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 29) & 1u) != 0 ? 2u : 0u));
        return 1;
    default:
        break;
    }

    switch (instruction & UINT32_C(0xbffffc00)) {
    case UINT32_C(0x0e216800): /* FCVTN/FCVTN2, single to half */
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_CONVERT_NARROW_WIDEN;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)(8u |
            ((((instruction >> 30) & 1u) != 0u) ? 2u : 0u));
        return 1;
    case UINT32_C(0x0e217800): /* FCVTL/FCVTL2, half to single */
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_CONVERT_NARROW_WIDEN;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)(
            1u | 4u |
            ((((instruction >> 30) & 1u) != 0u) ? 2u : 0u)
        );
        return 1;
    case UINT32_C(0x0e616800): /* FCVTN/FCVTN2 */
    case UINT32_C(0x0e617800): /* FCVTL/FCVTL2 */
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_CONVERT_NARROW_WIDEN;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)(
            (((instruction & UINT32_C(0x00001000)) != 0u) ? 1u : 0u) |
            ((((instruction >> 30) & 1u) != 0u) ? 2u : 0u)
        );
        return 1;
    case UINT32_C(0x0e21d800):
    case UINT32_C(0x0e61d800):
    case UINT32_C(0x2e21d800):
    case UINT32_C(0x2e61d800): {
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_SCALAR_SIGNED_INTEGER_TO_FP;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)(is_double |
            ((((instruction >> 29) & 1u) != 0u) ? 2u : 0u) |
            4u | (q << 3));
        return 1;
    }
    default:
        break;
    }

    if ((instruction & UINT32_C(0xffe01fe0)) == UINT32_C(0x1e201000) ||
        (instruction & UINT32_C(0xffe01fe0)) == UINT32_C(0x1e601000)) {
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_IMMEDIATE_MOVE;
        decoded->rd = instruction & 0x1f;
        decoded->immediate = (instruction >> 13) & 0xff;
        decoded->flags = ((instruction >> 22) & 1u) != 0 ? 1u : 0u;
        return 1;
    }

    switch (instruction & UINT32_C(0x7f3f0000)) {
    case UINT32_C(0x1e020000):
    case UINT32_C(0x1e030000): {
        unsigned source_bits = ((instruction >> 31) & 1u) != 0 ? 64u : 32u;
        unsigned fractional_bits = 64u - ((instruction >> 10) & 0x3fu);
        if (fractional_bits == 0 || fractional_bits > source_bits) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_INTEGER_TO_SCALAR_FP;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->shift_amount = (uint8_t)fractional_bits;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 31) & 1u) != 0 ? 2u : 0u) |
            (((instruction >> 16) & 1u) != 0 ? 4u : 0u));
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0x7fbffc00)) {
    case UINT32_C(0x1e220000):
    case UINT32_C(0x1e230000):
        decoded->kind = AVZ_NATIVE_OP_FP_INTEGER_TO_SCALAR_FP;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 31) & 1u) != 0 ? 2u : 0u) |
            (((instruction >> 16) & 1u) != 0 ? 4u : 0u));
        return 1;
    default:
        break;
    }

    if ((instruction & UINT32_C(0xff800000)) == UINT32_C(0x1f000000)) {
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_FUSED_MULTIPLY_ADD;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rt = (instruction >> 10) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 15) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 21) & 1u) != 0 ? 2u : 0u) |
            (((instruction >> 22) & 1u) != 0 ? 4u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xbfa0fc00)) == UINT32_C(0x2ea0d400)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_SCALAR_FP_ABSOLUTE_DIFFERENCE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)(is_double | 2u | (q << 2));
        return 1;
    }

    switch (instruction & UINT32_C(0xffe0fc00)) {
    case UINT32_C(0x7ea0d400):
    case UINT32_C(0x7ee0d400):
        decoded->kind = AVZ_NATIVE_OP_SIMD_SCALAR_FP_ABSOLUTE_DIFFERENCE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = ((instruction >> 22) & 1u) != 0 ? 1u : 0u;
        return 1;
    default:
        break;
    }

    if ((instruction & UINT32_C(0x9f20f400)) == UINT32_C(0x0e206400)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size == 3u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_INTEGER_MINMAX;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) |
            ((((instruction >> 29) & 1u) != 0u) ? 2u : 0u) |
            ((((instruction >> 11) & 1u) != 0u) ? 4u : 0u));
        return 1;
    }

    /* Vector FADDP adds adjacent pairs from each source, in source order. */
    if ((instruction & UINT32_C(0xbfa0fc00)) == UINT32_C(0x2e20d400)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_ARITHMETIC;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)(64u | 8u | (q << 4) | (is_double << 2));
        return 1;
    }

    /* Scalar FADDP reduces Vn.2S/2D using the existing lane-selected add. */
    if ((instruction & UINT32_C(0xffbffc00)) == UINT32_C(0x7e30d800)) {
        unsigned is_double = (instruction >> 22) & 1u;
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_ARITHMETIC;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = decoded->rn;
        decoded->bits = is_double ? 64u : 32u;
        decoded->condition = 1u;
        decoded->flags = (uint8_t)(32u | (is_double << 2));
        return 1;
    }

    switch (instruction & UINT32_C(0xbfa0fc00)) {
    case UINT32_C(0x0e20c400):
    case UINT32_C(0x0ea0c400):
    case UINT32_C(0x0e20f400):
    case UINT32_C(0x0ea0f400): {
        uint32_t masked = instruction & UINT32_C(0xbfa0fc00);
        unsigned operation = masked == UINT32_C(0x0e20c400) ? 0u
            : masked == UINT32_C(0x0ea0c400) ? 1u
            : masked == UINT32_C(0x0e20f400) ? 2u : 3u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_MINMAX;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)(operation | (is_double << 2) | 8u | (q << 4));
        return 1;
    }
    default:
        break;
    }

    /* FRECPE/FRSQRTE, scalar and vector single/double-precision forms. */
    switch (instruction & UINT32_C(0xbfbffc00)) {
    case UINT32_C(0x0ea1d800):
    case UINT32_C(0x2ea1d800): {
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_RECIPROCAL_ESTIMATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 29) & 1u) != 0u ? 1u : 0u) |
            (is_double << 1) | 4u | (q << 3));
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xffbffc00)) {
    case UINT32_C(0x5ea1d800):
    case UINT32_C(0x7ea1d800):
        decoded->kind = AVZ_NATIVE_OP_FP_RECIPROCAL_ESTIMATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 29) & 1u) != 0u ? 1u : 0u) |
            ((((instruction >> 22) & 1u) != 0u) ? 2u : 0u));
        return 1;
    default:
        break;
    }

    /* FRECPS/FRSQRTS, scalar and vector single/double-precision forms. */
    switch (instruction & UINT32_C(0xbfa0fc00)) {
    case UINT32_C(0x0e20fc00):
    case UINT32_C(0x0ea0fc00): {
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_RECIPROCAL_STEP;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 23) & 1u) != 0u ? 1u : 0u) |
            (is_double << 1) | 4u | (q << 3));
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xffa0fc00)) {
    case UINT32_C(0x5e20fc00):
    case UINT32_C(0x5ea0fc00):
        decoded->kind = AVZ_NATIVE_OP_FP_RECIPROCAL_STEP;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 23) & 1u) != 0u ? 1u : 0u) |
            ((((instruction >> 22) & 1u) != 0u) ? 2u : 0u));
        return 1;
    default:
        break;
    }

    /* FMLA/FMLS (vector), for the base single- and double-precision forms. */
    switch (instruction & UINT32_C(0xbfa0fc00)) {
    case UINT32_C(0x0e20cc00):
    case UINT32_C(0x0ea0cc00): {
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_FUSED_MULTIPLY_ADD;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->rt = decoded->rd;
        decoded->bits = (uint8_t)(is_double != 0u ? 64u : 32u);
        decoded->flags = (uint8_t)((((instruction >> 23) & 1u) != 0u ? 1u : 0u) |
            (is_double << 2) | 8u | (q << 4));
        return 1;
    }
    default:
        break;
    }

    /* FABS/FNEG/FSQRT (vector), excluding the separate FP16 encodings. */
    switch (instruction & UINT32_C(0xbfbffc00)) {
    case UINT32_C(0x0ea0f800):
    case UINT32_C(0x2ea0f800):
    case UINT32_C(0x2ea1f800): {
        uint32_t masked = instruction & UINT32_C(0xbfbffc00);
        unsigned operation = masked == UINT32_C(0x0ea0f800) ? 0u
            : masked == UINT32_C(0x2ea0f800) ? 1u : 2u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_UNARY;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(is_double != 0u ? 64u : 32u);
        decoded->flags = (uint8_t)(operation | (is_double << 2) | 8u | (q << 4));
        return 1;
    }
    default:
        break;
    }

    /*
     * FMLA/FMLS (vector, by element): fuse each destination lane with Vn and
     * one selected FP element from Vm. FP16 and scalar forms stay excluded.
     * Private flags on the existing fused-operation kind are:
     *   bit 0: subtract product (FMLS)
     *   bit 2: double precision
     *   bit 3: vector form
     *   bit 4: Q
     *   bit 5: selected-element source
     */
    uint32_t fused_by_element = instruction & UINT32_C(0xbf00b400);
    if (fused_by_element == UINT32_C(0x0f001000) ||
        fused_by_element == UINT32_C(0x1f001000)) {
        unsigned scalar = (instruction >> 28) & 1u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned l = (instruction >> 21) & 1u;
        unsigned h = (instruction >> 11) & 1u;
        unsigned element_bits = 0u;
        unsigned source_lane = 0u;

        if (size == 2u) {
            element_bits = 32u;
            source_lane = (h << 1) | l;
        } else if (size == 3u && (scalar != 0u || q != 0u) && l == 0u) {
            element_bits = 64u;
            source_lane = h;
        }

        if (element_bits != 0u) {
            decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_FUSED_MULTIPLY_ADD;
            decoded->rd = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->rm = (instruction >> 16) & 0x1f;
            decoded->rt = decoded->rd;
            decoded->bits = (uint8_t)element_bits;
            decoded->condition = (uint8_t)source_lane;
            decoded->flags = (uint8_t)((((instruction >> 14) & 1u) != 0u ? 1u : 0u) |
                (element_bits == 64u ? 4u : 0u) |
                (scalar != 0u ? 0u : (8u | (q << 4))) | 32u);
            return 1;
        }
    }

    /*
     * FMUL (scalar/vector, by element): multiply FP lanes in Vn by one selected
     * FP element from Vm.  Only the base Armv8 single- and double-precision
     * arrangements are accepted here; FP16 and
     * FMULX remain outside this narrowly gated family.
     *
     * Reuse AVZ_NATIVE_OP_FP_SCALAR_ARITHMETIC so the existing Swift ABI and
     * vector-state classification remain unchanged. Private flag bit 5 marks
     * the by-element source; condition carries the selected source lane.
     */
    if ((instruction & UINT32_C(0xbf80f400)) == UINT32_C(0x0f809000) ||
        (instruction & UINT32_C(0xff80f400)) == UINT32_C(0x5f809000)) {
        unsigned scalar = (instruction >> 28) & 1u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned l = (instruction >> 21) & 1u;
        unsigned h = (instruction >> 11) & 1u;
        unsigned element_bits = 0u;
        unsigned source_lane = 0u;

        if (size == 2u) {
            element_bits = 32u;
            source_lane = (h << 1) | l;
        } else if (size == 3u && (scalar != 0u || q != 0u) && l == 0u) {
            /* Double precision uses H as its one-bit lane index. */
            element_bits = 64u;
            source_lane = h;
        }

        if (element_bits != 0u) {
            decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_ARITHMETIC;
            decoded->rd = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->rm = (instruction >> 16) & 0x1f;
            decoded->bits = (uint8_t)element_bits;
            decoded->condition = (uint8_t)source_lane;
            decoded->flags = (uint8_t)(2u | ((element_bits == 64u) ? 4u : 0u) |
                (scalar != 0u ? 0u : (8u | (q << 4))) | 32u);
            return 1;
        }
        /* Neighboring encodings continue through the existing decoder. */
    }

    switch (instruction & UINT32_C(0xbfa0fc00)) {
    case UINT32_C(0x0e20d400):
    case UINT32_C(0x0ea0d400):
    case UINT32_C(0x2e20dc00):
    case UINT32_C(0x2e20fc00): {
        uint32_t masked = instruction & UINT32_C(0xbfa0fc00);
        unsigned operation = masked == UINT32_C(0x0e20d400) ? 0u
            : masked == UINT32_C(0x0ea0d400) ? 1u
            : masked == UINT32_C(0x2e20dc00) ? 2u : 3u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_ARITHMETIC;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)(operation | (is_double << 2) | 8u | (q << 4));
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xffe0fc00)) {
    case UINT32_C(0x1e202800):
    case UINT32_C(0x1e602800):
    case UINT32_C(0x1e203800):
    case UINT32_C(0x1e603800):
    case UINT32_C(0x1e200800):
    case UINT32_C(0x1e600800):
    case UINT32_C(0x1e201800):
    case UINT32_C(0x1e601800): {
        uint8_t operation = 0;
        uint32_t masked = instruction & UINT32_C(0xffe0fc00);
        if (masked == UINT32_C(0x1e203800) || masked == UINT32_C(0x1e603800)) {
            operation = 1;
        } else if (masked == UINT32_C(0x1e200800) || masked == UINT32_C(0x1e600800)) {
            operation = 2;
        } else if (masked == UINT32_C(0x1e201800) || masked == UINT32_C(0x1e601800)) {
            operation = 3;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_ARITHMETIC;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = operation | (((instruction >> 22) & 1u) != 0 ? 4u : 0u);
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xffe0fc00)) {
    case UINT32_C(0x1e206800):
    case UINT32_C(0x1e606800):
    case UINT32_C(0x1e207800):
    case UINT32_C(0x1e607800):
    case UINT32_C(0x1e204800):
    case UINT32_C(0x1e604800):
    case UINT32_C(0x1e205800):
    case UINT32_C(0x1e605800): {
        uint32_t masked = instruction & UINT32_C(0xffe0fc00);
        uint8_t operation;
        if (masked == UINT32_C(0x1e206800) || masked == UINT32_C(0x1e606800)) {
            operation = 0; // FMAXNM
        } else if (masked == UINT32_C(0x1e207800) || masked == UINT32_C(0x1e607800)) {
            operation = 1; // FMINNM
        } else if (masked == UINT32_C(0x1e204800) || masked == UINT32_C(0x1e604800)) {
            operation = 2; // FMAX
        } else {
            operation = 3; // FMIN
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_MINMAX;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = operation | (((instruction >> 22) & 1u) != 0 ? 4u : 0u);
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xffe0fc00)) {
    case UINT32_C(0x1e208800):
    case UINT32_C(0x1e608800):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_NEGATED_MULTIPLY;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = ((instruction >> 22) & 1u) != 0 ? 1u : 0u;
        return 1;
    default:
        break;
    }

    if ((instruction & UINT32_C(0xffe00c00)) == UINT32_C(0x1e200c00) ||
        (instruction & UINT32_C(0xffe00c00)) == UINT32_C(0x1e600c00)) {
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONDITIONAL_SELECT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->condition = (instruction >> 12) & 0xf;
        decoded->flags = ((instruction >> 22) & 1u) != 0 ? 1 : 0;
        return 1;
    }

    if ((instruction & UINT32_C(0xff200c00)) == UINT32_C(0x1e200400)) {
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONDITIONAL_COMPARE;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->condition = (instruction >> 12) & 0xf;
        decoded->immediate = instruction & 0xf;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 4) & 1u) != 0 ? 2u : 0u));
        return 1;
    }

    switch (instruction & UINT32_C(0xffe0fc1f)) {
    case UINT32_C(0x1e202008):
    case UINT32_C(0x1e202018):
    case UINT32_C(0x1e602008):
    case UINT32_C(0x1e602018):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_COMPARE;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) | 2u);
        return 1;
    default:
        break;
    }

    switch (instruction & UINT32_C(0xffe0fc1f)) {
    case UINT32_C(0x1e202000):
    case UINT32_C(0x1e202010):
    case UINT32_C(0x1e602000):
    case UINT32_C(0x1e602010):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_COMPARE;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = ((instruction >> 22) & 1u) != 0 ? 1 : 0;
        return 1;
    default:
        break;
    }

    switch (instruction & UINT32_C(0x7f3f0000)) {
    case UINT32_C(0x1e180000):
    case UINT32_C(0x1e190000): {
        unsigned destination_bits =
            ((instruction >> 31) & 1u) != 0 ? 64u : 32u;
        unsigned fractional_bits =
            64u - ((instruction >> 10) & 0x3fu);
        if (fractional_bits == 0u ||
            fractional_bits > destination_bits) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)destination_bits;
        decoded->shift_amount = (uint8_t)fractional_bits;
        decoded->flags = (uint8_t)(
            (((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 16) & 1u) != 0 ? 4u : 0u)
        );
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0x7f3ffc00)) {
    case UINT32_C(0x1e200000):
    case UINT32_C(0x1e210000):
    case UINT32_C(0x1e280000):
    case UINT32_C(0x1e290000):
    case UINT32_C(0x1e300000):
    case UINT32_C(0x1e310000):
    case UINT32_C(0x1e240000):
    case UINT32_C(0x1e250000):
    case UINT32_C(0x1e380000):
    case UINT32_C(0x1e390000): {
        uint32_t masked = instruction & UINT32_C(0x7f3ffc00);
        unsigned rounding_mode;
        if (masked == UINT32_C(0x1e200000) || masked == UINT32_C(0x1e210000)) {
            rounding_mode = 1;
        } else if (masked == UINT32_C(0x1e280000) || masked == UINT32_C(0x1e290000)) {
            rounding_mode = 2;
        } else if (masked == UINT32_C(0x1e300000) || masked == UINT32_C(0x1e310000)) {
            rounding_mode = 3;
        } else if (masked == UINT32_C(0x1e240000) || masked == UINT32_C(0x1e250000)) {
            rounding_mode = 4;
        } else {
            rounding_mode = 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1u) != 0 ? 64 : 32;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 16) & 1u) != 0 ? 4u : 0u) |
            (rounding_mode << 4));
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xfffffc00)) {
    case UINT32_C(0x5ea1b800):
    case UINT32_C(0x5ee1b800):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = ((instruction >> 22) & 1u) != 0 ? 64 : 32;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) | 8u);
        return 1;
    case UINT32_C(0x7ea1b800):
    case UINT32_C(0x7ee1b800):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = ((instruction >> 22) & 1u) != 0 ? 64 : 32;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) | 4u | 8u);
        return 1;
    case UINT32_C(0x1e390000):
    case UINT32_C(0x1e790000):
    case UINT32_C(0x9e390000):
    case UINT32_C(0x9e790000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1u) != 0 ? 64 : 32;
        decoded->flags = (uint8_t)((((instruction >> 22) & 1u) != 0 ? 1u : 0u) | 4u);
        return 1;
    case UINT32_C(0x1e380000):
    case UINT32_C(0x1e780000):
    case UINT32_C(0x9e380000):
    case UINT32_C(0x9e780000):
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = ((instruction >> 31) & 1u) != 0 ? 64 : 32;
        decoded->flags = ((instruction >> 22) & 1u) != 0 ? 1u : 0u;
        return 1;
    default:
        break;
    }

    /* AdvSIMD FCVTZS/FCVTZU (fixed-point), with the scale in immh:immb. */
    /* Q, U and immh:immb select vector width, signedness and scale. */
    if ((instruction & UINT32_C(0x9f80fc00)) == UINT32_C(0x0f00fc00)) {
        unsigned immediate = (instruction >> 16) & 0x7fu;
        unsigned element_bits;
        if ((immediate & 0x40u) != 0u) {
            element_bits = 64u;
        } else if ((immediate & 0x20u) != 0u) {
            element_bits = 32u;
        } else {
            return 0;
        }
        unsigned q = (instruction >> 30) & 1u;
        if (element_bits == 64u && q == 0u) {
            return 0;
        }
        unsigned fractional_bits = element_bits * 2u - immediate;
        if (fractional_bits == 0u || fractional_bits > element_bits) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)((element_bits == 64u ? 1u : 0u) |
            ((((instruction >> 29) & 1u) != 0u) ? 2u : 0u) | (q << 2));
        decoded->shift_amount = (uint8_t)fractional_bits;
        return 1;
    }

    /* AdvSIMD FCVT[NPMZA][SU], with an opcode-encoded rounding mode. */
    switch (instruction & UINT32_C(0x9fbffc00)) {
    case UINT32_C(0x0e21a800):
    case UINT32_C(0x0ea1a800):
    case UINT32_C(0x0e21b800):
    case UINT32_C(0x0ea1b800):
    case UINT32_C(0x0e21c800): {
        uint32_t masked = instruction & UINT32_C(0x9fbffc00);
        unsigned rounding_mode = masked == UINT32_C(0x0e21a800) ? 1u
            : masked == UINT32_C(0x0ea1a800) ? 2u
            : masked == UINT32_C(0x0e21b800) ? 3u
            : masked == UINT32_C(0x0ea1b800) ? 0u : 4u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_CONVERT_TO_INTEGER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(is_double != 0u ? 64u : 32u);
        decoded->flags = (uint8_t)(is_double |
            ((((instruction >> 29) & 1u) != 0u) ? 2u : 0u) |
            (q << 2) | (rounding_mode << 3));
        return 1;
    }
    default:
        break;
    }

    if ((instruction & UINT32_C(0xffe0fc00)) == UINT32_C(0x4e001c00)) {
        uint32_t imm5 = (instruction >> 16) & 0x1f;
        if (imm5 == 0) {
            return 0;
        }
        unsigned trailing = 0;
        while (((imm5 >> trailing) & 1u) == 0u) {
            trailing++;
        }
        unsigned element_bits = 8u << trailing;
        unsigned lane = imm5 >> (trailing + 1u);
        if (element_bits > 64 || lane >= 128 / element_bits) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_INSERT_GENERAL_TO_ELEMENT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->condition = (uint8_t)lane;
        return 1;
    }

    if ((instruction & UINT32_C(0xff208400)) == UINT32_C(0x6e000400)) {
        unsigned imm5 = (instruction >> 16) & 0x1fu;
        unsigned imm4 = (instruction >> 11) & 0x0fu;
        if (imm5 == 0u) {
            return 0;
        }
        unsigned trailing = 0;
        while (((imm5 >> trailing) & 1u) == 0u) {
            trailing++;
        }
        unsigned element_bits = 8u << trailing;
        unsigned destination_lane = imm5 >> (trailing + 1u);
        unsigned source_lane = imm4 >> trailing;
        unsigned lane_count = 128u / element_bits;
        if (element_bits > 64u || (imm4 & ((1u << trailing) - 1u)) != 0u ||
            destination_lane >= lane_count || source_lane >= lane_count) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_INSERT_VECTOR_ELEMENT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->condition = (uint8_t)destination_lane;
        decoded->shift_amount = (uint8_t)source_lane;
        return 1;
    }

    /*
     * SSHLL/SSHLL2 and USHLL/USHLL2 (shift left long by immediate).
     *
     * immh:immb encodes both the source element width and shift:
     *   0b0001xxx =>  8-bit source, shift 0...7
     *   0b001xxxx => 16-bit source, shift 0...15
     *   0b01xxxxx => 32-bit source, shift 0...31
     * Values with no set immh bit or a 64-bit source are reserved because
     * widening would require a 128-bit destination element.
     *
     * Preserve the legacy decoded representation for the already-supported
     * 32->64, shift 0...7 encodings so existing cache/decoder parity remains
     * byte-for-byte stable. New variants set bits to the source element width.
     */
    if ((instruction & UINT32_C(0x9f80fc00)) == UINT32_C(0x0f00a400)) {
        unsigned encoded_shift = (instruction >> 16) & 0x7fu;
        unsigned source_bits = 0u;

        if (encoded_shift >= 32u && encoded_shift < 64u) {
            source_bits = 32u;
        } else if (encoded_shift >= 16u && encoded_shift < 32u) {
            source_bits = 16u;
        } else if (encoded_shift >= 8u && encoded_shift < 16u) {
            source_bits = 8u;
        }

        if (source_bits != 0u) {
            unsigned shift = encoded_shift - source_bits;
            unsigned source_lane_count = 64u / source_bits;
            unsigned upper_half = (instruction >> 30) & 1u;

            decoded->kind = AVZ_NATIVE_OP_SIMD_SIGNED_SHIFT_LONG_S_TO_D;
            decoded->rd = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->flags = (uint8_t)((instruction >> 29) & 1u);
            decoded->shift_amount = (uint8_t)shift;
            decoded->condition = (uint8_t)(upper_half ? source_lane_count : 0u);

            if (!(source_bits == 32u && shift < 8u)) {
                decoded->bits = (uint8_t)source_bits;
            }
            return 1;
        }
    }

    /*
     * SHLL/SHLL2 widen unsigned lanes and shift each result by the complete
     * source element width. This is a separate two-register encoding from
     * USHLL even though both operations share the same widening datapath.
     */
    if ((instruction & UINT32_C(0xbf20fc00)) == UINT32_C(0x2e203800)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size < 3u) {
            unsigned source_bits = 8u << size;
            unsigned source_lane_count = 64u / source_bits;
            unsigned upper_half = (instruction >> 30) & 1u;

            decoded->kind = AVZ_NATIVE_OP_SIMD_SIGNED_SHIFT_LONG_S_TO_D;
            decoded->rd = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->bits = (uint8_t)source_bits;
            decoded->flags = 1u;
            decoded->shift_amount = (uint8_t)source_bits;
            decoded->condition = (uint8_t)(upper_half ? source_lane_count : 0u);
            return 1;
        }
    }

    if ((instruction & UINT32_C(0xbfe08400)) == UINT32_C(0x2e000000)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned byte_offset = (instruction >> 11) & 0x0fu;
        if (q == 0u && byte_offset >= 8u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_EXTRACT_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->shift_amount = (uint8_t)byte_offset;
        decoded->flags = (uint8_t)q;
        return 1;
    }

    if ((instruction & UINT32_C(0xbfe08c00)) == UINT32_C(0x0e000000)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_TABLE_LOOKUP;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->condition = (uint8_t)(((instruction >> 13) & 3u) + 1u);
        decoded->flags = (uint8_t)((((instruction >> 30) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 12) & 1u) != 0 ? 2u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xbf200c00)) == UINT32_C(0x0e000800)) {
        unsigned op = (instruction >> 12) & 7u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned element_bits = 8u << size;
        unsigned vector_bits = q != 0 ? 128u : 64u;
        if (op == 0 || op == 4 || element_bits > vector_bits / 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_PERMUTE_TWO_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)op;
        decoded->condition = (uint8_t)q;
        return 1;
    }

    /* SHADD/UHADD, SRHADD/URHADD, SHSUB/UHSUB (8/16/32-bit vectors).
     * Keep the full extra arithmetic bit until after halving. */
    switch (instruction & UINT32_C(0x9f20fc00)) {
    case UINT32_C(0x0e200400):
    case UINT32_C(0x0e201400):
    case UINT32_C(0x0e202400): {
        unsigned size = (instruction >> 22) & 3u;
        if (size == 3u) return 0;
        decoded->kind = AVZ_NATIVE_OP_SIMD_HALVING_ADD_SUBTRACT;
        decoded->rd = instruction & 31u;
        decoded->rn = (instruction >> 5) & 31u;
        decoded->rm = (instruction >> 16) & 31u;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) |
            (((instruction >> 29) & 1u) << 1) |
            (((instruction >> 13) & 1u) << 2) |
            (((instruction >> 12) & 1u) << 3));
        return 1;
    }
    default: break;
    }

    /*
     * SADDL/UADDL/SSUBL/USUBL and SADDW/UADDW/SSUBW/USUBW. Private flag bit
     * 2 marks widening, bit 3 selects unsigned extension, and bit 4 indicates
     * that Rn already contains widened elements (the *W forms).
     */
    if ((instruction & UINT32_C(0x9f20cc00)) == UINT32_C(0x0e200000)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)((((instruction >> 30) & 1u) != 0u ? 1u : 0u) |
            (((instruction >> 13) & 1u) != 0u ? 2u : 0u) |
            4u |
            (((instruction >> 29) & 1u) != 0u ? 8u : 0u) |
            (((instruction >> 12) & 1u) != 0u ? 16u : 0u));
        return 1;
    }

    /* SABD/UABD/SABA/UABA: flag 5 selects absolute difference, 6 unsigned,
     * and 7 accumulation. These forms only have 8/16/32-bit elements. */
    if ((instruction & UINT32_C(0x9f20f400)) == UINT32_C(0x0e207400)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size == 3u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(32u | ((instruction >> 30) & 1u) |
            (((instruction >> 29) & 1u) << 6) |
            (((instruction >> 11) & 1u) << 7));
        return 1;
    }

    /* SABDL/UABDL/SABDL2/UABDL2 and their accumulating *ABAL forms.
     * Reuse the widening add handler with private flag 5 for absolute
     * difference and flag 7 for accumulation into the wide destination. */
    if ((instruction & UINT32_C(0x9f20dc00)) == UINT32_C(0x0e205000)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(4u | 32u |
            (((instruction >> 30) & 1u) != 0u ? 1u : 0u) |
            (((instruction >> 29) & 1u) != 0u ? 8u : 0u) |
            (((instruction >> 13) & 1u) == 0u ? 128u : 0u));
        return 1;
    }

    /* ADD/SUB (Advanced SIMD scalar): the only allocated element is D. */
    if ((instruction & UINT32_C(0xdf20fc00)) == UINT32_C(0x5e208400)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size != 3u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = 64;
        decoded->flags = (uint8_t)((((instruction >> 29) & 1u) != 0u) ? 2u : 0u);
        return 1;
    }

    if ((instruction & UINT32_C(0x9f20fc00)) == UINT32_C(0x0e208400)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned subtract = (instruction >> 29) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned element_bits = 8u << size;
        if (element_bits > 64 || (element_bits == 64 && q == 0)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ADD_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q | (subtract << 1));
        return 1;
    }

    if ((instruction & UINT32_C(0xdf20fc00)) == UINT32_C(0x5e204400)) {
        if (((instruction >> 22) & 3u) != 3u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_UNSIGNED_SHIFT_REGISTER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = 64u;
        decoded->flags = (instruction & UINT32_C(0x20000000)) ? 0u : 2u;
        return 1;
    }

    if ((instruction & UINT32_C(0x9f20fc00)) == UINT32_C(0x0e204400)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned element_bits = 8u << size;
        if (element_bits > 64 || (element_bits == 64 && q == 0)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_UNSIGNED_SHIFT_REGISTER;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q | ((instruction & UINT32_C(0x20000000)) ? 0u : 2u));
        return 1;
    }

    switch (instruction & UINT32_C(0xbfbffc00)) {
    case UINT32_C(0x0e218800):
    case UINT32_C(0x0ea18800):
    case UINT32_C(0x0e219800):
    case UINT32_C(0x0ea19800):
    case UINT32_C(0x2e218800):
    case UINT32_C(0x2e219800):
    case UINT32_C(0x2ea19800): {
        uint32_t masked = instruction & UINT32_C(0xbfbffc00);
        unsigned operation;
        if (masked == UINT32_C(0x0e218800)) {
            operation = 1u; /* FRINTN */
        } else if (masked == UINT32_C(0x0ea18800)) {
            operation = 2u; /* FRINTP */
        } else if (masked == UINT32_C(0x0e219800)) {
            operation = 3u; /* FRINTM */
        } else if (masked == UINT32_C(0x0ea19800)) {
            operation = 0u; /* FRINTZ */
        } else if (masked == UINT32_C(0x2e218800)) {
            operation = 4u; /* FRINTA */
        } else {
            operation = 5u; /* FRINTX/FRINTI: same numerical result */
        }
        unsigned q = (instruction >> 30) & 1u;
        unsigned is_double = (instruction >> 22) & 1u;
        if (is_double != 0u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_FP_SCALAR_ROUND_INTEGRAL;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)(operation | (is_double << 3) | 16u | (q << 5));
        return 1;
    }
    default:
        break;
    }

    {
        uint32_t masked = instruction & UINT32_C(0xbf3ffc00);
        unsigned container_bits = 0u;
        unsigned maximum_size = 0u;
        if (masked == UINT32_C(0x0e201800)) {
            container_bits = 16u;
            maximum_size = 0u;
        } else if (masked == UINT32_C(0x2e200800)) {
            container_bits = 32u;
            maximum_size = 1u;
        } else if (masked == UINT32_C(0x0e200800)) {
            container_bits = 64u;
            maximum_size = 2u;
        }
        if (container_bits != 0u) {
            unsigned size = (instruction >> 22) & 3u;
            if (size > maximum_size) {
                return 0;
            }
            decoded->kind = AVZ_NATIVE_OP_SIMD_REVERSE_ELEMENTS;
            decoded->rd = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->bits = (uint8_t)(8u << size);
            decoded->shift_amount = (uint8_t)container_bits;
            decoded->flags = (uint8_t)((instruction >> 30) & 1u);
            return 1;
        }
    }

    if ((instruction & UINT32_C(0x9f20fc00)) == UINT32_C(0x0e208c00)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned test_bits = ((instruction >> 29) & 1u) == 0;
        unsigned size = (instruction >> 22) & 3u;
        unsigned element_bits = 8u << size;
        if (element_bits > 64 || (element_bits == 64 && q == 0)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_COMPARE_EQUAL_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q | (test_bits << 1));
        return 1;
    }

    switch (instruction & UINT32_C(0xbf20fc00)) {
    case UINT32_C(0x0e209800):
    case UINT32_C(0x0e208800):
    case UINT32_C(0x2e208800):
    case UINT32_C(0x0e20a800):
    case UINT32_C(0x2e209800): {
        uint32_t masked = instruction & UINT32_C(0xbf20fc00);
        unsigned comparison;
        if (masked == UINT32_C(0x0e209800)) {
            comparison = 4; // CMEQ #0
        } else if (masked == UINT32_C(0x0e208800)) {
            comparison = 5; // CMGT #0
        } else if (masked == UINT32_C(0x2e208800)) {
            comparison = 6; // CMGE #0
        } else if (masked == UINT32_C(0x0e20a800)) {
            comparison = 7; // CMLT #0
        } else {
            comparison = 8; // CMLE #0
        }
        unsigned q = (instruction >> 30) & 1u;
        unsigned element_bits = 8u << ((instruction >> 22) & 3u);
        if (element_bits > 64u || (element_bits == 64u && q == 0u)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_COMPARE_EQUAL_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q | (comparison << 1));
        return 1;
    }
    default:
        break;
    }

    /* Integer compare with zero (Advanced SIMD scalar, 64-bit D forms). */
    switch (instruction & UINT32_C(0xfffffc00)) {
    case UINT32_C(0x5ee09800): /* CMEQ */
    case UINT32_C(0x5ee08800): /* CMGT */
    case UINT32_C(0x7ee08800): /* CMGE */
    case UINT32_C(0x5ee0a800): /* CMLT */
    case UINT32_C(0x7ee09800): { /* CMLE */
        uint32_t masked = instruction & UINT32_C(0xfffffc00);
        unsigned comparison;
        if (masked == UINT32_C(0x5ee09800)) {
            comparison = 4u;
        } else if (masked == UINT32_C(0x5ee08800)) {
            comparison = 5u;
        } else if (masked == UINT32_C(0x7ee08800)) {
            comparison = 6u;
        } else if (masked == UINT32_C(0x5ee0a800)) {
            comparison = 7u;
        } else {
            comparison = 8u;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_COMPARE_EQUAL_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = 64;
        decoded->flags = (uint8_t)(comparison << 1);
        return 1;
    }
    default:
        break;
    }

    /* Integer register compare (Advanced SIMD scalar, 64-bit D forms). */
    switch (instruction & UINT32_C(0xffe0fc00)) {
    case UINT32_C(0x5ee03400): /* CMGT */
    case UINT32_C(0x5ee03c00): /* CMGE */
    case UINT32_C(0x7ee03400): /* CMHI */
    case UINT32_C(0x7ee03c00): /* CMHS */
    case UINT32_C(0x7ee08c00): { /* CMEQ */
        uint32_t masked = instruction & UINT32_C(0xffe0fc00);
        unsigned comparison;
        if (masked == UINT32_C(0x5ee03400)) {
            comparison = 9u;
        } else if (masked == UINT32_C(0x5ee03c00)) {
            comparison = 10u;
        } else if (masked == UINT32_C(0x7ee03400)) {
            comparison = 2u;
        } else if (masked == UINT32_C(0x7ee03c00)) {
            comparison = 3u;
        } else {
            comparison = 0u;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_COMPARE_EQUAL_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = 64;
        decoded->flags = (uint8_t)(comparison << 1);
        return 1;
    }
    default:
        break;
    }

    if ((instruction & UINT32_C(0x9f20f400)) == UINT32_C(0x0e203400)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned compare_or_same = (instruction >> 11) & 1u;
        unsigned is_unsigned = (instruction >> 29) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned element_bits = 8u << size;
        if (element_bits > 64 || (element_bits == 64 && q == 0)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_COMPARE_EQUAL_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        unsigned comparison = is_unsigned != 0
            ? 2u + compare_or_same
            : 9u + compare_or_same;
        decoded->flags = (uint8_t)(q | (comparison << 1));
        return 1;
    }

    switch (instruction & UINT32_C(0xbfa0fc00)) {
    case UINT32_C(0x0e20e400): /* FCMEQ */
    case UINT32_C(0x2ea0e400): /* FCMGT */
    case UINT32_C(0x2e20e400): /* FCMGE */
    case UINT32_C(0x2ea0ec00): /* FACGT */
    case UINT32_C(0x2e20ec00): { /* FACGE */
        uint32_t masked = instruction & UINT32_C(0xbfa0fc00);
        unsigned comparison;
        if (masked == UINT32_C(0x0e20e400)) {
            comparison = 0u;
        } else if (masked == UINT32_C(0x2ea0e400)) {
            comparison = 1u;
        } else if (masked == UINT32_C(0x2e20e400)) {
            comparison = 2u;
        } else if (masked == UINT32_C(0x2ea0ec00)) {
            comparison = 3u;
        } else {
            comparison = 4u;
        }
        unsigned q = (instruction >> 30) & 1u;
        unsigned element_bits = ((instruction >> 22) & 1u) != 0u ? 64u : 32u;
        if (element_bits == 64u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_COMPARE_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q | (comparison << 1));
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xbfbffc00)) {
    case UINT32_C(0x0ea0d800): /* FCMEQ #0 */
    case UINT32_C(0x0ea0c800): /* FCMGT #0 */
    case UINT32_C(0x2ea0c800): /* FCMGE #0 */
    case UINT32_C(0x0ea0e800): /* FCMLT #0 */
    case UINT32_C(0x2ea0d800): { /* FCMLE #0 */
        uint32_t masked = instruction & UINT32_C(0xbfbffc00);
        unsigned comparison;
        if (masked == UINT32_C(0x0ea0d800)) {
            comparison = 5u;
        } else if (masked == UINT32_C(0x0ea0c800)) {
            comparison = 6u;
        } else if (masked == UINT32_C(0x2ea0c800)) {
            comparison = 7u;
        } else if (masked == UINT32_C(0x0ea0e800)) {
            comparison = 8u;
        } else {
            comparison = 9u;
        }
        unsigned q = (instruction >> 30) & 1u;
        unsigned element_bits = ((instruction >> 22) & 1u) != 0u ? 64u : 32u;
        if (element_bits == 64u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_COMPARE_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = 0;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q | (comparison << 1));
        return 1;
    }
    default:
        break;
    }

    if ((instruction & UINT32_C(0xbffffc00)) == UINT32_C(0x0e205800)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_COUNT_SET_BITS;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = 8;
        decoded->flags = (uint8_t)((instruction >> 30) & 1u);
        return 1;
    }

    /* CLZ (Advanced SIMD), integer vector forms with 8/16/32-bit lanes. */
    if ((instruction & UINT32_C(0xbf3ffc00)) == UINT32_C(0x2e204800)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned element_bits = 8u << ((instruction >> 22) & 3u);
        if (element_bits > 32u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_COUNT_LEADING_ZEROS;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)q;
        return 1;
    }

    if ((instruction & UINT32_C(0xbffffc00)) == UINT32_C(0x2e205800)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_BITWISE_NOT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->flags = (uint8_t)((instruction >> 30) & 1u);
        return 1;
    }

    if ((instruction & UINT32_C(0xdffffc00)) == UINT32_C(0x5ee0b800)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_INTEGER_NEGATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = 64;
        decoded->flags = (uint8_t)(2u | ((instruction & UINT32_C(0x20000000)) ? 0u : 4u));
        return 1;
    }

    if ((instruction & UINT32_C(0x9f3ffc00)) == UINT32_C(0x0e20b800)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned element_bits = 8u << ((instruction >> 22) & 3u);
        if (element_bits > 64u || (element_bits == 64u && q == 0u)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_INTEGER_NEGATE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q | ((instruction & UINT32_C(0x20000000)) ? 0u : 4u));
        return 1;
    }

    /* PMULL/PMULL2 widen a carry-less polynomial product into 128 bits. */
    if ((instruction & UINT32_C(0xbf20fc00)) == UINT32_C(0x0e20e000)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size != 0u && size != 3u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(size == 0u ? 8u : 64u);
        decoded->flags = (uint8_t)(32u | ((instruction >> 30) & 1u));
        return 1;
    }

    /*
     * SMLAL/UMLAL/SMLSL/UMLSL: widen each product and add it to or subtract
     * it from the existing destination lane. Flag bits 3 and 4 distinguish
     * accumulation and subtraction from the existing SMULL/UMULL path.
     */
    if ((instruction & UINT32_C(0x9f20dc00)) == UINT32_C(0x0e208000)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)((((instruction >> 30) & 1u) != 0u ? 1u : 0u) |
            (((instruction >> 29) & 1u) != 0u ? 2u : 0u) |
            8u |
            (((instruction >> 13) & 1u) != 0u ? 16u : 0u));
        return 1;
    }

    /*
     * SMULL/UMULL, SMLAL/UMLAL, and SMLSL/UMLSL (vector, by element).
     * Halfword forms encode H:L:M as the selected lane and restrict Vm to
     * V0...V15. Word forms encode H:L as the lane and use M as Vm[4].
     */
    {
        uint32_t masked = instruction & UINT32_C(0x9f00f400);
        if (masked == UINT32_C(0x0f00a000) ||
            masked == UINT32_C(0x0f002000) ||
            masked == UINT32_C(0x0f006000)) {
            unsigned size = (instruction >> 22) & 3u;
            unsigned l = (instruction >> 21) & 1u;
            unsigned m = (instruction >> 20) & 1u;
            unsigned h = (instruction >> 11) & 1u;
            unsigned rm = (instruction >> 16) & 0x0fu;
            unsigned source_lane;

            if (size == 1u) {
                source_lane = (h << 2) | (l << 1) | m;
            } else if (size == 2u) {
                source_lane = (h << 1) | l;
                rm |= m << 4;
            } else {
                return 0;
            }

            unsigned accumulates = masked != UINT32_C(0x0f00a000);
            unsigned subtracts = masked == UINT32_C(0x0f006000);
            decoded->kind = AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG;
            decoded->rd = instruction & 0x1f;
            decoded->rn = (instruction >> 5) & 0x1f;
            decoded->rm = (uint8_t)rm;
            decoded->bits = (uint8_t)(8u << size);
            decoded->condition = (uint8_t)source_lane;
            decoded->flags = (uint8_t)((((instruction >> 30) & 1u) != 0u ? 1u : 0u) |
                (((instruction >> 29) & 1u) != 0u ? 2u : 0u) |
                (accumulates != 0u ? 8u : 0u) |
                (subtracts != 0u ? 16u : 0u) |
                64u);
            return 1;
        }
    }

    /*
     * MLA/MLS (vector): lane-wise multiply-accumulate/subtract modulo the
     * element width. These share the same private non-widening flag scheme as
     * MUL below. Private operation bits 4..5: 1 = MLA, 2 = MLS.
     */
    if ((instruction & UINT32_C(0x9f20fc00)) == UINT32_C(0x0e209400)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned subtract = (instruction >> 29) & 1u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(4u | (q << 3) |
            ((subtract != 0u ? 2u : 1u) << 4));
        return 1;
    }

    /*
     * MUL/MLA/MLS (vector, by element). Halfword forms encode H:L:M as the
     * lane and restrict Vm to V0...V15; word forms encode H:L as the lane and
     * use M as Vm[4]. Private flag bit 6 marks the selected-element source.
     */
    if ((instruction & UINT32_C(0xbf00f400)) == UINT32_C(0x0f008000) ||
        (instruction & UINT32_C(0xbf00b400)) == UINT32_C(0x2f000000)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        unsigned l = (instruction >> 21) & 1u;
        unsigned m = (instruction >> 20) & 1u;
        unsigned h = (instruction >> 11) & 1u;
        unsigned rm = (instruction >> 16) & 0x0fu;
        unsigned source_lane;
        unsigned operation;

        if (size == 1u) {
            source_lane = (h << 2) | (l << 1) | m;
        } else if (size == 2u) {
            source_lane = (h << 1) | l;
            rm |= m << 4;
        } else {
            return 0;
        }

        if (((instruction >> 29) & 1u) == 0u) {
            operation = 0u;
        } else {
            operation = ((instruction >> 14) & 1u) != 0u ? 2u : 1u;
        }

        decoded->kind = AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (uint8_t)rm;
        decoded->bits = (uint8_t)(8u << size);
        decoded->condition = (uint8_t)source_lane;
        decoded->flags = (uint8_t)(4u | (q << 3) | (operation << 4) | 64u);
        return 1;
    }

    /*
     * MUL (vector): integer lane-wise multiply modulo the element width.
     *
     * Reuse AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG with a private decoded flag so
     * the public ABI and Swift vector-state classification remain unchanged:
     *   bit 2: non-widening MUL
     *   bit 3: Q (0 = 64-bit vector, 1 = 128-bit vector)
     */
    if ((instruction & UINT32_C(0xbf20fc00)) == UINT32_C(0x0e209c00)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(4u | (q << 3));
        return 1;
    }

    if ((instruction & UINT32_C(0x9f20fc00)) == UINT32_C(0x0e20c000)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)((((instruction >> 30) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 29) & 1u) != 0 ? 2u : 0u));
        return 1;
    }

    /* SQDMULH/SQRDMULH by indexed element, H/S vector and scalar forms.
     * H elements use M as the low lane bit and only four Rm bits; S elements
     * use M as Rm[4]. H is the high lane bit in both encodings. */
    if ((instruction & UINT32_C(0xbf00e400)) == UINT32_C(0x0f00c000) ||
        (instruction & UINT32_C(0xff00e400)) == UINT32_C(0x5f00c000)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size != 1u && size != 2u) return 0;
        unsigned scalar = (instruction >> 28) & 1u;
        unsigned lane = ((instruction >> 11) & 1u) << 1 |
            ((instruction >> 21) & 1u);
        if (size == 1u) lane = (lane << 1) | ((instruction >> 20) & 1u);
        decoded->kind = AVZ_NATIVE_OP_SIMD_SATURATING_MULTIPLY_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & (size == 1u ? 0x0fu : 0x1fu);
        decoded->bits = (uint8_t)(8u << size);
        decoded->condition = (uint8_t)lane;
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) |
            (((instruction >> 12) & 1u) << 1) | (scalar << 2) | 8u);
        return 1;
    }

    /* SQDMULH/SQRDMULH, vector and scalar (H/S lanes only). */
    if ((instruction & UINT32_C(0x9f20fc00)) == UINT32_C(0x0e20b400) ||
        (instruction & UINT32_C(0xdf20fc00)) == UINT32_C(0x5e20b400)) {
        unsigned size = (instruction >> 22) & 3u;
        unsigned scalar = (instruction >> 28) & 1u;
        if (size != 1u && size != 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_SATURATING_MULTIPLY_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) |
            (((instruction >> 29) & 1u) << 1) | (scalar << 2));
        return 1;
    }

    /* Shifted saturating narrow. immh=0 is the modified-immediate class. */
    switch (instruction & UINT32_C(0xbf80f400)) {
    case UINT32_C(0x0f009400):
    case UINT32_C(0x2f009400):
    case UINT32_C(0x2f008400):
    case UINT32_C(0x1f009400):
    case UINT32_C(0x3f009400):
    case UINT32_C(0x3f008400): {
        unsigned encoded = (instruction >> 16) & 0x7fu;
        unsigned scalar = (instruction >> 28) & 1u;
        if (encoded < 8u) {
            break;
        }
        if (encoded >= 64u || (scalar && (instruction & UINT32_C(0x40000000)) == 0u)) {
            return 0;
        }
        unsigned source_bits = encoded < 16u ? 16u : encoded < 32u ? 32u : 64u;
        decoded->kind = AVZ_NATIVE_OP_SIMD_NARROW_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)source_bits;
        decoded->shift_amount = (uint8_t)(source_bits - encoded);
        decoded->condition = (instruction & UINT32_C(0x1000)) == 0u
            ? 0u : ((instruction >> 29) & 1u) ? 2u : 1u;
        decoded->flags = (uint8_t)(64u | 16u | (((instruction >> 11) & 1u) << 3) |
            (scalar ? 128u : ((instruction >> 30) & 1u)));
        return 1;
    }
    default:
        break;
    }

    /* Saturating narrow: condition selects signed-to-unsigned, signed, unsigned.
     * Scalar forms use one lane; vector *2 forms preserve the low half. */
    switch (instruction & UINT32_C(0xbf3ffc00)) {
    case UINT32_C(0x2e212800):
    case UINT32_C(0x0e214800):
    case UINT32_C(0x2e214800):
    case UINT32_C(0x3e212800):
    case UINT32_C(0x1e214800):
    case UINT32_C(0x3e214800): {
        unsigned size = (instruction >> 22) & 3u;
        unsigned scalar = (instruction >> 28) & 1u;
        if (size == 3u || (scalar != 0u && (instruction & UINT32_C(0x40000000)) == 0u)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_NARROW_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(16u << size);
        decoded->condition = (instruction & UINT32_C(0x6000)) == UINT32_C(0x2000)
            ? 0u : ((instruction >> 29) & 1u) != 0u ? 2u : 1u;
        decoded->flags = (uint8_t)(64u | (scalar ? 128u : ((instruction >> 30) & 1u)));
        return 1;
    }
    default:
        break;
    }

    /* XTN/XTN2: truncate each source lane to half its width. */
    if ((instruction & UINT32_C(0xbf3ffc00)) == UINT32_C(0x0e212800)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_NARROW_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)(16u << size);
        decoded->flags = (uint8_t)(32u | ((instruction >> 30) & 1u));
        return 1;
    }

    if ((instruction & UINT32_C(0x9f20dc00)) == UINT32_C(0x0e204000)) {
        unsigned size = (instruction >> 22) & 3u;
        if (size > 2u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_NARROW_HIGH;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(16u << size);
        decoded->flags = (uint8_t)((((instruction >> 30) & 1u) != 0 ? 1u : 0u) |
            (((instruction >> 29) & 1u) != 0 ? 2u : 0u) |
            (((instruction >> 13) & 1u) != 0 ? 4u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xdf20dc00)) == UINT32_C(0x5e200c00)) {
        unsigned size = (instruction >> 22) & 3u;
        decoded->kind = AVZ_NATIVE_OP_SIMD_SATURATING_ADD_SUBTRACT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)(8u |
            (((instruction >> 29) & 1u) != 0 ? 2u : 0u) |
            (((instruction >> 13) & 1u) != 0 ? 4u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0x9f20dc00)) == UINT32_C(0x0e200c00)) {
        unsigned size = (instruction >> 22) & 3u;
        unsigned q = (instruction >> 30) & 1u;
        unsigned element_bits = 8u << size;
        if (element_bits > 64u || (element_bits == 64u && q == 0u)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_SATURATING_ADD_SUBTRACT;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(q |
            (((instruction >> 29) & 1u) != 0 ? 2u : 0u) |
            (((instruction >> 13) & 1u) != 0 ? 4u : 0u));
        return 1;
    }

    if ((instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x0ea01c00)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_ORR_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)((instruction >> 30) & 1u);
        return 1;
    }

    if ((instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x0e201c00) ||
        (instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x0e601c00) ||
        (instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x0ee01c00)) {
        uint32_t masked = instruction & UINT32_C(0xbfe0fc00);
        unsigned operation = masked == UINT32_C(0x0e201c00)
            ? 5u
            : (masked == UINT32_C(0x0e601c00) ? 6u : 7u);
        decoded->kind = AVZ_NATIVE_OP_SIMD_ORR_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) | (operation << 1));
        return 1;
    }

    if ((instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x2e201c00)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_ORR_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) | 2u);
        return 1;
    }

    if ((instruction & UINT32_C(0xbf20fc00)) == UINT32_C(0x2e201c00)) {
        unsigned opcode = (instruction >> 21) & 7u;
        if (opcode != 3u && opcode != 5u && opcode != 7u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_ORR_VECTOR;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) | (((opcode + 1u) / 2u) << 1));
        return 1;
    }

    if ((instruction & UINT32_C(0xbf20f400)) == UINT32_C(0x2e20a400)) {
        unsigned element_bits = 8u << ((instruction >> 22) & 3u);
        if (element_bits > 32) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_UNSIGNED_MAX_PAIRWISE;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = (uint8_t)(((instruction >> 30) & 1u) | (((instruction >> 11) & 1u) << 1));
        return 1;
    }

    if ((instruction & UINT32_C(0xbfe0fc00)) == UINT32_C(0x0e000c00)) {
        uint32_t imm5 = (instruction >> 16) & 0x1f;
        if (imm5 == 0) {
            return 0;
        }
        unsigned trailing = 0;
        while (((imm5 >> trailing) & 1u) == 0u) {
            trailing++;
        }
        unsigned element_bits = 8u << trailing;
        int writes_full_vector = ((instruction >> 30) & 1u) != 0;
        if (element_bits > 64 || (!writes_full_vector && element_bits >= 64)) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_DUPLICATE_GENERAL;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->bits = (uint8_t)element_bits;
        decoded->flags = writes_full_vector ? 1 : 0;
        return 1;
    }

    if (decode_simd_movi_zero(instruction)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_MOVI_ZERO;
        decoded->rd = instruction & 0x1f;
        return 1;
    }

    {
        uint64_t value = 0;
        unsigned element_bits = 0;
        int writes_full_vector = 0;
        if (decode_simd_fp_immediate(instruction, &value, &element_bits, &writes_full_vector)) {
            decoded->kind = AVZ_NATIVE_OP_SIMD_FP_IMMEDIATE_MOVE;
            decoded->rd = instruction & 0x1f;
            decoded->bits = (uint8_t)element_bits;
            decoded->flags = writes_full_vector ? 1 : 0;
            decoded->immediate = (int64_t)value;
            return 1;
        }
    }

    {
        uint64_t value = 0;
        unsigned element_bits = 0;
        int writes_full_vector = 0;
        int is_bic = 0;
        if (decode_simd_logical_word_immediate(
            instruction, &value, &element_bits, &writes_full_vector, &is_bic
        )) {
            decoded->kind = AVZ_NATIVE_OP_SIMD_MOVI_WORD_IMMEDIATE;
            decoded->rd = instruction & 0x1f;
            decoded->bits = (uint8_t)element_bits;
            decoded->flags = (uint8_t)((writes_full_vector ? 1u : 0u) |
                (is_bic ? 4u : 2u));
            decoded->immediate = (int64_t)value;
            return 1;
        }
    }

    {
        uint64_t value = 0;
        unsigned element_bits = 0;
        int writes_full_vector = 0;
        if (decode_simd_movi_word_immediate(
            instruction, &value, &element_bits, &writes_full_vector
        )) {
            decoded->kind = AVZ_NATIVE_OP_SIMD_MOVI_WORD_IMMEDIATE;
            decoded->rd = instruction & 0x1f;
            decoded->bits = (uint8_t)element_bits;
            decoded->flags = writes_full_vector ? 1 : 0;
            decoded->immediate = (int64_t)value;
            return 1;
        }
    }

    {
        uint64_t byte = 0;
        int writes_full_vector = 0;
        if (decode_simd_movi_byte(instruction, &byte, &writes_full_vector)) {
            decoded->kind = AVZ_NATIVE_OP_SIMD_MOVI_BYTE;
            decoded->rd = instruction & 0x1f;
            decoded->immediate = (int64_t)byte;
            decoded->flags = writes_full_vector ? 1 : 0;
            return 1;
        }
    }

    {
        uint64_t value = 0;
        int writes_full_vector = 0;
        if (decode_simd_movi_d_immediate(instruction, &value, &writes_full_vector)) {
            decoded->kind = AVZ_NATIVE_OP_SIMD_MOVI_D_IMMEDIATE;
            decoded->rd = instruction & 0x1f;
            decoded->bits = 64;
            decoded->flags = writes_full_vector ? 1 : 0;
            decoded->immediate = (int64_t)value;
            return 1;
        }
    }

    {
        uint64_t value = 0;
        unsigned element_bits = 0;
        int writes_full_vector = 0;
        if (decode_simd_mvni_immediate(instruction, &value, &element_bits, &writes_full_vector)) {
            decoded->kind = AVZ_NATIVE_OP_SIMD_MVNI_IMMEDIATE;
            decoded->rd = instruction & 0x1f;
            decoded->bits = (uint8_t)element_bits;
            decoded->flags = writes_full_vector ? 1 : 0;
            decoded->immediate = (int64_t)value;
            return 1;
        }
    }

    switch (instruction & UINT32_C(0xffc00000)) {
    case UINT32_C(0x2c800000):
    case UINT32_C(0x2cc00000):
    case UINT32_C(0x2d000000):
    case UINT32_C(0x2d400000):
    case UINT32_C(0x2d800000):
    case UINT32_C(0x2dc00000):
    case UINT32_C(0x6c800000):
    case UINT32_C(0x6cc00000):
    case UINT32_C(0x6d000000):
    case UINT32_C(0x6d400000):
    case UINT32_C(0x6d800000):
    case UINT32_C(0x6dc00000):
    case UINT32_C(0xac800000):
    case UINT32_C(0xacc00000):
    case UINT32_C(0xad000000):
    case UINT32_C(0xad400000):
    case UINT32_C(0xad800000):
    case UINT32_C(0xadc00000): {
        uint32_t masked = instruction & UINT32_C(0xffc00000);
        uint8_t load = ((masked & UINT32_C(0x00400000)) != 0) ? 1 : 0;
        uint8_t width = (uint8_t)(4u << ((instruction >> 30) & 3u));
        uint8_t writeback = (masked == UINT32_C(0x2c800000) ||
            masked == UINT32_C(0x2cc00000) ||
            masked == UINT32_C(0x2d800000) ||
            masked == UINT32_C(0x2dc00000) ||
            masked == UINT32_C(0x6c800000) ||
            masked == UINT32_C(0x6cc00000) ||
            masked == UINT32_C(0x6d800000) ||
            masked == UINT32_C(0x6dc00000) ||
            masked == UINT32_C(0xac800000) ||
            masked == UINT32_C(0xacc00000) ||
            masked == UINT32_C(0xad800000) ||
            masked == UINT32_C(0xadc00000)) ? 1 : 0;
        uint8_t post_index = (masked == UINT32_C(0x2c800000) ||
            masked == UINT32_C(0x2cc00000) ||
            masked == UINT32_C(0x6c800000) ||
            masked == UINT32_C(0x6cc00000) ||
            masked == UINT32_C(0xac800000) ||
            masked == UINT32_C(0xacc00000)) ? 1 : 0;
        int64_t imm7 = sign_extend_u64((instruction >> 15) & 0x7f, 7);
        int64_t offset = imm7 * width;

        decoded->kind = AVZ_NATIVE_OP_SIMD_FP_LOAD_STORE_PAIR;
        decoded->rt = instruction & 0x1f;
        decoded->rd = (instruction >> 10) & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = width;
        decoded->bits = (uint8_t)(width * 8u);
        decoded->flags = (load ? 1 : 0) | (writeback ? 8 : 0);
        decoded->immediate = post_index ? 0 : offset;
        decoded->immediate2 = offset;
        return 1;
    }
    default:
        break;
    }

    switch (instruction & UINT32_C(0xffc00000)) {
    case UINT32_C(0x28000000):
    case UINT32_C(0x28400000):
    case UINT32_C(0x28800000):
    case UINT32_C(0x28c00000):
    case UINT32_C(0x29000000):
    case UINT32_C(0x29400000):
    case UINT32_C(0x29800000):
    case UINT32_C(0x29c00000):
    case UINT32_C(0x68c00000):
    case UINT32_C(0x69400000):
    case UINT32_C(0x69c00000):
    case UINT32_C(0xa8000000):
    case UINT32_C(0xa8400000):
    case UINT32_C(0xa8800000):
    case UINT32_C(0xa8c00000):
    case UINT32_C(0xa9000000):
    case UINT32_C(0xa9400000):
    case UINT32_C(0xa9800000):
    case UINT32_C(0xa9c00000): {
        uint32_t masked = instruction & UINT32_C(0xffc00000);
        uint8_t load = ((masked & UINT32_C(0x00400000)) != 0) ? 1 : 0;
        uint8_t width = (masked & UINT32_C(0x80000000)) != 0 ? 8 : 4;
        uint8_t sign_extend_words = (masked == UINT32_C(0x68c00000) ||
            masked == UINT32_C(0x69400000) ||
            masked == UINT32_C(0x69c00000)) ? 1 : 0;
        uint8_t writeback = (masked == UINT32_C(0x28800000) ||
            masked == UINT32_C(0x28c00000) ||
            masked == UINT32_C(0x29800000) ||
            masked == UINT32_C(0x29c00000) ||
            masked == UINT32_C(0x68c00000) ||
            masked == UINT32_C(0x69c00000) ||
            masked == UINT32_C(0xa8800000) ||
            masked == UINT32_C(0xa8c00000) ||
            masked == UINT32_C(0xa9800000) ||
            masked == UINT32_C(0xa9c00000)) ? 1 : 0;
        uint8_t post_index = (masked == UINT32_C(0x28800000) ||
            masked == UINT32_C(0x28c00000) ||
            masked == UINT32_C(0x68c00000) ||
            masked == UINT32_C(0xa8800000) ||
            masked == UINT32_C(0xa8c00000)) ? 1 : 0;
        int64_t imm7 = sign_extend_u64((instruction >> 15) & 0x7f, 7);
        int64_t offset = imm7 * width;

        decoded->kind = AVZ_NATIVE_OP_LOAD_STORE_PAIR;
        decoded->rt = instruction & 0x1f;
        decoded->rd = (instruction >> 10) & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->width = width;
        decoded->bits = (uint8_t)(width * 8);
        decoded->flags = (load ? 1 : 0) |
            (sign_extend_words ? 2 : 0) |
            (writeback ? 8 : 0);
        decoded->immediate = post_index ? 0 : offset;
        decoded->immediate2 = offset;
        return 1;
    }
    default:
        break;
    }

    if ((instruction & UINT32_C(0xfffffc00)) == UINT32_C(0x5ef1b800)) {
        decoded->kind = AVZ_NATIVE_OP_SIMD_PAIRWISE_ADD;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = 0;
        decoded->bits = 64;
        decoded->flags = 2u;
        return 1;
    }

    if ((instruction & UINT32_C(0xbf20fc00)) == UINT32_C(0x0e20bc00)) {
        unsigned q = (instruction >> 30) & 1u;
        unsigned size = (instruction >> 22) & 3u;
        if (size == 3u && q == 0u) {
            return 0;
        }
        decoded->kind = AVZ_NATIVE_OP_SIMD_PAIRWISE_ADD;
        decoded->rd = instruction & 0x1f;
        decoded->rn = (instruction >> 5) & 0x1f;
        decoded->rm = (instruction >> 16) & 0x1f;
        decoded->bits = (uint8_t)(8u << size);
        decoded->flags = (uint8_t)q;
        return 1;
    }

    if ((instruction & UINT32_C(0xfc000000)) == UINT32_C(0x14000000) ||
        (instruction & UINT32_C(0xfc000000)) == UINT32_C(0x94000000)) {
        decoded->kind = AVZ_NATIVE_OP_BRANCH;
        decoded->flags = ((instruction & UINT32_C(0xfc000000)) == UINT32_C(0x94000000)) ? 1 : 0;
        decoded->immediate = decode_scaled_signed_immediate(
            instruction & UINT32_C(0x03ffffff),
            26,
            4
        );
        return 1;
    }

    return 0;
}

int avz_native_instruction_supported(uint32_t instruction) {
    AVZNativeInstruction decoded;
    return avz_native_decode_instruction(instruction, &decoded);
}

AVZNativeBlockResult avz_native_run_block(
    const uint32_t *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    AVZNativeCPU *cpu
) {
    AVZNativeBlockResult result = {
        .steps = 0,
        .generic_dispatches = 0,
        .fast_path_steps = 0,
        .fast_path_hits = 0,
        .status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,
        .unsupported_instruction = 0
    };

    while (result.steps < max_steps) {
        if (cpu->halted) {
            result.status = AVZ_NATIVE_STATUS_HALTED;
            return result;
        }
        if (cpu->pc < base_pc || ((cpu->pc - base_pc) & 3) != 0) {
            result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            return result;
        }
        uint64_t index64 = (cpu->pc - base_pc) >> 2;
        if (index64 >= instruction_count) {
            result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            return result;
        }

        uint32_t instruction = instructions[index64];
        uint64_t pc = cpu->pc;

        if (instruction == UINT32_C(0xd503201f) ||
            instruction == UINT32_C(0xd503209f) ||
            instruction == UINT32_C(0xd50320bf) ||
            (instruction & UINT32_C(0xfffff01f)) == UINT32_C(0xd503201f)) {
            cpu->pc = pc + 4;
        } else if ((instruction & UINT32_C(0xffe0001f)) == UINT32_C(0xd4400000)) {
            cpu->pc = pc + 4;
            cpu->halted = 1;
            result.steps++;
            result.status = AVZ_NATIVE_STATUS_HALTED;
            return result;
        } else if ((instruction & UINT32_C(0x9f000000)) == UINT32_C(0x10000000) ||
                   (instruction & UINT32_C(0x9f000000)) == UINT32_C(0x90000000)) {
            int page = (instruction & UINT32_C(0x9f000000)) == UINT32_C(0x90000000);
            unsigned rd = instruction & 0x1f;
            uint64_t immlo = (instruction >> 29) & 3;
            uint64_t immhi = (instruction >> 5) & 0x7ffff;
            int64_t offset = sign_extend_u64((immhi << 2) | immlo, 21);
            uint64_t base = page ? (pc & ~UINT64_C(0xfff)) : pc;
            if (page) {
                offset *= INT64_C(4096);
            }
            write_register(cpu, rd, add_signed_offset(base, offset));
            cpu->pc = pc + 4;
        } else if ((instruction & UINT32_C(0x7e000000)) == UINT32_C(0x34000000)) {
            unsigned rt = instruction & 0x1f;
            uint64_t value = ((instruction >> 31) & 1) ? read_register(cpu, rt) : (read_register(cpu, rt) & UINT64_C(0xffffffff));
            int branch_non_zero = ((instruction >> 24) & 1) != 0;
            int64_t offset = decode_scaled_signed_immediate(
                (instruction >> 5) & 0x7ffff,
                19,
                4
            );
            cpu->pc = ((value != 0) == branch_non_zero)
                ? add_signed_offset(pc, offset)
                : pc + 4;
        } else if ((instruction & UINT32_C(0x7e000000)) == UINT32_C(0x36000000)) {
            unsigned rt = instruction & 0x1f;
            unsigned bit = (unsigned)(((instruction >> 31) & 1) << 5) | ((instruction >> 19) & 0x1f);
            int bit_set = ((read_register(cpu, rt) >> bit) & 1) != 0;
            int branch_non_zero = ((instruction >> 24) & 1) != 0;
            int64_t offset = decode_scaled_signed_immediate(
                (instruction >> 5) & 0x3fff,
                14,
                4
            );
            cpu->pc = (bit_set == branch_non_zero)
                ? add_signed_offset(pc, offset)
                : pc + 4;
        } else if ((instruction & UINT32_C(0xff000010)) == UINT32_C(0x54000000)) {
            int64_t offset = decode_scaled_signed_immediate(
                (instruction >> 5) & 0x7ffff,
                19,
                4
            );
            uint8_t condition = instruction & 0xf;
            cpu->pc = condition_holds(condition, cpu->pstate)
                ? add_signed_offset(pc, offset)
                : pc + 4;
        } else if ((instruction & UINT32_C(0x1f200000)) == UINT32_C(0x0b000000)) {
            if (!execute_add_sub_shifted_register(cpu, instruction)) {
                result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
                result.unsupported_instruction = instruction;
                return result;
            }
        } else if ((instruction & UINT32_C(0x1f800000)) == UINT32_C(0x12800000)) {
            if (!execute_move_wide(cpu, instruction)) {
                result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
                result.unsupported_instruction = instruction;
                return result;
            }
        } else if ((instruction & UINT32_C(0x1f000000)) == UINT32_C(0x11000000)) {
            if (!execute_add_sub_immediate(cpu, instruction)) {
                result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
                result.unsupported_instruction = instruction;
                return result;
            }
        } else if ((instruction & UINT32_C(0xfc000000)) == UINT32_C(0x14000000) ||
                   (instruction & UINT32_C(0xfc000000)) == UINT32_C(0x94000000)) {
            int link = (instruction & UINT32_C(0xfc000000)) == UINT32_C(0x94000000);
            int64_t offset = decode_scaled_signed_immediate(
                instruction & UINT32_C(0x03ffffff),
                26,
                4
            );
            if (link) {
                cpu->x[30] = pc + 4;
            }
            cpu->pc = add_signed_offset(pc, offset);
        } else {
            result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
            result.unsupported_instruction = instruction;
            return result;
        }

        result.steps++;
    }

    result.status = AVZ_NATIVE_STATUS_MAX_STEPS;
    return result;
}

static int execute_simd_shift_left_immediate_portable(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    unsigned element_bits = instruction->bits;
    unsigned shift = instruction->shift_amount;
    if ((element_bits != 8u && element_bits != 16u &&
         element_bits != 32u && element_bits != 64u) ||
        shift >= element_bits) {
        return 0;
    }
    unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
    uint64_t lane_mask = mask_for_bits(element_bits);
    int inserts = (instruction->flags & 2u) != 0u;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t source = read_vector_element(cpu, instruction->rn, lane, element_bits);
        uint64_t value = (source << shift) & lane_mask;
        if (inserts && shift != 0u) {
            uint64_t destination = read_vector_element(
                cpu, instruction->rd, lane, element_bits
            );
            value |= destination & ((UINT64_C(1) << shift) - 1u);
        }
        write_vector_element(&result, lane, element_bits, value);
    }
    cpu->v[instruction->rd] = result;
    return 1;
}

static int execute_simd_halving_add_subtract(
    AVZNativeCPU *cpu, const AVZNativeInstruction *instruction
) {
    unsigned bits = instruction->bits;
    unsigned flags = instruction->flags;
    if ((bits != 8u && bits != 16u && bits != 32u) || (flags & ~15u) ||
        (flags & 12u) == 12u) return 0;
    unsigned lanes = ((flags & 1u) ? 128u : 64u) / bits;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < lanes; lane++) {
        int64_t lhs = (flags & 2u)
            ? (int64_t)read_vector_element(cpu, instruction->rn, lane, bits)
            : (int64_t)sign_extend_vector_element(cpu, instruction->rn, lane, bits);
        int64_t rhs = (flags & 2u)
            ? (int64_t)read_vector_element(cpu, instruction->rm, lane, bits)
            : (int64_t)sign_extend_vector_element(cpu, instruction->rm, lane, bits);
        // At most 32-bit inputs: the full sum/difference fits int64_t.
        int64_t value = (flags & 4u) ? lhs - rhs : lhs + rhs;
        if (flags & 8u) value++;
        // Floor division, including negative odd differences in UHSUB.
        int64_t half = value >= 0 ? value / 2 : -((-value + 1) / 2);
        write_vector_element(&result, lane, bits, (uint64_t)half & mask_for_bits(bits));
    }
    cpu->v[instruction->rd] = result;
    return 1;
}

static int execute_simd_saturating_multiply_high(
    AVZNativeCPU *cpu, const AVZNativeInstruction *instruction
) {
    unsigned bits = instruction->bits;
    if (bits != 16u && bits != 32u) return 0;
    unsigned lanes = (instruction->flags & 4u) != 0u ? 1u
        : ((instruction->flags & 1u) != 0u ? 128u : 64u) / bits;
    int64_t minimum = -(INT64_C(1) << (bits - 1u));
    int64_t maximum = (INT64_C(1) << (bits - 1u)) - 1;
    int64_t rounding = (instruction->flags & 2u) != 0u
        ? INT64_C(1) << (bits - 2u) : 0;
    AVZNativeVectorRegister result = {0, 0};
    for (unsigned lane = 0; lane < lanes; ++lane) {
        int64_t lhs = (int64_t)sign_extend_vector_element(cpu, instruction->rn, lane, bits);
        int64_t rhs = (int64_t)sign_extend_vector_element(cpu, instruction->rm,
            (instruction->flags & 8u) != 0u ? instruction->condition : lane, bits);
        /* Equivalent to (2*a*b + rounding_bit) >> bits, without overflowing
         * a signed 64-bit intermediate for INT32_MIN * INT32_MIN. */
        int64_t value = (lhs * rhs + rounding) >> (bits - 1u);
        if (value > maximum || value < minimum) {
            value = value > maximum ? maximum : minimum;
            cpu->fpsr |= UINT64_C(1) << 27;
        }
        write_vector_element(&result, lane, bits, (uint64_t)value & mask_for_bits(bits));
    }
    cpu->v[instruction->rd] = result;
    return 1;
}

static int execute_simd_saturating_add_subtract_portable(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 8u) != 0u
        ? element_bits
        : ((instruction->flags & 1u) != 0 ? 128u : 64u);
    unsigned is_unsigned = instruction->flags & 2u;
    unsigned subtracts = instruction->flags & 4u;
    uint64_t element_mask = mask_for_bits(element_bits);
    int saturated = 0;
    AVZNativeVectorRegister result = {0, 0};

    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t lhs_bits = read_vector_element(
            cpu,
            instruction->rn,
            lane,
            element_bits
        );
        uint64_t rhs_bits = read_vector_element(
            cpu,
            instruction->rm,
            lane,
            element_bits
        );
        uint64_t value;
        if (is_unsigned != 0) {
            if (subtracts != 0) {
                if (lhs_bits < rhs_bits) {
                    value = 0;
                    saturated = 1;
                } else {
                    value = lhs_bits - rhs_bits;
                }
            } else if (lhs_bits > element_mask - rhs_bits) {
                value = element_mask;
                saturated = 1;
            } else {
                value = lhs_bits + rhs_bits;
            }
        } else {
            int64_t lhs = (int64_t)sign_extend_vector_element(
                cpu,
                instruction->rn,
                lane,
                element_bits
            );
            int64_t rhs = (int64_t)sign_extend_vector_element(
                cpu,
                instruction->rm,
                lane,
                element_bits
            );
            uint64_t signed_limit = sign_bit_for_bits(element_bits);
            int64_t minimum = element_bits >= 64u
                ? INT64_MIN
                : -(int64_t)signed_limit;
            int64_t maximum = element_bits >= 64u
                ? INT64_MAX
                : (int64_t)(signed_limit - 1u);
            int64_t signed_value;
            if (subtracts != 0) {
                if (rhs < 0 && lhs > maximum + rhs) {
                    signed_value = maximum;
                    saturated = 1;
                } else if (rhs > 0 && lhs < minimum + rhs) {
                    signed_value = minimum;
                    saturated = 1;
                } else {
                    signed_value = lhs - rhs;
                }
            } else if (rhs > 0 && lhs > maximum - rhs) {
                signed_value = maximum;
                saturated = 1;
            } else if (rhs < 0 && lhs < minimum - rhs) {
                signed_value = minimum;
                saturated = 1;
            } else {
                signed_value = lhs + rhs;
            }
            value = (uint64_t)signed_value & element_mask;
        }
        write_vector_element(&result, lane, element_bits, value);
    }
    if (saturated) {
        cpu->fpsr |= UINT64_C(1) << 27;
    }
    cpu->v[instruction->rd] = result;
    return 1;
}

static int execute_simd_shift_right_immediate_portable(
    AVZNativeCPU *cpu,
    const AVZNativeInstruction *instruction
) {
    unsigned element_bits = instruction->bits;
    unsigned shift = instruction->shift_amount;
    unsigned is_scalar = instruction->flags & 4u;
    unsigned vector_bits = is_scalar != 0
        ? 64u
        : ((instruction->flags & 1u) != 0 ? 128u : 64u);
    unsigned is_unsigned = instruction->flags & 2u;
    unsigned inserts = instruction->flags & 8u;
    unsigned rounds = instruction->flags & 16u;
    unsigned accumulates = instruction->flags & 32u;
    uint64_t element_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister result = {0, 0};

    if (element_bits == 0 || shift == 0 || shift > element_bits) {
        return 0;
    }
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t source = read_vector_element(
            cpu,
            instruction->rn,
            lane,
            element_bits
        );
        uint64_t value;
        if (rounds != 0u) {
            if (is_unsigned != 0u) {
                __uint128_t wide = source;
                wide += ((__uint128_t)1u) << (shift - 1u);
                value = (uint64_t)(wide >> shift);
            } else {
                __int128 wide = (__int128)sign_extend_u64(source, element_bits);
                wide += ((__int128)1) << (shift - 1u);
                value = (uint64_t)(wide >> shift);
            }
        } else if (is_unsigned != 0u) {
            value = shift == element_bits ? 0u : source >> shift;
        } else {
            value = (uint64_t)(
                (__int128)sign_extend_u64(source, element_bits) >> shift
            );
        }
        if (inserts != 0u) {
            uint64_t destination = read_vector_element(
                cpu,
                instruction->rd,
                lane,
                element_bits
            );
            uint64_t preserved_mask = shift == element_bits
                ? element_mask
                : element_mask ^ (element_mask >> shift);
            value |= destination & preserved_mask;
        } else if (accumulates != 0u) {
            value += read_vector_element(
                cpu,
                instruction->rd,
                lane,
                element_bits
            );
        }
        write_vector_element(
            &result,
            lane,
            element_bits,
            value & element_mask
        );
    }
    cpu->v[instruction->rd] = result;
    return 1;
}

static inline uint16_t decoded_system_register_key(uint32_t raw) {
    return (uint16_t)(
        (((raw >> 19) & 0x3u) << 14) |
        (((raw >> 16) & 0x7u) << 11) |
        (((raw >> 12) & 0xfu) << 7) |
        (((raw >> 8) & 0xfu) << 3) |
        ((raw >> 5) & 0x7u)
    );
}

static int execute_lse_atomic(
    const AVZNativeInstruction *instruction,
    AVZNativeCPU *cpu,
    int uses_fast_memory_context,
    void *memory_context
) {
    if (!uses_fast_memory_context) {
        return 0;
    }
    const uint64_t mask = mask_for_bits(instruction->bits);
    const uint64_t address = read_base_register(cpu, instruction->rn);
    uint64_t operand;
    uint64_t replacement = 0;
    if (instruction->condition == AVZ_NATIVE_LSE_COMPARE_EXCHANGE) {
        operand = read_register(cpu, instruction->rd) & mask;
        replacement = read_register(cpu, instruction->rt) & mask;
    } else {
        operand = read_register(cpu, instruction->rm) & mask;
    }
    if ((instruction->flags & 2u) != 0u) {
        atomic_thread_fence(memory_order_release);
    }
    uint64_t old_value = 0;
    if (!avz_native_fast_memory_atomic_rmw(
            memory_context,
            address,
            instruction->width,
            instruction->condition,
            operand,
            replacement,
            &old_value
        )) {
        return 0;
    }
    if ((instruction->flags & 1u) != 0u) {
        atomic_thread_fence(memory_order_acquire);
    }
    if (instruction->condition == AVZ_NATIVE_LSE_COMPARE_EXCHANGE) {
        write_register(cpu, instruction->rd, old_value & mask);
    } else {
        write_register(cpu, instruction->rt, old_value & mask);
    }
    clear_exclusive_reservation(cpu);
    return 1;
}

static inline int avz_native_is_local_el0_register(uint16_t key) {
    return key == ((3u << 14) | (3u << 11) | (4u << 7) | (2u << 3)) ||
        key == ((3u << 14) | (3u << 11) | (4u << 7) | (4u << 3)) ||
        key == ((3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 1u);
}

typedef uint64_t AVZNativeLogicalVector __attribute__((vector_size(16)));

static inline AVZNativeLogicalVector avz_native_logical_vector_read(
    const AVZNativeCPU *cpu,uint32_t offset) {
    AVZNativeLogicalVector result;
    memcpy(&result,(const unsigned char *)cpu+offset,sizeof(result));
    return result;
}

static inline void avz_native_logical_vector_write(
    AVZNativeCPU *cpu,uint32_t offset,AVZNativeLogicalVector value) {
    memcpy((unsigned char *)cpu+offset,&value,sizeof(value));
}

static inline int avz_native_logical_reads_destination(unsigned operation) {
    return operation>=2&&operation<=4;
}

static __attribute__((always_inline)) inline AVZNativeLogicalVector avz_native_logical_vector_bits(
    unsigned operation,AVZNativeLogicalVector destination,
    AVZNativeLogicalVector lhs,AVZNativeLogicalVector rhs) {
    switch(operation) {
    case 0:return lhs|rhs;                          /* ORR */
    case 1:return lhs^rhs;                          /* EOR */
    case 2:return (destination&lhs)|(~destination&rhs); /* BSL */
    case 3:return (destination&~rhs)|(lhs&rhs);       /* BIT */
    case 4:return (destination&rhs)|(lhs&~rhs);       /* BIF */
    case 5:return lhs&rhs;                          /* AND */
    case 6:return lhs&~rhs;                         /* BIC */
    case 7:return lhs|~rhs;                         /* ORN */
    default:return (AVZNativeLogicalVector){0,0};
    }
}

static __attribute__((always_inline)) inline AVZNativeLogicalVector avz_native_logical_vector_value(
    unsigned flags,AVZNativeLogicalVector destination,
    AVZNativeLogicalVector lhs,AVZNativeLogicalVector rhs) {
    AVZNativeLogicalVector result=avz_native_logical_vector_bits(flags>>1,destination,lhs,rhs);
    if(!(flags&1))result[1]=0;
    return result;
}

static __attribute__((always_inline)) inline void avz_native_logical_vector_execute(
    AVZNativeCPU *cpu, const AVZNativeCompactOp *op) {
    const unsigned variant=op->aux;
    const AVZNativeLogicalVector previous=avz_native_logical_reads_destination(variant>>1)
        ? avz_native_logical_vector_read(cpu,op->dst) : (AVZNativeLogicalVector){0,0};
    avz_native_logical_vector_write(cpu,op->dst,avz_native_logical_vector_value(variant,previous,
        avz_native_logical_vector_read(cpu,op->a),avz_native_logical_vector_read(cpu,op->b)));
}

static inline AVZNativeVectorRegister avz_native_simd_logical_value(
    unsigned flags, AVZNativeVectorRegister destination,
    AVZNativeVectorRegister lhs, AVZNativeVectorRegister rhs) {
    const AVZNativeLogicalVector bits=avz_native_logical_vector_value(flags,
        (AVZNativeLogicalVector){destination.low,destination.high},
        (AVZNativeLogicalVector){lhs.low,lhs.high},
        (AVZNativeLogicalVector){rhs.low,rhs.high});
    return (AVZNativeVectorRegister){bits[0],bits[1]};
}

#include "ARM64VizInstructionHandlers.inc"

static int execute_decoded_instruction(
    const AVZNativeInstruction *instruction,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    int uses_fast_memory_context,
    void *memory_context
) {
    AVZInstructionHandler handler = avz_instruction_handler(instruction->kind);
    if (!handler) return 0;
    const AVZInstructionCallbacks callbacks = {
        .read_memory = read_memory, .write_memory = write_memory,
        .can_access_memory = can_access_memory,
        .read_system_register = read_system_register, .write_system_register = write_system_register,
        .execute_system_instruction = execute_system_instruction,
        .exception_return = exception_return, .synchronous_exception = synchronous_exception,
        .wait = wait, .uses_fast_memory_context = uses_fast_memory_context,
        .memory_context = memory_context
    };
    return handler(instruction, cpu, &callbacks);
}

/* Common prologues and epilogues start with a pair access. Only a
 * backwards loop with the fill register and counter shape can batch stores. */
static int is_store_pair_fill_loop_candidate(
    const AVZNativeInstruction *instructions, size_t count
) {
    if (count < 3) return 0;

    const AVZNativeInstruction *first = &instructions[0];
    const AVZNativeInstruction *subtract = &instructions[count - 2];
    const AVZNativeInstruction *branch = &instructions[count - 1];
    return first->kind == AVZ_NATIVE_OP_LOAD_STORE_PAIR &&
        (first->flags & 1) == 0 &&
        first->width == 8 &&
        first->rt == first->rd &&
        first->rt != first->rn &&
        subtract->kind == AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE &&
        (subtract->flags & 3) == 3 &&
        subtract->rd == subtract->rn &&
        subtract->rd != first->rn &&
        subtract->bits == 64 &&
        subtract->immediate > 0 &&
        branch->kind == AVZ_NATIVE_OP_BCOND &&
        branch->immediate == -(int64_t)((count - 1) * 4);
}

static int try_execute_store_pair_fill_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    if (fill_memory == 0 || executed_steps == 0 || remaining_steps == 0 ||
        cpu->pc != base_pc || !is_store_pair_fill_loop_candidate(instructions, instruction_count)) {
        return 0;
    }

    const AVZNativeInstruction *subtract = &instructions[instruction_count - 2];
    const AVZNativeInstruction *branch = &instructions[instruction_count - 1];
    uint64_t branch_pc = base_pc + ((uint64_t)instruction_count - 1) * 4;
    size_t store_count = instruction_count - 2;
    uint8_t base_register = instructions[0].rn;
    uint8_t fill_register = instructions[0].rt;
    uint64_t store_width = instructions[0].width;
    int64_t relative_base = 0;
    int64_t range_start = 0;
    int64_t range_end = 0;
    int saw_range = 0;

    for (size_t index = 0; index < store_count; index++) {
        const AVZNativeInstruction *store = &instructions[index];
        if (store->kind != AVZ_NATIVE_OP_LOAD_STORE_PAIR ||
            (store->flags & 1) != 0 ||
            store->width != store_width ||
            store->bits != store_width * 8 ||
            store->rn != base_register ||
            store->rt != fill_register ||
            store->rd != fill_register) {
            return 0;
        }

        int64_t first = relative_base + store->immediate;
        int64_t end = first + (int64_t)(store_width * 2);
        if (end <= first) {
            return 0;
        }
        if (!saw_range) {
            range_start = first;
            range_end = end;
            saw_range = 1;
        } else if (first == range_end) {
            range_end = end;
        } else {
            return 0;
        }

        if ((store->flags & 8) != 0) {
            relative_base += store->immediate2;
        }
    }

    if (!saw_range || range_end <= range_start || relative_base <= 0 ||
        range_start + relative_base != range_end) {
        return 0;
    }

    uint64_t max_iterations = remaining_steps / (uint64_t)instruction_count;
    if (max_iterations == 0) {
        return 0;
    }

    uint64_t counter = read_register(cpu, subtract->rn);
    uint64_t pstate = cpu->pstate;
    uint64_t iterations = 0;
    uint64_t final_counter = counter;
    uint64_t final_pstate = pstate;
    uint64_t final_pc = base_pc;
    uint64_t decrement = (uint64_t)subtract->immediate;

    while (iterations < max_iterations) {
        uint64_t result_value = 0;
        uint64_t rhs = (~decrement) & UINT64_MAX;
        uint64_t flags = add_with_carry_nzcv(counter, rhs, 1, 64, &result_value);
        final_counter = result_value;
        final_pstate = (pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
        iterations++;

        if (condition_holds(branch->condition, final_pstate)) {
            counter = result_value;
            pstate = final_pstate;
            final_pc = base_pc;
        } else {
            final_pc = branch_pc + 4;
            break;
        }
    }

    if (iterations == 0) {
        return 0;
    }

    uint64_t bytes_per_iteration = (uint64_t)(range_end - range_start);
    if (bytes_per_iteration == 0 || iterations > UINT64_MAX / bytes_per_iteration) {
        return 0;
    }
    uint64_t byte_count = iterations * bytes_per_iteration;
    uint64_t virtual_start = (uint64_t)((int64_t)read_base_register(cpu, base_register) + range_start);
    uint64_t pattern = read_register(cpu, fill_register) & mask_for_bits((unsigned)(store_width * 8));

    if (!fill_memory(memory_context, virtual_start, byte_count, pattern, (uint8_t)store_width)) {
        return 0;
    }
    clear_exclusive_reservation(cpu);

    write_base_register(
        cpu,
        base_register,
        (uint64_t)((int64_t)read_base_register(cpu, base_register) + relative_base * (int64_t)iterations)
    );
    write_register(cpu, subtract->rd, final_counter);
    cpu->pstate = final_pstate;
    cpu->pc = final_pc;
    *executed_steps = iterations * (uint64_t)instruction_count;
    return 1;
}

static int try_execute_simd_solid_fill_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    if (fill_memory == NULL || executed_steps == NULL ||
        remaining_steps < 3 || cpu->pc != base_pc ||
        instruction_count != 3) {
        return 0;
    }

    const AVZNativeInstruction *store = &instructions[0];
    const AVZNativeInstruction *subtract = &instructions[1];
    const AVZNativeInstruction *branch = &instructions[2];
    uint64_t branch_pc = base_pc + 8;
    unsigned register_count = store->condition;
    if (store->kind != AVZ_NATIVE_OP_SIMD_LOAD_STORE_MULTIPLE_STRUCTURE ||
        (store->flags & (1u | 16u | 32u)) != 0 ||
        (store->flags & 8u) == 0 ||
        store->width != 8 ||
        register_count < 1 || register_count > 4 ||
        subtract->kind != AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE ||
        (subtract->flags & 3u) != 3u ||
        subtract->rd != subtract->rn || subtract->bits != 64 ||
        subtract->immediate <= 0 || subtract->rd == store->rn ||
        branch->kind != AVZ_NATIVE_OP_BCOND ||
        (uint64_t)((int64_t)branch_pc + branch->immediate) != base_pc) {
        return 0;
    }

    uint64_t pattern = cpu->v[store->rt].low;
    for (unsigned index = 0; index < register_count; index++) {
        const AVZNativeVectorRegister *vector =
            &cpu->v[(store->rt + index) & 0x1fu];
        if (vector->low != pattern) {
            return 0;
        }
    }

    uint64_t max_iterations = remaining_steps / instruction_count;
    if (max_iterations == 0) {
        return 0;
    }
    uint64_t counter = read_register(cpu, subtract->rn);
    uint64_t pstate = cpu->pstate;
    uint64_t final_counter = counter;
    uint64_t final_pstate = pstate;
    uint64_t final_pc = base_pc;
    uint64_t decrement = (uint64_t)subtract->immediate;
    uint64_t iterations = 0;
    while (iterations < max_iterations) {
        uint64_t result_value = 0;
        uint64_t flags = add_with_carry_nzcv(
            counter,
            (~decrement) & UINT64_MAX,
            1,
            64,
            &result_value
        );
        final_counter = result_value;
        final_pstate =
            (pstate & ~UINT64_C(0xf0000000)) |
            (flags & UINT64_C(0xf0000000));
        iterations++;
        if (condition_holds(branch->condition, final_pstate)) {
            counter = result_value;
            pstate = final_pstate;
            final_pc = base_pc;
        } else {
            final_pc = branch_pc + 4;
            break;
        }
    }

    uint64_t bytes_per_iteration = (uint64_t)store->width * register_count;
    if (iterations == 0 ||
        iterations > UINT64_MAX / bytes_per_iteration) {
        return 0;
    }
    uint64_t byte_count = iterations * bytes_per_iteration;
    uint64_t virtual_start = read_base_register(cpu, store->rn);
    if (!fill_memory(
            memory_context,
            virtual_start,
            byte_count,
            pattern,
            8
        )) {
        return 0;
    }

    clear_exclusive_reservation(cpu);
    write_base_register(cpu, store->rn, virtual_start + byte_count);
    write_register(cpu, subtract->rd, final_counter);
    cpu->pstate = final_pstate;
    cpu->pc = final_pc;
    *executed_steps = iterations * instruction_count;
    return 1;
}

/* Linux's arm64 memset implementation uses DC ZVA for large zero fills:
 *
 *     dc      zva, address
 *     add     address, address, block_size
 *     subs    remaining, remaining, block_size
 *     b.ge    loop
 *
 * DC ZVA normally enters the system-instruction callback once per cache
 * block.  Collapsing the validated loop into the bulk fill callback avoids
 * that boundary while retaining the architectural register, NZCV and PC
 * state at either the loop exit or an execution-budget boundary. */
static int try_execute_dc_zva_fill_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    if (instructions == NULL || cpu == NULL || fill_memory == NULL ||
        executed_steps == NULL || instruction_count != 4 ||
        remaining_steps < 4 || cpu->pc != base_pc) {
        return 0;
    }

    const AVZNativeInstruction *zero = &instructions[0];
    const AVZNativeInstruction *advance = &instructions[1];
    const AVZNativeInstruction *subtract = &instructions[2];
    const AVZNativeInstruction *branch = &instructions[3];
    const uint8_t address_register = zero->rt;
    const uint8_t block_size_register = advance->rm;
    const uint8_t remaining_register = subtract->rd;
    const uint64_t branch_pc = base_pc + 12;

    if (zero->kind != AVZ_NATIVE_OP_SYSTEM_INSTRUCTION ||
        (zero->raw & UINT32_C(0xffffffe0)) != UINT32_C(0xd50b7420) ||
        address_register >= 31 ||
        advance->kind != AVZ_NATIVE_OP_ADD_SUB_SHIFTED_REGISTER ||
        advance->flags != 0 || advance->bits != 64 ||
        advance->shift_type != 0 || advance->shift_amount != 0 ||
        advance->rd != address_register || advance->rn != address_register ||
        subtract->kind != AVZ_NATIVE_OP_ADD_SUB_SHIFTED_REGISTER ||
        subtract->flags != 3 || subtract->bits != 64 ||
        subtract->shift_type != 0 || subtract->shift_amount != 0 ||
        subtract->rd != remaining_register ||
        subtract->rn != remaining_register ||
        subtract->rm != block_size_register ||
        remaining_register >= 31 || block_size_register >= 31 ||
        address_register == block_size_register ||
        address_register == remaining_register ||
        remaining_register == block_size_register ||
        branch->kind != AVZ_NATIVE_OP_BCOND || branch->condition != 0xa ||
        (uint64_t)((int64_t)branch_pc + branch->immediate) != base_pc) {
        return 0;
    }

    const uint64_t block_size = read_register(cpu, block_size_register);
    const uint64_t start = read_register(cpu, address_register);
    if (block_size < 4 || block_size > UINT64_C(131072) ||
        (block_size & (block_size - 1)) != 0 ||
        (start & (block_size - 1)) != 0) {
        return 0;
    }

    const uint64_t max_iterations = remaining_steps / 4;
    uint64_t iterations = 0;
    uint64_t remaining = read_register(cpu, remaining_register);
    uint64_t final_pstate = cpu->pstate;
    uint64_t final_pc = base_pc;
    while (iterations < max_iterations) {
        uint64_t result_value = 0;
        const uint64_t flags = add_with_carry_nzcv(
            remaining,
            ~block_size,
            1,
            64,
            &result_value
        );
        remaining = result_value;
        final_pstate =
            (final_pstate & ~UINT64_C(0xf0000000)) |
            (flags & UINT64_C(0xf0000000));
        iterations++;
        if (condition_holds(branch->condition, final_pstate)) {
            final_pc = base_pc;
        } else {
            final_pc = branch_pc + 4;
            break;
        }
    }

    if (iterations == 0 || iterations > UINT64_MAX / block_size) {
        return 0;
    }
    const uint64_t byte_count = iterations * block_size;
    if (start > UINT64_MAX - byte_count ||
        !fill_memory(memory_context, start, byte_count, 0, 1)) {
        return 0;
    }

    clear_exclusive_reservation(cpu);
    write_register(cpu, address_register, start + byte_count);
    write_register(cpu, remaining_register, remaining);
    cpu->pstate = final_pstate;
    cpu->pc = final_pc;
    *executed_steps = iterations * 4;
    return 1;
}

typedef struct {
    uint16_t offset;
    uint32_t raw;
} AVZPixmanSourceOverInstruction;

static int trace_contains_raw_instruction(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint64_t pc,
    uint32_t raw
) {
    for (size_t index = 0; index < instruction_count; index++) {
        if (instruction_pcs[index] == pc && instructions[index].raw == raw) {
            return 1;
        }
    }
    return 0;
}

/* This kallsyms-style scan walks a newest-to-oldest
 * chain of symbol segments, maps a global symbol index into one segment, and
 * checks the five-bit symbol type before doing the expensive name compare.
 *
 * Only those mismatch iterations are batched here.  A type match, terminal
 * index, invalid segment range, read failure, or an untrained traversal path
 * leaves the next iteration at the original block entry for ordinary guest
 * execution. */
static int try_execute_kernel_segmented_symbol_type_scan_loop(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_hint,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    static const AVZPixmanSourceOverInstruction common_shape[] = {
        {0x00, UINT32_C(0x110006b5)}, /* add  w21, w21, #1 */
        {0x04, UINT32_C(0x6b1602bf)}, /* cmp  w21, w22 */
        {0x08, UINT32_C(0x540004c0)}, /* b.eq scan_done */
        {0x0c, UINT32_C(0x6b1702bf)}, /* cmp  w21, w23 */
        {0x10, UINT32_C(0xaa1303e8)}, /* mov  x8, x19 */
        {0x14, UINT32_C(0x2a1703e9)}, /* mov  w9, w23 */
        {0x18, UINT32_C(0x540000c2)}, /* b.hs segment_found */
        {0x30, UINT32_C(0xb940490a)}, /* ldr  w10, [x8, #0x48] */
        {0x34, UINT32_C(0x4b0902a9)}, /* sub  w9, w21, w9 */
        {0x38, UINT32_C(0x6b0a013f)}, /* cmp  w9, w10 */
        {0x3c, UINT32_C(0x54000082)}, /* b.hs invalid_entry */
        {0x40, UINT32_C(0xf9400508)}, /* ldr  x8, [x8, #8] */
        {0x44, UINT32_C(0xf8695908)}, /* ldr  x8, [x8, w9, uxtw #3] */
        {0x48, UINT32_C(0x14000002)}, /* b    type_check */
        {0x50, UINT32_C(0x39401d09)}, /* ldrb w9, [x8, #7] */
        {0x54, UINT32_C(0x12001129)}, /* and  w9, w9, #0x1f */
        {0x58, UINT32_C(0x6b18013f)}, /* cmp  w9, w24 */
        {0x5c, UINT32_C(0x54fffd21)}  /* b.ne scan_loop */
    };
    static const AVZPixmanSourceOverInstruction traversal_shape[] = {
        {0x1c, UINT32_C(0xaa1303e8)}, /* mov  x8, x19 */
        {0x20, UINT32_C(0xf9404908)}, /* ldr  x8, [x8, #0x90] */
        {0x24, UINT32_C(0xb9409909)}, /* ldr  w9, [x8, #0x98] */
        {0x28, UINT32_C(0x6b0902bf)}, /* cmp  w21, w9 */
        {0x2c, UINT32_C(0x54ffffa3)}  /* b.lo segment_next */
    };
    enum {
        minimum_steps_per_iteration = 18,
        maximum_iterations = 16,
        maximum_segment_links = 16,
        validated_common_shape = 1,
        validated_traversal_shape = 2
    };

    if (instructions == NULL || instruction_pcs == NULL || cpu == NULL ||
        executed_steps == NULL || cpu->pc != base_pc ||
        remaining_steps < minimum_steps_per_iteration ||
        read_memory != avz_native_fast_memory_read ||
        base_pc > UINT64_MAX - UINT64_C(0xa0)) {
        return 0;
    }

    uint8_t shape = validated_hint == NULL ? 0 : *validated_hint;
    if ((shape & validated_common_shape) == 0) {
        for (size_t index = 0;
             index < sizeof(common_shape) / sizeof(common_shape[0]); index++) {
            if (!trace_contains_raw_instruction(
                    instructions,
                    instruction_pcs,
                    instruction_count,
                    base_pc + common_shape[index].offset,
                    common_shape[index].raw)) {
                return 0;
            }
        }
        shape = validated_common_shape;
        int has_traversal_shape = 1;
        for (size_t index = 0;
             index < sizeof(traversal_shape) / sizeof(traversal_shape[0]); index++) {
            if (!trace_contains_raw_instruction(
                    instructions,
                    instruction_pcs,
                    instruction_count,
                    base_pc + traversal_shape[index].offset,
                    traversal_shape[index].raw)) {
                has_traversal_shape = 0;
                break;
            }
        }
        if (has_traversal_shape) {
            shape |= validated_traversal_shape;
        }
        if (validated_hint != NULL) {
            *validated_hint = shape;
        }
    }

    const uint64_t root_segment = read_register(cpu, 19);
    const uint32_t total_symbols = (uint32_t)read_register(cpu, 22);
    const uint32_t root_base = (uint32_t)read_register(cpu, 23);
    const uint32_t requested_type = (uint32_t)read_register(cpu, 24);
    uint32_t symbol_index = (uint32_t)read_register(cpu, 21);
    uint64_t total_steps = 0;
    uint64_t completed = 0;
    uint64_t final_symbol = 0;
    uint32_t final_type = 0;
    uint32_t final_segment_count = 0;
    uint64_t final_pstate = cpu->pstate;

    while (completed < maximum_iterations &&
           remaining_steps - total_steps >= minimum_steps_per_iteration) {
        const uint32_t candidate = symbol_index + UINT32_C(1);
        /* The equality path exits after three instructions and is deliberately
         * left to the ordinary engine: this fast path batches mismatches only. */
        if (candidate == total_symbols) {
            break;
        }

        uint64_t segment = root_segment;
        uint32_t segment_base = root_base;
        uint64_t segment_links = 0;
        if (candidate < root_base) {
            if ((shape & validated_traversal_shape) == 0) {
                break;
            }
            while (candidate < segment_base &&
                   segment_links < maximum_segment_links) {
                uint64_t next_segment = 0;
                uint64_t next_base = 0;
                if (segment > UINT64_MAX - UINT64_C(0x90) ||
                    !avz_native_dispatch_memory_read(
                        read_memory, 1, memory_context,
                        segment + UINT64_C(0x90), 8, &next_segment) ||
                    next_segment == 0 ||
                    next_segment > UINT64_MAX - UINT64_C(0x98) ||
                    !avz_native_dispatch_memory_read(
                        read_memory, 1, memory_context,
                        next_segment + UINT64_C(0x98), 4, &next_base)) {
                    segment_links = maximum_segment_links;
                    break;
                }
                segment = next_segment;
                segment_base = (uint32_t)next_base;
                segment_links++;
            }
            if (candidate < segment_base ||
                segment_links == maximum_segment_links) {
                break;
            }
        }

        uint64_t segment_count_value = 0;
        if (segment > UINT64_MAX - UINT64_C(0x48) ||
            !avz_native_dispatch_memory_read(
                read_memory, 1, memory_context,
                segment + UINT64_C(0x48), 4, &segment_count_value)) {
            break;
        }
        const uint32_t segment_count = (uint32_t)segment_count_value;
        const uint32_t segment_offset = candidate - segment_base;
        if (segment_offset >= segment_count) {
            break;
        }

        uint64_t symbol_table = 0;
        uint64_t symbol = 0;
        uint64_t type_byte = 0;
        if (segment > UINT64_MAX - 8 ||
            !avz_native_dispatch_memory_read(
                read_memory, 1, memory_context,
                segment + 8, 8, &symbol_table) ||
            (uint64_t)segment_offset > (UINT64_MAX - symbol_table) / 8 ||
            !avz_native_dispatch_memory_read(
                read_memory, 1, memory_context,
                symbol_table + (uint64_t)segment_offset * 8, 8, &symbol) ||
            symbol > UINT64_MAX - 7 ||
            !avz_native_dispatch_memory_read(
                read_memory, 1, memory_context,
                symbol + 7, 1, &type_byte)) {
            break;
        }
        const uint32_t symbol_type = (uint32_t)type_byte & UINT32_C(0x1f);
        if (symbol_type == requested_type) {
            break;
        }

        const uint64_t iteration_steps = candidate >= root_base
            ? UINT64_C(18)
            : UINT64_C(19) + segment_links * UINT64_C(4);
        if (iteration_steps > remaining_steps - total_steps) {
            break;
        }

        uint64_t ignored_result = 0;
        const uint64_t flags = add_with_carry_nzcv(
            symbol_type,
            (~(uint64_t)requested_type) & UINT32_MAX,
            1,
            32,
            &ignored_result
        );
        final_pstate =
            (final_pstate & ~UINT64_C(0xf0000000)) |
            (flags & UINT64_C(0xf0000000));
        symbol_index = candidate;
        final_symbol = symbol;
        final_type = symbol_type;
        final_segment_count = segment_count;
        total_steps += iteration_steps;
        completed++;
    }

    if (completed == 0) {
        return 0;
    }
    write_register(cpu, 8, final_symbol);
    write_register(cpu, 9, final_type);
    write_register(cpu, 10, final_segment_count);
    write_register(cpu, 21, symbol_index);
    cpu->pstate = final_pstate;
    cpu->pc = base_pc;
    *executed_steps = total_steps;
    return 1;
}

static const uint32_t avz_musl_memcmp_body[] = {
    UINT32_C(0x39400003), /* ldrb w3, [x0] */
    UINT32_C(0xd1000442), /* sub  x2, x2, #1 */
    UINT32_C(0x39400024), /* ldrb w4, [x1] */
    UINT32_C(0x91000400), /* add  x0, x0, #1 */
    UINT32_C(0x91000421), /* add  x1, x1, #1 */
    UINT32_C(0x6b04007f), /* cmp  w3, w4 */
    UINT32_C(0x54ffff20)  /* b.eq memcmp */
};

static int avz_native_is_musl_memcmp_body_shape(
    const AVZNativeInstruction *instructions,
    size_t instruction_count
) {
    if (instructions == NULL ||
        instruction_count !=
            sizeof(avz_musl_memcmp_body) /
                sizeof(avz_musl_memcmp_body[0])) {
        return 0;
    }
    for (size_t index = 0; index < instruction_count; index++) {
        if (instructions[index].raw != avz_musl_memcmp_body[index]) {
            return 0;
        }
    }
    return 1;
}

static int try_execute_musl_memcmp_loop(
    const AVZNativeInstruction *trace_instructions,
    const uint64_t *instruction_pcs,
    size_t trace_instruction_count,
    size_t trace_instruction_index,
    uint8_t *validated_hint,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    enum { steps_per_iteration = 7, maximum_bytes = 64 };

    const size_t expected_count =
        sizeof(avz_musl_memcmp_body) / sizeof(avz_musl_memcmp_body[0]);
    if (cpu == NULL || executed_steps == NULL ||
        cpu->pc != base_pc ||
        remaining_steps < steps_per_iteration ||
        read_memory != avz_native_fast_memory_read) {
        return 0;
    }
    if (instruction_pcs != NULL && trace_instructions == NULL) {
        return 0;
    }
    if (validated_hint == NULL || *validated_hint == 0) {
        if (instruction_pcs != NULL) {
            if (trace_instruction_index == 0 ||
                trace_instruction_index > trace_instruction_count ||
                expected_count >
                    trace_instruction_count - trace_instruction_index ||
                instruction_pcs[trace_instruction_index - 1] != base_pc - 4 ||
                trace_instructions[trace_instruction_index - 1].raw !=
                    UINT32_C(0xb4000142)) {
                return 0;
            }
            for (size_t index = 0; index < expected_count; index++) {
                const size_t trace_index = trace_instruction_index + index;
                if (instruction_pcs[trace_index] != base_pc + index * 4 ||
                    trace_instructions[trace_index].raw !=
                        avz_musl_memcmp_body[index]) {
                    return 0;
                }
            }
        } else {
            uint64_t code_word = 0;
            if (!avz_native_dispatch_memory_read(
                    read_memory, 1, memory_context,
                    base_pc - 4, 4, &code_word) ||
                (uint32_t)code_word != UINT32_C(0xb4000142) ||
                !avz_native_is_musl_memcmp_body_shape(
                    trace_instructions, trace_instruction_count)) {
                return 0;
            }
        }
        if (validated_hint != NULL)
            *validated_hint = 1;
    }

    uint64_t left_address = read_register(cpu, 0);
    uint64_t right_address = read_register(cpu, 1);
    uint64_t remaining = read_register(cpu, 2);
    uint64_t iterations = (remaining_steps + 1) / 8;
    if (iterations > remaining) {
        iterations = remaining;
    }
    if (iterations > maximum_bytes) {
        iterations = maximum_bytes;
    }
    uint64_t left_page_bytes = UINT64_C(4096) -
        (left_address & UINT64_C(4095));
    uint64_t right_page_bytes = UINT64_C(4096) -
        (right_address & UINT64_C(4095));
    if (iterations > left_page_bytes) {
        iterations = left_page_bytes;
    }
    if (iterations > right_page_bytes) {
        iterations = right_page_bytes;
    }
    if (iterations == 0) {
        return 0;
    }

    uint8_t left[maximum_bytes];
    uint8_t right[maximum_bytes];
    if (!avz_native_fast_memory_read_bytes(
            memory_context, left_address, left, (size_t)iterations
        ) ||
        !avz_native_fast_memory_read_bytes(
            memory_context, right_address, right, (size_t)iterations
        )) {
        return 0;
    }
    uint64_t completed = 0;
    uint8_t left_byte = 0;
    uint8_t right_byte = 0;
    int mismatch = 0;
    if (memcmp(left, right, (size_t)iterations) == 0) {
        completed = iterations;
        left_byte = left[iterations - 1];
        right_byte = right[iterations - 1];
    } else {
        while (completed < iterations) {
            left_byte = left[completed];
            right_byte = right[completed];
            completed++;
            if (left_byte != right_byte) {
                mismatch = 1;
                break;
            }
        }
    }

    uint64_t ignored_result = 0;
    uint64_t flags = add_with_carry_nzcv(
        left_byte, (~(uint64_t)right_byte) & UINT32_MAX, 1, 32,
        &ignored_result
    );
    write_register(cpu, 0, left_address + completed);
    write_register(cpu, 1, right_address + completed);
    write_register(cpu, 2, remaining - completed);
    write_register(cpu, 3, left_byte);
    write_register(cpu, 4, right_byte);
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) |
        (flags & UINT64_C(0xf0000000));
    cpu->pc = mismatch ? base_pc + UINT64_C(0x1c) : base_pc - 4;
    *executed_steps = completed * steps_per_iteration + (completed - 1);
    return 1;
}


static int try_execute_musl_gnu_hash_chain_loop(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_hint,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    static const AVZPixmanSourceOverInstruction expected[] = {
        {0x00, UINT32_C(0xb94000a6)}, /* ldr  w6, [x5] */
        {0x04, UINT32_C(0x320000c0)}, /* orr  w0, w6, #1 */
        {0x08, UINT32_C(0x6b00015f)}, /* cmp  w10, w0 */
        {0x0c, UINT32_C(0x54ffff41)}, /* b.ne chain_next */
        {0xfff4, UINT32_C(0x37000346)}, /* tbnz w6, #0, miss */
        {0xfff8, UINT32_C(0x910010a5)}, /* add  x5, x5, #4 */
        {0xfffc, UINT32_C(0x11000508)}  /* add  w8, w8, #1 */
    };
    enum {
        steps_per_nonterminal_entry = 7,
        /* One atomic snapshot carries sixteen 32-bit hash entries. */
        maximum_entries = 16
    };

    if (instructions == NULL || instruction_pcs == NULL || cpu == NULL ||
        executed_steps == NULL || remaining_steps < 7 ||
        read_memory != avz_native_fast_memory_read || cpu->pc != base_pc) {
        return 0;
    }
    if (validated_hint == NULL || *validated_hint == 0) {
        for (size_t index = 0;
             index < sizeof(expected) / sizeof(expected[0]); index++) {
            int64_t signed_offset = expected[index].offset >= UINT16_C(0x8000)
                ? (int64_t)expected[index].offset - INT64_C(0x10000)
                : (int64_t)expected[index].offset;
            uint64_t pc = (uint64_t)((int64_t)base_pc + signed_offset);
            if (!trace_contains_raw_instruction(
                    instructions,
                    instruction_pcs,
                    instruction_count,
                    pc,
                    expected[index].raw)) {
                return 0;
            }
        }
        if (validated_hint != NULL) {
            *validated_hint = 1;
        }
    }

    uint64_t chain_address = read_base_register(cpu, 5);
    uint64_t maximum_by_budget = remaining_steps /
        steps_per_nonterminal_entry;
    uint64_t page_entries =
        (UINT64_C(4096) - (chain_address & UINT64_C(4095))) / 4;
    uint64_t entry_count = maximum_by_budget;
    if (entry_count > maximum_entries) {
        entry_count = maximum_entries;
    }
    if (entry_count > page_entries) {
        entry_count = page_entries;
    }
    if (entry_count == 0) {
        return 0;
    }

    uint8_t chain[64];
    size_t mapped_bytes = (size_t)entry_count * 4;
    if (!avz_native_fast_memory_read_bytes(
            memory_context,
            chain_address,
            chain,
            mapped_bytes
        )) {
        return 0;
    }

    uint32_t target_hash = (uint32_t)read_register(cpu, 10);
    uint32_t symbol_index = (uint32_t)read_register(cpu, 8);
    uint32_t chain_hash = 0;
    uint32_t candidate_hash = 0;
    uint64_t compare_flags = cpu->pstate;
    uint64_t total_steps = 0;
    int matched = 0;
    int reached_end = 0;
    for (uint64_t index = 0; index < entry_count; index++) {
        memcpy(&chain_hash, chain + index * 4, sizeof(chain_hash));
        candidate_hash = chain_hash | UINT32_C(1);
        uint64_t ignored = 0;
        compare_flags = add_with_carry_nzcv(
            target_hash,
            (~(uint64_t)candidate_hash) & UINT32_MAX,
            1,
            32,
            &ignored
        );
        if (target_hash == candidate_hash) {
            total_steps += 4;
            matched = 1;
            break;
        }
        if ((chain_hash & UINT32_C(1)) != 0) {
            total_steps += 5;
            reached_end = 1;
            break;
        }
        chain_address += 4;
        symbol_index++;
        total_steps += steps_per_nonterminal_entry;
    }

    write_register(cpu, 0, candidate_hash);
    write_register(cpu, 5, chain_address);
    write_register(cpu, 6, chain_hash);
    write_register(cpu, 8, symbol_index);
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) |
        (compare_flags & UINT64_C(0xf0000000));
    if (matched) {
        cpu->pc = base_pc + UINT64_C(0x10);
    } else if (reached_end) {
        cpu->pc = base_pc + UINT64_C(0x5c);
    } else {
        cpu->pc = base_pc;
    }
    *executed_steps = total_steps;
    return 1;
}

static int try_execute_pixman_neon_copy_loop(
    uint8_t *validated_hint,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    static const uint32_t expected[] = {
        UINT32_C(0x0c9f2840), /* st1 {v0.2s-v3.2s}, [x2], #32 */
        UINT32_C(0x0cdf2880), /* ld1 {v0.2s-v3.2s}, [x4], #32 */
        UINT32_C(0x9100214a), /* add x10, x10, #8 */
        UINT32_C(0xf2400d3f), /* tst x9, #15 */
        UINT32_C(0x54000060), /* b.eq +12 */
        UINT32_C(0x9100214a), /* add x10, x10, #8 */
        UINT32_C(0xd1000529), /* sub x9, x9, #1 */
        UINT32_C(0xeb0e015f), /* cmp x10, x14 */
        UINT32_C(0xd37ef54f), /* lsl x15, x10, #2 */
        UINT32_C(0xf8af6960), /* prfm pldl1keep, [x11, x15] */
        UINT32_C(0x540000cd), /* b.le +24 */
        UINT32_C(0xcb0e014a), /* sub x10, x10, x14 */
        UINT32_C(0xf1004129), /* subs x9, x9, #16 */
        UINT32_C(0x5400006d), /* b.le +12 */
        UINT32_C(0x8b05096b), /* add x11, x11, x5, lsl #2 */
        UINT32_C(0x3980016f), /* ldrsb x15, [x11] */
        UINT32_C(0xf1002000), /* subs x0, x0, #8 */
        UINT32_C(0x54fffdea)  /* b.ge loop */
    };
    enum {
        minimum_steps_per_iteration = 11,
        maximum_iterations = 1024
    };

    if (cpu == NULL || executed_steps == NULL || cpu->pc != base_pc ||
        remaining_steps < minimum_steps_per_iteration ||
        read_memory != avz_native_fast_memory_read ||
        write_memory != avz_native_fast_memory_write) {
        return 0;
    }
    if (validated_hint == NULL || *validated_hint == 0) {
        for (size_t index = 0;
             index < sizeof(expected) / sizeof(expected[0]); index++) {
            uint64_t code_word = 0;
            if (!avz_native_dispatch_memory_read(
                    read_memory, 1, memory_context,
                    base_pc + index * 4, 4, &code_word) ||
                (uint32_t)code_word != expected[index]) {
                return 0;
            }
        }
        if (validated_hint != NULL) {
            *validated_hint = 1;
        }
    }

    uint64_t source_address = read_base_register(cpu, 4);
    uint64_t destination_address = read_base_register(cpu, 2);
    uint64_t max_iterations = remaining_steps /
        minimum_steps_per_iteration;
    if (max_iterations > maximum_iterations) {
        max_iterations = maximum_iterations;
    }
    /*
     * Pixman commonly enters this loop at a clipped, 16-byte-aligned pixel
     * offset. memcpy handles that alignment efficiently on ARM64. Bound this
     * invocation to complete 32-byte iterations before either page boundary;
     * the ordinary decoder handles a crossing iteration and the fast path can
     * resume on the next page.
     */
    uint64_t source_page_iterations =
        (UINT64_C(4096) - (source_address & UINT64_C(4095))) / 32;
    uint64_t destination_page_iterations =
        (UINT64_C(4096) - (destination_address & UINT64_C(4095))) / 32;
    if (max_iterations > source_page_iterations) {
        max_iterations = source_page_iterations;
    }
    if (max_iterations > destination_page_iterations) {
        max_iterations = destination_page_iterations;
    }
    if (max_iterations == 0) {
        return 0;
    }

    uint64_t x0 = read_register(cpu, 0);
    uint64_t x9 = read_register(cpu, 9);
    uint64_t x10 = read_register(cpu, 10);
    uint64_t x11 = read_register(cpu, 11);
    uint64_t x5 = read_register(cpu, 5);
    uint64_t x14 = read_register(cpu, 14);
    uint64_t final_x15 = read_register(cpu, 15);
    uint64_t final_flags = cpu->pstate;
    uint64_t total_steps = 0;
    uint64_t iterations = 0;
    int exits_loop = 0;

    while (iterations < max_iterations) {
        uint64_t iteration_steps = 5;
        uint64_t next_x10 = x10 + 8;
        uint64_t next_x9 = x9;
        uint64_t next_x11 = x11;
        uint64_t next_x15 = next_x10 << 2;
        if ((next_x9 & UINT64_C(15)) != 0) {
            next_x10 += 8;
            next_x9 -= 1;
            iteration_steps += 2;
        }

        uint64_t ignored_result = 0;
        uint64_t compare_flags = add_with_carry_nzcv(
            next_x10, ~x14, 1, 64, &ignored_result
        );
        next_x15 = next_x10 << 2;
        iteration_steps += 4;
        if (!condition_holds(13, compare_flags)) {
            next_x10 -= x14;
            uint64_t decremented_x9 = 0;
            uint64_t x9_flags = add_with_carry_nzcv(
                next_x9, ~UINT64_C(16), 1, 64, &decremented_x9
            );
            next_x9 = decremented_x9;
            iteration_steps += 3;
            if (!condition_holds(13, x9_flags)) {
                next_x11 += x5 << 2;
                uint64_t probe_value = 0;
                if (!avz_native_dispatch_memory_read(
                        read_memory, 1, memory_context,
                        next_x11, 1, &probe_value)) {
                    return 0;
                }
                next_x15 = (uint64_t)(int64_t)(int8_t)probe_value;
                iteration_steps += 2;
            }
        }

        uint64_t next_x0 = 0;
        uint64_t x0_flags = add_with_carry_nzcv(
            x0, ~UINT64_C(8), 1, 64, &next_x0
        );
        iteration_steps += 2;
        if (iteration_steps > remaining_steps - total_steps) {
            break;
        }

        x0 = next_x0;
        x9 = next_x9;
        x10 = next_x10;
        x11 = next_x11;
        final_x15 = next_x15;
        final_flags = x0_flags;
        total_steps += iteration_steps;
        iterations++;
        if (!condition_holds(10, x0_flags)) {
            exits_loop = 1;
            break;
        }
    }
    if (iterations == 0) {
        return 0;
    }

    uint64_t byte_count = iterations * 32;
    if (source_address > UINT64_MAX - byte_count ||
        destination_address > UINT64_MAX - byte_count) {
        return 0;
    }
    uint64_t current_vectors[4];
    for (size_t vector = 0; vector < 4; vector++) {
        current_vectors[vector] = cpu->v[vector].low;
    }
    for (uint64_t iteration = 0; iteration < iterations; iteration++) {
        uint64_t offset = iteration * 32u;
        uint8_t next_vectors[32];
        if (!avz_native_fast_memory_write_bytes(
                memory_context,
                destination_address + offset,
                current_vectors,
                sizeof(current_vectors)
            ) ||
            !avz_native_fast_memory_read_bytes(
                memory_context,
                source_address + offset,
                next_vectors,
                sizeof(next_vectors))) {
            return 0;
        }
        memcpy(current_vectors, next_vectors, sizeof(current_vectors));
    }

    clear_exclusive_reservation(cpu);
    write_base_register(cpu, 2, destination_address + byte_count);
    write_base_register(cpu, 4, source_address + byte_count);
    write_register(cpu, 0, x0);
    write_register(cpu, 9, x9);
    write_register(cpu, 10, x10);
    write_register(cpu, 11, x11);
    write_register(cpu, 15, final_x15);
    for (size_t vector = 0; vector < 4; vector++) {
        cpu->v[vector].low = current_vectors[vector];
        cpu->v[vector].high = 0;
    }
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) |
        (final_flags & UINT64_C(0xf0000000));
    cpu->pc = exits_loop ? base_pc + UINT64_C(0x48) : base_pc;
    *executed_steps = total_steps;
    return 1;
}

static int try_execute_musl_memcpy_64_loop(
    uint8_t *validated_hint,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    static const uint32_t expected[] = {
        UINT32_C(0xa9011c66), /* stp x6, x7, [x3, #16] */
        UINT32_C(0xa9411c26), /* ldp x6, x7, [x1, #16] */
        UINT32_C(0xa9022468), /* stp x8, x9, [x3, #32] */
        UINT32_C(0xa9422428), /* ldp x8, x9, [x1, #32] */
        UINT32_C(0xa9032c6a), /* stp x10, x11, [x3, #48] */
        UINT32_C(0xa9432c2a), /* ldp x10, x11, [x1, #48] */
        UINT32_C(0xa984346c), /* stp x12, x13, [x3, #64]! */
        UINT32_C(0xa9c4342c), /* ldp x12, x13, [x1, #64]! */
        UINT32_C(0xf1010042), /* subs x2, x2, #64 */
        UINT32_C(0x54fffee8)  /* b.hi loop */
    };
    enum {
        steps_per_iteration = 10,
        bytes_per_iteration = 64,
        maximum_iterations = 64
    };

    if (cpu == NULL || executed_steps == NULL || cpu->pc != base_pc ||
        remaining_steps < steps_per_iteration ||
        read_memory != avz_native_fast_memory_read ||
        write_memory != avz_native_fast_memory_write) {
        return 0;
    }
    if (validated_hint == NULL || *validated_hint == 0) {
        for (size_t index = 0;
             index < sizeof(expected) / sizeof(expected[0]); index++) {
            uint64_t code_word = 0;
            if (!avz_native_dispatch_memory_read(
                    read_memory, 1, memory_context,
                    base_pc + index * 4, 4, &code_word) ||
                (uint32_t)code_word != expected[index]) {
                return 0;
            }
        }
        if (validated_hint != NULL) {
            *validated_hint = 1;
        }
    }

    uint64_t source_base = read_base_register(cpu, 1);
    uint64_t destination_base = read_base_register(cpu, 3);
    if (source_base > UINT64_MAX - 16 ||
        destination_base > UINT64_MAX - 16) {
        return 0;
    }
    uint64_t source_address = source_base + 16;
    uint64_t destination_address = destination_base + 16;
    uint64_t iterations = remaining_steps / steps_per_iteration;
    if (iterations > maximum_iterations) {
        iterations = maximum_iterations;
    }
    uint64_t source_page_iterations =
        (UINT64_C(4096) - (source_address & UINT64_C(4095))) /
        bytes_per_iteration;
    uint64_t destination_page_iterations =
        (UINT64_C(4096) - (destination_address & UINT64_C(4095))) /
        bytes_per_iteration;
    if (iterations > source_page_iterations) {
        iterations = source_page_iterations;
    }
    if (iterations > destination_page_iterations) {
        iterations = destination_page_iterations;
    }
    if (iterations == 0) {
        return 0;
    }

    uint64_t counter = read_register(cpu, 2);
    uint64_t final_flags = cpu->pstate;
    int exits_loop = 0;
    uint64_t completed = 0;
    while (completed < iterations) {
        uint64_t next_counter = 0;
        final_flags = add_with_carry_nzcv(
            counter, ~UINT64_C(64), 1, 64, &next_counter
        );
        counter = next_counter;
        completed++;
        if (!condition_holds(8, final_flags)) {
            exits_loop = 1;
            break;
        }
    }
    iterations = completed;

    uint64_t pipeline[8];
    for (unsigned index = 0; index < 8; index++) {
        pipeline[index] = read_register(cpu, (uint8_t)(6 + index));
    }
    for (uint64_t iteration = 0; iteration < iterations; iteration++) {
        uint8_t next_pipeline[bytes_per_iteration];
        uint64_t offset = iteration * bytes_per_iteration;
        if (!avz_native_fast_memory_write_bytes(
                memory_context,
                destination_address + offset,
                pipeline,
                bytes_per_iteration
            ) ||
            !avz_native_fast_memory_read_bytes(
                memory_context,
                source_address + offset,
                next_pipeline,
                bytes_per_iteration
            )) {
            return 0;
        }
        memcpy(pipeline, next_pipeline, bytes_per_iteration);
    }

    clear_exclusive_reservation(cpu);
    write_base_register(
        cpu, 1, source_base + iterations * bytes_per_iteration);
    write_register(cpu, 2, counter);
    write_base_register(
        cpu, 3, destination_base + iterations * bytes_per_iteration);
    for (unsigned index = 0; index < 8; index++) {
        write_register(cpu, (uint8_t)(6 + index), pipeline[index]);
    }
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) |
        (final_flags & UINT64_C(0xf0000000));
    cpu->pc = exits_loop ? base_pc + sizeof(expected) : base_pc;
    *executed_steps = iterations * steps_per_iteration;
    return 1;
}

static int try_execute_glib_djb2_string_hash_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps,
    int *exited_loop
) {
    static const uint32_t expected[] = {
        UINT32_C(0x11000718), /* add  w24, w24, #1 */
        UINT32_C(0x0b1a175a), /* add  w26, w26, w26, lsl #5 */
        UINT32_C(0x0b22835a), /* add  w26, w26, w2, sxtb */
        UINT32_C(0x38784822), /* ldrb w2, [x1, w24, uxtw] */
        UINT32_C(0x35ffff82)  /* cbnz w2, loop */
    };
    enum { steps_per_iteration = 5, maximum_bytes = 64 };

    if (instructions == NULL || cpu == NULL || executed_steps == NULL ||
        exited_loop == NULL ||
        instruction_count != sizeof(expected) / sizeof(expected[0]) ||
        remaining_steps < steps_per_iteration ||
        read_memory != avz_native_fast_memory_read || cpu->pc != base_pc) {
        return 0;
    }
    for (size_t index = 0; index < instruction_count; index++) {
        if (instructions[index].raw != expected[index]) {
            return 0;
        }
    }

    uint64_t string_address = read_register(cpu, 1);
    uint32_t string_index = (uint32_t)read_register(cpu, 24);
    uint32_t hash = (uint32_t)read_register(cpu, 26);
    uint8_t current = (uint8_t)read_register(cpu, 2);
    uint64_t next_address = string_address + (uint64_t)string_index + 1;
    if (next_address < string_address) {
        return 0;
    }

    uint64_t iterations = remaining_steps / steps_per_iteration;
    if (iterations > maximum_bytes) {
        iterations = maximum_bytes;
    }
    uint64_t page_bytes = UINT64_C(4096) -
        (next_address & UINT64_C(4095));
    if (iterations > page_bytes) {
        iterations = page_bytes;
    }
    if (iterations == 0) {
        return 0;
    }

    uint8_t next_bytes[maximum_bytes];
    if (!avz_native_fast_memory_read_bytes(
            memory_context,
            next_address,
            next_bytes,
            (size_t)iterations)) {
        return 0;
    }
    uint64_t completed = 0;
    int completed_string = 0;
    while (completed < iterations) {
        string_index++;
        hash = hash * UINT32_C(33) +
            (uint32_t)(int32_t)(int8_t)current;
        current = next_bytes[completed];
        completed++;
        if (current == 0) {
            completed_string = 1;
            break;
        }
    }

    write_register(cpu, 24, string_index);
    write_register(cpu, 26, hash);
    write_register(cpu, 2, current);
    cpu->pc = completed_string ? base_pc + UINT64_C(0x14) : base_pc;
    *executed_steps = completed * steps_per_iteration;
    *exited_loop = completed_string;
    return 1;
}

static int try_execute_byte_string_scan_loop(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    static const uint32_t expected[] = {
        UINT32_C(0x91000421), /* add  x1, x1, #1 */
        UINT32_C(0x39400022), /* ldrb w2, [x1] */
        UINT32_C(0x35ffffc2)  /* cbnz w2, loop */
    };
    enum { steps_per_iteration = 3, maximum_bytes = 64 };

    if (instructions == NULL || cpu == NULL || executed_steps == NULL ||
        instruction_count != sizeof(expected) / sizeof(expected[0]) ||
        remaining_steps < steps_per_iteration ||
        read_memory != avz_native_fast_memory_read || cpu->pc != base_pc) {
        return 0;
    }
    for (size_t index = 0; index < instruction_count; index++) {
        if (instructions[index].raw != expected[index]) {
            return 0;
        }
    }

    uint64_t cursor = read_register(cpu, 1);
    if (cursor == UINT64_MAX) {
        return 0;
    }
    uint64_t first_address = cursor + 1;
    uint64_t iterations = remaining_steps / steps_per_iteration;
    if (iterations > maximum_bytes) {
        iterations = maximum_bytes;
    }
    uint64_t page_bytes = UINT64_C(4096) -
        (first_address & UINT64_C(4095));
    if (iterations > page_bytes) {
        iterations = page_bytes;
    }
    if (iterations == 0) {
        return 0;
    }

    uint8_t bytes[maximum_bytes];
    if (!avz_native_fast_memory_read_bytes(
            memory_context,
            first_address,
            bytes,
            (size_t)iterations)) {
        return 0;
    }
    uint64_t completed = 0;
    uint8_t current = 0;
    int completed_string = 0;
    while (completed < iterations) {
        current = bytes[completed];
        completed++;
        if (current == 0) {
            completed_string = 1;
            break;
        }
    }

    write_register(cpu, 1, cursor + completed);
    write_register(cpu, 2, current);
    cpu->pc = completed_string ? base_pc + UINT64_C(0x0c) : base_pc;
    *executed_steps = completed * steps_per_iteration;
    return 1;
}

static int try_execute_musl_symbol_name_compare_loop(
    const AVZNativeInstruction *trace_instructions,
    const uint64_t *instruction_pcs,
    size_t trace_instruction_count,
    uint8_t *validated_hint,
    uint64_t base_pc,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    static const uint32_t gnu_expected[] = {
        UINT32_C(0x38616864), /* ldrb w4, [x3, x1] */
        UINT32_C(0x38616927), /* ldrb w7, [x9, x1] */
        UINT32_C(0x6b07009f), /* cmp  w4, w7 */
        UINT32_C(0x54fffd41), /* b.ne next GNU hash chain entry */
        UINT32_C(0x91000421), /* add  x1, x1, #1 */
        UINT32_C(0x35ffff64)  /* cbnz w4, loop */
    };
    static const uint32_t sysv_expected[] = {
        UINT32_C(0x38616803), /* ldrb w3, [x0, x1] */
        UINT32_C(0x386168c4), /* ldrb w4, [x6, x1] */
        UINT32_C(0x6b04007f), /* cmp  w3, w4 */
        UINT32_C(0x54fffe21), /* b.ne next SysV hash chain entry */
        UINT32_C(0x91000421), /* add  x1, x1, #1 */
        UINT32_C(0x35ffff63)  /* cbnz w3, loop */
    };
    enum { steps_per_equal_byte = 6, maximum_bytes = 64 };

    if (trace_instructions == NULL || instruction_pcs == NULL ||
        cpu == NULL || executed_steps == NULL ||
        remaining_steps < steps_per_equal_byte ||
        read_memory != avz_native_fast_memory_read || cpu->pc != base_pc) {
        return 0;
    }

    const uint32_t *expected = NULL;
    unsigned left_base_register = 0;
    unsigned right_base_register = 0;
    unsigned left_value_register = 0;
    unsigned right_value_register = 0;
    int64_t mismatch_offset = 0;
    uint8_t variant = validated_hint == NULL ? 0 : *validated_hint;
    if (variant == 1 || (variant == 0 && trace_contains_raw_instruction(
            trace_instructions,
            instruction_pcs,
            trace_instruction_count,
            base_pc,
            gnu_expected[0]))) {
        expected = gnu_expected;
        left_base_register = 3;
        right_base_register = 9;
        left_value_register = 4;
        right_value_register = 7;
        mismatch_offset = -INT64_C(0x4c);
        variant = 1;
    } else if (variant == 2 || (variant == 0 && trace_contains_raw_instruction(
                   trace_instructions,
                   instruction_pcs,
                   trace_instruction_count,
                   base_pc,
                   sysv_expected[0]))) {
        expected = sysv_expected;
        left_base_register = 0;
        right_base_register = 6;
        left_value_register = 3;
        right_value_register = 4;
        mismatch_offset = -INT64_C(0x30);
        variant = 2;
    } else {
        return 0;
    }
    if (validated_hint == NULL || *validated_hint == 0) {
        for (size_t index = 0; index < 6; index++) {
            if (!trace_contains_raw_instruction(
                    trace_instructions,
                    instruction_pcs,
                    trace_instruction_count,
                    base_pc + index * 4,
                    expected[index])) {
                return 0;
            }
        }
        if (validated_hint != NULL)
            *validated_hint = variant;
    }

    uint64_t string_index = read_register(cpu, 1);
    uint64_t left_base = read_register(cpu, left_base_register);
    uint64_t right_base = read_register(cpu, right_base_register);
    if (string_index > UINT64_MAX - left_base ||
        string_index > UINT64_MAX - right_base) {
        return 0;
    }
    uint64_t left_address = left_base + string_index;
    uint64_t right_address = right_base + string_index;
    uint64_t iterations = remaining_steps / steps_per_equal_byte;
    if (iterations > maximum_bytes) {
        iterations = maximum_bytes;
    }
    uint64_t left_page_bytes = UINT64_C(4096) -
        (left_address & UINT64_C(4095));
    uint64_t right_page_bytes = UINT64_C(4096) -
        (right_address & UINT64_C(4095));
    if (iterations > left_page_bytes) {
        iterations = left_page_bytes;
    }
    if (iterations > right_page_bytes) {
        iterations = right_page_bytes;
    }
    if (iterations == 0) {
        return 0;
    }

    uint8_t left[maximum_bytes];
    uint8_t right[maximum_bytes];
    if (!avz_native_fast_memory_read_bytes(
            memory_context, left_address, left, (size_t)iterations
        ) ||
        !avz_native_fast_memory_read_bytes(
            memory_context, right_address, right, (size_t)iterations
        )) {
        return 0;
    }
    uint64_t completed = 0;
    uint64_t equal_bytes = 0;
    uint8_t left_byte = 0;
    uint8_t right_byte = 0;
    int mismatch = 0;
    int completed_string = 0;
    while (completed < iterations) {
        left_byte = left[completed];
        right_byte = right[completed];
        completed++;
        if (left_byte != right_byte) {
            mismatch = 1;
            break;
        }
        equal_bytes++;
        if (left_byte == 0) {
            completed_string = 1;
            break;
        }
    }

    uint64_t ignored_result = 0;
    uint64_t flags = add_with_carry_nzcv(
        left_byte, (~(uint64_t)right_byte) & UINT32_MAX, 1, 32,
        &ignored_result
    );
    write_register(cpu, 1, string_index + equal_bytes);
    write_register(cpu, left_value_register, left_byte);
    write_register(cpu, right_value_register, right_byte);
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) |
        (flags & UINT64_C(0xf0000000));
    if (mismatch) {
        cpu->pc = (uint64_t)((int64_t)base_pc + mismatch_offset);
        *executed_steps = (completed - 1) * steps_per_equal_byte + 4;
    } else {
        cpu->pc = completed_string ? base_pc + UINT64_C(0x18) : base_pc;
        *executed_steps = completed * steps_per_equal_byte;
    }
    return 1;
}

#if defined(__aarch64__) && defined(__ARM_NEON)
static uint64_t vector_low_from_u8x8(uint8x8_t value) {
    return vget_lane_u64(vreinterpret_u64_u8(value), 0);
}

static void store_u16x8_vector(
    AVZNativeVectorRegister *destination,
    uint16x8_t value
) {
    memcpy(destination, &value, sizeof(value));
}

static uint16x8_t load_u16x8_vector(
    const AVZNativeVectorRegister *source
) {
    uint16x8_t value;
    memcpy(&value, source, sizeof(value));
    return value;
}

#endif

static int try_execute_pixman_source_over_prefix(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_hint,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
#if !defined(__aarch64__) || !defined(__ARM_NEON)
    (void)instructions;
    (void)instruction_pcs;
    (void)instruction_count;
    (void)validated_hint;
    (void)remaining_steps;
    (void)cpu;
    (void)read_memory;
    (void)write_memory;
    (void)memory_context;
    (void)executed_steps;
    return 0;
#else
    enum { minimum_steps = 24, extended_steps = 26 };
    static const AVZPixmanSourceOverInstruction expected[] = {
        {0x00, 0x0cdf0104}, {0x04, 0x6f18250e},
        {0x08, 0x9100214a}, {0x0c, 0xf2400d3f},
        {0x10, 0x6f18252f}, {0x14, 0x6f182550},
        {0x18, 0x6f182571}, {0x1c, 0x54000060},
        {0x20, 0x9100214a}, {0x24, 0xd1000529},
        {0x28, 0x2e2841dc}, {0x2c, 0x2e2941fd},
        {0x30, 0xeb0e015f}, {0x34, 0x2e2a421e},
        {0x38, 0x2e2b423f}, {0x3c, 0x2e3c0c1c},
        {0x40, 0x2e3d0c3d}, {0x44, 0x2e3e0c5e},
        {0x48, 0x2e3f0c7f}, {0x4c, 0x0cdf0080},
        {0x50, 0xd37ef54f}, {0x54, 0xf8af6960},
        {0x58, 0x2e205876}, {0x5c, 0xd37ef54f},
        {0x60, 0xf8af6980}, {0x64, 0x0c9f005c}
    };
    if (instructions == NULL || instruction_pcs == NULL ||
        executed_steps == NULL || remaining_steps < minimum_steps ||
        read_memory != avz_native_fast_memory_read ||
        write_memory != avz_native_fast_memory_write ||
        ((validated_hint == NULL || *validated_hint == 0) &&
         !trace_contains_raw_instruction(
            instructions,
            instruction_pcs,
            instruction_count,
            cpu->pc,
            expected[0].raw
        ))) {
        return 0;
    }
    uint64_t base_pc = cpu->pc;
    if (validated_hint == NULL || *validated_hint == 0) {
        for (size_t index = 0;
             index < sizeof(expected) / sizeof(expected[0]); index++) {
            if (!trace_contains_raw_instruction(
                    instructions,
                    instruction_pcs,
                    instruction_count,
                    base_pc + expected[index].offset,
                    expected[index].raw
                )) {
                return 0;
            }
        }
        if (validated_hint != NULL) {
            *validated_hint = 1;
        }
    }

    uint64_t source_address = read_base_register(cpu, 4);
    uint64_t destination_address = read_base_register(cpu, 8);
    uint64_t output_address = read_base_register(cpu, 2);
    uint64_t x9 = read_register(cpu, 9);
    uint64_t x10 = read_register(cpu, 10);
    uint64_t x14 = read_register(cpu, 14);
    int executes_unaligned_adjustment = (x9 & UINT64_C(0xf)) != 0;
    uint64_t step_count = executes_unaligned_adjustment
        ? extended_steps : minimum_steps;
    if (remaining_steps < step_count) {
        return 0;
    }

    uint8_t source[32];
    uint8_t destination[32];
    uint8_t output[32];
    if (!avz_native_fast_memory_read_bytes(
            memory_context, destination_address, destination, sizeof(destination)
        ) ||
        !avz_native_fast_memory_read_bytes(
            memory_context, source_address, source, sizeof(source))) {
        return 0;
    }
    uint8x8x4_t next_destination = vld4_u8(destination);
    uint16x8_t products[4];
    uint16x8_t rounded[4];
    uint8x8x4_t result;
    uint8x8x4_t wrapping;
    int saturated = 0;
    for (unsigned component = 0; component < 4; component++) {
        cpu->v[4 + component] = (AVZNativeVectorRegister){
            vector_low_from_u8x8(next_destination.val[component]), 0
        };
        products[component] = load_u16x8_vector(&cpu->v[8 + component]);
        rounded[component] = vrshrq_n_u16(products[component], 8);
        store_u16x8_vector(&cpu->v[14 + component], rounded[component]);
    }

    x10 += 8;
    if (executes_unaligned_adjustment) {
        x10 += 8;
        x9 -= 1;
    }

    for (unsigned component = 0; component < 4; component++) {
        uint8x8_t scaled = vraddhn_u16(
            rounded[component], products[component]
        );
        uint8x8_t source_component = vcreate_u8(cpu->v[component].low);
        result.val[component] = vqadd_u8(source_component, scaled);
        wrapping.val[component] = vadd_u8(source_component, scaled);
        saturated |= vmaxv_u8(veor_u8(
            result.val[component], wrapping.val[component]
        )) != 0;
        cpu->v[28 + component] = (AVZNativeVectorRegister){
            vector_low_from_u8x8(result.val[component]), 0
        };
    }
    if (saturated) {
        cpu->fpsr |= UINT64_C(1) << 27;
    }

    uint64_t ignored = 0;
    uint64_t compare_flags = add_with_carry_nzcv(
        x10, ~x14, 1, 64, &ignored
    );
    uint8x8x4_t next_source = vld4_u8(source);
    for (unsigned component = 0; component < 4; component++) {
        cpu->v[component] = (AVZNativeVectorRegister){
            vector_low_from_u8x8(next_source.val[component]), 0
        };
    }
    uint8x8_t inverse_alpha = vmvn_u8(next_source.val[3]);
    cpu->v[22] = (AVZNativeVectorRegister){
        vector_low_from_u8x8(inverse_alpha), 0
    };
    vst4_u8(output, result);
    if (!avz_native_fast_memory_write_bytes(
            memory_context, output_address, output, sizeof(output))) {
        return 0;
    }
    clear_exclusive_reservation(cpu);
    write_base_register(cpu, 4, source_address + 32);
    write_base_register(cpu, 8, destination_address + 32);
    write_base_register(cpu, 2, output_address + 32);
    write_register(cpu, 9, x9);
    write_register(cpu, 10, x10);
    write_register(cpu, 15, x10 << 2);
    cpu->pstate =
        (cpu->pstate & ~UINT64_C(0xf0000000)) |
        (compare_flags & UINT64_C(0xf0000000));
    cpu->pc = base_pc + 0x68;
    *executed_steps = step_count;
    return 1;
#endif
}

static int try_execute_pixman_source_over_tail(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_hint,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
#if !defined(__aarch64__) || !defined(__ARM_NEON)
    (void)instructions;
    (void)instruction_pcs;
    (void)instruction_count;
    (void)validated_hint;
    (void)remaining_steps;
    (void)cpu;
    (void)read_memory;
    (void)memory_context;
    (void)executed_steps;
    return 0;
#else
    static const uint32_t expected[] = {
        UINT32_C(0x5400004d), UINT32_C(0xcb0e014a),
        UINT32_C(0x2e24c2c8), UINT32_C(0x5400004d),
        UINT32_C(0xf1004129), UINT32_C(0x2e25c2c9),
        UINT32_C(0x5400006d), UINT32_C(0x8b05096b),
        UINT32_C(0x3980016f), UINT32_C(0x2e26c2ca),
        UINT32_C(0x5400006d), UINT32_C(0x8b03098c),
        UINT32_C(0x3980018f), UINT32_C(0x2e27c2cb),
        UINT32_C(0xf1002000), UINT32_C(0x54fffaea)
    };
    if (instructions == NULL || instruction_pcs == NULL ||
        cpu == NULL || executed_steps == NULL ||
        remaining_steps < 10 ||
        read_memory != avz_native_fast_memory_read ||
        ((validated_hint == NULL || *validated_hint == 0) &&
         !trace_contains_raw_instruction(
            instructions, instruction_pcs, instruction_count,
            cpu->pc, expected[0]
         ))) {
        return 0;
    }
    uint64_t base_pc = cpu->pc;
    if (validated_hint == NULL || *validated_hint == 0) {
        for (size_t index = 0;
             index < sizeof(expected) / sizeof(expected[0]); index++) {
            if (!trace_contains_raw_instruction(
                    instructions,
                    instruction_pcs,
                    instruction_count,
                    base_pc + index * 4,
                    expected[index]
                )) {
                return 0;
            }
        }
        if (validated_hint != NULL) {
            *validated_hint = 1;
        }
    }

    uint64_t initial_flags = cpu->pstate;
    int initial_le = condition_holds(13, initial_flags);
    uint64_t x9 = read_register(cpu, 9);
    uint64_t x10 = read_register(cpu, 10);
    uint64_t tail_flags = initial_flags;
    uint64_t next_x9 = x9;
    int reads_probe_addresses = 0;
    uint64_t step_count = 10;
    if (!initial_le) {
        x10 -= read_register(cpu, 14);
        tail_flags = add_with_carry_nzcv(
            x9, ~UINT64_C(16), 1, 64, &next_x9
        );
        reads_probe_addresses = !condition_holds(13, tail_flags);
        step_count = 12 + (reads_probe_addresses ? 4 : 0);
    }
    if (remaining_steps < step_count) {
        return 0;
    }

    uint64_t x11 = read_register(cpu, 11);
    uint64_t x12 = read_register(cpu, 12);
    uint64_t x15 = read_register(cpu, 15);
    if (reads_probe_addresses) {
        x11 += read_register(cpu, 5) << 2;
        uint64_t probe_value = 0;
        if (!avz_native_dispatch_memory_read(
                read_memory, 1, memory_context,
                x11, 1, &probe_value)) {
            return 0;
        }
        x15 = (uint64_t)(int64_t)(int8_t)probe_value;
        x12 += read_register(cpu, 3) << 2;
        if (!avz_native_dispatch_memory_read(
                read_memory, 1, memory_context,
                x12, 1, &probe_value)) {
            return 0;
        }
        x15 = (uint64_t)(int64_t)(int8_t)probe_value;
    }

    uint8x8_t inverse_alpha = vcreate_u8(cpu->v[22].low);
    for (unsigned component = 0; component < 4; component++) {
        uint8x8_t destination = vcreate_u8(cpu->v[4 + component].low);
        store_u16x8_vector(
            &cpu->v[8 + component],
            vmull_u8(inverse_alpha, destination)
        );
    }

    uint64_t x0 = read_register(cpu, 0);
    uint64_t next_x0 = 0;
    uint64_t final_flags = add_with_carry_nzcv(
        x0, ~UINT64_C(8), 1, 64, &next_x0
    );
    write_register(cpu, 0, next_x0);
    write_register(cpu, 9, next_x9);
    write_register(cpu, 10, x10);
    if (reads_probe_addresses) {
        write_register(cpu, 11, x11);
        write_register(cpu, 12, x12);
        write_register(cpu, 15, x15);
    }
    cpu->pstate =
        (cpu->pstate & ~UINT64_C(0xf0000000)) |
        (final_flags & UINT64_C(0xf0000000));
    cpu->pc = condition_holds(10, final_flags)
        ? base_pc - UINT64_C(0x68)
        : base_pc + UINT64_C(0x40);
    *executed_steps = step_count;
    return 1;
#endif
}

static int try_execute_pixman_source_over_loop(
    const AVZNativeInstruction *instructions,
    const uint64_t *instruction_pcs,
    size_t instruction_count,
    uint8_t *validated_prefix_hint,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    enum { maximum_iterations = 256 };
    if (cpu == NULL || executed_steps == NULL) {
        return 0;
    }

    uint64_t loop_pc = cpu->pc;
    uint64_t total_steps = 0;
    uint8_t validated_tail_hint = 0;
    unsigned completed_iterations = 0;
    while (completed_iterations < maximum_iterations &&
           total_steps < remaining_steps && cpu->pc == loop_pc) {
        uint64_t prefix_steps = 0;
        if (!try_execute_pixman_source_over_prefix(
                instructions,
                instruction_pcs,
                instruction_count,
                validated_prefix_hint,
                remaining_steps - total_steps,
                cpu,
                read_memory,
                write_memory,
                memory_context,
                &prefix_steps
            )) {
            break;
        }
        total_steps += prefix_steps;

        uint64_t tail_steps = 0;
        if (!try_execute_pixman_source_over_tail(
                instructions,
                instruction_pcs,
                instruction_count,
                &validated_tail_hint,
                remaining_steps - total_steps,
                cpu,
                read_memory,
                memory_context,
                &tail_steps
            )) {
            break;
        }
        total_steps += tail_steps;
        completed_iterations++;
    }

    if (total_steps == 0) {
        return 0;
    }
    *executed_steps = total_steps;
    return 1;
}

/*
 * ELF AArch64 PLT entries use ADRP/LDR/ADD/BR to resolve and enter a target.
 * Treat the decoded shape as one exact micro-operation while retaining the
 * architectural instruction count and the load-fault boundary.
 */
static int try_execute_elf_plt_thunk(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t remaining_steps,
    AVZNativeCPU *cpu,
    AVZNativeMemoryReadCallback read_memory,
    void *memory_context,
    uint64_t *executed_steps
) {
    if (instructions == NULL || instruction_count != 4 ||
        remaining_steps < 4 || cpu == NULL || executed_steps == NULL) {
        return 0;
    }

    const AVZNativeInstruction *adrp = &instructions[0];
    const AVZNativeInstruction *load = &instructions[1];
    const AVZNativeInstruction *add = &instructions[2];
    const AVZNativeInstruction *branch = &instructions[3];
    const uint8_t base_register = adrp->rd;
    const uint8_t target_register = load->rt;
    if (adrp->kind != AVZ_NATIVE_OP_ADR || (adrp->flags & 1u) == 0u ||
        base_register >= 31 ||
        load->kind != AVZ_NATIVE_OP_LOAD_STORE_UNSIGNED_IMMEDIATE ||
        load->flags != 1u || load->width != 8 ||
        load->rn != base_register || target_register >= 31 ||
        target_register == base_register ||
        add->kind != AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE ||
        add->flags != 0u || add->bits != 64 ||
        add->rn != base_register || add->rd != base_register ||
        branch->kind != AVZ_NATIVE_OP_REGISTER_BRANCH ||
        branch->flags != 0u || branch->rn != target_register) {
        return 0;
    }

    const uint64_t initial_pc = cpu->pc;
    const uint64_t page = add_signed_offset(
        initial_pc & ~UINT64_C(0xfff),
        adrp->immediate
    );
    const uint64_t load_address = page + (uint64_t)load->immediate;
    uint64_t target = 0;
    if (!avz_native_dispatch_memory_read(
            read_memory,
            read_memory == avz_native_fast_memory_read,
            memory_context,
            load_address,
            8,
            &target
        )) {
        write_register(cpu, base_register, page);
        cpu->pc = initial_pc + 4;
        *executed_steps = 1;
        return 1;
    }

    write_register(cpu, target_register, target);
    write_register(
        cpu,
        base_register,
        page + (uint64_t)add->immediate
    );
    cpu->pc = target;
    *executed_steps = 4;
    return 1;
}

typedef enum {
    AVZ_NATIVE_SEMANTIC_NONE = 0,
    AVZ_NATIVE_SEMANTIC_ELF_PLT_THUNK,
    AVZ_NATIVE_SEMANTIC_MUSL_SYMBOL_NAME_COMPARE,
    AVZ_NATIVE_SEMANTIC_PIXMAN_SOURCE_OVER,
    AVZ_NATIVE_SEMANTIC_PIXMAN_SOURCE_OVER_TAIL,
    AVZ_NATIVE_SEMANTIC_BYTE_STRING_SCAN,
    AVZ_NATIVE_SEMANTIC_GLIB_DJB2_STRING_HASH,
    AVZ_NATIVE_SEMANTIC_MUSL_GNU_HASH_CHAIN,
    AVZ_NATIVE_SEMANTIC_MUSL_MEMCMP,
    AVZ_NATIVE_SEMANTIC_MUSL_MEMCPY_64,
    AVZ_NATIVE_SEMANTIC_PIXMAN_NEON_COPY,
    AVZ_NATIVE_SEMANTIC_SIMD_SOLID_FILL,
    AVZ_NATIVE_SEMANTIC_STORE_PAIR_FILL,
    AVZ_NATIVE_SEMANTIC_DC_ZVA_FILL,
    AVZ_NATIVE_SEMANTIC_KERNEL_SEGMENTED_SYMBOL_TYPE_SCAN,
    AVZ_NATIVE_SEMANTIC_COMPARE_BRANCH,
    AVZ_NATIVE_SEMANTIC_BYTE_COMPARE,
    AVZ_NATIVE_SEMANTIC_BYTE_TEST,
    AVZ_NATIVE_SEMANTIC_RELATIVE_JUMP
} AVZNativeSemanticCandidate;

/* Recognize short sequences ending at a branch while copying a decoded
 * block into an immutable trace. The existing per-instruction candidate
 * byte records the shape. No guest address or memory value is cached. */
static inline int avz_is_cmp_w_imm(const AVZNativeInstruction *op) {
    return op->kind == AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE && op->bits == 32 &&
        op->flags == 3 && op->rd == 31 && op->rn < 31;
}

static inline int avz_is_register_move(const AVZNativeInstruction *op) {
    return op->kind == AVZ_NATIVE_OP_LOGICAL_SHIFTED_REGISTER &&
        op->rn == 31 && op->flags == 1 && !op->shift_amount;
}

static uint8_t avz_classify_trace_suffix(const AVZNativeInstruction *op, size_t n) {
    if (n < 2 || n > 5) return AVZ_NATIVE_SEMANTIC_NONE;
    const AVZNativeInstruction *last = op + n - 1;
    /* CMP Wn, #imm followed by zero to two MOV aliases and B.cond. */
    if (last->kind == AVZ_NATIVE_OP_BCOND && n <= 4 && avz_is_cmp_w_imm(op)) {
        for (size_t i = 1; i + 1 < n; ++i)
            if (!avz_is_register_move(op + i)) return AVZ_NATIVE_SEMANTIC_NONE;
        return AVZ_NATIVE_SEMANTIC_COMPARE_BRANCH;
    }
    /* Byte load with writeback, followed by CMP + B.cond or an
     * independent arithmetic destination and a test of the loaded byte. */
    if (n == 3 && op->kind == AVZ_NATIVE_OP_LOAD_STORE_SIGNED_IMMEDIATE &&
        op->width == 1 && (op->flags & 9) == 9 && op->rn < 31 && op->rt < 31 &&
        op->rn != op->rt) {
        if (last->kind == AVZ_NATIVE_OP_BCOND && op->flags == 9 &&
            avz_is_cmp_w_imm(op + 1) && op[1].rn == op->rt)
            return AVZ_NATIVE_SEMANTIC_BYTE_COMPARE;
        if (last->kind == AVZ_NATIVE_OP_TBZ && last->rt == op->rt &&
            op[1].kind == AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE && op[1].flags < 2 &&
            op[1].rd != op->rt && op[1].rd < 31 && op[1].rn < 31)
            return AVZ_NATIVE_SEMANTIC_BYTE_TEST;
    }
    /* ADR, LDRSW [base, index, LSL #2], ADD, optional ADD/SUB, BR.
     * The table address must not depend on the ADR result because the load
     * is attempted before the first register write. */
    if ((n == 4 || n == 5) && op->kind == AVZ_NATIVE_OP_ADR && !op->flags &&
        op->rd < 31 && last->kind == AVZ_NATIVE_OP_REGISTER_BRANCH &&
        !last->flags && last->rn == op->rd &&
        op[1].kind == AVZ_NATIVE_OP_LOAD_STORE_REGISTER_OFFSET &&
        op[1].width == 4 && op[1].flags == 3 && op[1].condition == 3 &&
        op[1].shift_amount == 2 && op[1].rn != op->rd && op[1].rm != op->rd &&
        op[1].rt < 31 && op[1].rt != op->rd &&
        op[2].kind == AVZ_NATIVE_OP_ADD_SUB_SHIFTED_REGISTER &&
        !op[2].flags && op[2].bits == 64 && !op[2].shift_amount &&
        op[2].rn == op->rd && op[2].rm == op[1].rt && op[2].rd == op->rd &&
        (n == 4 || (op[3].kind == AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE &&
            op[3].flags < 2 && op[3].rn < 31 && op[3].rd < 31 && op[3].rd != op->rd)))
        return AVZ_NATIVE_SEMANTIC_RELATIVE_JUMP;
    return AVZ_NATIVE_SEMANTIC_NONE;
}

static inline void avz_trace_add_imm(AVZNativeCPU *cpu, const AVZNativeInstruction *op) {
    uint64_t a = cpu->x[op->rn], b = (uint64_t)op->immediate;
    uint64_t value = op->flags ? a - b : a + b;
    cpu->x[op->rd] = op->bits == 32 ? (uint32_t)value : value;
}

static inline void avz_trace_cmp_w(AVZNativeCPU *cpu, const AVZNativeInstruction *op) {
    uint64_t ignored;
    uint64_t flags = add_with_carry_nzcv((uint32_t)cpu->x[op->rn],
        ~(uint32_t)op->immediate, 1, 32, &ignored);
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | flags;
}

/* Try only observer-free RAM. Complete every fallible check before modifying
 * the CPU so that translation misses and faults resume on the exact scalar PC. */
static inline int avz_execute_trace_suffix(AVZNativeCPU *cpu, uint8_t kind,
        const AVZNativeInstruction *op, size_t n, AVZNativeMemoryFastPath *ram) {
    const AVZNativeInstruction *last = op + n - 1;
    uint64_t value;
    if (kind == AVZ_NATIVE_SEMANTIC_RELATIVE_JUMP) {
        uint64_t table = read_base_register(cpu, op[1].rn);
        uint64_t offset = read_register(cpu, op[1].rm) << 2;
        if (!avz_native_fast_memory_try_read_hot(ram, table + offset, 4, &value))
            return 0;
        uint64_t delta = (uint64_t)(int64_t)(int32_t)value;
        cpu->x[op[1].rt] = delta;
        cpu->x[op->rd] = cpu->pc + (uint64_t)op->immediate + delta;
        if (n == 5) avz_trace_add_imm(cpu, op + 3);
        cpu->pc = cpu->x[op->rd];
        return 1;
    }
    uint64_t branch_pc = cpu->pc + (n - 1) * 4;
    if (kind == AVZ_NATIVE_SEMANTIC_COMPARE_BRANCH) {
        avz_trace_cmp_w(cpu, op);
        for (size_t i = 1; i + 1 < n; ++i) {
            uint64_t x = read_register(cpu, op[i].rm);
            write_register(cpu, op[i].rd, op[i].bits == 32 ? (uint32_t)x : x);
        }
    } else {
        uint64_t base = cpu->x[op->rn];
        if (!avz_native_fast_memory_try_read_hot(ram, base + (uint64_t)op->immediate, 1, &value))
            return 0;
        if (op->flags & 2) value = (uint64_t)(int64_t)(int8_t)value;
        if (op->flags & 4) value = (uint32_t)value;
        cpu->x[op->rt] = value;
        cpu->x[op->rn] = base + (uint64_t)op->immediate2;
        if (kind == AVZ_NATIVE_SEMANTIC_BYTE_TEST) {
            avz_trace_add_imm(cpu, op + 1);
            int take = ((value >> last->shift_amount) & 1) == (last->flags & 1);
            cpu->pc = branch_pc + (take ? (uint64_t)last->immediate : 4);
            return 1;
        }
        avz_trace_cmp_w(cpu, op + 1);
    }
    cpu->pc = branch_pc + (condition_holds(last->condition, cpu->pstate)
        ? (uint64_t)last->immediate : 4);
    return 1;
}

static int avz_native_is_elf_plt_thunk_shape(
    const AVZNativeInstruction *instructions,
    size_t instruction_count
) {
    if (instructions == NULL || instruction_count != 4) {
        return 0;
    }
    const AVZNativeInstruction *adrp = &instructions[0];
    const AVZNativeInstruction *load = &instructions[1];
    const AVZNativeInstruction *add = &instructions[2];
    const AVZNativeInstruction *branch = &instructions[3];
    const uint8_t base_register = adrp->rd;
    const uint8_t target_register = load->rt;
    return adrp->kind == AVZ_NATIVE_OP_ADR &&
        (adrp->flags & 1u) != 0u &&
        base_register < 31 &&
        load->kind == AVZ_NATIVE_OP_LOAD_STORE_UNSIGNED_IMMEDIATE &&
        load->flags == 1u && load->width == 8 &&
        load->rn == base_register && target_register < 31 &&
        target_register != base_register &&
        add->kind == AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE &&
        add->flags == 0u && add->bits == 64 &&
        add->rn == base_register && add->rd == base_register &&
        branch->kind == AVZ_NATIVE_OP_REGISTER_BRANCH &&
        branch->flags == 0u && branch->rn == target_register;
}

uint8_t avz_native_classify_semantic_candidate(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    size_t instruction_index,
    int is_block_start,
    int has_mapped_trace
) {
    if (instructions == NULL || instruction_index >= instruction_count) {
        return AVZ_NATIVE_SEMANTIC_NONE;
    }
    const AVZNativeInstruction *instruction =
        &instructions[instruction_index];
    const AVZNativeInstruction *block =
        is_block_start ? instruction : NULL;
    size_t block_instruction_count = is_block_start
        ? instruction_count - instruction_index : 0;

    if (is_block_start &&
        avz_native_is_elf_plt_thunk_shape(
            block,
            block_instruction_count
        )) {
        return AVZ_NATIVE_SEMANTIC_ELF_PLT_THUNK;
    }
    if (has_mapped_trace &&
        (instruction->raw == UINT32_C(0x38616864) ||
         instruction->raw == UINT32_C(0x38616803))) {
        return AVZ_NATIVE_SEMANTIC_MUSL_SYMBOL_NAME_COMPARE;
    }
    if (is_block_start &&
        instruction->raw == UINT32_C(0x0cdf0104)) {
        return AVZ_NATIVE_SEMANTIC_PIXMAN_SOURCE_OVER;
    }
    if (is_block_start &&
        instruction->raw == UINT32_C(0x5400004d)) {
        return AVZ_NATIVE_SEMANTIC_PIXMAN_SOURCE_OVER_TAIL;
    }
    if (is_block_start && block_instruction_count == 3 &&
        instruction->raw == UINT32_C(0x91000421)) {
        return AVZ_NATIVE_SEMANTIC_BYTE_STRING_SCAN;
    }
    if (is_block_start && block_instruction_count == 5 &&
        instruction->raw == UINT32_C(0x11000718)) {
        return AVZ_NATIVE_SEMANTIC_GLIB_DJB2_STRING_HASH;
    }
    if (has_mapped_trace &&
        instruction->raw == UINT32_C(0xb94000a6)) {
        return AVZ_NATIVE_SEMANTIC_MUSL_GNU_HASH_CHAIN;
    }
    if (has_mapped_trace &&
        instruction->raw == UINT32_C(0x110006b5)) {
        return AVZ_NATIVE_SEMANTIC_KERNEL_SEGMENTED_SYMBOL_TYPE_SCAN;
    }
    if (is_block_start &&
        avz_native_is_musl_memcmp_body_shape(
            block,
            block_instruction_count
        )) {
        return AVZ_NATIVE_SEMANTIC_MUSL_MEMCMP;
    }
    if (has_mapped_trace && instruction_index + 1 < instruction_count &&
        instruction->raw == UINT32_C(0xa9011c66) &&
        instructions[instruction_index + 1].raw ==
            UINT32_C(0xa9411c26)) {
        return AVZ_NATIVE_SEMANTIC_MUSL_MEMCPY_64;
    }
    if (has_mapped_trace && instruction_index + 1 < instruction_count &&
        instruction->raw == UINT32_C(0x0c9f2840) &&
        instructions[instruction_index + 1].raw ==
            UINT32_C(0x0cdf2880)) {
        return AVZ_NATIVE_SEMANTIC_PIXMAN_NEON_COPY;
    }
    if (is_block_start && block_instruction_count == 3 &&
        instruction->kind ==
            AVZ_NATIVE_OP_SIMD_LOAD_STORE_MULTIPLE_STRUCTURE) {
        return AVZ_NATIVE_SEMANTIC_SIMD_SOLID_FILL;
    }
    if (is_block_start && instruction->kind == AVZ_NATIVE_OP_LOAD_STORE_PAIR &&
        is_store_pair_fill_loop_candidate(block, block_instruction_count)) {
        return AVZ_NATIVE_SEMANTIC_STORE_PAIR_FILL;
    }
    if (is_block_start && block_instruction_count == 4 &&
        instruction->kind == AVZ_NATIVE_OP_SYSTEM_INSTRUCTION &&
        (instruction->raw & UINT32_C(0xffffffe0)) ==
            UINT32_C(0xd50b7420)) {
        return AVZ_NATIVE_SEMANTIC_DC_ZVA_FILL;
    }
    return AVZ_NATIVE_SEMANTIC_NONE;
}

static void copy_registers_to_cpu(
    AVZNativeCPU *cpu,
    const uint64_t *x31,
    const uint64_t *v32_low,
    const uint64_t *v32_high,
    uint64_t sp,
    uint64_t pc,
    uint64_t pstate,
    uint64_t fpcr,
    uint64_t fpsr,
    uint64_t exclusive_address,
    uint8_t exclusive_size,
    uint8_t exclusive_valid,
    uint8_t halted
) {
    for (size_t index = 0; index < 31; index++) {
        cpu->x[index] = x31[index];
    }
    for (size_t index = 0; index < 32; index++) {
        cpu->v[index].low = v32_low == 0 ? 0 : v32_low[index];
        cpu->v[index].high = v32_high == 0 ? 0 : v32_high[index];
    }
    cpu->sp = sp;
    cpu->pc = pc;
    cpu->pstate = pstate;
    cpu->fpcr = fpcr;
    cpu->fpsr = fpsr;
    cpu->exclusive_address = exclusive_address;
    cpu->exclusive_generation = 0;
    cpu->exclusive_size = exclusive_size;
    cpu->exclusive_valid = exclusive_valid;
    cpu->halted = halted;
    cpu->atomic_instruction = NULL;
    cpu->atomic_instruction_context = NULL;
    cpu->local_el0_registers = 0;
    cpu->native_fp_environment = 0;
    cpu->cache_preserving_callbacks = 0;
}

static void copy_cpu_to_registers(
    const AVZNativeCPU *cpu,
    uint64_t *x31,
    uint64_t *v32_low,
    uint64_t *v32_high,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint64_t *fpcr,
    uint64_t *fpsr,
    uint64_t *exclusive_address,
    uint8_t *exclusive_size,
    uint8_t *exclusive_valid,
    uint8_t *halted
) {
    for (size_t index = 0; index < 31; index++) {
        x31[index] = cpu->x[index];
    }
    if (v32_low != 0 && v32_high != 0) {
        for (size_t index = 0; index < 32; index++) {
            v32_low[index] = cpu->v[index].low;
            v32_high[index] = cpu->v[index].high;
        }
    }
    *sp = cpu->sp;
    *pc = cpu->pc;
    *pstate = cpu->pstate;
    if (fpcr != 0) {
        *fpcr = cpu->fpcr;
    }
    if (fpsr != 0) {
        *fpsr = avz_native_cpu_fpsr(cpu);
    }
    if (exclusive_address != 0) {
        *exclusive_address = cpu->exclusive_address;
    }
    if (exclusive_size != 0) {
        *exclusive_size = cpu->exclusive_size;
    }
    if (exclusive_valid != 0) {
        *exclusive_valid = cpu->exclusive_valid;
    }
    *halted = cpu->halted;
}

AVZNativeBlockResult avz_native_run_threaded_decoded_block_full_registers(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    uint64_t *x31,
    uint64_t *v32_low,
    uint64_t *v32_high,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint64_t *fpcr,
    uint64_t *fpsr,
    uint8_t *halted,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context
) {
    uint64_t exclusive_address = 0;
    uint64_t exclusive_generation = 0;
    uint8_t exclusive_size = 0;
    uint8_t exclusive_valid = 0;
    return avz_native_run_threaded_decoded_block_full_registers_with_exclusive(
        instructions,
        instruction_count,
        base_pc,
        max_steps,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        &exclusive_address,
        &exclusive_generation,
        &exclusive_size,
        &exclusive_valid,
        halted,
        read_memory,
        write_memory,
        can_access_memory,
        fill_memory,
        0,
        0,
        0,
        0,
        0,
        0,
        memory_context
    );
}

#if defined(AVZ_DISABLE_COMPUTED_GOTO)
static AVZNativeBlockResult avz_native_run_decoded_block_full_generic(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    uint64_t *x31,
    uint64_t *v32_low,
    uint64_t *v32_high,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint64_t *fpcr,
    uint64_t *fpsr,
    uint64_t *exclusive_address,
    uint8_t *exclusive_size,
    uint8_t *exclusive_valid,
    uint8_t *halted,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *memory_context
) {
    AVZNativeBlockResult result = {
        .steps = 0,
        .generic_dispatches = 0,
        .status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,
        .unsupported_instruction = 0
    };
    (void)fill_memory;
    if (instructions == 0 || x31 == 0 || sp == 0 || pc == 0 ||
        pstate == 0 || halted == 0) {
        result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
        return result;
    }

    AVZNativeCPU cpu;
    copy_registers_to_cpu(
        &cpu,
        x31,
        v32_low,
        v32_high,
        *sp,
        *pc,
        *pstate,
        fpcr == 0 ? 0 : *fpcr,
        fpsr == 0 ? 0 : *fpsr,
        exclusive_address == 0 ? 0 : *exclusive_address,
        exclusive_size == 0 ? 0 : *exclusive_size,
        exclusive_valid == 0 ? 0 : *exclusive_valid,
        *halted
    );

    while (result.steps < max_steps) {
        if (cpu.halted) {
            result.status = AVZ_NATIVE_STATUS_HALTED;
            break;
        }
        if (cpu.pc < base_pc || ((cpu.pc - base_pc) & 3u) != 0u) {
            result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            break;
        }
        uint64_t index64 = (cpu.pc - base_pc) >> 2;
        if (index64 >= instruction_count) {
            result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            break;
        }
        const AVZNativeInstruction *instruction = &instructions[index64];
        int execution_status = execute_decoded_instruction(
            instruction,
            &cpu,
            read_memory,
            write_memory,
            can_access_memory,
            read_system_register,
            write_system_register,
            execute_system_instruction,
            exception_return,
            synchronous_exception,
            wait,
            0,
            memory_context
        );
        if (execution_status == 0) {
            result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
            result.unsupported_instruction = instruction->raw;
            break;
        }
        result.steps++;
        if (execution_status == AVZ_NATIVE_WAIT_YIELD) {
            result.status = AVZ_NATIVE_STATUS_YIELDED;
            break;
        }
    }
    if (result.steps >= max_steps && result.status == AVZ_NATIVE_STATUS_OUTSIDE_BLOCK) {
        result.status = AVZ_NATIVE_STATUS_MAX_STEPS;
    }

    copy_cpu_to_registers(
        &cpu,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        exclusive_address,
        exclusive_size,
        exclusive_valid,
        halted
    );
    return result;
}

#endif

#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline int avz_native_code_span_is_current(
    const uint64_t *code_token, uint64_t code_epoch,
    const uint64_t *shared_token, uint64_t shared_epoch
) {
    return code_token != NULL && *code_token == code_epoch &&
        (shared_epoch == 0 || (shared_token != NULL &&
         __atomic_load_n(shared_token, __ATOMIC_ACQUIRE) == shared_epoch));
}

typedef struct AVZNativeSuperblock AVZNativeSuperblock;

typedef struct {
    AVZNativeBlockCache *cache;
    const AVZNativeDecodedBlock *block;
    const uint64_t *serial_token;
    uint64_t serial;
    uint64_t reset_epoch;
    AVZNativeBlockKey key;
    const AVZNativeSuperblock *superblock;
} AVZNativeExecutionSpan;

#if defined(__clang__) || defined(__GNUC__)
__attribute__((cold, noinline))
#endif
static int avz_native_revalidate_execution_span(
    const AVZNativeExecutionSpan *span,
    uint64_t *code_epoch, uint64_t *shared_epoch
);

#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline int avz_native_execution_span_is_current(
    const AVZNativeExecutionSpan *span,
    const uint64_t *code_token, uint64_t *code_epoch,
    const uint64_t *shared_token, uint64_t *shared_epoch
) {
    if (span != NULL && span->block != NULL &&
        (span->serial_token == NULL || span->serial == 0 ||
         *span->serial_token != span->serial)) {
        return 0;
    }
    if (avz_native_code_span_is_current(
            code_token, *code_epoch, shared_token, *shared_epoch)) {
        return 1;
    }
    return span != NULL && avz_native_revalidate_execution_span(
        span, code_epoch, shared_epoch);
}

/* A plan refers only to the raw guest words from one validated basic block.
 * Scalar instructions run through the ordinary dispatcher at the original PC. */
static unsigned avz_ace_execute_step(const ACEPlan *plan, size_t index,
                                     uint64_t remaining, AVZNativeCPU *cpu) {
    if (!plan || index >= plan->count || !plan->step_at[index]) return 0;
    const ACEPlanStep *step = &plan->steps[plan->step_at[index] - 1];
    if (!step->token || step->length > remaining) return 0;
    cpu->pc = ace_plan_execute_arch(plan, step, cpu->x, cpu->pc, &cpu->pstate);
    return step->length;
}

/* ADD Xd,Xd,#imm ; SUBS Xn,Xn,#1 ; B.NE .-8. The registers must
 * be independent. Retain the last subtraction's carry and overflow. */
static int avz_ace_counted_loop_operands(const AVZNativeInstruction *ins, size_t count,
                                         ace_ir *add, unsigned *counter) {
    if (count != 3 || ins[2].raw != UINT32_C(0x54ffffc1)) return 0;
    uint32_t sub = ins[1].raw;
    *counter = sub & 31;
    if ((sub & UINT32_C(0xfffffc00)) != UINT32_C(0xf1000400) ||
        *counter == 31 || ((sub >> 5) & 31) != *counter) return 0;
    *add = ace_normalize(ins[0].raw);
    return add->kind == ACE_ADDI && add->width == 64 &&
           add->rd == add->rn && add->rd != *counter;
}

static unsigned avz_ace_counted_loop(const AVZNativeInstruction *ins,
        size_t count, uint64_t remaining, int checkpoint_backedges,
        AVZNativeCPU *cpu) {
    ace_ir add;
    unsigned counter;
    if (remaining < 3 || !avz_ace_counted_loop_operands(ins, count, &add, &counter)) return 0;
    uint64_t iterations = remaining / 3;
    if (iterations > 64) iterations = 64;
    if (checkpoint_backedges) iterations = 1;
    uint64_t initial = cpu->x[counter];
    if (initial && iterations > initial) iterations = initial;
    cpu->x[add.rd] += iterations * ace_immediate(add);
    uint64_t flags = add_with_carry_nzcv(initial - (iterations - 1),
        ~UINT64_C(1), 1, 64, &cpu->x[counter]);
    cpu->pstate = (cpu->pstate & ~UINT64_C(0xf0000000)) | flags;
    if (!cpu->x[counter]) cpu->pc += 12;
    return (unsigned)(iterations * 3);
}

typedef struct {
    const ACEPlan *plan;
    uint64_t entry_steps, entry_savings;
    ACEPlanTrial trial;
    uint64_t entry_pc;
    size_t count;
} AVZACETraceCursor;

static inline uint32_t avz_ace_trace_position(const AVZNativeExecutionSpan *, size_t);

#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline void avz_ace_finish_trace_block(ACEPlanCache *cache, AVZACETraceCursor *cursor,
        const AVZNativeACEStatistics *stats, uint64_t steps, uint64_t pc) {
    if (cursor->trial.begin && steps - cursor->entry_steps == cursor->count) {
        uint64_t end = ace_clock_ns();
        if (end > cursor->trial.begin)
            ace_plan_observe_time(cache, cursor->plan, cursor->trial.arm,
                end - cursor->trial.begin, pc - cursor->entry_pc, true);
    }
    if (!cursor->plan || cursor->trial.arm == 1) return;
    uint64_t retired = steps - cursor->entry_steps;
    uint64_t saved = stats->fused_steps - stats->token_dispatches;
    uint64_t dispatches = retired - (saved - cursor->entry_savings);
    ace_plan_feedback(cache, cursor->plan,
        retired > UINT32_MAX ? UINT32_MAX : (unsigned)retired,
        dispatches > UINT32_MAX ? UINT32_MAX : (unsigned)dispatches);
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline const ACEPlan *avz_ace_enter_trace_block(ACEPlanCache *cache, AVZACETraceCursor *cursor,
        AVZNativeACEStatistics *stats, const AVZNativeInstruction *instructions,
        size_t index, size_t count, uint64_t steps, uint64_t pc,
        const AVZNativeExecutionSpan *span, size_t block) {
    avz_ace_finish_trace_block(cache, cursor, stats, steps, pc);
    cursor->plan = ace_plan_sampled_lookup(cache, instructions + index, (unsigned)count,
        avz_ace_trace_position(span, block), &cursor->trial);
    cursor->entry_steps = steps;
    if (cursor->plan)
        cursor->entry_savings = stats->fused_steps - stats->token_dispatches;
    if (cursor->trial.begin) {
        cursor->entry_pc = pc;
        cursor->count = count;
    }
    ++stats->block_visits;
    stats->planned_blocks += cursor->plan != NULL;
    return cursor->trial.arm == 1 ? NULL : cursor->plan;
}

/* Generate the scalar trace and general loops from one set of handlers.
 * Constants at the scalar call site remove ACE and backedge checks without
 * changing the publication, fault and budget checks shared by both paths. */
#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline AVZNativeBlockResult avz_native_execute_span_loop(
    const AVZNativeInstruction *restrict instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    AVZNativeCPU *restrict cpu_state,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *restrict memory_context,
    uint8_t *restrict semantic_hints,
    const uint8_t *restrict semantic_candidates,
    const uint64_t *restrict instruction_pcs,
    const uint16_t *restrict block_offsets,
    size_t first_block,
    size_t first_index,
    size_t fused_block_count,
    const AVZNativeBlockCache *block_cache,
    uint64_t code_mutation_epoch,
    uint64_t shared_code_mutation_epoch,
    int uses_fast_memory_context,
    const AVZNativeExecutionSpan *execution_span, int checkpoint_backedges,
    const ACEPlan *ace_plan, int loop_candidate, AVZNativeACEStatistics *ace_stats,
    ACEPlanCache *trace_cache
) {
    AVZNativeBlockResult result = {
        .steps = 0,
        .generic_dispatches = 0,
        .status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,
        .unsupported_instruction = 0
    };

    if (instructions == 0 || cpu_state == 0) {
        result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
        return result;
    }

    AVZACETraceCursor trace_cursor = {0};
    size_t plan_offset = 0;
    if(checkpoint_backedges&&max_steps>256)max_steps=256;
    const uint64_t *code_epoch_token =
        avz_native_block_cache_code_mutation_epoch_token(block_cache);
    const uint64_t *shared_code_epoch_token =
        avz_native_block_cache_shared_code_mutation_epoch_token(block_cache);
    if ((instruction_pcs != NULL || block_cache != NULL) &&
        !avz_native_execution_span_is_current(execution_span,
            code_epoch_token, &code_mutation_epoch,
            shared_code_epoch_token, &shared_code_mutation_epoch)) {
        return result;
    }
    uint64_t entry_mutation_epoch = execution_span == NULL
        ? avz_native_block_cache_mutation_epoch(block_cache) : 0;

#define cpu (*cpu_state)

#if !defined(AVZ_DISABLE_COMPUTED_GOTO)
    const AVZNativeInstruction *instruction = 0;
    AVZNativeInstruction callback_instruction;
    uint64_t index64 = first_index;
    uint64_t checkpoint_instruction_pc=cpu.pc;
    size_t boundary_cursor = first_block + 1;

#define AVZ_THREADED_FINISH(next_status) \
    do { \
        result.status = (uint32_t)(next_status); \
        goto done; \
    } while (0)

#define AVZ_THREADED_STEP() \
    do { \
        result.steps++; \
        if (instruction_pcs != NULL) { \
            index64++; \
        } \
        goto dispatch; \
    } while (0)

#define AVZ_PRESERVE_CALLBACK_INSTRUCTION() \
    do { \
        if (block_cache != NULL && !cpu.cache_preserving_callbacks && instruction_pcs == NULL) { \
            callback_instruction = *instruction; \
            instruction = &callback_instruction; \
        } \
    } while (0)

    goto dispatch;
callback_step:
    result.steps++;
    if (instruction_pcs != NULL) index64++;
    /* Callbacks may write code, remap it, or recycle a resident single block.
     * Copied traces do not depend on resident entries while executing. */
    if (block_cache != NULL && !cpu.cache_preserving_callbacks &&
        (!avz_native_execution_span_is_current(execution_span,
             code_epoch_token, &code_mutation_epoch,
             shared_code_epoch_token, &shared_code_mutation_epoch) ||
         (execution_span == NULL && instruction_pcs == NULL && entry_mutation_epoch !=
             avz_native_block_cache_mutation_epoch(block_cache)))) {
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
    }

dispatch:
    if(checkpoint_backedges&&result.steps&&cpu.pc<=checkpoint_instruction_pc)AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
    checkpoint_instruction_pc=cpu.pc;
    if (result.steps >= max_steps) {
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_MAX_STEPS);
    }
    if (instruction_pcs != NULL) {
        if (index64 >= instruction_count) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        int at_block_boundary = block_offsets != NULL &&
            boundary_cursor < fused_block_count &&
            index64 == block_offsets[boundary_cursor];
        /*
         * Every control-flow instruction terminates a decoded block. Within a
         * block, the next PC is therefore necessarily linear. Validate the
         * mapped trace at entry and after each terminator instead of loading
         * and comparing the expected PC for every guest instruction.
         */
        if (index64 == first_index) {
            if (instruction_pcs[index64] != cpu.pc) {
                AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
            }
            result.mapped_blocks = 1;
        } else if (at_block_boundary) {
            if (instruction_pcs[index64] != cpu.pc) {
                AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
            }
            /* A different vCPU may have changed code since trace entry. */
            if (!avz_native_execution_span_is_current(execution_span,
                    code_epoch_token, &code_mutation_epoch,
                    shared_code_epoch_token, &shared_code_mutation_epoch)) {
                AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
            }
            result.mapped_blocks++;
            boundary_cursor++;
        }
        /* A semantic loop can resume at the same index after a partial
         * chunk. Start just one ACE trial for the entire block. */
        if (trace_cache && (at_block_boundary ||
            (!result.steps && index64 == block_offsets[first_block]))) {
            size_t end = block_offsets[boundary_cursor];
            if (end > instruction_count) end = instruction_count;
            ace_plan = avz_ace_enter_trace_block(trace_cache, &trace_cursor, ace_stats,
                instructions, index64, end - index64, result.steps, cpu.pc,
                execution_span, boundary_cursor - 1);
            plan_offset = index64;
        }
    } else {
        if (cpu.pc < base_pc || ((cpu.pc - base_pc) & 3) != 0) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        index64 = (cpu.pc - base_pc) >> 2;
        if (index64 >= instruction_count) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
    }
    if (ace_plan || loop_candidate) {
        if (!avz_native_execution_span_is_current(execution_span, code_epoch_token,
                &code_mutation_epoch, shared_code_epoch_token, &shared_code_mutation_epoch))
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        unsigned retired = 0;
        if (loop_candidate && index64 == 0)
            retired = avz_ace_counted_loop(instructions, instruction_count, max_steps - result.steps,
                                           checkpoint_backedges, &cpu);
        if (retired) ace_stats->loop_iterations += retired / 3;
        else {
            retired = avz_ace_execute_step(ace_plan, index64 - plan_offset, max_steps - result.steps, &cpu);
            if (retired) {
                unsigned step = ace_plan->step_at[index64 - plan_offset] - 1u;
                ++ace_stats->token_counts[ace_plan->steps[step].token];
                checkpoint_instruction_pc += 4u * (retired - 1);
                if (instruction_pcs) index64 += retired;
            }
        }
        if (retired) {
            ace_stats->token_dispatches++;
            ace_stats->fused_steps += retired;
            result.steps += retired;
            result.fast_path_steps += retired;
            result.fast_path_hits++;
            goto dispatch;
        }
    }
    /*
     * Decoded traces carry a candidate byte for every instruction. Ordinary
     * instructions dominate Linux and Phosh execution, so enter their handler
     * dispatch before preparing block-local semantic-loop metadata. This is a
     * predictable load-and-branch and removes several pointer/offset
     * operations from the common path.
     */
    if (semantic_candidates != NULL &&
        semantic_candidates[index64] == AVZ_NATIVE_SEMANTIC_NONE) {
        goto ordinary_instruction_dispatch;
    }

    uint64_t fast_steps = 0;
    const AVZNativeInstruction *fast_instructions = instructions;
    size_t fast_instruction_count = instruction_count;
    uint64_t fast_base_pc = base_pc;
    if (instruction_pcs != NULL) {
        size_t block_index = boundary_cursor - 1;
        size_t block_start = block_offsets[block_index];
        size_t block_end = block_offsets[block_index + 1];
        if (index64 == block_start && block_end > block_start) {
            fast_instructions = &instructions[block_start];
            fast_instruction_count = block_end - block_start;
            fast_base_pc = instruction_pcs[block_start];
        } else {
            fast_instruction_count = 0;
        }
    }
    int used_semantic_fast_path = 0;
    int semantic_fast_path_exits_mapped_block = 0;
    uint8_t semantic_candidate = semantic_candidates == NULL
        ? avz_native_classify_semantic_candidate(
            fast_instructions,
            fast_instruction_count,
            0,
            fast_instruction_count > 0,
            instruction_pcs != NULL
        )
        : semantic_candidates[index64];
    switch ((AVZNativeSemanticCandidate)semantic_candidate) {
    case AVZ_NATIVE_SEMANTIC_COMPARE_BRANCH:
    case AVZ_NATIVE_SEMANTIC_BYTE_COMPARE:
    case AVZ_NATIVE_SEMANTIC_BYTE_TEST:
    case AVZ_NATIVE_SEMANTIC_RELATIVE_JUMP: {
        /* Preserve the fast scalar suffix on blocks without a selected plan,
         * including the planner's timed scalar reference. */
        if (instruction_pcs && block_offsets && !ace_plan && !checkpoint_backedges &&
            execution_span && execution_span->superblock && uses_fast_memory_context) {
            size_t end = block_offsets[boundary_cursor];
            size_t count = end - index64;
            if (end <= instruction_count && count <= max_steps - result.steps &&
                avz_execute_trace_suffix(&cpu, semantic_candidate, instructions + index64,
                    count, memory_context)) {
                result.steps += count;
                result.fast_path_steps += count;
                result.fast_path_hits++;
                index64 = end;
                goto dispatch;
            }
        }
        goto ordinary_instruction_dispatch;
    }
    case AVZ_NATIVE_SEMANTIC_ELF_PLT_THUNK:
        used_semantic_fast_path =
            try_execute_elf_plt_thunk(
            fast_instructions,
            fast_instruction_count,
            max_steps - result.steps,
            &cpu,
            read_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = 1;
        break;
    case AVZ_NATIVE_SEMANTIC_MUSL_SYMBOL_NAME_COMPARE:
        used_semantic_fast_path = try_execute_musl_symbol_name_compare_loop(
            instructions,
            instruction_pcs,
            instruction_count,
            semantic_hints == NULL ? NULL : &semantic_hints[index64],
            cpu.pc,
            max_steps - result.steps,
            &cpu,
            read_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_PIXMAN_SOURCE_OVER:
        used_semantic_fast_path = try_execute_pixman_source_over_loop(
            instructions,
            instruction_pcs,
            instruction_count,
            semantic_hints == NULL ? NULL : &semantic_hints[index64],
            max_steps - result.steps,
            &cpu,
            read_memory,
            write_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_PIXMAN_SOURCE_OVER_TAIL:
        used_semantic_fast_path = try_execute_pixman_source_over_tail(
            instructions,
            instruction_pcs,
            instruction_count,
            semantic_hints == NULL ? NULL : &semantic_hints[index64],
            max_steps - result.steps,
            &cpu,
            read_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_BYTE_STRING_SCAN:
        used_semantic_fast_path = try_execute_byte_string_scan_loop(
            fast_instructions,
            fast_instruction_count,
            fast_base_pc,
            max_steps - result.steps,
            &cpu,
            read_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_GLIB_DJB2_STRING_HASH: {
        int exited_hash_loop = 0;
        used_semantic_fast_path = try_execute_glib_djb2_string_hash_loop(
            fast_instructions,
            fast_instruction_count,
            fast_base_pc,
            max_steps - result.steps,
            &cpu,
            read_memory,
            memory_context,
            &fast_steps,
            &exited_hash_loop
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    }
    case AVZ_NATIVE_SEMANTIC_MUSL_GNU_HASH_CHAIN:
        used_semantic_fast_path = try_execute_musl_gnu_hash_chain_loop(
            instructions,
            instruction_pcs,
            instruction_count,
            semantic_hints == NULL ? NULL : &semantic_hints[index64],
            cpu.pc,
            max_steps - result.steps,
            &cpu,
            read_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_MUSL_MEMCMP:
        used_semantic_fast_path = try_execute_musl_memcmp_loop(
            instructions,
            instruction_pcs,
            instruction_count,
            index64,
            semantic_hints == NULL ? NULL : &semantic_hints[index64],
            cpu.pc,
            max_steps - result.steps,
            &cpu,
            read_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_MUSL_MEMCPY_64:
        used_semantic_fast_path = try_execute_musl_memcpy_64_loop(
            semantic_hints == NULL ? NULL : &semantic_hints[index64],
            cpu.pc,
            max_steps - result.steps,
            &cpu,
            read_memory,
            write_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_PIXMAN_NEON_COPY:
        used_semantic_fast_path = try_execute_pixman_neon_copy_loop(
            semantic_hints == NULL ? NULL : &semantic_hints[index64],
            cpu.pc,
            max_steps - result.steps,
            &cpu,
            read_memory,
            write_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_SIMD_SOLID_FILL:
        used_semantic_fast_path = try_execute_simd_solid_fill_loop(
            fast_instructions,
            fast_instruction_count,
            fast_base_pc,
            max_steps - result.steps,
            &cpu,
            fill_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_STORE_PAIR_FILL:
        used_semantic_fast_path = try_execute_store_pair_fill_loop(
            fast_instructions,
            fast_instruction_count,
            fast_base_pc,
            max_steps - result.steps,
            &cpu,
            fill_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_DC_ZVA_FILL:
        used_semantic_fast_path = try_execute_dc_zva_fill_loop(
            fast_instructions,
            fast_instruction_count,
            fast_base_pc,
            max_steps - result.steps,
            &cpu,
            fill_memory,
            memory_context,
            &fast_steps
        );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_KERNEL_SEGMENTED_SYMBOL_TYPE_SCAN:
        used_semantic_fast_path =
            try_execute_kernel_segmented_symbol_type_scan_loop(
                instructions,
                instruction_pcs,
                instruction_count,
                semantic_hints == NULL ? NULL : &semantic_hints[index64],
                cpu.pc,
                max_steps - result.steps,
                &cpu,
                read_memory,
                memory_context,
                &fast_steps
            );
        semantic_fast_path_exits_mapped_block = used_semantic_fast_path;
        break;
    case AVZ_NATIVE_SEMANTIC_NONE:
        break;
    }
    if (block_cache != NULL &&
        (!avz_native_execution_span_is_current(execution_span,
            code_epoch_token, &code_mutation_epoch,
            shared_code_epoch_token, &shared_code_mutation_epoch) ||
         (execution_span == NULL && instruction_pcs == NULL && entry_mutation_epoch !=
            avz_native_block_cache_mutation_epoch(block_cache)))) {
        result.steps += fast_steps;
        result.fast_path_steps += fast_steps;
        result.fast_path_hits += used_semantic_fast_path != 0;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
    }
    if (used_semantic_fast_path) {
        result.steps += fast_steps;
        result.fast_path_steps += fast_steps;
        result.fast_path_hits++;
        if (semantic_fast_path_exits_mapped_block) {
            /*
             * Page and execution-budget bounds can split one semantic loop
             * into several exact chunks. Resume it inside this C invocation
             * when its architectural PC remains at the mapped block entry.
             */
            if (instruction_pcs != NULL && index64 < instruction_count &&
                instruction_pcs[index64] == cpu.pc) {
                goto dispatch;
            }
            /*
             * A trained superblock may already contain the dynamic target of
             * a PLT thunk or semantic loop exit. Continue in the validated
             * trace when that target is its next block instead of forcing the
             * outer block-cache dispatcher to rediscover the same edge.
             */
            if (instruction_pcs != NULL && block_offsets != NULL &&
                boundary_cursor < fused_block_count) {
                size_t next_index = block_offsets[boundary_cursor];
                if (next_index < instruction_count &&
                    instruction_pcs[next_index] == cpu.pc) {
                    index64 = next_index;
                    goto dispatch;
                }
            }
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        goto dispatch;
    }

ordinary_instruction_dispatch:
    instruction = &instructions[index64];
    /*
     * Keep dispatch in standard C. Label-address computed goto made this
     * function's generated control flow sensitive to unrelated handler edits.
     */
    switch (instruction->kind) {
    case AVZ_NATIVE_OP_NOP: goto op_nop;
    case AVZ_NATIVE_OP_HALT: goto op_halt;
    case AVZ_NATIVE_OP_ADR: goto op_adr;
    case AVZ_NATIVE_OP_CBZ: goto op_cbz;
    case AVZ_NATIVE_OP_TBZ: goto op_tbz;
    case AVZ_NATIVE_OP_BCOND: goto op_bcond;
    case AVZ_NATIVE_OP_ADD_SUB_IMMEDIATE: goto op_add_sub_immediate;
    case AVZ_NATIVE_OP_MOVE_WIDE: goto op_move_wide;
    case AVZ_NATIVE_OP_ADD_SUB_SHIFTED_REGISTER: goto op_add_sub_shifted_register;
    case AVZ_NATIVE_OP_BRANCH: goto op_branch;
    case AVZ_NATIVE_OP_LOAD_STORE_UNSIGNED_IMMEDIATE: goto op_load_store_unsigned_immediate;
    case AVZ_NATIVE_OP_LOAD_STORE_SIGNED_IMMEDIATE: goto op_load_store_signed_immediate;
    case AVZ_NATIVE_OP_LOAD_STORE_REGISTER_OFFSET: goto op_load_store_register_offset;
    case AVZ_NATIVE_OP_LOAD_STORE_PAIR: goto op_load_store_pair;
    case AVZ_NATIVE_OP_LOGICAL_SHIFTED_REGISTER: goto op_logical_shifted_register;
    case AVZ_NATIVE_OP_EXTRACT_REGISTER: goto op_extract_register;
    case AVZ_NATIVE_OP_LOGICAL_IMMEDIATE: goto op_logical_immediate;
    case AVZ_NATIVE_OP_REGISTER_BRANCH: goto op_register_branch;
    case AVZ_NATIVE_OP_CONDITIONAL_SELECT: goto op_conditional_select;
    case AVZ_NATIVE_OP_BITFIELD_MOVE: goto op_bitfield_move;
    case AVZ_NATIVE_OP_DATA_PROCESSING_ONE_SOURCE: goto op_data_processing_one_source;
    case AVZ_NATIVE_OP_DATA_PROCESSING_TWO_SOURCE: goto op_data_processing_two_source;
    case AVZ_NATIVE_OP_LOAD_LITERAL: goto op_load_literal;
    case AVZ_NATIVE_OP_SIMD_FP_LOAD_LITERAL: goto op_simd_fp_load_literal;
    case AVZ_NATIVE_OP_CONDITIONAL_COMPARE_REGISTER:
    case AVZ_NATIVE_OP_CONDITIONAL_COMPARE_IMMEDIATE: goto op_conditional_compare;
    case AVZ_NATIVE_OP_ADD_SUB_EXTENDED_REGISTER: goto op_add_sub_extended_register;
    case AVZ_NATIVE_OP_MULTIPLY_ADD_SUBTRACT: goto op_multiply_add_subtract;
    case AVZ_NATIVE_OP_SIGNED_MULTIPLY_LONG_ADD_SUBTRACT: goto op_signed_multiply_long_add_subtract;
    case AVZ_NATIVE_OP_UNSIGNED_MULTIPLY_LONG_ADD_SUBTRACT: goto op_unsigned_multiply_long_add_subtract;
    case AVZ_NATIVE_OP_ADD_SUB_CARRY: goto op_add_sub_carry;
    case AVZ_NATIVE_OP_SIGNED_MULTIPLY_HIGH: goto op_signed_multiply_high;
    case AVZ_NATIVE_OP_UNSIGNED_MULTIPLY_HIGH: goto op_unsigned_multiply_high;
    case AVZ_NATIVE_OP_LOAD_ACQUIRE_STORE_RELEASE: goto op_load_acquire_store_release;
    case AVZ_NATIVE_OP_LOAD_STORE_EXCLUSIVE: goto op_load_store_exclusive;
    case AVZ_NATIVE_OP_LSE_ATOMIC: goto op_lse_atomic;
    case AVZ_NATIVE_OP_SYSTEM_REGISTER_READ: goto op_system_register_read;
    case AVZ_NATIVE_OP_SYSTEM_REGISTER_WRITE: goto op_system_register_write;
    case AVZ_NATIVE_OP_BARRIER: goto op_barrier;
    case AVZ_NATIVE_OP_CLEAR_EXCLUSIVE: goto op_clear_exclusive;
    case AVZ_NATIVE_OP_SYSTEM_INSTRUCTION: goto op_system_instruction;
    case AVZ_NATIVE_OP_EXCEPTION_RETURN: goto op_exception_return;
    case AVZ_NATIVE_OP_PSTATE_IMMEDIATE: goto op_pstate_immediate;
    case AVZ_NATIVE_OP_SYNCHRONOUS_EXCEPTION: goto op_synchronous_exception;
    case AVZ_NATIVE_OP_WAIT: goto op_wait;
    case AVZ_NATIVE_OP_SIMD_MOVE_VECTOR_ELEMENT_TO_GENERAL: goto op_simd_move_vector_element_to_general;
    case AVZ_NATIVE_OP_SIMD_MULTIPLY_LONG: goto op_simd_multiply_long;
    case AVZ_NATIVE_OP_SIMD_SHA256: goto op_simd_sha256;
    case AVZ_NATIVE_OP_SIMD_HALVING_ADD_SUBTRACT: goto op_simd_halving_add_subtract;
    case AVZ_NATIVE_OP_SIMD_SATURATING_MULTIPLY_HIGH: goto op_simd_saturating_multiply_high;
    case AVZ_NATIVE_OP_SIMD_NARROW_HIGH: goto op_simd_narrow_high;
    case AVZ_NATIVE_OP_SIMD_BITWISE_NOT: goto op_simd_bitwise_not;
    case AVZ_NATIVE_OP_SIMD_SATURATING_ADD_SUBTRACT: goto op_simd_saturating_add_subtract;
    case AVZ_NATIVE_OP_SIMD_SHIFT_LEFT_IMMEDIATE: goto op_simd_shift_left_immediate;
    case AVZ_NATIVE_OP_SIMD_SHIFT_RIGHT_IMMEDIATE: goto op_simd_shift_right_immediate;
    case AVZ_NATIVE_OP_SIMD_DUPLICATE_GENERAL: goto op_simd_duplicate_general;
    case AVZ_NATIVE_OP_SIMD_DUPLICATE_VECTOR_ELEMENT: goto op_simd_duplicate_vector_element;
    case AVZ_NATIVE_OP_SIMD_LOAD_STORE_SINGLE_STRUCTURE_LANE: goto op_simd_load_store_single_structure_lane;
    case AVZ_NATIVE_OP_SIMD_LOAD_STORE_MULTIPLE_STRUCTURE: goto op_simd_load_store_multiple_structure;
    case AVZ_NATIVE_OP_SIMD_COMPARE_EQUAL_VECTOR: goto op_simd_compare_equal_vector;
    case AVZ_NATIVE_OP_SIMD_COUNT_SET_BITS: goto op_simd_count_set_bits;
    case AVZ_NATIVE_OP_SIMD_COUNT_LEADING_ZEROS: goto op_simd_count_leading_zeros;
    case AVZ_NATIVE_OP_SIMD_INSERT_GENERAL_TO_ELEMENT: goto op_simd_insert_general_to_element;
    case AVZ_NATIVE_OP_SIMD_INSERT_VECTOR_ELEMENT: goto op_simd_insert_vector_element;
    case AVZ_NATIVE_OP_SIMD_TABLE_LOOKUP: goto op_simd_table_lookup;
    case AVZ_NATIVE_OP_SIMD_EXTRACT_VECTOR: goto op_simd_extract_vector;
    case AVZ_NATIVE_OP_SIMD_INTEGER_NEGATE: goto op_simd_integer_negate;
    case AVZ_NATIVE_OP_SIMD_REVERSE_ELEMENTS: goto op_simd_reverse_elements;
    case AVZ_NATIVE_OP_SIMD_ORR_VECTOR: goto op_simd_orr_vector;
    case AVZ_NATIVE_OP_SIMD_MOVI_ZERO: goto op_simd_movi_zero;
    case AVZ_NATIVE_OP_SIMD_MOVI_BYTE: goto op_simd_movi_byte;
    case AVZ_NATIVE_OP_SIMD_MOVI_WORD_IMMEDIATE: goto op_simd_movi_word_immediate;
    case AVZ_NATIVE_OP_SIMD_MVNI_IMMEDIATE: goto op_simd_mvni_immediate;
    case AVZ_NATIVE_OP_SIMD_MOVI_D_IMMEDIATE: goto op_simd_movi_d_immediate;
    default: goto op_generic;
    }

op_nop:
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_halt:
    cpu.pc += 4;
    cpu.halted = 1;
    result.steps++;
    AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_HALTED);

op_adr: {
    uint64_t current_pc = cpu.pc;
    uint64_t base = (instruction->flags & 1) ? (current_pc & ~UINT64_C(0xfff)) : current_pc;
    write_register(
        &cpu,
        instruction->rd,
        add_signed_offset(base, instruction->immediate)
    );
    cpu.pc = current_pc + 4;
    AVZ_THREADED_STEP();
}

op_cbz: {
    uint64_t current_pc = cpu.pc;
    uint64_t value = instruction->bits == 64
        ? read_register(&cpu, instruction->rt)
        : (read_register(&cpu, instruction->rt) & UINT64_C(0xffffffff));
    int branch_non_zero = (instruction->flags & 1) != 0;
    cpu.pc = ((value != 0) == branch_non_zero)
        ? add_signed_offset(current_pc, instruction->immediate)
        : current_pc + 4;
    AVZ_THREADED_STEP();
}

op_tbz: {
    uint64_t current_pc = cpu.pc;
    int bit_set = ((read_register(&cpu, instruction->rt) >> instruction->shift_amount) & 1) != 0;
    int branch_non_zero = (instruction->flags & 1) != 0;
    cpu.pc = (bit_set == branch_non_zero)
        ? add_signed_offset(current_pc, instruction->immediate)
        : current_pc + 4;
    AVZ_THREADED_STEP();
}

op_bcond: {
    uint64_t current_pc = cpu.pc;
    cpu.pc = condition_holds(instruction->condition, cpu.pstate)
        ? add_signed_offset(current_pc, instruction->immediate)
        : current_pc + 4;
    AVZ_THREADED_STEP();
}

op_add_sub_immediate: {
    /* Cached preparation proves ordinary-register, non-flag arithmetic and
     * precomputes the signed addend. Public/raw decoded instructions retain
     * width=0 and continue through the general semantics below. */
    if (block_cache != NULL && (instruction->width & AVZ_PREPARED_ARITHMETIC)) {
        uint64_t value = cpu.x[instruction->rn] + (uint64_t)instruction->immediate2;
        cpu.x[instruction->rd] = (instruction->width & 1) ? (uint32_t)value : value;
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
    unsigned bits = instruction->bits;
    int subtract = (instruction->flags & 1) != 0;
    int set_flags = (instruction->flags & 2) != 0;
    uint64_t lhs = masked_operand(read_base_register(&cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand((uint64_t)instruction->immediate, bits);
    uint64_t value = 0;
    uint64_t flags = 0;
    if (bits == 32 || bits == 64) {
        value = masked_operand(subtract ? lhs - rhs : lhs + rhs, bits);
        if (set_flags) {
            /* Operands and result are already narrowed to the decoded width. */
            uint64_t sign = UINT64_C(1) << (bits - 1);
            uint64_t overflow = (lhs ^ value) &
                (subtract ? lhs ^ rhs : ~(lhs ^ rhs));
            flags = ((value & sign) ? UINT64_C(0x80000000) : 0) |
                (value == 0 ? UINT64_C(0x40000000) : 0) |
                ((subtract ? lhs >= rhs : value < lhs) ? UINT64_C(0x20000000) : 0) |
                ((overflow & sign) ? UINT64_C(0x10000000) : 0);
        }
    } else {
        if (subtract) {
            rhs = (~rhs) & mask_for_bits(bits);
        }
        flags = add_with_carry_nzcv(lhs, rhs, subtract ? 1 : 0, bits, &value);
    }
    if (set_flags) {
        cpu.pstate = (cpu.pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
        write_register(&cpu, instruction->rd, value);
    } else {
        write_base_register(&cpu, instruction->rd, value);
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_move_wide: {
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t imm = (uint64_t)instruction->immediate;
    uint64_t value = 0;
    switch (instruction->flags) {
    case 0:
        value = (~imm) & mask;
        break;
    case 2:
        value = imm & mask;
        break;
    case 3: {
        uint64_t field_mask = (UINT64_C(0xffff) << instruction->shift_amount) & mask;
        value = (read_register(&cpu, instruction->rd) & ~field_mask) | (imm & field_mask);
        value &= mask;
        break;
    }
    default:
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    write_register(&cpu, instruction->rd, value);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_add_sub_shifted_register: {
    /* Plain LSL and non-flag arithmetic need only one narrowing step. */
    if (instruction->flags < 2 && !instruction->shift_type &&
        instruction->rn < 31 && instruction->rm < 31 && instruction->rd < 31) {
        uint64_t a = cpu.x[instruction->rn];
        uint64_t b = cpu.x[instruction->rm] << instruction->shift_amount;
        uint64_t out = instruction->flags ? a - b : a + b;
        cpu.x[instruction->rd] = instruction->bits == 32 ? (uint32_t)out : out;
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(&cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(read_register(&cpu, instruction->rm), bits);
    uint64_t value = 0;
    switch (instruction->shift_type) {
    case 0:
        rhs = (rhs << instruction->shift_amount) & mask;
        break;
    case 1:
        rhs >>= instruction->shift_amount;
        break;
    case 2:
        if (instruction->shift_amount > 0) {
            rhs = bits == 64
                ? (uint64_t)(((int64_t)rhs) >> instruction->shift_amount)
                : (uint64_t)(((int32_t)(uint32_t)rhs) >> instruction->shift_amount);
        }
        rhs &= mask;
        break;
    default:
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    int subtract = (instruction->flags & 1) != 0;
    int set_flags = (instruction->flags & 2) != 0;
    if (set_flags) {
        if (subtract) {
            rhs = (~rhs) & mask;
        }
        uint64_t flags = add_with_carry_nzcv(lhs, rhs, subtract ? 1 : 0, bits, &value);
        cpu.pstate = (cpu.pstate & ~UINT64_C(0xf0000000)) | (flags & UINT64_C(0xf0000000));
    } else {
        value = (subtract ? lhs - rhs : lhs + rhs) & mask;
    }
    write_register(&cpu, instruction->rd, value);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_branch: {
    uint64_t current_pc = cpu.pc;
    if ((instruction->flags & 1) != 0) {
        cpu.x[30] = current_pc + 4;
    }
    cpu.pc = add_signed_offset(current_pc, instruction->immediate);
    AVZ_THREADED_STEP();
}

op_register_branch: {
    uint64_t target = read_register(&cpu, instruction->rn);
    if ((instruction->flags & 1) != 0) {
        cpu.x[30] = cpu.pc + 4;
    }
    cpu.pc = target;
    AVZ_THREADED_STEP();
}

op_conditional_select: {
    unsigned bits = instruction->bits;
    uint64_t value;
    uint8_t operation = instruction->flags & 3u;
    int invert_or_negate = (instruction->flags & 4u) != 0u;
    if (condition_holds(instruction->condition, cpu.pstate)) {
        value = read_register(&cpu, instruction->rn);
    } else {
        uint64_t fallback = read_register(&cpu, instruction->rm);
        if (operation == 0u) {
            value = invert_or_negate ? ~fallback : fallback;
        } else if (operation == 1u) {
            value = invert_or_negate ? (UINT64_C(0) - fallback) : (fallback + 1u);
        } else {
            result.unsupported_instruction = instruction->raw;
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
        }
    }
    write_register(&cpu, instruction->rd, masked_operand(value, bits));
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_bitfield_move: {
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint8_t opcode = instruction->flags & 3u;
    uint8_t immr = instruction->shift_amount;
    uint8_t imms = instruction->condition;
    uint64_t source = masked_operand(read_register(&cpu, instruction->rn), bits);
    uint64_t rotated = rotate_right_width(source, immr, bits);
    uint64_t write_mask = (uint64_t)instruction->immediate & mask;
    uint64_t top_mask = (uint64_t)instruction->immediate2 & mask;
    uint64_t value;
    if (opcode == 0u) {
        uint64_t sign_bit = (source >> (imms & (bits - 1u))) & 1u;
        value = ((sign_bit ? mask : 0u) & ~top_mask) |
            ((rotated & write_mask) & top_mask);
    } else if (opcode == 1u) {
        uint64_t insert_value = 0;
        uint64_t insert_mask = 0;
        bitfield_insert(source, immr, imms, bits, &insert_value, &insert_mask);
        value = (read_register(&cpu, instruction->rd) & ~insert_mask & mask) |
            (insert_value & insert_mask);
    } else if (opcode == 2u) {
        value = (rotated & write_mask) & top_mask;
    } else {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    write_register(&cpu, instruction->rd, value & mask);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_data_processing_one_source: {
    unsigned bits = instruction->bits;
    uint64_t source = masked_operand(read_register(&cpu, instruction->rn), bits);
    uint64_t value;
    switch (instruction->flags) {
    case 0x00: value = reverse_bits_width(source, bits); break;
    case 0x01: value = reverse_bytes_group(source, 2, bits); break;
    case 0x02: value = reverse_bytes_group(source, 4, bits); break;
    case 0x03:
        if (bits != 64u) {
            result.unsupported_instruction = instruction->raw;
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
        }
        value = reverse_bytes_group(source, 8, bits);
        break;
    case 0x04: value = count_leading_zeros_width(source, bits); break;
    case 0x05: value = count_leading_sign_bits_width(source, bits); break;
    default:
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    write_register(&cpu, instruction->rd, value);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_data_processing_two_source: {
    unsigned bits = instruction->bits;
    uint64_t source = read_register(&cpu, instruction->rn);
    uint64_t rhs = read_register(&cpu, instruction->rm);
    uint64_t value = 0;
    switch (instruction->flags) {
    case 0x02:
        source = masked_operand(source, bits);
        rhs = masked_operand(rhs, bits);
        value = rhs == 0 ? 0 : source / rhs;
        break;
    case 0x03:
        value = signed_divide_width(source, rhs, bits);
        break;
    case 0x08:
        value = shifted_register_value(
            source,
            0,
            (uint8_t)(rhs & (bits - 1u)),
            bits
        );
        break;
    case 0x09:
        value = shifted_register_value(
            source,
            1,
            (uint8_t)(rhs & (bits - 1u)),
            bits
        );
        break;
    case 0x0a:
        value = shifted_register_value(
            source,
            2,
            (uint8_t)(rhs & (bits - 1u)),
            bits
        );
        break;
    case 0x0b:
        value = rotate_right_width(
            source,
            (unsigned)(rhs & (bits - 1u)),
            bits
        );
        break;
    case 0x10 ... 0x17: {
        unsigned byte_count = 1u << (instruction->flags & 3u);
        uint32_t polynomial = instruction->flags >= 0x14
            ? UINT32_C(0x82f63b78)
            : UINT32_C(0xedb88320);
        value = crc32_update((uint32_t)source, rhs, byte_count, polynomial);
        bits = 32;
        break;
    }
    default:
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    write_register(&cpu, instruction->rd, masked_operand(value, bits));
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_load_literal: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (instruction->flags == 3u) {
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
    uint64_t address = add_signed_offset(cpu.pc, instruction->immediate);
    uint64_t value = 0;
    int memory_dispatch = avz_native_dispatch_memory_read(
            read_memory,
            uses_fast_memory_context,
            memory_context,
            address,
            instruction->width,
            &value
        );
    if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_FAILED) {
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
    }
    if (instruction->flags == 2u) {
        value = sign_extend_loaded(value, 32);
    }
    write_register(&cpu, instruction->rt, value);
    cpu.pc += 4;
    if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_HOT_RAM) {
        AVZ_THREADED_STEP();
    }
    goto callback_step;
}

op_simd_fp_load_literal: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t address = add_signed_offset(cpu.pc, instruction->immediate);
    AVZNativeVectorRegister value;
    if (!read_simd_fp_register_memory(
            read_memory,
            uses_fast_memory_context,
            memory_context,
            address,
            instruction->width,
            &value
        )) {
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
    }
    cpu.v[instruction->rt] = value;
    cpu.pc += 4;
    goto callback_step;
}

op_conditional_compare: {
    unsigned bits = instruction->bits;
    uint64_t flags;
    if (condition_holds(instruction->condition, cpu.pstate)) {
        uint64_t lhs = masked_operand(read_register(&cpu, instruction->rn), bits);
        uint64_t rhs = instruction->kind == AVZ_NATIVE_OP_CONDITIONAL_COMPARE_REGISTER
            ? masked_operand(read_register(&cpu, instruction->rm), bits)
            : masked_operand((uint64_t)instruction->immediate, bits);
        uint64_t arithmetic_result = 0;
        int subtract = (instruction->flags & 1u) != 0u;
        if (subtract) {
            rhs = (~rhs) & mask_for_bits(bits);
        }
        flags = add_with_carry_nzcv(
            lhs, rhs, subtract, bits, &arithmetic_result
        );
    } else {
        flags = instruction->kind == AVZ_NATIVE_OP_CONDITIONAL_COMPARE_REGISTER
            ? (uint64_t)instruction->immediate
            : (uint64_t)instruction->immediate2;
    }
    cpu.pstate = (cpu.pstate & ~UINT64_C(0xf0000000)) |
        (flags & UINT64_C(0xf0000000));
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_add_sub_extended_register: {
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_base_register(&cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(
        extended_register_value(
            read_register(&cpu, instruction->rm), instruction->condition
        ) << instruction->shift_amount,
        bits
    );
    uint64_t arithmetic_result;
    int subtract = (instruction->flags & 1u) != 0u;
    int set_flags = (instruction->flags & 2u) != 0u;
    if (subtract) {
        rhs = (~rhs) & mask;
    }
    uint64_t flags = add_with_carry_nzcv(
        lhs, rhs, subtract, bits, &arithmetic_result
    );
    if (set_flags) {
        cpu.pstate = (cpu.pstate & ~UINT64_C(0xf0000000)) |
            (flags & UINT64_C(0xf0000000));
        write_register(&cpu, instruction->rd, arithmetic_result);
    } else {
        write_base_register(&cpu, instruction->rd, arithmetic_result);
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_add_sub_carry: {
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(&cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(read_register(&cpu, instruction->rm), bits);
    uint64_t arithmetic_result;
    int subtract = (instruction->flags & 1u) != 0u;
    int set_flags = (instruction->flags & 2u) != 0u;
    int carry_in = (cpu.pstate & UINT64_C(0x20000000)) != 0u;
    if (subtract) {
        rhs = (~rhs) & mask;
    }
    uint64_t flags = add_with_carry_nzcv(
        lhs, rhs, carry_in, bits, &arithmetic_result
    );
    if (set_flags) {
        cpu.pstate = (cpu.pstate & ~UINT64_C(0xf0000000)) |
            (flags & UINT64_C(0xf0000000));
    }
    write_register(&cpu, instruction->rd, arithmetic_result);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_multiply_add_subtract: {
    unsigned bits = instruction->bits;
    uint64_t lhs = masked_operand(read_register(&cpu, instruction->rn), bits);
    uint64_t rhs = masked_operand(read_register(&cpu, instruction->rm), bits);
    uint64_t addend = masked_operand(read_register(&cpu, instruction->rt), bits);
    uint64_t product = (lhs * rhs) & mask_for_bits(bits);
    uint64_t value = (instruction->flags & 1u) != 0u
        ? addend - product : addend + product;
    write_register(&cpu, instruction->rd, masked_operand(value, bits));
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_signed_multiply_long_add_subtract: {
    int64_t lhs = (int64_t)(int32_t)(uint32_t)read_register(&cpu, instruction->rn);
    int64_t rhs = (int64_t)(int32_t)(uint32_t)read_register(&cpu, instruction->rm);
    uint64_t addend = read_register(&cpu, instruction->rt);
    uint64_t product = (uint64_t)(lhs * rhs);
    write_register(&cpu, instruction->rd, (instruction->flags & 1u) != 0u
        ? addend - product : addend + product);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_unsigned_multiply_long_add_subtract: {
    uint64_t lhs = read_register(&cpu, instruction->rn) & UINT64_C(0xffffffff);
    uint64_t rhs = read_register(&cpu, instruction->rm) & UINT64_C(0xffffffff);
    uint64_t addend = read_register(&cpu, instruction->rt);
    uint64_t product = lhs * rhs;
    write_register(&cpu, instruction->rd, (instruction->flags & 1u) != 0u
        ? addend - product : addend + product);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_signed_multiply_high: {
    __int128 product = (__int128)(int64_t)read_register(&cpu, instruction->rn) *
        (__int128)(int64_t)read_register(&cpu, instruction->rm);
    write_register(&cpu, instruction->rd, (uint64_t)(product >> 64));
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_unsigned_multiply_high: {
    unsigned __int128 product =
        (unsigned __int128)read_register(&cpu, instruction->rn) *
        (unsigned __int128)read_register(&cpu, instruction->rm);
    write_register(&cpu, instruction->rd, (uint64_t)(product >> 64));
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_system_register_read: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t value = 0;
    uint16_t key = decoded_system_register_key(instruction->raw);
    int use_local_system_registers =
        read_system_register == NULL ||
        read_system_register == avz_native_fast_read_system_register;
    switch ((use_local_system_registers || (cpu.local_el0_registers &&
        avz_native_is_local_el0_register(key))) ? key : UINT16_MAX) {
    case (3u << 14) | (0u << 11) | (4u << 7) | (2u << 3) | 2u:
        value = cpu.pstate & UINT64_C(0xc);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 0u:
        value = cpu.pstate & UINT64_C(0xf0000000);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 1u:
        value = cpu.pstate & UINT64_C(0x3c0);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 0u:
        value = cpu.fpcr;
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 1u:
        value = avz_native_cpu_fpsr(&cpu);
        break;
    default:
        if (read_system_register == NULL ||
            !read_system_register(
                memory_context,
                instruction->raw,
                cpu.pc,
                cpu.pstate,
                cpu.sp,
                &value
            )) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        break;
    }
    write_register(&cpu, instruction->rt, value);
    cpu.pc += 4;
    goto callback_step;
}

op_system_register_write: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t value = read_register(&cpu, instruction->rt);
    uint16_t key = decoded_system_register_key(instruction->raw);
    int use_local_system_registers =
        write_system_register == NULL ||
        write_system_register == avz_native_fast_write_system_register;
    switch ((use_local_system_registers || (cpu.local_el0_registers &&
        avz_native_is_local_el0_register(key))) ? key : UINT16_MAX) {
    case (3u << 14) | (0u << 11) | (4u << 7) | (2u << 3) | 2u:
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 0u:
        cpu.pstate =
            (cpu.pstate & ~UINT64_C(0xf0000000)) |
            (value & UINT64_C(0xf0000000));
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (2u << 3) | 1u:
        cpu.pstate =
            (cpu.pstate & ~UINT64_C(0x3c0)) |
            (value & UINT64_C(0x3c0));
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 0u:
        avz_native_cpu_write_fpcr(&cpu, value);
        break;
    case (3u << 14) | (3u << 11) | (4u << 7) | (4u << 3) | 1u:
        avz_native_cpu_write_fpsr(&cpu, value);
        break;
    default:
        if (write_system_register == NULL ||
            !write_system_register(
                memory_context,
                instruction->raw,
                cpu.pc,
                value,
                &cpu.pstate,
                &cpu.sp
            )) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        break;
    }
    cpu.pc += 4;
    goto callback_step;
}

op_barrier:
    atomic_thread_fence(memory_order_seq_cst);
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_clear_exclusive:
    if (cpu.atomic_instruction != NULL) {
        AVZ_PRESERVE_CALLBACK_INSTRUCTION();
        int atomic_result = cpu.atomic_instruction(
            cpu.atomic_instruction_context, instruction, &cpu);
        if (atomic_result != 1) {
            result.unsupported_instruction = instruction->raw;
            AVZ_THREADED_FINISH(atomic_result == 0
                ? AVZ_NATIVE_STATUS_OUTSIDE_BLOCK : AVZ_NATIVE_STATUS_UNSUPPORTED);
        }
        goto callback_step;
    }
    clear_exclusive_reservation(&cpu);
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_system_instruction:
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (execute_system_instruction == 0 ||
        !execute_system_instruction(
            memory_context,
            instruction->raw,
            read_register(&cpu, instruction->rt)
        )) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    cpu.pc += 4;
    goto callback_step;

op_exception_return:
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (exception_return == 0 ||
        !exception_return(memory_context, &cpu.pstate, &cpu.sp, &cpu.pc)) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    goto callback_step;

op_pstate_immediate:
    if (instruction->flags == 0x6u) {
        cpu.pstate |= (uint64_t)instruction->immediate;
    } else {
        cpu.pstate &= ~(uint64_t)instruction->immediate;
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_synchronous_exception:
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (synchronous_exception == 0 ||
        !synchronous_exception(
            memory_context,
            instruction->raw,
            cpu.x,
            &cpu.pstate,
            &cpu.sp,
            &cpu.pc
        )) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    clear_exclusive_reservation(&cpu);
    goto callback_step;

op_wait:
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (wait == 0) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    {
        int wait_status = wait(memory_context, instruction->raw, &cpu.pc);
        if (wait_status == AVZ_NATIVE_WAIT_UNSUPPORTED) {
            result.unsupported_instruction = instruction->raw;
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
        }
        if (wait_status == AVZ_NATIVE_WAIT_YIELD) {
            result.steps++;
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_YIELDED);
        }
    }
    goto callback_step;

op_simd_move_vector_element_to_general:
    write_register(
        &cpu,
        instruction->rd,
        vector_element_to_general(&cpu, instruction)
    );
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_sha256:
    if (!execute_simd_sha256(&cpu, instruction)) goto op_generic;
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_halving_add_subtract:
    if (!execute_simd_halving_add_subtract(&cpu, instruction)) goto op_generic;
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_saturating_multiply_high:
    if (!execute_simd_saturating_multiply_high(&cpu, instruction)) goto op_generic;
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_multiply_long:
    if (execute_simd_polynomial_multiply(&cpu, instruction)) {
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_multiply_long_neon(&cpu, instruction)) {
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
#endif
    goto op_generic;

op_simd_narrow_high:
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_narrow_high_neon(&cpu, instruction)) {
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
#endif
    goto op_generic;

op_simd_bitwise_not:
    cpu.v[instruction->rd] = (AVZNativeVectorRegister){
        ~cpu.v[instruction->rn].low,
        (instruction->flags & 1u) != 0u
            ? ~cpu.v[instruction->rn].high
            : 0
    };
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_saturating_add_subtract:
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_saturating_add_subtract_neon(&cpu, instruction)) {
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
#endif
    if (!execute_simd_saturating_add_subtract_portable(&cpu, instruction)) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_shift_left_immediate:
    if (!execute_simd_shift_left_immediate_portable(&cpu, instruction)) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_shift_right_immediate:
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (execute_simd_shift_right_immediate_neon(&cpu, instruction)) {
        cpu.pc += 4;
        AVZ_THREADED_STEP();
    }
#endif
    if (!execute_simd_shift_right_immediate_portable(&cpu, instruction)) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_load_store_multiple_structure:
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (try_execute_simd_multiple_structure_bulk(
            &cpu,
            instruction,
            read_memory,
            write_memory,
            memory_context
        )) {
        goto callback_step;
    }
    goto op_generic;

op_logical_shifted_register: {
    unsigned bits = instruction->bits;
    uint64_t mask = bits == 32 ? UINT32_MAX : UINT64_MAX;
    uint64_t lhs = read_register(&cpu, instruction->rn) & mask;
    uint64_t rhs = read_register(&cpu, instruction->rm);
    if (instruction->shift_type == 0)
        rhs = (rhs << instruction->shift_amount) & mask;
    else
        rhs = shifted_register_value(rhs, instruction->shift_type, instruction->shift_amount, bits);
    uint8_t opcode = instruction->flags & 3;
    if ((instruction->flags & 4) != 0) {
        rhs = (~rhs) & mask;
    }

    uint64_t value = 0;
    switch (opcode) {
    case 0:
        value = lhs & rhs;
        break;
    case 1:
        value = lhs | rhs;
        break;
    case 2:
        value = lhs ^ rhs;
        break;
    case 3:
        value = lhs & rhs;
        cpu.pstate &= ~UINT64_C(0xf0000000);
        if ((value & sign_bit_for_bits(bits)) != 0) {
            cpu.pstate |= UINT64_C(0x80000000);
        }
        if (value == 0) {
            cpu.pstate |= UINT64_C(0x40000000);
        }
        break;
    default:
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }

    write_register(&cpu, instruction->rd, value & mask);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_extract_register: {
    unsigned bits = instruction->bits;
    unsigned lsb = instruction->shift_amount;
    uint64_t low = read_register(&cpu, instruction->rm);
    uint64_t high = read_register(&cpu, instruction->rn);
    /* Shift the high word in 64 bits so a zero 32-bit shift is defined. */
    uint64_t value = bits == 32
        ? (uint32_t)((high << (32 - lsb)) | ((uint32_t)low >> lsb))
        : (lsb ? (high << (64 - lsb)) | (low >> lsb) : low);
    write_register(&cpu, instruction->rd, value);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_logical_immediate: {
    unsigned bits = instruction->bits;
    uint64_t mask = mask_for_bits(bits);
    uint64_t lhs = masked_operand(read_register(&cpu, instruction->rn), bits);
    uint64_t immediate = ((uint64_t)instruction->immediate) & mask;
    uint8_t opcode = instruction->flags & 3;
    uint64_t value = 0;
    switch (opcode) {
    case 0:
        value = lhs & immediate;
        break;
    case 1:
        value = lhs | immediate;
        break;
    case 2:
        value = lhs ^ immediate;
        break;
    case 3:
        value = lhs & immediate;
        cpu.pstate &= ~UINT64_C(0xf0000000);
        if ((value & sign_bit_for_bits(bits)) != 0) {
            cpu.pstate |= UINT64_C(0x80000000);
        }
        if (value == 0) {
            cpu.pstate |= UINT64_C(0x40000000);
        }
        break;
    default:
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    if (opcode == 3) {
        write_register(&cpu, instruction->rd, value & mask);
    } else {
        write_base_register(&cpu, instruction->rd, value & mask);
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_load_store_register_offset: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t offset = extended_register_value(
        read_register(&cpu, instruction->rm),
        instruction->condition
    ) << instruction->shift_amount;
    uint64_t address = read_base_register(&cpu, instruction->rn) + offset;
    uint64_t value = 0;
    int memory_dispatch = AVZ_NATIVE_MEMORY_DISPATCH_CALLBACK_REQUIRED;
    if ((instruction->flags & 1u) != 0u) {
        memory_dispatch = avz_native_dispatch_memory_read(
                read_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                &value
            );
        if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_FAILED) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        if ((instruction->flags & 2u) != 0u) {
            value = sign_extend_loaded(value, instruction->bits);
            if ((instruction->flags & 4u) != 0u) {
                value &= UINT64_C(0xffffffff);
            }
        }
        write_register(&cpu, instruction->rt, value);
    } else {
        value = read_register(&cpu, instruction->rt) &
            mask_for_bits(instruction->bits);
        if (!avz_native_dispatch_memory_write(
                write_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                value
            )) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        clear_exclusive_reservation(&cpu);
    }
    cpu.pc += 4;
    if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_HOT_RAM) {
        AVZ_THREADED_STEP();
    }
    goto callback_step;
}

op_load_acquire_store_release: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t address = read_base_register(&cpu, instruction->rn);
    uint64_t value = 0;
    int memory_dispatch = AVZ_NATIVE_MEMORY_DISPATCH_CALLBACK_REQUIRED;
    if ((instruction->flags & 1) != 0) {
        memory_dispatch = avz_native_dispatch_memory_read(
                read_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                &value
            );
        if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_FAILED) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        atomic_thread_fence(memory_order_acquire);
        write_register(&cpu, instruction->rt, value);
    } else {
        atomic_thread_fence(memory_order_release);
        if (!avz_native_dispatch_memory_write(
                write_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                read_register(&cpu, instruction->rt) &
                    mask_for_bits(instruction->bits)
            )) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        clear_exclusive_reservation(&cpu);
    }
    cpu.pc += 4;
    if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_HOT_RAM) {
        AVZ_THREADED_STEP();
    }
    goto callback_step;
}

op_lse_atomic: {
    if (cpu.atomic_instruction != NULL) {
        AVZ_PRESERVE_CALLBACK_INSTRUCTION();
        int atomic_result = cpu.atomic_instruction(
            cpu.atomic_instruction_context, instruction, &cpu);
        if (atomic_result != 1) {
            result.unsupported_instruction = instruction->raw;
            AVZ_THREADED_FINISH(atomic_result == 0
                ? AVZ_NATIVE_STATUS_OUTSIDE_BLOCK : AVZ_NATIVE_STATUS_UNSUPPORTED);
        }
        goto callback_step;
    }

    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (!execute_lse_atomic(
            instruction, &cpu, uses_fast_memory_context, memory_context)) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    cpu.pc += 4;
    goto callback_step;
}

op_load_store_exclusive: {
    if (cpu.atomic_instruction != NULL) {
        AVZ_PRESERVE_CALLBACK_INSTRUCTION();
        int atomic_result = cpu.atomic_instruction(
            cpu.atomic_instruction_context, instruction, &cpu);
        if (atomic_result != 1) {
            result.unsupported_instruction = instruction->raw;
            AVZ_THREADED_FINISH(atomic_result == 0
                ? AVZ_NATIVE_STATUS_OUTSIDE_BLOCK : AVZ_NATIVE_STATUS_UNSUPPORTED);
        }
        goto callback_step;
    }

    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t address = read_base_register(&cpu, instruction->rn);
    uint64_t value = 0;
    if ((instruction->flags & 1) != 0) {
        if (uses_fast_memory_context) {
            if (!avz_native_fast_memory_exclusive_read(
                    memory_context,
                    address,
                    instruction->width,
                    &value,
                    &cpu.exclusive_generation
                )) {
                AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
            }
        } else if (read_memory == NULL ||
                   !read_memory(
                       memory_context,
                       address,
                       instruction->width,
                       &value
                   )) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        if ((instruction->flags & 2u) != 0u) {
            atomic_thread_fence(memory_order_acquire);
        }
        write_register(
            &cpu,
            instruction->rt,
            value & mask_for_bits(instruction->bits)
        );
        cpu.exclusive_address = address;
        cpu.exclusive_size = instruction->width;
        cpu.exclusive_valid = 1;
    } else {
        if ((instruction->flags & 2u) != 0u) {
            atomic_thread_fence(memory_order_release);
        }
        int reservation_matches = cpu.exclusive_valid != 0 &&
            cpu.exclusive_address == address &&
            cpu.exclusive_size == instruction->width;
        if (reservation_matches) {
            uint64_t store_value = read_register(&cpu, instruction->rt) &
                mask_for_bits(instruction->bits);
            if (uses_fast_memory_context) {
                int exclusive_result = avz_native_fast_memory_exclusive_write(
                    memory_context,
                    address,
                    instruction->width,
                    store_value,
                    cpu.exclusive_generation
                );
                if (exclusive_result < 0) {
                    AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
                }
                reservation_matches = exclusive_result;
            } else if (write_memory == NULL ||
                       !write_memory(
                           memory_context,
                           address,
                           instruction->width,
                           store_value
                       )) {
                AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
            }
        }
        write_register(&cpu, instruction->rd, reservation_matches ? 0 : 1);
        clear_exclusive_reservation(&cpu);
    }
    cpu.pc += 4;
    goto callback_step;
}

op_load_store_unsigned_immediate: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t address = read_base_register(&cpu, instruction->rn) +
        (uint64_t)instruction->immediate;
    uint64_t value = 0;
    int memory_dispatch = AVZ_NATIVE_MEMORY_DISPATCH_CALLBACK_REQUIRED;
    if ((instruction->flags & 1u) != 0u) {
        memory_dispatch = avz_native_dispatch_memory_read(
                read_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                &value
            );
        if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_FAILED) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        if ((instruction->flags & 2u) != 0u) {
            value = sign_extend_loaded(value, instruction->bits);
            if ((instruction->flags & 4u) != 0u) {
                value &= UINT64_C(0xffffffff);
            }
        }
        write_register(&cpu, instruction->rt, value);
    } else {
        value = read_register(&cpu, instruction->rt) &
            mask_for_bits(instruction->bits);
        if (!avz_native_dispatch_memory_write(
                write_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                value
            )) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        clear_exclusive_reservation(&cpu);
    }
    cpu.pc += 4;
    if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_HOT_RAM) {
        AVZ_THREADED_STEP();
    }
    goto callback_step;
}

op_simd_compare_equal_vector: {
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1) != 0 ? 128 : 64;
    unsigned comparison = instruction->flags >> 1;
    uint64_t lane_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister vector_result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t lhs = read_vector_element(&cpu, instruction->rn, lane, element_bits);
        uint64_t rhs = read_vector_element(&cpu, instruction->rm, lane, element_bits);
        int matches;
        switch (comparison) {
        case 0:
            matches = lhs == rhs;
            break;
        case 1:
            matches = (lhs & rhs) != 0;
            break;
        case 2:
            matches = lhs > rhs;
            break;
        case 3:
            matches = lhs >= rhs;
            break;
        case 4:
            matches = lhs == 0;
            break;
        case 5:
            matches = (int64_t)sign_extend_vector_element(
                &cpu, instruction->rn, lane, element_bits
            ) > 0;
            break;
        case 6:
            matches = (int64_t)sign_extend_vector_element(
                &cpu, instruction->rn, lane, element_bits
            ) >= 0;
            break;
        case 7:
            matches = (int64_t)sign_extend_vector_element(
                &cpu, instruction->rn, lane, element_bits
            ) < 0;
            break;
        case 8:
            matches = (int64_t)sign_extend_vector_element(
                &cpu, instruction->rn, lane, element_bits
            ) <= 0;
            break;
        case 9:
            matches = (int64_t)sign_extend_vector_element(
                &cpu, instruction->rn, lane, element_bits
            ) > (int64_t)sign_extend_vector_element(
                &cpu, instruction->rm, lane, element_bits
            );
            break;
        case 10:
            matches = (int64_t)sign_extend_vector_element(
                &cpu, instruction->rn, lane, element_bits
            ) >= (int64_t)sign_extend_vector_element(
                &cpu, instruction->rm, lane, element_bits
            );
            break;
        default:
            result.unsupported_instruction = instruction->raw;
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
        }
        write_vector_element(&vector_result, lane, element_bits, matches ? lane_mask : 0);
    }
    cpu.v[instruction->rd] = vector_result;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_count_set_bits: {
    unsigned vector_bits = (instruction->flags & 1) != 0 ? 128 : 64;
    AVZNativeVectorRegister vector_result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / 8u; lane++) {
        uint8_t byte = (uint8_t)read_vector_element(&cpu, instruction->rn, lane, 8);
        write_vector_element(&vector_result, lane, 8, popcount_u8(byte));
    }
    cpu.v[instruction->rd] = vector_result;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_count_leading_zeros: {
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
    AVZNativeVectorRegister vector_result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t value = read_vector_element(
            &cpu, instruction->rn, lane, element_bits
        );
        write_vector_element(
            &vector_result, lane, element_bits,
            count_leading_zeros_width(value, element_bits)
        );
    }
    cpu.v[instruction->rd] = vector_result;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_insert_general_to_element: {
    AVZNativeVectorRegister vector = cpu.v[instruction->rd];
    write_vector_element(
        &vector,
        instruction->condition,
        instruction->bits,
        read_register(&cpu, instruction->rn)
    );
    cpu.v[instruction->rd] = vector;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_insert_vector_element: {
    uint64_t value = read_vector_element(
        &cpu,
        instruction->rn,
        instruction->shift_amount,
        instruction->bits
    );
    AVZNativeVectorRegister vector = cpu.v[instruction->rd];
    write_vector_element(
        &vector,
        instruction->condition,
        instruction->bits,
        value
    );
    cpu.v[instruction->rd] = vector;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_table_lookup: {
    unsigned lane_count = (instruction->flags & 1u) != 0u ? 16u : 8u;
    unsigned table_register_count = instruction->condition;
    unsigned table_byte_count = table_register_count * 16u;
    int preserve_destination = (instruction->flags & 2u) != 0u;
    AVZNativeVectorRegister vector_result = {0, 0};
    if (preserve_destination) {
        vector_result.low = cpu.v[instruction->rd].low;
        vector_result.high = lane_count == 16u ? cpu.v[instruction->rd].high : 0;
    }

    for (unsigned lane = 0; lane < lane_count; lane++) {
        uint64_t index = read_vector_element(&cpu, instruction->rm, lane, 8u);
        uint64_t byte = 0;
        if (index < table_byte_count) {
            unsigned table_register_offset = (unsigned)(index >> 4);
            unsigned table_lane = (unsigned)(index & 0xfu);
            unsigned source_register =
                (instruction->rn + table_register_offset) & 0x1fu;
            byte = read_vector_element(
                &cpu, source_register, table_lane, 8u
            );
        } else if (preserve_destination) {
            byte = read_vector_element(&cpu, instruction->rd, lane, 8u);
        }
        write_vector_element(&vector_result, lane, 8u, byte);
    }

    cpu.v[instruction->rd] = vector_result;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_extract_vector: {
    unsigned byte_count = (instruction->flags & 1u) != 0u ? 16u : 8u;
    unsigned byte_offset = instruction->shift_amount;
    AVZNativeVectorRegister first = cpu.v[instruction->rn];
    AVZNativeVectorRegister second = cpu.v[instruction->rm];
    AVZNativeVectorRegister vector_result = {0, 0};

    if (byte_count == 8u) {
        if (byte_offset == 0u) {
            vector_result.low = first.low;
        } else {
            unsigned shift = byte_offset * 8u;
            vector_result.low =
                (first.low >> shift) | (second.low << (64u - shift));
        }
    } else if (byte_offset == 0u) {
        vector_result = first;
    } else if (byte_offset < 8u) {
        unsigned shift = byte_offset * 8u;
        vector_result.low =
            (first.low >> shift) | (first.high << (64u - shift));
        vector_result.high =
            (first.high >> shift) | (second.low << (64u - shift));
    } else if (byte_offset == 8u) {
        vector_result.low = first.high;
        vector_result.high = second.low;
    } else {
        unsigned shift = (byte_offset - 8u) * 8u;
        vector_result.low =
            (first.high >> shift) | (second.low << (64u - shift));
        vector_result.high =
            (second.low >> shift) | (second.high << (64u - shift));
    }

    cpu.v[instruction->rd] = vector_result;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_integer_negate: {
    unsigned element_bits = instruction->bits;
    unsigned vector_bits = (instruction->flags & 2u) != 0u
        ? 64u
        : ((instruction->flags & 1u) != 0u ? 128u : 64u);
    uint64_t lane_mask = mask_for_bits(element_bits);
    AVZNativeVectorRegister vector_result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        uint64_t source = read_vector_element(
            &cpu, instruction->rn, lane, element_bits
        );
        int absolute = (instruction->flags & 4u) != 0u;
        uint64_t value = absolute &&
                (source >> (element_bits - 1u)) == 0u
            ? source
            : (UINT64_C(0) - source) & lane_mask;
        write_vector_element(&vector_result, lane, element_bits, value);
    }
    cpu.v[instruction->rd] = vector_result;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_reverse_elements: {
    unsigned element_bits = instruction->bits;
    unsigned container_bits = instruction->shift_amount;
    unsigned vector_bits = (instruction->flags & 1u) != 0u ? 128u : 64u;
    unsigned elements_per_container = container_bits / element_bits;
    AVZNativeVectorRegister vector_result = {0, 0};
    for (unsigned lane = 0; lane < vector_bits / element_bits; lane++) {
        unsigned container_start =
            (lane / elements_per_container) * elements_per_container;
        unsigned offset = lane % elements_per_container;
        unsigned source_lane =
            container_start + elements_per_container - 1u - offset;
        write_vector_element(
            &vector_result,
            lane,
            element_bits,
            read_vector_element(&cpu, instruction->rn, source_lane, element_bits)
        );
    }
    cpu.v[instruction->rd] = vector_result;
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_orr_vector: {
    if ((instruction->flags >> 1) > 7) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    cpu.v[instruction->rd] = avz_native_simd_logical_value(
        instruction->flags, cpu.v[instruction->rd],
        cpu.v[instruction->rn], cpu.v[instruction->rm]);
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_movi_zero:
    cpu.v[instruction->rd] = (AVZNativeVectorRegister){0, 0};
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_movi_byte: {
    uint64_t byte = (uint64_t)instruction->immediate & UINT64_C(0xff);
    uint64_t repeated = 0;
    for (unsigned lane = 0; lane < 8u; lane++) {
        repeated |= byte << (lane * 8u);
    }
    cpu.v[instruction->rd] = (AVZNativeVectorRegister){
        repeated,
        (instruction->flags & 1u) != 0u ? repeated : 0
    };
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_movi_word_immediate: {
    AVZNativeVectorRegister immediate = duplicate_simd_element(
        (uint64_t)instruction->immediate,
        instruction->bits,
        (instruction->flags & 1u) != 0u
    );
    if ((instruction->flags & 2u) != 0u) {
        cpu.v[instruction->rd].low |= immediate.low;
        if ((instruction->flags & 1u) != 0u) {
            cpu.v[instruction->rd].high |= immediate.high;
        } else {
            cpu.v[instruction->rd].high = 0;
        }
    } else if ((instruction->flags & 4u) != 0u) {
        cpu.v[instruction->rd].low &= ~immediate.low;
        if ((instruction->flags & 1u) != 0u) {
            cpu.v[instruction->rd].high &= ~immediate.high;
        } else {
            cpu.v[instruction->rd].high = 0;
        }
    } else {
        cpu.v[instruction->rd] = immediate;
    }
    cpu.pc += 4;
    AVZ_THREADED_STEP();
}

op_simd_mvni_immediate:
    cpu.v[instruction->rd] = duplicate_simd_element(
        (uint64_t)instruction->immediate,
        instruction->bits,
        (instruction->flags & 1u) != 0u
    );
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_simd_movi_d_immediate:
    cpu.v[instruction->rd] = (AVZNativeVectorRegister){
        (uint64_t)instruction->immediate,
        (instruction->flags & 1u) != 0u
            ? (uint64_t)instruction->immediate
            : 0
    };
    cpu.pc += 4;
    AVZ_THREADED_STEP();

op_load_store_signed_immediate: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t base = read_base_register(&cpu, instruction->rn);
    uint64_t address = add_signed_offset(base, instruction->immediate);
    uint64_t value = 0;
    int memory_dispatch = AVZ_NATIVE_MEMORY_DISPATCH_CALLBACK_REQUIRED;
    if ((instruction->flags & 1u) != 0u) {
        memory_dispatch = avz_native_dispatch_memory_read(
                read_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                &value
            );
        if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_FAILED) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        if ((instruction->flags & 2u) != 0u) {
            value = sign_extend_loaded(value, instruction->bits);
            if ((instruction->flags & 4u) != 0u) {
                value &= UINT64_C(0xffffffff);
            }
        }
        write_register(&cpu, instruction->rt, value);
    } else {
        value = read_register(&cpu, instruction->rt) &
            mask_for_bits(instruction->bits);
        if (!avz_native_dispatch_memory_write(
                write_memory,
                uses_fast_memory_context,
                memory_context,
                address,
                instruction->width,
                value
            )) {
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
        }
        clear_exclusive_reservation(&cpu);
    }
    if ((instruction->flags & 8u) != 0u) {
        write_base_register(
            &cpu,
            instruction->rn,
            add_signed_offset(base, instruction->immediate2)
        );
    }
    cpu.pc += 4;
    if (memory_dispatch == AVZ_NATIVE_MEMORY_DISPATCH_HOT_RAM) {
        AVZ_THREADED_STEP();
    }
    goto callback_step;
}

op_load_store_pair: {
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    uint64_t base = read_base_register(&cpu, instruction->rn);
    uint64_t first_address = add_signed_offset(base, instruction->immediate);
    uint64_t second_address = first_address + instruction->width;
    if ((instruction->flags & 1) != 0) {
        uint64_t first = 0;
        uint64_t second = 0;
        int used_fast_pair = uses_fast_memory_context &&
            avz_native_fast_memory_read_pair(
                memory_context,
                first_address,
                instruction->width,
                &first,
                &second
            );
        if (!used_fast_pair) {
            if (can_access_memory == 0 ||
                !can_access_memory(memory_context, first_address, instruction->width, 0) ||
                !can_access_memory(memory_context, second_address, instruction->width, 0) ||
                read_memory == 0 ||
                !read_memory(memory_context, first_address, instruction->width, &first) ||
                !read_memory(memory_context, second_address, instruction->width, &second)) {
                AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
            }
        }
        if ((instruction->flags & 2) != 0) {
            first = sign_extend_loaded(first, 32);
            second = sign_extend_loaded(second, 32);
        }
        write_register(&cpu, instruction->rt, first);
        write_register(&cpu, instruction->rd, second);
    } else {
        uint64_t first = read_register(&cpu, instruction->rt) & mask_for_bits(instruction->bits);
        uint64_t second = read_register(&cpu, instruction->rd) & mask_for_bits(instruction->bits);
        int used_fast_pair = uses_fast_memory_context &&
            avz_native_fast_memory_write_pair(
                memory_context,
                first_address,
                instruction->width,
                first,
                second
            );
        if (!used_fast_pair) {
            if (can_access_memory == 0 ||
                !can_access_memory(memory_context, first_address, instruction->width, 1) ||
                !can_access_memory(memory_context, second_address, instruction->width, 1) ||
                write_memory == 0 ||
                !write_memory(
                    memory_context,
                    first_address,
                    instruction->width,
                    first
                ) ||
                !write_memory(
                    memory_context,
                    second_address,
                    instruction->width,
                    second
                )) {
                AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
            }
        }
        clear_exclusive_reservation(&cpu);
    }
    if ((instruction->flags & 8) != 0) {
        write_base_register(
            &cpu,
            instruction->rn,
            add_signed_offset(base, instruction->immediate2)
        );
    }
    cpu.pc += 4;
    goto callback_step;
}

op_simd_duplicate_general:
    execute_simd_duplicate_general(&cpu, instruction);
    AVZ_THREADED_STEP();

op_simd_duplicate_vector_element:
    execute_simd_duplicate_vector_element(&cpu, instruction);
    AVZ_THREADED_STEP();

op_simd_load_store_single_structure_lane:
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    if (!execute_simd_load_store_single_structure_lane(
            &cpu, instruction, read_memory, write_memory,
            uses_fast_memory_context, memory_context)) {
        result.unsupported_instruction = instruction->raw;
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_UNSUPPORTED);
    }
    goto callback_step;

op_generic:
    if (block_cache != NULL &&
        (!avz_native_execution_span_is_current(execution_span,
            code_epoch_token, &code_mutation_epoch,
            shared_code_epoch_token, &shared_code_mutation_epoch) ||
         (execution_span == NULL && instruction_pcs == NULL && entry_mutation_epoch !=
            avz_native_block_cache_mutation_epoch(block_cache)))) {
        AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_OUTSIDE_BLOCK);
    }
    AVZ_PRESERVE_CALLBACK_INSTRUCTION();
    result.generic_dispatches++;
    {
        uint64_t checkpoint_pc=cpu.pc;
        int execution_status = execute_decoded_instruction(
        instruction,
        &cpu,
        read_memory,
        write_memory,
        can_access_memory,
        read_system_register,
        write_system_register,
        execute_system_instruction,
        exception_return,
        synchronous_exception,
        wait,
        uses_fast_memory_context,
        memory_context
        );
        if (execution_status == 0) {
            result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
            result.unsupported_instruction = instruction == 0 ? 0 : instruction->raw;
            goto done;
        }
        if (execution_status == AVZ_NATIVE_WAIT_YIELD) {
            result.steps++;
            AVZ_THREADED_FINISH(AVZ_NATIVE_STATUS_YIELDED);
        }
    }
    goto callback_step;

done:
    avz_ace_finish_trace_block(trace_cache, &trace_cursor, ace_stats, result.steps, cpu.pc);
    return result;

#undef AVZ_THREADED_FINISH
#undef AVZ_THREADED_STEP
#undef AVZ_PRESERVE_CALLBACK_INSTRUCTION
#else
    (void)fill_memory;
    uint64_t index64 = first_index;
    uint64_t checkpoint_instruction_pc=cpu.pc;
    size_t boundary_cursor = first_block + 1;
    while (result.steps < max_steps) {
        if (block_cache != NULL &&
            (!avz_native_execution_span_is_current(execution_span,
                code_epoch_token, &code_mutation_epoch,
                shared_code_epoch_token, &shared_code_mutation_epoch) ||
             (execution_span == NULL && instruction_pcs == NULL && entry_mutation_epoch !=
                avz_native_block_cache_mutation_epoch(block_cache)))) {
            break;
        }
        if (cpu.halted) {
            result.status = AVZ_NATIVE_STATUS_HALTED;
            break;
        }
        if (instruction_pcs != NULL) {
            if (index64 >= instruction_count ||
                instruction_pcs[index64] != cpu.pc) {
                result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
                break;
            }
            if (result.mapped_blocks == 0)
                result.mapped_blocks = 1;
            if (block_offsets != NULL &&
                boundary_cursor < fused_block_count &&
                index64 == block_offsets[boundary_cursor]) {
                result.mapped_blocks++;
                boundary_cursor++;
            }
            if (trace_cache && index64 == block_offsets[boundary_cursor - 1]) {
                size_t end = block_offsets[boundary_cursor];
                if (end > instruction_count) end = instruction_count;
                ace_plan = avz_ace_enter_trace_block(trace_cache, &trace_cursor, ace_stats,
                    instructions, index64, end - index64, result.steps, cpu.pc,
                    execution_span, boundary_cursor - 1);
                plan_offset = index64;
            }
        } else {
            if (cpu.pc < base_pc || ((cpu.pc - base_pc) & 3u) != 0u) {
                result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
                break;
            }
            index64 = (cpu.pc - base_pc) >> 2;
            if (index64 >= instruction_count) {
                result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
                break;
            }
        }
        uint64_t token_pc = cpu.pc;
        unsigned fused = 0;
        if (loop_candidate && index64 == 0)
            fused = avz_ace_counted_loop(instructions, instruction_count, max_steps - result.steps,
                                         checkpoint_backedges, &cpu);
        if (fused) ace_stats->loop_iterations += fused / 3;
        else {
            fused = avz_ace_execute_step(ace_plan, index64 - plan_offset, max_steps - result.steps, &cpu);
            if (fused) {
                unsigned step = ace_plan->step_at[index64 - plan_offset] - 1u;
                ++ace_stats->token_counts[ace_plan->steps[step].token];
                token_pc += 4u * (fused - 1);
                if (instruction_pcs) index64 += fused;
            }
        }
        if (fused) {
            ace_stats->token_dispatches++;
            ace_stats->fused_steps += fused;
            result.steps += fused;
            result.fast_path_steps += fused;
            result.fast_path_hits++;
            if (checkpoint_backedges && cpu.pc <= token_pc) break;
            continue;
        }
        AVZNativeInstruction instruction_snapshot = instructions[index64];
        const AVZNativeInstruction *instruction = &instruction_snapshot;
        uint64_t checkpoint_pc=cpu.pc;
        int execution_status = execute_decoded_instruction(
            instruction,
            &cpu,
            read_memory,
            write_memory,
            can_access_memory,
            read_system_register,
            write_system_register,
            execute_system_instruction,
            exception_return,
            synchronous_exception,
            wait,
            uses_fast_memory_context,
            memory_context
        );
        if (execution_status == 0) {
            result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
            result.unsupported_instruction = instruction->raw;
            break;
        }
        result.steps++;
        if(checkpoint_backedges&&cpu.pc<=checkpoint_pc){result.status=AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;break;}
        if (execution_status == AVZ_NATIVE_WAIT_YIELD) {
            result.status = AVZ_NATIVE_STATUS_YIELDED;
            break;
        }
        if (instruction_pcs != NULL) {
            index64++;
        }
    }
    if (result.steps >= max_steps &&
        result.status == AVZ_NATIVE_STATUS_OUTSIDE_BLOCK) {
        result.status = AVZ_NATIVE_STATUS_MAX_STEPS;
    }
    avz_ace_finish_trace_block(trace_cache, &trace_cursor, ace_stats, result.steps, cpu.pc);
    return result;
#endif
#undef cpu
}

static AVZNativeBlockResult avz_native_run_threaded_decoded_block_cpu_mapped_span(
    const AVZNativeInstruction *restrict instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    AVZNativeCPU *cpu_state,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *restrict memory_context,
    uint8_t *restrict semantic_hints,
    const uint8_t *restrict semantic_candidates,
    const uint64_t *restrict instruction_pcs,
    const uint16_t *restrict block_offsets,
    size_t first_block,
    size_t first_index,
    size_t fused_block_count,
    const AVZNativeBlockCache *block_cache,
    uint64_t code_mutation_epoch,
    uint64_t shared_code_mutation_epoch,
    int uses_fast_memory_context,
    const AVZNativeExecutionSpan *execution_span,
    const AVZNativeCompactOp *ops, AVZNativeExecutionContext *native_context
);

static AVZNativeBlockResult avz_native_run_threaded_decoded_block_cpu_mapped(
    const AVZNativeInstruction *restrict instructions,
    size_t instruction_count, uint64_t base_pc, uint64_t max_steps,
    AVZNativeCPU *restrict cpu_state,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait, void *restrict memory_context,
    uint8_t *restrict semantic_hints,
    const uint8_t *restrict semantic_candidates,
    const uint64_t *restrict instruction_pcs,
    const uint16_t *restrict block_offsets, size_t fused_block_count,
    const AVZNativeBlockCache *block_cache,
    uint64_t code_mutation_epoch, uint64_t shared_code_mutation_epoch,
    int uses_fast_memory_context
) {
    return avz_native_run_threaded_decoded_block_cpu_mapped_span(
        instructions, instruction_count, base_pc, max_steps, cpu_state,
        read_memory, write_memory, can_access_memory, fill_memory,
        read_system_register, write_system_register, execute_system_instruction,
        exception_return, synchronous_exception, wait, memory_context,
        semantic_hints, semantic_candidates, instruction_pcs, block_offsets,
        0, 0, fused_block_count, block_cache, code_mutation_epoch,
        shared_code_mutation_epoch, uses_fast_memory_context, NULL, NULL, NULL);
}

static AVZNativeBlockResult avz_native_run_threaded_decoded_block_cpu_impl(
    const AVZNativeInstruction *restrict instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    AVZNativeCPU *restrict cpu_state,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *restrict memory_context,
    const uint8_t *restrict semantic_candidates,
    int uses_fast_memory_context
) {
    return avz_native_run_threaded_decoded_block_cpu_mapped(
        instructions,
        instruction_count,
        base_pc,
        max_steps,
        cpu_state,
        read_memory,
        write_memory,
        can_access_memory,
        fill_memory,
        read_system_register,
        write_system_register,
        execute_system_instruction,
        exception_return,
        synchronous_exception,
        wait,
        memory_context,
        NULL,
        semantic_candidates,
        NULL,
        NULL,
        0,
        NULL,
        0,
        0,
        uses_fast_memory_context
    );
}

AVZNativeBlockResult avz_native_run_threaded_decoded_block_full_registers_with_exclusive_and_semantic_candidates(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    const uint8_t *semantic_candidates,
    uint64_t base_pc,
    uint64_t max_steps,
    uint64_t *x31,
    uint64_t *v32_low,
    uint64_t *v32_high,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint64_t *fpcr,
    uint64_t *fpsr,
    uint64_t *exclusive_address,
    uint64_t *exclusive_generation,
    uint8_t *exclusive_size,
    uint8_t *exclusive_valid,
    uint8_t *halted,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *memory_context
) {
    AVZNativeBlockResult invalid = {
        .steps = 0,
        .generic_dispatches = 0,
        .status = AVZ_NATIVE_STATUS_UNSUPPORTED,
        .unsupported_instruction = 0
    };
    if (instructions == 0 || x31 == 0 || sp == 0 || pc == 0 ||
        pstate == 0 || halted == 0) {
        return invalid;
    }

    AVZNativeCPU cpu;
    copy_registers_to_cpu(
        &cpu,
        x31,
        v32_low,
        v32_high,
        *sp,
        *pc,
        *pstate,
        fpcr == 0 ? 0 : *fpcr,
        fpsr == 0 ? 0 : *fpsr,
        exclusive_address == 0 ? 0 : *exclusive_address,
        exclusive_size == 0 ? 0 : *exclusive_size,
        exclusive_valid == 0 ? 0 : *exclusive_valid,
        *halted
    );
    cpu.exclusive_generation = exclusive_generation == 0
        ? 0
        : *exclusive_generation;
    AVZNativeBlockResult result = avz_native_run_threaded_decoded_block_cpu_impl(
        instructions,
        instruction_count,
        base_pc,
        max_steps,
        &cpu,
        read_memory,
        write_memory,
        can_access_memory,
        fill_memory,
        read_system_register,
        write_system_register,
        execute_system_instruction,
        exception_return,
        synchronous_exception,
        wait,
        memory_context,
        semantic_candidates,
        read_memory == avz_native_fast_memory_read &&
            write_memory == avz_native_fast_memory_write
    );
    if (exclusive_generation != 0) {
        *exclusive_generation = cpu.exclusive_generation;
    }
    copy_cpu_to_registers(
        &cpu,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        exclusive_address,
        exclusive_size,
        exclusive_valid,
        halted
    );
    return result;
}

AVZNativeBlockResult avz_native_run_threaded_decoded_block_full_registers_with_exclusive(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    uint64_t *x31,
    uint64_t *v32_low,
    uint64_t *v32_high,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint64_t *fpcr,
    uint64_t *fpsr,
    uint64_t *exclusive_address,
    uint64_t *exclusive_generation,
    uint8_t *exclusive_size,
    uint8_t *exclusive_valid,
    uint8_t *halted,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *memory_context
) {
    return avz_native_run_threaded_decoded_block_full_registers_with_exclusive_and_semantic_candidates(
        instructions,
        instruction_count,
        NULL,
        base_pc,
        max_steps,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        exclusive_address,
        exclusive_generation,
        exclusive_size,
        exclusive_valid,
        halted,
        read_memory,
        write_memory,
        can_access_memory,
        fill_memory,
        read_system_register,
        write_system_register,
        execute_system_instruction,
        exception_return,
        synchronous_exception,
        wait,
        memory_context
    );
}

#define AVZ_NATIVE_DIRECT_LINK_COUNT 8192
#define AVZ_NATIVE_DIRECT_LINK_WAYS 4
#define AVZ_NATIVE_DIRECT_LINK_SET_COUNT \
    (AVZ_NATIVE_DIRECT_LINK_COUNT / AVZ_NATIVE_DIRECT_LINK_WAYS)
#define AVZ_NATIVE_RECENT_LINK_COUNT 8192
#define AVZ_NATIVE_RECENT_LINK_WAYS 4
#define AVZ_NATIVE_RECENT_LINK_SET_COUNT \
    (AVZ_NATIVE_RECENT_LINK_COUNT / AVZ_NATIVE_RECENT_LINK_WAYS)
#define AVZ_NATIVE_SUPERBLOCK_COUNT 1024
#define AVZ_NATIVE_SUPERBLOCK_WAYS 4
#define AVZ_NATIVE_SUPERBLOCK_SET_COUNT \
    (AVZ_NATIVE_SUPERBLOCK_COUNT / AVZ_NATIVE_SUPERBLOCK_WAYS)
#define AVZ_NATIVE_SUPERBLOCK_FRONT_COUNT 256
#define AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS 32
#define AVZ_NATIVE_SUPERBLOCK_MAX_INSTRUCTIONS \
    (AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS * AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS)
#define AVZ_NATIVE_SUPERBLOCK_MAX_CODE_PAGES \
    (AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS * AVZ_NATIVE_BLOCK_MAX_CODE_PAGES)
#define AVZ_NATIVE_HOT_PC_SET_COUNT 64
#define AVZ_NATIVE_HOT_PC_WAYS 4
#define AVZ_NATIVE_HOT_PC_SAMPLE_INTERVAL 4096
#define AVZ_NATIVE_TTBR_BASE_MASK UINT64_C(0x0000fffffffff000)

_Static_assert(
    AVZ_NATIVE_DIRECT_LINK_COUNT % AVZ_NATIVE_DIRECT_LINK_WAYS == 0,
    "direct-link ways must divide the cache size"
);
_Static_assert(
    (AVZ_NATIVE_DIRECT_LINK_SET_COUNT &
     (AVZ_NATIVE_DIRECT_LINK_SET_COUNT - 1)) == 0,
    "direct-link set count must be a power of two"
);
_Static_assert(
    AVZ_NATIVE_RECENT_LINK_COUNT % AVZ_NATIVE_RECENT_LINK_WAYS == 0,
    "recent-link ways must divide the cache size"
);
_Static_assert(
    (AVZ_NATIVE_RECENT_LINK_SET_COUNT &
     (AVZ_NATIVE_RECENT_LINK_SET_COUNT - 1)) == 0,
    "recent-link set count must be a power of two"
);
_Static_assert(
    AVZ_NATIVE_SUPERBLOCK_COUNT % AVZ_NATIVE_SUPERBLOCK_WAYS == 0,
    "superblock ways must divide the cache size"
);
_Static_assert(
    (AVZ_NATIVE_SUPERBLOCK_SET_COUNT &
     (AVZ_NATIVE_SUPERBLOCK_SET_COUNT - 1)) == 0,
    "superblock set count must be a power of two"
);
_Static_assert(
    (AVZ_NATIVE_SUPERBLOCK_FRONT_COUNT &
     (AVZ_NATIVE_SUPERBLOCK_FRONT_COUNT - 1)) == 0,
    "superblock front-cache size must be a power of two"
);
_Static_assert(
    sizeof(AVZNativeInstruction) % _Alignof(uint64_t) == 0,
    "packed trace PC storage requires uint64_t alignment"
);
_Static_assert(
    (AVZ_NATIVE_HOT_PC_SET_COUNT & (AVZ_NATIVE_HOT_PC_SET_COUNT - 1)) == 0,
    "hot-PC set count must be a power of two"
);
_Static_assert(
    (AVZ_NATIVE_HOT_PC_SAMPLE_INTERVAL &
     (AVZ_NATIVE_HOT_PC_SAMPLE_INTERVAL - 1)) == 0,
    "hot-PC sampling interval must be a power of two"
);

typedef struct AVZNativeDirectLink {
    const AVZNativeDecodedBlock *source;
    const AVZNativeDecodedBlock *target;
    const uint64_t *source_serial_token;
    const uint64_t *target_serial_token;
    uint64_t source_serial;
    uint64_t target_serial;
    AVZNativeBlockKey target_key;
    uint64_t code_mutation_epoch;
    uint64_t shared_code_mutation_epoch;
    uint64_t last_used;
    const AVZNativeCompactOp *prepared_ops;
    const AVZNativeInstruction *prepared_instructions;
    const AVZNativeBlockCache *prepared_cache;
    uint64_t prepared_reset;
    uint16_t prepared_count;
    uint8_t prepared_barrier;
    struct AVZNativeDirectLink *next[2];
} AVZNativeDirectLink;

/* Native execution contexts own their cache for their entire lifetime.
 * A resident slot names an existing flat prepared stream, never owns it. */
#define AVZ_NATIVE_RESIDENT_DISPATCH_COUNT 2048
typedef struct {
    AVZNativeDirectLink entries[AVZ_NATIVE_RESIDENT_DISPATCH_COUNT];
    const AVZNativeBlockCache *cache;
    AVZNativeBlockKey context_key;
    uint64_t entry_hits;
} AVZNativeResidentDispatch;

struct AVZNativeSuperblock {
    AVZNativeBlockKey key;
    const AVZNativeBlockCache *cache;
    const AVZNativeDecodedBlock
        *blocks[AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS];
    const uint64_t
        *serial_tokens[AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS];
    uint64_t serials[AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS];
    AVZNativeInstruction *instructions;
    uint64_t *instruction_pcs;
    uint8_t *semantic_hints;
    uint8_t *semantic_candidates;
    AVZNativeCompactOp *compact_ops;
    const uint64_t
        *code_page_generation_tokens[AVZ_NATIVE_SUPERBLOCK_MAX_CODE_PAGES];
    uint64_t
        code_page_generations[AVZ_NATIVE_SUPERBLOCK_MAX_CODE_PAGES];
    uint16_t block_offsets[AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS + 1];
    uint32_t ace_trace_first;
    uint64_t reset_epoch;
    uint64_t mutation_epoch;
    uint64_t code_mutation_epoch;
    uint64_t shared_code_mutation_epoch;
    uint16_t instruction_count;
    uint8_t count;
    uint8_t code_page_count;
    uint8_t requires_cache_residency;
    uint8_t valid;
    uint8_t miss_block;
    uint8_t miss_count;
    uint64_t miss_pc;
};

static inline uint32_t avz_ace_trace_position(const AVZNativeExecutionSpan *span, size_t block) {
    /* Only the validated, immutable trace executor passes a non-null trace cache. */
    uint32_t first = span->superblock->ace_trace_first;
    return first ? first + (uint32_t)block : 0;
}

static int avz_native_serial_token_matches(
    const uint64_t *token,
    uint64_t serial
) {
    return token != NULL && serial != 0 && *token == serial;
}

static int avz_native_block_keys_match(
    const AVZNativeBlockKey *left,
    const AVZNativeBlockKey *right
);

static int avz_native_direct_link_is_current(
    AVZNativeDirectLink *link,
    AVZNativeBlockCache *cache,
    const AVZNativeDecodedBlock *source,
    uint64_t source_serial,
    const AVZNativeBlockKey *target_key
) {
    if (link->source != source || link->source_serial != source_serial ||
        target_key == NULL ||
        !avz_native_block_keys_match(&link->target_key, target_key) ||
        !avz_native_serial_token_matches(
            link->source_serial_token,
            source_serial
        ) ||
        !avz_native_serial_token_matches(
            link->target_serial_token,
            link->target_serial
        )) {
        return 0;
    }
    uint64_t code_mutation_epoch =
        avz_native_block_cache_code_mutation_epoch(cache);
    uint64_t shared_code_mutation_epoch =
        avz_native_block_cache_shared_code_mutation_epoch(cache);
    /*
     * Code-page generations are advanced by the block-cache invalidation
     * path.  Once a link has been checked for the current epoch, its page
     * walk is unnecessary on every dispatch.  Keep the serial-token checks
     * above because cache eviction is independent of code mutation.
     */
    if (link->code_mutation_epoch == code_mutation_epoch &&
        link->shared_code_mutation_epoch == shared_code_mutation_epoch) {
        return 1;
    }
    if (!avz_native_decoded_block_code_is_current(cache, link->source) ||
        (link->target != link->source &&
         !avz_native_decoded_block_code_is_current(cache, link->target))) {
        return 0;
    }
    link->code_mutation_epoch = code_mutation_epoch;
    link->shared_code_mutation_epoch = shared_code_mutation_epoch;
    return 1;
}


typedef struct {
    AVZNativeBlockCache *cache;
    AVZNativeSparseRAM *ram;
    const AVZNativeBlockKey *key_template;
    AVZNativeChainCheckpointCallback checkpoint;
    void *checkpoint_context;
    uint64_t prior_steps,prior_blocks,max_steps,max_blocks,reset_epoch;
    uint64_t started_blocks,accounted_steps,accounted_blocks,next_limit,hits;
    const AVZNativeDecodedBlock *source;
    uint64_t source_serial;
    AVZNativeDirectLink *last_edge;
    const uint64_t *code_token,*shared_token;
    uint8_t source_barrier,used,stopped;
} AVZCompactContinuation;
#define AVZ_NATIVE_HOT_STREAM_IMPLEMENTATION 1
#include "ARM64VizHotStream.h"
#undef AVZ_NATIVE_HOT_STREAM_IMPLEMENTATION
/* Keep complete block samples for the offline dictionary ranker. Formatting
 * and filesystem access happen only after the vCPU has yielded to its owner. */
enum { AVZ_ACE_PROFILE_CAPACITY = 256 };
typedef struct {
    uint32_t words[AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS];
    uint8_t count;
} AVZACEProfileRow;

struct AVZNativeExecutionContext {
    AVZNativeCPU cpu;
    ACEPlanCache *ace_cache;
    AVZACEProfileRow *ace_profile;
    AVZNativeACEStatistics ace_stats;
    AVZNativeDirectLink direct_links[AVZ_NATIVE_DIRECT_LINK_COUNT];
    AVZNativeDirectLink recent_links[AVZ_NATIVE_RECENT_LINK_COUNT];
    AVZNativeSuperblock superblocks[AVZ_NATIVE_SUPERBLOCK_COUNT];
    AVZNativeSuperblock
        *superblock_front[AVZ_NATIVE_SUPERBLOCK_FRONT_COUNT];
    uint8_t superblock_next_victim[AVZ_NATIVE_SUPERBLOCK_SET_COUNT];
    AVZNativeBlockKey superblock_context_key;
    uint64_t superblock_context_hash;
    uint64_t direct_link_clock;
    uint64_t hot_pc_sample_clock;
    AVZNativeHotPC hot_pcs[
        AVZ_NATIVE_HOT_PC_SET_COUNT * AVZ_NATIVE_HOT_PC_WAYS
    ];
    uint8_t hot_pc_profiling_enabled;
    uint8_t superblock_context_valid;
    uint32_t ace_trace_last;
    const AVZNativeDecodedBlock *last_block;
    uint64_t last_block_serial;
    AVZNativeSparseRAM *sparse_ram;
    uint64_t compact_zero,compact_discard;
    uint8_t checkpoint_backedges;
    AVZCompactContinuation *continuation;
    AVZNativeGuardWindow *guard_window;
    uint64_t semantic_slice_bypasses;
    AVZNativeResidentDispatch *resident_dispatch;
    AVZNativeHotRecord hot_tail_records[AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS+1];
    AVZNativeHotStreamStats hot_stream_stats;
    uint64_t hot_revocable_slices;
#if defined(AVZ_NATIVE_TEST_CONTROLS)
    uint8_t hot_stream_enabled;
    uint8_t fixed_loop_enabled;
#endif
    uint64_t fixed_graph_epoch;
    AVZNativeFixedLoopStats fixed_loop_stats;
    AVZFixedBlock fixed_nodes[8];
    AVZFixedOp fixed_ops[8][16];
    AVZNativeHotStream *fixed_owners[8];
    AVZFixedFrame fixed_frame;
    AVZNativeHotReturns hot_returns;
    AVZNativeSparseRAMLane hot_stack_read;

};
_Static_assert(offsetof(AVZNativeExecutionContext,cpu)==0,"compact CPU prefix");
_Static_assert(sizeof(AVZNativeExecutionContext)<UINT32_MAX,"compact offsets fit");
uint32_t avz_native_compact_zero_offset(void){return (uint32_t)offsetof(AVZNativeExecutionContext,compact_zero);}
uint32_t avz_native_compact_discard_offset(void){return (uint32_t)offsetof(AVZNativeExecutionContext,compact_discard);}
void avz_native_execution_context_bind_sparse_ram(AVZNativeExecutionContext *context,AVZNativeSparseRAM *ram){
    if(context)context->sparse_ram=ram;
}
uint64_t avz_native_execution_context_semantic_slice_bypasses(const AVZNativeExecutionContext *context){
    return context?context->semantic_slice_bypasses:0;
}

void avz_native_execution_context_bind_guard_window(AVZNativeExecutionContext *context,AVZNativeGuardWindow *guard){if(context)context->guard_window=guard;}
/* Native-owner-only window. No borrowed code-page token is touched before the
 * mapping lease has been acquired and its interrupt state checked. */
#include "ARM64VizGuardPredicate.inc"
static inline int avz_native_guard_window_accepts(AVZNativeExecutionContext *context,
    AVZCompactContinuation *c,uint64_t pc,uint64_t flags){
    return avz_native_guard_window_accepts_impl(context,c,pc,flags);
}

static AVZNativeBlockKey avz_native_canonical_block_key(const AVZNativeBlockKey *);

static inline AVZNativeDirectLink *avz_native_resident_slot(
    AVZNativeResidentDispatch *dispatch, uint64_t pc) {
    const uint64_t word=pc>>2;
    /* Fold in the guest page number so matching offsets in neighboring
     * pages do not collapse into the same two entries. */
    return &dispatch->entries[(word^(word>>10)^(word>>20))&(AVZ_NATIVE_RESIDENT_DISPATCH_COUNT-1)];
}

static inline int avz_native_resident_is_current(
    const AVZNativeDirectLink *slot,uint64_t pc,uint64_t reset,uint64_t code,uint64_t shared) {
    return slot->prepared_ops&&slot->target_key.pc==pc&&slot->prepared_reset==reset&&
        slot->code_mutation_epoch==code&&slot->shared_code_mutation_epoch==shared&&
        *slot->target_serial_token==slot->target_serial;
}

void avz_native_execution_context_enable_resident_dispatch(
    AVZNativeExecutionContext *context, AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key) {
    if (!context->resident_dispatch)
        context->resident_dispatch = calloc(1, sizeof(*context->resident_dispatch));
    AVZNativeResidentDispatch *resident = context->resident_dispatch;
    if (!resident)
        return;
    AVZNativeBlockKey context_key = *key;
    context_key.pc = 0;
    if (resident->cache != cache ||
        !avz_native_block_keys_match(&resident->context_key, &context_key)) {
        memset(resident->entries, 0, sizeof(resident->entries));
        resident->cache = cache;
        resident->context_key = context_key;
    }
}

uint64_t avz_native_execution_context_resident_entry_hits(
    const AVZNativeExecutionContext *context) {
    return context && context->resident_dispatch ? context->resident_dispatch->entry_hits : 0;
}
static AVZNativeDirectLink *avz_native_find_direct_link(AVZNativeExecutionContext *,AVZNativeBlockCache *,const AVZNativeDecodedBlock *,uint64_t,const AVZNativeBlockKey *);
static uint64_t avz_native_next_direct_link_clock(AVZNativeExecutionContext *);
/* This is an outgoing hint in the existing edge table, never a second code
 * cache. Epochs are read through stable tokens only after the reset check. */
static int avz_compact_hint_is_current(AVZCompactContinuation *c,
    AVZNativeDirectLink *link,const AVZNativeBlockKey *key) {
    if(!link||link->prepared_cache!=c->cache||link->prepared_reset!=c->reset_epoch||
       link->source!=c->source||link->source_serial!=c->source_serial||
       !avz_native_block_keys_match(&link->target_key,key)||
       !avz_native_serial_token_matches(link->source_serial_token,c->source_serial)||
       !avz_native_serial_token_matches(link->target_serial_token,link->target_serial))return 0;
    uint64_t code=c->code_token?*c->code_token:0;
    uint64_t shared=c->shared_token?__atomic_load_n(c->shared_token,__ATOMIC_ACQUIRE):0;
    if(link->code_mutation_epoch==code&&link->shared_code_mutation_epoch==shared)return 1;
    return avz_native_direct_link_is_current(link,c->cache,c->source,c->source_serial,key);
}

static int avz_compact_refreshed_target_is_current(AVZNativeExecutionContext *context,
    AVZCompactContinuation *c, const AVZNativeDirectLink *slot,
    uint64_t pc, uint64_t flags) {
    if(!avz_native_guard_window_accepts(context,c,pc,flags))return 0;
    AVZNativeBlockKey key=*c->key_template;
    key.pc=pc;
    key.current_el=(uint8_t)((flags>>2)&3);
    key=avz_native_canonical_block_key(&key);
    return avz_native_block_keys_match(&slot->target_key,&key);
}
/* Returns only a currently resident, pre-prepared target. The checkpoint is
 * exactly the one previously performed by the outer chain after this block.
 * Borrowed payloads may be freed there: no stream read follows until guards. */
static AVZNativeDirectLink *avz_compact_checkpoint_edge(
    AVZNativeExecutionContext *context,AVZCompactContinuation *c,
    AVZNativeBlockResult *result,uint64_t *pc,uint64_t *flags,int follow,int force) {
    if(!c)return NULL;
    if(c->accounted_blocks==c->started_blocks&&c->accounted_steps==result->steps)return NULL;
    c->used=1;
    uint64_t remaining=c->max_steps-result->steps;
    const int guarded=!force&&avz_native_guard_window_accepts(context,c,*pc,*flags);
    if(guarded){
        c->next_limit=remaining;
    }else{
        context->cpu.pc=*pc;context->cpu.pstate=*flags;
        c->next_limit=c->checkpoint(c->checkpoint_context,
            result->steps-c->accounted_steps,c->started_blocks-c->accounted_blocks,
            c->prior_steps+result->steps,*pc,*flags,remaining);
        *pc=context->cpu.pc;*flags=context->cpu.pstate;
    }
    c->accounted_steps=result->steps;c->accounted_blocks=c->started_blocks;
    if(!c->next_limit||(c->source_barrier&2)){c->stopped=1;return NULL;}
    if(!follow||c->source_barrier||context->cpu.halted||!remaining||
       c->started_blocks>=c->max_blocks||c->next_limit<remaining||
       context->continuation!=c||!context->cpu.cache_preserving_callbacks||
       context->sparse_ram!=c->ram||!context->sparse_ram||!context->sparse_ram->enabled||
       avz_native_block_cache_reset_epoch(c->cache)!=c->reset_epoch)return NULL;
    AVZNativeResidentDispatch *resident=context->resident_dispatch;
    if (resident && resident->cache == c->cache) {
        AVZNativeDirectLink *slot=avz_native_resident_slot(resident,*pc);
        /* A real checkpoint may have refreshed the page proof or redirected
         * the PC. Validate the new target before using its resident stream. */
        if(slot->target_key.current_el==((*flags>>2)&3)&&
           avz_native_resident_is_current(slot,*pc,c->reset_epoch,*c->code_token,
              c->shared_token?__atomic_load_n(c->shared_token,__ATOMIC_ACQUIRE):0)&&
           (guarded||avz_compact_refreshed_target_is_current(context,c,slot,*pc,*flags))){
            c->last_edge = NULL;
            c->source = slot->target;
            c->source_serial = slot->target_serial;
            c->source_barrier = slot->prepared_barrier;
            c->started_blocks++;
            c->hits++;
            return slot;
        }
    }
    AVZNativeBlockKey key=*c->key_template;key.pc=*pc;key.current_el=(uint8_t)((*flags>>2)&3);key=avz_native_canonical_block_key(&key);
    AVZNativeDirectLink *owner=c->last_edge,*link=NULL;
    if(owner&&(owner->prepared_cache!=c->cache||owner->prepared_reset!=c->reset_epoch||
       owner->target!=c->source||owner->target_serial!=c->source_serial))owner=NULL;
    if(owner){
        for(unsigned i=0;i<2;i++)if(avz_compact_hint_is_current(c,owner->next[i],&key)){
            link=owner->next[i];link->last_used=avz_native_next_direct_link_clock(context);break;
        }
    }
    if(!link)link=avz_native_find_direct_link(context,c->cache,c->source,c->source_serial,&key);
    if(owner&&link&&owner->next[0]!=link){owner->next[1]=owner->next[0];owner->next[0]=link;}
    if(!link||link->prepared_cache!=c->cache||link->prepared_reset!=c->reset_epoch||
       !link->prepared_ops||!link->prepared_count)return NULL;
    /* find_direct_link has checked both serials and current code epochs. */
    c->last_edge=link;c->source=link->target;c->source_serial=link->target_serial;
    c->source_barrier=link->prepared_barrier;c->started_blocks++;c->hits++;
    return link;
}

#include "ARM64VizHotStream.inc"

static AVZNativeBlockResult avz_native_run_threaded_decoded_block_cpu_mapped_span_selected(
    const AVZNativeInstruction *restrict instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    AVZNativeCPU *cpu_state,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *restrict memory_context,
    uint8_t *restrict semantic_hints,
    const uint8_t *restrict semantic_candidates,
    const uint64_t *restrict instruction_pcs,
    const uint16_t *restrict block_offsets,
    size_t first_block,
    size_t first_index,
    size_t fused_block_count,
    const AVZNativeBlockCache *block_cache,
    uint64_t code_mutation_epoch,
    uint64_t shared_code_mutation_epoch,
    int uses_fast_memory_context,
    const AVZNativeExecutionSpan *execution_span,
    const AVZNativeCompactOp *restrict ops, AVZNativeExecutionContext *native_context,
    const ACEPlan *ace_plan, int loop_candidate
) {
    int compact_eligible=native_context&&native_context->sparse_ram&&native_context->sparse_ram->enabled&&
       ops&&instruction_count&&cpu_state&&cpu_state==&native_context->cpu&&
       cpu_state->cache_preserving_callbacks&&memory_context==native_context->sparse_ram&&
       read_memory==avz_native_sparse_ram_read&&write_memory==avz_native_sparse_ram_write;
    int needs_semantic=compact_eligible&&(ops[0].opcode&128);
    if(needs_semantic&&instruction_pcs&&semantic_candidates){
        needs_semantic=0;
        for(size_t i=first_index;i<instruction_count;i++)if(semantic_candidates[i]){needs_semantic=1;break;}
        if(!needs_semantic)native_context->semantic_slice_bypasses++;
    }
    const int prepared_entry=compact_eligible&&!instruction_pcs&&native_context->continuation&&avz_use_hot_stream(native_context);
    if(ace_plan || loop_candidate || !compact_eligible||(needs_semantic&&!prepared_entry)) {
        const int checkpoint_backedges = native_context && native_context->checkpoint_backedges;
        ACEPlanCache *trace_cache = native_context && execution_span &&
            execution_span->superblock && instruction_pcs && block_offsets &&
            first_block < fused_block_count ? native_context->ace_cache : NULL;
        if (instruction_pcs && block_offsets && semantic_candidates &&
            !checkpoint_backedges && !trace_cache && !ace_plan && !loop_candidate) {
            return avz_native_execute_span_loop(
                instructions, instruction_count, base_pc, max_steps, cpu_state,
                read_memory, write_memory, can_access_memory, fill_memory,
                read_system_register, write_system_register, execute_system_instruction,
                exception_return, synchronous_exception, wait, memory_context,
                semantic_hints, semantic_candidates, instruction_pcs, block_offsets,
                first_block, first_index, fused_block_count, block_cache, code_mutation_epoch,
                shared_code_mutation_epoch, uses_fast_memory_context, execution_span,
                0, NULL, 0, NULL, NULL);
        }
        uint64_t prior_fused = ace_plan ? native_context->ace_stats.fused_steps : 0;
        uint64_t prior_tokens = ace_plan ? native_context->ace_stats.token_dispatches : 0;
        AVZNativeBlockResult execution = avz_native_execute_span_loop(
            instructions, instruction_count, base_pc, max_steps, cpu_state,
            read_memory, write_memory, can_access_memory, fill_memory,
            read_system_register, write_system_register, execute_system_instruction,
            exception_return, synchronous_exception, wait, memory_context,
            semantic_hints, semantic_candidates, instruction_pcs, block_offsets,
            first_block, first_index, fused_block_count, block_cache, code_mutation_epoch,
            shared_code_mutation_epoch, uses_fast_memory_context, execution_span,
            checkpoint_backedges, ace_plan, loop_candidate,
            native_context ? &native_context->ace_stats : NULL, trace_cache);
        if (ace_plan) {
            uint64_t fused = native_context->ace_stats.fused_steps - prior_fused;
            uint64_t tokens = native_context->ace_stats.token_dispatches - prior_tokens;
            uint64_t dispatches = execution.steps - fused + tokens;
            ace_plan_feedback(native_context->ace_cache, ace_plan,
                              execution.steps > UINT32_MAX ? UINT32_MAX : (unsigned)execution.steps,
                              dispatches > UINT32_MAX ? UINT32_MAX : (unsigned)dispatches);
        }
        return execution;
    }
    const AVZInstructionCallbacks hot_callbacks={.read_memory=read_memory,.write_memory=write_memory,.can_access_memory=can_access_memory,.read_system_register=read_system_register,.write_system_register=write_system_register,.execute_system_instruction=execute_system_instruction,.exception_return=exception_return,.synchronous_exception=synchronous_exception,.wait=wait,.uses_fast_memory_context=uses_fast_memory_context,.memory_context=memory_context};
    AVZNativeBlockResult result={.status=AVZ_NATIVE_STATUS_OUTSIDE_BLOCK};
    const uint64_t *code_token=avz_native_block_cache_code_mutation_epoch_token(block_cache);
    const uint64_t *shared_token=avz_native_block_cache_shared_code_mutation_epoch_token(block_cache);
    if(!avz_native_execution_span_is_current(execution_span,code_token,&code_mutation_epoch,shared_token,&shared_code_mutation_epoch))return result;
    if(!instruction_pcs&&avz_native_hot_stream_run(native_context,ops,instruction_count,base_pc,max_steps,result,&hot_callbacks,&result))return result;
    uint64_t pc=cpu_state->pc,flags=cpu_state->pstate;
    size_t index=first_index,boundary=first_block+1;
    if(instruction_pcs){if(index>=instruction_count||instruction_pcs[index]!=pc)return result;result.mapped_blocks=1;}
    else {if(pc<base_pc||((pc-base_pc)&3))return result;index=(size_t)((pc-base_pc)>>2);}
#define C_READ(offset) (*(uint64_t*)((unsigned char*)native_context+(offset)))
#define C_WRITE(offset,v) (C_READ(offset)=(v))
#define C_FLAGS(n) (flags=(flags&~UINT64_C(0xf0000000))|((n)&UINT64_C(0xf0000000)))
#define C_ALU_IMM(bits,subtract,setflags) do {uint64_t a=(bits)==32?(uint32_t)C_READ(op->a):C_READ(op->a),b=(uint32_t)op->immediate,v,n=0; if(setflags){if(subtract)n=add_with_carry_nzcv(a,(~b)&mask_for_bits(bits),1,bits,&v);else n=add_with_carry_nzcv(a,b,0,bits,&v);C_FLAGS(n);}else v=(subtract)?a-b:a+b; C_WRITE(op->dst,(bits)==32?(uint32_t)v:v);}while(0)
#define C_ALU_REG(bits,subtract,setflags) do {uint64_t a=(bits)==32?(uint32_t)C_READ(op->a):C_READ(op->a),b=C_READ(op->b)<<op->shift,v,n=0;if((bits)==32)b=(uint32_t)b;if(setflags){if(subtract)n=add_with_carry_nzcv(a,(~b)&mask_for_bits(bits),1,bits,&v);else n=add_with_carry_nzcv(a,b,0,bits,&v);C_FLAGS(n);}else v=(subtract)?a-b:a+b; C_WRITE(op->dst,(bits)==32?(uint32_t)v:v);}while(0)
    static void *const dispatch[C_END+1]={[C_COLD]=&&compact_cold,
[C_I32+0]=&&thread_C_I32_0,
[C_I32+1]=&&thread_C_I32_1,
[C_I32+2]=&&thread_C_I32_2,
[C_I32+3]=&&thread_C_I32_3,
[C_I64+0]=&&thread_C_I64_0,
[C_I64+1]=&&thread_C_I64_1,
[C_I64+2]=&&thread_C_I64_2,
[C_I64+3]=&&thread_C_I64_3,
[C_R32+0]=&&thread_C_R32_0,
[C_R32+1]=&&thread_C_R32_1,
[C_R32+2]=&&thread_C_R32_2,
[C_R32+3]=&&thread_C_R32_3,
[C_R64+0]=&&thread_C_R64_0,
[C_R64+1]=&&thread_C_R64_1,
[C_R64+2]=&&thread_C_R64_2,
[C_R64+3]=&&thread_C_R64_3,
[C_B]=&&thread_C_B,
[C_BCOND]=&&thread_C_BCOND,
[C_CBZ32]=&&thread_C_CBZ32,
[C_CBZ64]=&&thread_C_CBZ64,
[C_TBZ]=&&thread_C_TBZ,
[C_BR]=&&thread_C_BR,
[C_UDIV32]=&&thread_C_UDIV32,
[C_UDIV64]=&&thread_C_UDIV64,
[C_SDIV32]=&&thread_C_SDIV32,
[C_SDIV64]=&&thread_C_SDIV64,
[C_ADC32]=&&thread_C_ADC32,
[C_ADC64]=&&thread_C_ADC64,
[C_LD32]=&&thread_C_LD32,
[C_LD64]=&&thread_C_LD64,
[C_ST32]=&&thread_C_ST32,
[C_ST64]=&&thread_C_ST64,
[C_LOG32]=&&thread_C_LOG32,
[C_LOG64]=&&thread_C_LOG64,
[C_CCMP32]=&&thread_C_CCMP32,
[C_CCMP64]=&&thread_C_CCMP64,
[C_CCMPI32]=&&thread_C_CCMPI32,
[C_CCMPI64]=&&thread_C_CCMPI64,
[C_CSEL32]=&&thread_C_CSEL32,
[C_CSEL64]=&&thread_C_CSEL64,
[C_ADR]=&&thread_C_ADR,
[C_ADRP]=&&thread_C_ADRP,
[C_MOV32]=&&thread_C_MOV32,
[C_MOV64]=&&thread_C_MOV64,
[C_NOP]=&&thread_C_NOP,
[C_PAIR32]=&&thread_C_PAIR32,
[C_PAIR64]=&&thread_C_PAIR64,
[C_REGOFF32]=&&thread_C_REGOFF32,
[C_REGOFF64]=&&thread_C_REGOFF64,
[C_LD8]=&&compact_cold,
[C_LD16]=&&compact_cold,
[C_ST8]=&&compact_cold,
[C_ST16]=&&compact_cold,
[C_REGOFF8]=&&compact_cold,
[C_REGOFF16]=&&compact_cold,
[C_LOGI32]=&&thread_C_LOGI32,
[C_LOGI64]=&&thread_C_LOGI64,
[C_BFM32]=&&thread_C_BFM32,
[C_BFM64]=&&thread_C_BFM64,
[C_VLOG]=&&thread_C_VLOG,
[C_END]=&&thread_C_END};
    const AVZNativeCompactOp *op;uint64_t next;int admitted=0;
#define C_SYNC() do {if(admitted){size_t here=(size_t)(op-ops);result.steps+=here-index;index=here;pc=base_pc+4*here;next=pc+4;}}while(0)
#define C_CONTROL_ADVANCE() do {if(admitted){result.steps++;pc=next;goto compact_block_done;}else C_ADVANCE();}while(0)
#define C_DISPATCH() do { \
    if(result.steps>=max_steps){result.status=AVZ_NATIVE_STATUS_MAX_STEPS;goto compact_block_done;} \
    if(index>=instruction_count)goto compact_block_done; \
    if(instruction_pcs&&block_offsets&&boundary<fused_block_count&&index==block_offsets[boundary]){ \
        if(instruction_pcs[index]!=pc||!avz_native_execution_span_is_current(execution_span,code_token,&code_mutation_epoch,shared_token,&shared_code_mutation_epoch))goto compact_block_done; \
        result.mapped_blocks++;boundary++; \
    } \
    admitted=!instruction_pcs&&native_context->checkpoint_backedges&&max_steps-result.steps>=instruction_count-index; \
    op=&ops[index];next=pc+4;goto *dispatch[op->opcode<=C_END?op->opcode:C_COLD]; \
}while(0)
#define C_ADVANCE() do { \
    if(admitted){op++;goto *dispatch[op->opcode];} \
    result.steps++; \
    if(next==pc+4){pc=next;index++;}else{if(native_context->checkpoint_backedges&&next<=pc){pc=next;goto compact_block_done;}pc=next;if(instruction_pcs){index++;if(index>=instruction_count||instruction_pcs[index]!=pc)goto compact_block_done;}else{if(pc<base_pc||((pc-base_pc)&3))goto compact_block_done;index=(size_t)((pc-base_pc)>>2);}} \
    C_DISPATCH(); \
}while(0)
    C_DISPATCH();

        thread_C_I32_0:;C_ALU_IMM(32,0,0);C_ADVANCE();thread_C_I32_1:;C_ALU_IMM(32,1,0);C_ADVANCE();thread_C_I32_2:;C_ALU_IMM(32,0,1);C_ADVANCE();thread_C_I32_3:;C_ALU_IMM(32,1,1);C_ADVANCE();
        thread_C_I64_0:;C_ALU_IMM(64,0,0);C_ADVANCE();thread_C_I64_1:;C_ALU_IMM(64,1,0);C_ADVANCE();thread_C_I64_2:;C_ALU_IMM(64,0,1);C_ADVANCE();thread_C_I64_3:;C_ALU_IMM(64,1,1);C_ADVANCE();
        thread_C_R32_0:;C_ALU_REG(32,0,0);C_ADVANCE();thread_C_R32_1:;C_ALU_REG(32,1,0);C_ADVANCE();thread_C_R32_2:;C_ALU_REG(32,0,1);C_ADVANCE();thread_C_R32_3:;C_ALU_REG(32,1,1);C_ADVANCE();
        thread_C_R64_0:;C_ALU_REG(64,0,0);C_ADVANCE();thread_C_R64_1:;C_ALU_REG(64,1,0);C_ADVANCE();thread_C_R64_2:;C_ALU_REG(64,0,1);C_ADVANCE();thread_C_R64_3:;C_ALU_REG(64,1,1);C_ADVANCE();
        thread_C_B:;C_SYNC();if(op->aux&1)cpu_state->x[30]=pc+4;next=pc+(int64_t)op->immediate;C_CONTROL_ADVANCE();
        thread_C_BCOND:;C_SYNC();if(condition_holds(op->condition,flags))next=pc+(int64_t)op->immediate;C_CONTROL_ADVANCE();
        thread_C_CBZ32:;C_SYNC();thread_C_CBZ64:;C_SYNC();{uint64_t v=C_READ(op->a);if(op->opcode==C_CBZ32)v=(uint32_t)v;if((v!=0)==!!(op->aux&1))next=pc+(int64_t)op->immediate;C_CONTROL_ADVANCE();}
        thread_C_TBZ:;C_SYNC();if(((C_READ(op->a)>>op->shift)&1)==!!(op->aux&1))next=pc+(int64_t)op->immediate;C_CONTROL_ADVANCE();
        thread_C_BR:;C_SYNC();{uint64_t target=C_READ(op->a);if(op->aux&1)cpu_state->x[30]=pc+4;next=target;C_CONTROL_ADVANCE();}
        thread_C_UDIV32:;thread_C_UDIV64:;{uint64_t a=C_READ(op->a),b=C_READ(op->b);if(op->opcode==C_UDIV32){a=(uint32_t)a;b=(uint32_t)b;}C_WRITE(op->dst,b?a/b:0);C_ADVANCE();}
        thread_C_SDIV32:;thread_C_SDIV64:;C_WRITE(op->dst,signed_divide_width(C_READ(op->a),C_READ(op->b),op->opcode==C_SDIV64?64:32));C_ADVANCE();
        thread_C_ADC32:;thread_C_ADC64:;{unsigned bits=op->opcode==C_ADC64?64:32;uint64_t mask=mask_for_bits(bits),a=C_READ(op->a)&mask,b=C_READ(op->b)&mask,v;if(op->aux&1)b=(~b)&mask;uint64_t n=add_with_carry_nzcv(a,b,!!(flags&UINT64_C(0x20000000)),bits,&v);C_WRITE(op->dst,v);if(op->aux&2)C_FLAGS(n);C_ADVANCE();}
        thread_C_LD32:;thread_C_LD64:;{C_SYNC();cpu_state->pc=pc;cpu_state->pstate=flags;uint64_t v;int ok=op->opcode==C_LD64?avz_native_sparse_ram_read64(memory_context,C_READ(op->a)+(int64_t)op->immediate,&v):avz_native_sparse_ram_read32(memory_context,C_READ(op->a)+(int64_t)op->immediate,&v);if(!ok)goto compact_done;C_WRITE(op->dst,v);C_ADVANCE();}
        thread_C_ST32:;thread_C_ST64:;{C_SYNC();cpu_state->pc=pc;cpu_state->pstate=flags;int ok=op->opcode==C_ST64?avz_native_sparse_ram_write64(memory_context,C_READ(op->a)+(int64_t)op->immediate,C_READ(op->b)):avz_native_sparse_ram_write32(memory_context,C_READ(op->a)+(int64_t)op->immediate,(uint32_t)C_READ(op->b));if(!ok)goto compact_done;clear_exclusive_reservation(cpu_state);C_ADVANCE();}
        thread_C_LOG32:;thread_C_LOG64:;{unsigned bits=op->opcode==C_LOG64?64:32;uint64_t mask=mask_for_bits(bits),a=C_READ(op->a)&mask,b=shifted_register_value(C_READ(op->b),op->condition,op->shift,bits),v;if(op->aux&4)b=(~b)&mask;switch(op->aux&3){case 0:v=a&b;break;case 1:v=a|b;break;case 2:v=a^b;break;default:v=a&b;C_FLAGS(((v&sign_bit_for_bits(bits))?UINT64_C(0x80000000):0)|(v==0?UINT64_C(0x40000000):0));break;}C_WRITE(op->dst,v);C_ADVANCE();}
        thread_C_CCMP32:;thread_C_CCMP64:;thread_C_CCMPI32:;thread_C_CCMPI64:;{unsigned bits=(op->opcode==C_CCMP64||op->opcode==C_CCMPI64)?64:32;uint64_t n=(uint64_t)(op->condition>>4)<<28;if(condition_holds(op->condition&15,flags)){uint64_t mask=mask_for_bits(bits),a=C_READ(op->a)&mask,b=(op->opcode==C_CCMPI32||op->opcode==C_CCMPI64)?(uint32_t)op->immediate:C_READ(op->b)&mask,v;if(op->aux&1)b=(~b)&mask;n=add_with_carry_nzcv(a,b,op->aux&1,bits,&v);}C_FLAGS(n);C_ADVANCE();}
        thread_C_CSEL32:;thread_C_CSEL64:;{uint64_t v=C_READ(op->a);if(!condition_holds(op->condition,flags)){v=C_READ(op->b);if((op->aux&3)==0){if(op->aux&4)v=~v;}else if((op->aux&3)==1)v=(op->aux&4)?-v:v+1;else goto compact_cold;}if(op->opcode==C_CSEL32)v=(uint32_t)v;C_WRITE(op->dst,v);C_ADVANCE();}
        thread_C_ADR:;C_SYNC();C_WRITE(op->dst,pc+(int64_t)op->immediate);C_ADVANCE();thread_C_ADRP:;C_SYNC();C_WRITE(op->dst,(pc&~UINT64_C(4095))+(int64_t)op->immediate);C_ADVANCE();
        thread_C_MOV32:;thread_C_MOV64:;{uint64_t mask=op->opcode==C_MOV64?UINT64_MAX:UINT32_MAX,imm=(uint64_t)(uint32_t)op->immediate<<op->shift,v;if(op->aux==0)v=~imm;else if(op->aux==2)v=imm;else if(op->aux==3)v=(C_READ(op->a)&~(UINT64_C(65535)<<op->shift))|imm;else goto compact_cold;C_WRITE(op->dst,v&mask);C_ADVANCE();}
        thread_C_BFM32:;thread_C_BFM64:;{unsigned bits=op->opcode==C_BFM64?64:32,r=op->shift,s=op->condition;uint64_t mask=mask_for_bits(bits),source=C_READ(op->a)&mask,v,fieldmask;
            if(s>=r){unsigned count=s-r+1;fieldmask=mask_for_bits(count);v=(source>>r)&fieldmask;if(op->aux==0&&count<bits&&(v&(UINT64_C(1)<<(count-1))))v|=~fieldmask;}
            else{unsigned count=s+1,shift=bits-r;fieldmask=mask_for_bits(count)<<shift;v=(source<<shift)&fieldmask;if(op->aux==0){unsigned top=count+shift;if(top<bits&&(source&(UINT64_C(1)<<s)))v|=~mask_for_bits(top);}}
            if(op->aux==1)v=(C_READ(op->b)&~fieldmask)|v;C_WRITE(op->dst,v&mask);C_ADVANCE();}
        thread_C_LOGI32:;thread_C_LOGI64:;{unsigned bits=op->opcode==C_LOGI64?64:32;uint64_t mask=mask_for_bits(bits),a=C_READ(op->a)&mask,b=((uint64_t)op->b<<32)|(uint32_t)op->immediate,v;
            switch(op->aux){case 0:v=a&b;break;case 1:v=a|b;break;case 2:v=a^b;break;default:v=a&b;C_FLAGS(((v&sign_bit_for_bits(bits))?UINT64_C(0x80000000):0)|(v==0?UINT64_C(0x40000000):0));break;}C_WRITE(op->dst,v&mask);C_ADVANCE();}
        thread_C_NOP:;C_ADVANCE();

        thread_C_VLOG:;avz_native_logical_vector_execute(cpu_state,op);C_ADVANCE();

compact_cold:
            C_SYNC();cpu_state->pc=pc;cpu_state->pstate=flags;
            int execution_status=execute_decoded_instruction(&instructions[index],cpu_state,read_memory,write_memory,can_access_memory,read_system_register,write_system_register,execute_system_instruction,exception_return,synchronous_exception,wait,uses_fast_memory_context,memory_context);if(!execution_status){
                pc=cpu_state->pc;flags=cpu_state->pstate;result.status=AVZ_NATIVE_STATUS_UNSUPPORTED;result.unsupported_instruction=instructions[index].raw;goto compact_done;
            }
            result.generic_dispatches++;next=cpu_state->pc;flags=cpu_state->pstate;
            if(execution_status==AVZ_NATIVE_WAIT_YIELD){pc=next;result.steps++;result.status=AVZ_NATIVE_STATUS_YIELDED;goto compact_done;}
            if(cpu_state->halted){pc=next;result.steps++;result.status=AVZ_NATIVE_STATUS_HALTED;goto compact_done;}
            if(next!=pc+4)C_CONTROL_ADVANCE();
            C_ADVANCE();

        thread_C_PAIR32:;thread_C_PAIR64:;{
            uint64_t base=C_READ(op->a),address=base+((op->aux&16)?0:(int64_t)op->immediate),first,second;
            if(op->aux&1){
                if(!avz_native_sparse_ram_read_pair_hit(memory_context,address,op->shift,&first,&second))goto compact_cold;
                if(op->aux&2){first=(uint64_t)(int64_t)(int32_t)first;second=(uint64_t)(int64_t)(int32_t)second;}
                C_WRITE(op->dst,first);C_WRITE(op->b,second);
            }else{
                if(!avz_native_sparse_ram_write_pair_hit(memory_context,address,op->shift,C_READ(op->dst),C_READ(op->b)))goto compact_cold;
                clear_exclusive_reservation(cpu_state);
            }
            if(op->aux&8)C_WRITE(op->a,base+(int64_t)op->immediate);
            C_ADVANCE();
        }
        thread_C_REGOFF32:;thread_C_REGOFF64:;{
            uint64_t offset,value;unsigned width=op->opcode==C_REGOFF64?8:4;
            if(!avz_native_hot_register_offset(C_READ(op->b),op->condition,op->shift,&offset))goto compact_cold;
            uint64_t address=C_READ(op->a)+offset;C_SYNC();cpu_state->pc=pc;cpu_state->pstate=flags;
            if(op->aux&1){
                int ok=width==8?avz_native_sparse_ram_read64(memory_context,address,&value):avz_native_sparse_ram_read32(memory_context,address,&value);
                if(!ok)goto compact_done;C_WRITE(op->dst,value);
            }else{
                int ok=width==8?avz_native_sparse_ram_write64(memory_context,address,C_READ(op->dst)):avz_native_sparse_ram_write32(memory_context,address,C_READ(op->dst));
                if(!ok)goto compact_done;clear_exclusive_reservation(cpu_state);
            }
            C_ADVANCE();
        }

thread_C_END:;
    result.steps+=instruction_count-index;index=instruction_count;pc=base_pc+4*instruction_count;
    if(result.steps>=max_steps)result.status=AVZ_NATIVE_STATUS_MAX_STEPS;
    goto compact_block_done;
compact_block_done:;
    AVZNativeDirectLink *edge=NULL;
    if(native_context->continuation)edge=avz_compact_checkpoint_edge(native_context,native_context->continuation,&result,&pc,&flags,result.status==AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,0);
    if(edge){
        cpu_state->pc=pc;cpu_state->pstate=flags;
        if(avz_native_hot_stream_run(native_context,edge->prepared_ops,edge->prepared_count,pc,max_steps,result,&hot_callbacks,&result))return result;
        instructions=edge->prepared_instructions;instruction_count=edge->prepared_count;
        ops=edge->prepared_ops;base_pc=pc;index=0;instruction_pcs=NULL;block_offsets=NULL;
        fused_block_count=0;result.status=AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
        C_DISPATCH();
    }
    goto compact_finish;
compact_done:
    if(native_context->continuation)(void)avz_compact_checkpoint_edge(native_context,native_context->continuation,&result,&pc,&flags,0,0);
compact_finish:;
    cpu_state->pc=pc;cpu_state->pstate=flags;
#undef C_SYNC
#undef C_CONTROL_ADVANCE
#undef C_ADVANCE
#undef C_DISPATCH
#undef C_READ
#undef C_WRITE
#undef C_FLAGS
#undef C_ALU_IMM
#undef C_ALU_REG
    return result;

}


static AVZNativeBlockResult avz_native_run_threaded_decoded_block_cpu_mapped_span(
    const AVZNativeInstruction *restrict instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    AVZNativeCPU *cpu_state,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *restrict memory_context,
    uint8_t *restrict semantic_hints,
    const uint8_t *restrict semantic_candidates,
    const uint64_t *restrict instruction_pcs,
    const uint16_t *restrict block_offsets,
    size_t first_block,
    size_t first_index,
    size_t fused_block_count,
    const AVZNativeBlockCache *block_cache,
    uint64_t code_mutation_epoch,
    uint64_t shared_code_mutation_epoch,
    int uses_fast_memory_context,
    const AVZNativeExecutionSpan *execution_span,
    const AVZNativeCompactOp *restrict ops, AVZNativeExecutionContext *native_context
) {
    const ACEPlan *ace_plan = NULL;
    ACEPlanTrial trial = {0};
    int loop_candidate = 0;
    if (native_context && native_context->ace_cache &&
        !instruction_pcs && execution_span && execution_span->block && instruction_count &&
        instruction_count <= AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS && cpu_state->pc == base_pc) {
        const uint64_t *code = avz_native_block_cache_code_mutation_epoch_token(block_cache);
        const uint64_t *shared = avz_native_block_cache_shared_code_mutation_epoch_token(block_cache);
        AVZNativeBlockResult early = {.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK};
        if (!avz_native_execution_span_is_current(execution_span, code, &code_mutation_epoch,
                                                  shared, &shared_code_mutation_epoch))
            return early;
        native_context->ace_stats.block_visits++;
        ace_ir add;
        unsigned counter;
        loop_candidate = avz_ace_counted_loop_operands(instructions, instruction_count, &add, &counter);
        ace_plan = ace_plan_sampled_lookup(native_context->ace_cache, instructions,
                                           (unsigned)instruction_count, 0, &trial);
        if (loop_candidate) trial = (ACEPlanTrial){0};
        native_context->ace_stats.planned_blocks += ace_plan != NULL;
    }
    AVZNativeBlockResult result = avz_native_run_threaded_decoded_block_cpu_mapped_span_selected(
        instructions, instruction_count, base_pc, max_steps, cpu_state,
        read_memory, write_memory, can_access_memory, fill_memory, read_system_register,
        write_system_register, execute_system_instruction, exception_return, synchronous_exception,
        wait, memory_context, semantic_hints, semantic_candidates, instruction_pcs, block_offsets,
        first_block, first_index, fused_block_count, block_cache, code_mutation_epoch,
        shared_code_mutation_epoch, uses_fast_memory_context, execution_span, ops, native_context,
        trial.arm == 1 ? NULL : ace_plan, loop_candidate);
    if (trial.begin && result.steps == instruction_count && !result.unsupported_instruction &&
        (!native_context->continuation || !native_context->continuation->used)) {
        uint64_t end = ace_clock_ns();
        if (end > trial.begin)
            ace_plan_observe_time(native_context->ace_cache, ace_plan, trial.arm,
                end - trial.begin, cpu_state->pc - base_pc, false);
    }
    return result;
}

static uint64_t avz_native_mix_u64(uint64_t value);

static inline void avz_native_sample_hot_pc(
    AVZNativeExecutionContext *context,
    uint64_t pc,
    const AVZNativeInstruction *instructions,
    size_t instruction_count
) {
    if (!context->hot_pc_profiling_enabled) {
        return;
    }
    context->hot_pc_sample_clock++;
    if ((context->hot_pc_sample_clock &
         (AVZ_NATIVE_HOT_PC_SAMPLE_INTERVAL - 1)) != 0) {
        return;
    }

    if (context->ace_profile && instruction_count && instruction_count <= AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS) {
        size_t slot = context->ace_stats.profiled_blocks++ % AVZ_ACE_PROFILE_CAPACITY;
        AVZACEProfileRow *row = &context->ace_profile[slot];
        row->count = (uint8_t)instruction_count;
        for (size_t i = 0; i < instruction_count; ++i) row->words[i] = instructions[i].raw;
    }

    uint64_t hash = avz_native_mix_u64(pc >> 2);
    uint64_t link_register = context->cpu.x[30];
    size_t base = (size_t)(hash & (AVZ_NATIVE_HOT_PC_SET_COUNT - 1)) *
        AVZ_NATIVE_HOT_PC_WAYS;
    size_t victim = base;
    for (size_t way = 0; way < AVZ_NATIVE_HOT_PC_WAYS; way++) {
        AVZNativeHotPC *entry = &context->hot_pcs[base + way];
        if (entry->pc == pc) {
            entry->samples++;
            if (entry->link_register == link_register) {
                entry->link_register_votes++;
            } else if (entry->link_register_votes != 0) {
                entry->link_register_votes--;
            } else {
                entry->link_register = link_register;
                entry->link_register_votes = 1;
            }
            return;
        }
        if (entry->samples == 0) {
            entry->pc = pc;
            entry->samples = 1;
            entry->link_register = link_register;
            entry->link_register_votes = 1;
            entry->instruction_count = (uint8_t)(
                instruction_count < 4 ? instruction_count : 4
            );
            entry->instruction0 = entry->instruction_count > 0
                ? instructions[0].raw : 0;
            entry->instruction1 = entry->instruction_count > 1
                ? instructions[1].raw : 0;
            entry->instruction2 = entry->instruction_count > 2
                ? instructions[2].raw : 0;
            entry->instruction3 = entry->instruction_count > 3
                ? instructions[3].raw : 0;
            return;
        }
        if (entry->samples < context->hot_pcs[victim].samples) {
            victim = base + way;
        }
    }

    // Space-Saving retains frequent PCs under bounded collision pressure.
    uint64_t inherited_samples = context->hot_pcs[victim].samples;
    context->hot_pcs[victim].pc = pc;
    context->hot_pcs[victim].samples = inherited_samples + 1;
    context->hot_pcs[victim].link_register = link_register;
    context->hot_pcs[victim].link_register_votes = 1;
    context->hot_pcs[victim].instruction_count = (uint8_t)(
        instruction_count < 4 ? instruction_count : 4
    );
    context->hot_pcs[victim].instruction0 =
        context->hot_pcs[victim].instruction_count > 0
            ? instructions[0].raw : 0;
    context->hot_pcs[victim].instruction1 =
        context->hot_pcs[victim].instruction_count > 1
            ? instructions[1].raw : 0;
    context->hot_pcs[victim].instruction2 =
        context->hot_pcs[victim].instruction_count > 2
            ? instructions[2].raw : 0;
    context->hot_pcs[victim].instruction3 =
        context->hot_pcs[victim].instruction_count > 3
            ? instructions[3].raw : 0;
}

/* Keep the disabled profiling guard before cross-TU metadata accessors.
 * Function arguments are otherwise evaluated before sample_hot_pc can return. */
static inline void avz_native_sample_block_hot_pc(
    AVZNativeExecutionContext *context, const AVZNativeDecodedBlock *block
) {
    if (!context->hot_pc_profiling_enabled) return;
    avz_native_sample_hot_pc(context, avz_native_decoded_block_pc(block),
        avz_native_decoded_block_instructions(block),
        avz_native_decoded_block_instruction_count(block));
}

static size_t avz_native_source_link_set_base(
    const AVZNativeDecodedBlock *block,
    uint64_t serial
) {
    uint64_t value = ((uint64_t)(uintptr_t)block >> 4) ^ serial;
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    return (size_t)(value & (AVZ_NATIVE_RECENT_LINK_SET_COUNT - 1)) *
        AVZ_NATIVE_RECENT_LINK_WAYS;
}

static size_t avz_native_exact_link_set_base(
    const AVZNativeDecodedBlock *block,
    uint64_t serial,
    const AVZNativeBlockKey *target_key
) {
    uint64_t value = ((uint64_t)(uintptr_t)block >> 4) ^
        avz_native_mix_u64(serial);
    if (target_key != NULL) {
        value ^= avz_native_mix_u64(target_key->pc >> 2);
        value ^= avz_native_mix_u64(target_key->current_el);
    }
    value = avz_native_mix_u64(value);
    return (size_t)(value & (AVZ_NATIVE_DIRECT_LINK_SET_COUNT - 1)) *
        AVZ_NATIVE_DIRECT_LINK_WAYS;
}

static uint64_t avz_native_mix_u64(uint64_t value) {
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    value ^= value >> 31;
    return value;
}

static AVZNativeBlockKey avz_native_canonical_block_key(
    const AVZNativeBlockKey *key
) {
    AVZNativeBlockKey canonical = *key;
    if ((canonical.pc >> 63) != 0) {
        canonical.ttbr0_el1 = 0;
        canonical.ttbr1_el1 &= AVZ_NATIVE_TTBR_BASE_MASK;
    } else {
        canonical.ttbr0_el1 &= AVZ_NATIVE_TTBR_BASE_MASK;
        canonical.ttbr1_el1 = 0;
    }
    return canonical;
}

static int avz_native_block_contexts_match(
    const AVZNativeBlockKey *left,
    const AVZNativeBlockKey *right
) {
    return left->sctlr_el1 == right->sctlr_el1 &&
        left->tcr_el1 == right->tcr_el1 &&
        left->ttbr0_el1 == right->ttbr0_el1 &&
        left->ttbr1_el1 == right->ttbr1_el1 &&
        left->current_el == right->current_el;
}

static uint64_t avz_native_superblock_context_hash(
    AVZNativeExecutionContext *context,
    const AVZNativeBlockKey *key
) {
    if (context->superblock_context_valid &&
        avz_native_block_contexts_match(
            &context->superblock_context_key,
            key
        )) {
        return context->superblock_context_hash;
    }
    uint64_t hash = avz_native_mix_u64(key->sctlr_el1);
    hash ^= avz_native_mix_u64(key->tcr_el1);
    hash ^= avz_native_mix_u64(key->ttbr0_el1);
    hash ^= avz_native_mix_u64(key->ttbr1_el1);
    hash ^= avz_native_mix_u64(key->current_el);
    context->superblock_context_key = *key;
    context->superblock_context_hash = hash;
    context->superblock_context_valid = 1;
    return hash;
}

static size_t avz_native_superblock_index(
    AVZNativeExecutionContext *context,
    const AVZNativeBlockKey *key
) {
    uint64_t hash = avz_native_mix_u64(key->pc) ^
        avz_native_superblock_context_hash(context, key);
    return (size_t)(hash & (AVZ_NATIVE_SUPERBLOCK_SET_COUNT - 1)) *
        AVZ_NATIVE_SUPERBLOCK_WAYS;
}

static size_t avz_native_superblock_front_index(
    AVZNativeExecutionContext *context,
    const AVZNativeBlockKey *key
) {
    uint64_t pc = key->pc >> 2;
    uint64_t hash = pc ^ (pc >> 11) ^
        avz_native_superblock_context_hash(context, key);
    return (size_t)(hash & (AVZ_NATIVE_SUPERBLOCK_FRONT_COUNT - 1));
}

static int avz_native_block_keys_match(
    const AVZNativeBlockKey *left,
    const AVZNativeBlockKey *right
) {
    return left->pc == right->pc &&
        left->sctlr_el1 == right->sctlr_el1 &&
        left->tcr_el1 == right->tcr_el1 &&
        left->ttbr0_el1 == right->ttbr0_el1 &&
        left->ttbr1_el1 == right->ttbr1_el1 &&
        left->current_el == right->current_el;
}

static uint64_t avz_native_next_direct_link_clock(
    AVZNativeExecutionContext *context
) {
    context->direct_link_clock++;
    if (context->direct_link_clock == 0) {
        for (size_t index = 0; index < AVZ_NATIVE_DIRECT_LINK_COUNT; index++) {
            context->direct_links[index].last_used = 0;
        }
        for (size_t index = 0; index < AVZ_NATIVE_RECENT_LINK_COUNT; index++) {
            context->recent_links[index].last_used = 0;
        }
        context->direct_link_clock = 1;
    }
    return context->direct_link_clock;
}

static AVZNativeDirectLink *avz_native_find_direct_link(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeDecodedBlock *source,
    uint64_t source_serial,
    const AVZNativeBlockKey *target_key
) {
    size_t base = avz_native_exact_link_set_base(
        source, source_serial, target_key
    );
    for (size_t way = 0; way < AVZ_NATIVE_DIRECT_LINK_WAYS; way++) {
        AVZNativeDirectLink *link = &context->direct_links[base + way];
        if (link->source != source ||
            link->source_serial != source_serial ||
            !avz_native_block_keys_match(&link->target_key, target_key)) {
            continue;
        }
        if (avz_native_direct_link_is_current(
                link,
                cache,
                source,
                source_serial,
                target_key
            )) {
            link->last_used = avz_native_next_direct_link_clock(context);
            return link;
        }
    }
    return NULL;
}

static AVZNativeDirectLink *avz_native_find_recent_direct_link(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeDecodedBlock *source,
    uint64_t source_serial,
    const AVZNativeBlockKey *key_template
) {
    size_t base = avz_native_source_link_set_base(source, source_serial);
    AVZNativeDirectLink *recent = NULL;
    for (size_t way = 0; way < AVZ_NATIVE_RECENT_LINK_WAYS; way++) {
        AVZNativeDirectLink *link = &context->recent_links[base + way];
        if (link->source != source ||
            link->source_serial != source_serial ||
            !avz_native_block_contexts_match(
                &link->target_key,
                key_template
            )) {
            continue;
        }
        AVZNativeBlockKey target_key = *key_template;
        target_key.pc = link->target_key.pc;
        if (avz_native_direct_link_is_current(
                link,
                cache,
                source,
                source_serial,
                &target_key
            ) && (recent == NULL || link->last_used > recent->last_used)) {
            recent = link;
        }
    }
    if (recent != NULL) {
        recent->last_used = avz_native_next_direct_link_clock(context);
    }
    return recent;
}

static void avz_native_store_direct_link(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    AVZNativeDirectLink *links,
    size_t base,
    size_t way_count,
    const AVZNativeDecodedBlock *source,
    const AVZNativeDecodedBlock *target,
    uint64_t source_serial,
    uint64_t target_serial,
    const AVZNativeBlockKey *target_key
) {
    AVZNativeDirectLink *slot = NULL;
    AVZNativeDirectLink *oldest = &links[base];
    for (size_t way = 0; way < way_count; way++) {
        AVZNativeDirectLink *candidate = &links[base + way];
        if (candidate->source == source &&
            candidate->source_serial == source_serial &&
            avz_native_block_keys_match(&candidate->target_key, target_key)) {
            slot = candidate;
            break;
        }
        if (candidate->source == NULL ||
            !avz_native_serial_token_matches(
                candidate->source_serial_token,
                candidate->source_serial
            ) ||
            !avz_native_serial_token_matches(
                candidate->target_serial_token,
                candidate->target_serial
            )) {
            slot = candidate;
            break;
        }
        if (candidate->last_used < oldest->last_used) {
            oldest = candidate;
        }
    }
    if (slot == NULL) {
        slot = oldest;
    }
    *slot = (AVZNativeDirectLink){
        .source = source,
        .target = target,
        .source_serial_token =
            avz_native_decoded_block_serial_token(cache, source),
        .target_serial_token =
            avz_native_decoded_block_serial_token(cache, target),
        .source_serial = source_serial,
        .target_serial = target_serial,
        .target_key = *target_key,
        .code_mutation_epoch =
            avz_native_block_cache_code_mutation_epoch(cache),
        .shared_code_mutation_epoch =
            avz_native_block_cache_shared_code_mutation_epoch(cache),
        .last_used = avz_native_next_direct_link_clock(context),
        .prepared_cache = cache,
        .prepared_reset = avz_native_block_cache_reset_epoch(cache),
        .prepared_count = (uint16_t)avz_native_decoded_block_instruction_count(target),
        .prepared_instructions = avz_native_decoded_block_instructions(target),
        .prepared_barrier = avz_native_decoded_block_is_chain_barrier(target)|(avz_native_decoded_block_requires_host_checkpoint(target)<<1)
    };
    if(context->sparse_ram){
        const AVZNativeCompactOp *ops=avz_native_decoded_block_compact_ops(cache,target);
        if(ops&&!(ops[0].opcode&128u))slot->prepared_ops=ops;
    }
}

static void avz_native_record_direct_link(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeDecodedBlock *source,
    const AVZNativeDecodedBlock *target,
    uint64_t source_serial,
    uint64_t target_serial,
    const AVZNativeBlockKey *target_key,
    int record_recent
) {
    size_t exact_base = avz_native_exact_link_set_base(
        source, source_serial, target_key
    );
    avz_native_store_direct_link(
        context,
        cache,
        context->direct_links,
        exact_base,
        AVZ_NATIVE_DIRECT_LINK_WAYS,
        source,
        target,
        source_serial,
        target_serial,
        target_key
    );

    /* The prepared stream follows the next PC, so it never queries the
     * source-only table used to predict targets when composing superblocks. */
    if (!record_recent) return;
    size_t recent_base = avz_native_source_link_set_base(
        source, source_serial
    );
    avz_native_store_direct_link(
        context,
        cache,
        context->recent_links,
        recent_base,
        AVZ_NATIVE_RECENT_LINK_WAYS,
        source,
        target,
        source_serial,
        target_serial,
        target_key
    );
}

AVZNativeExecutionContext *avz_native_execution_context_create(void) {
    return calloc(1, sizeof(AVZNativeExecutionContext));
}


AVZNativeACEStatistics avz_native_execution_context_ace_statistics(const AVZNativeExecutionContext *ctx) {
    AVZNativeACEStatistics stats = ctx ? ctx->ace_stats : (AVZNativeACEStatistics){0};
    if (ctx && ctx->ace_cache) {
        stats.cache_lookups = ctx->ace_cache->lookups;
        stats.cache_hits = ctx->ace_cache->hits;
        stats.constructions = ctx->ace_cache->constructions;
        stats.promotions = ctx->ace_cache->promotions;
        stats.demotions = ctx->ace_cache->demotions;
        stats.evictions = ctx->ace_cache->evictions;
        stats.cache_bytes = sizeof(*ctx->ace_cache);
        stats.cache_admission_skips = ctx->ace_cache->admission_skips;
        stats.construction_ns = ctx->ace_cache->construction_ns;
        stats.scalar_samples = ctx->ace_cache->scalar_samples;
        stats.fused_samples = ctx->ace_cache->fused_samples;
        stats.scalar_sample_ns = ctx->ace_cache->scalar_ns;
        stats.fused_sample_ns = ctx->ace_cache->fused_ns;
        stats.timing_demotions = ctx->ace_cache->timing_demotions;
        stats.hint_hits = ctx->ace_cache->hint_hits;
        stats.negative_hint_hits = ctx->ace_cache->negative_hint_hits;
        stats.lookup_samples = ctx->ace_cache->lookup_samples;
        stats.lookup_ns = ctx->ace_cache->lookup_ns;
        stats.miss_samples = ctx->ace_cache->miss_samples;
        stats.miss_lookup_ns = ctx->ace_cache->miss_lookup_ns;
        stats.miss_block_samples = ctx->ace_cache->miss_block_samples;
        stats.miss_block_ns = ctx->ace_cache->miss_block_ns;
    }
    return stats;
}

AVZNativeExecutionContext *avz_native_execution_context_create_full_system(void) {
    AVZNativeExecutionContext *ctx = avz_native_execution_context_create();
    if (!ctx) return NULL;
    ctx->hot_pc_profiling_enabled = 1;
    ctx->ace_cache = ace_plan_cache_create();
    ctx->ace_profile = calloc(AVZ_ACE_PROFILE_CAPACITY, sizeof(*ctx->ace_profile));
    return ctx;
}

int avz_native_execution_context_load_ace_cache(AVZNativeExecutionContext *ctx, const char *path) {
    return ctx && ctx->ace_cache && path && ace_plan_cache_load(ctx->ace_cache, path);
}

int avz_native_execution_context_save_ace_cache(AVZNativeExecutionContext *ctx, const char *path) {
    return ctx && ctx->ace_cache && path && ace_plan_cache_save(ctx->ace_cache, path);
}

static bool avz_ace_store_profile(int fd, const void *source) {
    const AVZNativeExecutionContext *ctx = source;
    uint64_t end = ctx->ace_stats.profiled_blocks;
    uint64_t start = end > AVZ_ACE_PROFILE_CAPACITY ? end - AVZ_ACE_PROFILE_CAPACITY : 0;
    for (uint64_t i = start; i < end; ++i) {
        const AVZACEProfileRow *row = &ctx->ace_profile[i % AVZ_ACE_PROFILE_CAPACITY];
        char line[AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS * 9 + 1];
        for (unsigned j = 0; j < row->count; ++j)
            snprintf(line + j * 9, 10, "%08x%c", row->words[j], j + 1 == row->count ? '\n' : ' ');
        if (!ace_store_write(fd, (const uint8_t *)line, 9 * row->count)) return false;
    }
    return true;
}

int avz_native_execution_context_save_ace_profile(const AVZNativeExecutionContext *ctx, const char *path) {
    return ctx && ctx->ace_profile && ace_store_replace(path, ctx, avz_ace_store_profile);
}

void avz_native_execution_context_set_cache_preserving_callbacks(
    AVZNativeExecutionContext *context, uint8_t enabled
) {
    if (context != NULL) context->cpu.cache_preserving_callbacks = enabled != 0;
}

void avz_native_execution_context_set_native_fp_environment(
    AVZNativeExecutionContext *context, uint8_t enabled
) {
    if (context == NULL) return;
    context->cpu.native_fp_environment = enabled != 0;
    if (enabled) {
        context->cpu.fpcr &= AVZ_NATIVE_FPCR_ENVIRONMENT_MASK;
        context->cpu.fpsr &= AVZ_NATIVE_FPSR_ENVIRONMENT_MASK;
    }
}

void avz_native_execution_context_set_local_el0_registers(
    AVZNativeExecutionContext *context, uint8_t enabled
) {
    if (context != NULL) context->cpu.local_el0_registers = enabled != 0;
}

void avz_native_execution_context_set_atomic_callback(
    AVZNativeExecutionContext *context, AVZNativeAtomicInstructionCallback callback,
    void *opaque
) {
    if (context == NULL) return;
    context->cpu.atomic_instruction = callback;
    context->cpu.atomic_instruction_context = opaque;
}

void avz_native_execution_context_destroy(AVZNativeExecutionContext *context) {
    if (context == NULL) {
        return;
    }
    for (size_t index = 0; index < AVZ_NATIVE_SUPERBLOCK_COUNT; index++) {
        free(context->superblocks[index].instructions);
    }
    free(context->resident_dispatch);
    ace_plan_cache_free(context->ace_cache);
    free(context->ace_profile);
    free(context);
}

void avz_native_execution_context_load(
    AVZNativeExecutionContext *context,
    const uint64_t *x31,
    const uint64_t *v32_low,
    const uint64_t *v32_high,
    uint64_t sp,
    uint64_t pc,
    uint64_t pstate,
    uint64_t fpcr,
    uint64_t fpsr,
    uint64_t exclusive_address,
    uint8_t exclusive_size,
    uint8_t exclusive_valid,
    uint8_t halted
) {
    if (context == 0 || x31 == 0) {
        return;
    }
    const uint64_t preserved_generation =
        context->cpu.exclusive_valid != 0 && exclusive_valid != 0 &&
        context->cpu.exclusive_address == exclusive_address &&
        context->cpu.exclusive_size == exclusive_size
            ? context->cpu.exclusive_generation
            : 0;
    avz_native_execution_context_load_with_exclusive_generation(
        context,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        exclusive_address,
        preserved_generation,
        exclusive_size,
        exclusive_valid,
        halted
    );
}

void avz_native_execution_context_load_with_exclusive_generation(
    AVZNativeExecutionContext *context,
    const uint64_t *x31,
    const uint64_t *v32_low,
    const uint64_t *v32_high,
    uint64_t sp,
    uint64_t pc,
    uint64_t pstate,
    uint64_t fpcr,
    uint64_t fpsr,
    uint64_t exclusive_address,
    uint64_t exclusive_generation,
    uint8_t exclusive_size,
    uint8_t exclusive_valid,
    uint8_t halted
) {
    if (context == 0 || x31 == 0) {
        return;
    }
    context->sparse_ram=NULL;context->guard_window=NULL;context->compact_zero=0;context->compact_discard=0;
    copy_registers_to_cpu(
        &context->cpu,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        exclusive_address,
        exclusive_size,
        exclusive_valid,
        halted
    );
    context->cpu.exclusive_generation = exclusive_valid != 0
        ? exclusive_generation
        : 0;
    avz_native_execution_context_reset_chain(context);
}

void avz_native_execution_context_reset_chain(AVZNativeExecutionContext *context) {
    if (!context) return;
    context->last_block = NULL;
    context->last_block_serial = 0;
}

void avz_native_execution_context_store(
    const AVZNativeExecutionContext *context,
    uint64_t *x31,
    uint64_t *v32_low,
    uint64_t *v32_high,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint64_t *fpcr,
    uint64_t *fpsr,
    uint64_t *exclusive_address,
    uint8_t *exclusive_size,
    uint8_t *exclusive_valid,
    uint8_t *halted
) {
    avz_native_execution_context_store_with_exclusive_generation(
        context,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        exclusive_address,
        NULL,
        exclusive_size,
        exclusive_valid,
        halted
    );
}

void avz_native_execution_context_store_with_exclusive_generation(
    const AVZNativeExecutionContext *context,
    uint64_t *x31,
    uint64_t *v32_low,
    uint64_t *v32_high,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint64_t *fpcr,
    uint64_t *fpsr,
    uint64_t *exclusive_address,
    uint64_t *exclusive_generation,
    uint8_t *exclusive_size,
    uint8_t *exclusive_valid,
    uint8_t *halted
) {
    if (context == 0 || x31 == 0 || sp == 0 || pc == 0 ||
        pstate == 0 || halted == 0) {
        return;
    }
    copy_cpu_to_registers(
        &context->cpu,
        x31,
        v32_low,
        v32_high,
        sp,
        pc,
        pstate,
        fpcr,
        fpsr,
        exclusive_address,
        exclusive_size,
        exclusive_valid,
        halted
    );
    if (exclusive_generation != NULL) {
        *exclusive_generation = context->cpu.exclusive_valid != 0
            ? context->cpu.exclusive_generation
            : 0;
    }
}

uint64_t avz_native_execution_context_pc(
    const AVZNativeExecutionContext *context
) {
    return context == 0 ? 0 : context->cpu.pc;
}

uint64_t avz_native_execution_context_pstate(
    const AVZNativeExecutionContext *context
) {
    return context == 0 ? 0 : context->cpu.pstate;
}

uint8_t avz_native_execution_context_halted(
    const AVZNativeExecutionContext *context
) {
    return context == 0 ? 0 : context->cpu.halted;
}

size_t avz_native_execution_context_copy_hot_pcs(
    const AVZNativeExecutionContext *context,
    AVZNativeHotPC *entries,
    size_t capacity
) {
    if (context == NULL || entries == NULL || capacity == 0) {
        return 0;
    }

    size_t copied = 0;
    size_t entry_count = AVZ_NATIVE_HOT_PC_SET_COUNT *
        AVZ_NATIVE_HOT_PC_WAYS;
    for (size_t source = 0; source < entry_count; source++) {
        AVZNativeHotPC candidate = context->hot_pcs[source];
        if (candidate.samples == 0) {
            continue;
        }

        size_t insertion = 0;
        while (insertion < copied &&
               entries[insertion].samples >= candidate.samples) {
            insertion++;
        }
        if (insertion >= capacity) {
            continue;
        }
        size_t last = copied < capacity ? copied : capacity - 1;
        while (last > insertion) {
            entries[last] = entries[last - 1];
            last--;
        }
        entries[insertion] = candidate;
        if (copied < capacity) {
            copied++;
        }
    }
    return copied;
}

void avz_native_execution_context_reset_hot_pc_profile(
    AVZNativeExecutionContext *context
) {
    if (context == NULL) {
        return;
    }
    memset(context->hot_pcs, 0, sizeof(context->hot_pcs));
    context->hot_pc_sample_clock = 0;
}

void avz_native_execution_context_set_hot_pc_profiling(
    AVZNativeExecutionContext *context,
    int enabled
) {
    if (context == NULL) {
        return;
    }
    context->hot_pc_profiling_enabled = enabled != 0;
}

static int avz_native_block_is_chain_barrier(
    const AVZNativeDecodedBlock *block
) {
    return avz_native_decoded_block_is_chain_barrier(block);
}

static int avz_native_block_requires_host_checkpoint(
    const AVZNativeDecodedBlock *block
) {
    return avz_native_decoded_block_requires_host_checkpoint(block);
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
static inline AVZNativeSuperblock *avz_native_validate_superblock(
    AVZNativeSuperblock *superblock,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key,
    uint64_t mutation_epoch,
    uint64_t code_mutation_epoch,
    uint64_t shared_code_mutation_epoch,
    uint64_t reset_epoch
) {
    if (superblock == NULL || !superblock->valid ||
        !avz_native_block_keys_match(&superblock->key, key)) {
        return NULL;
    }
    if (superblock->count < 2 || superblock->instructions == NULL ||
        superblock->instruction_pcs == NULL) {
        superblock->valid = 0;
        return NULL;
    }
    if (superblock->cache != cache ||
        superblock->reset_epoch != reset_epoch) {
        superblock->valid = 0;
        return NULL;
    }
    /*
     * Do not re-walk every executable page for an unchanged code epoch.
     * Writes/remaps/TLBI advance the cache epoch; only that transition needs
     * the bounded page-generation validation below.
     */
    int shared_code_changed =
        superblock->shared_code_mutation_epoch !=
            shared_code_mutation_epoch;
    if (superblock->code_mutation_epoch != code_mutation_epoch ||
        shared_code_changed) {
        for (size_t slot = 0; slot < superblock->count; slot++) {
            /* The trace owns its instructions, but not these cache entries.
             * Never validate replacement code on behalf of the old trace. */
            if (!avz_native_serial_token_matches(
                    superblock->serial_tokens[slot],
                    superblock->serials[slot])) {
                superblock->valid = 0;
                return NULL;
            }
            int duplicate = 0;
            for (size_t earlier = 0; earlier < slot; earlier++) {
                if (superblock->blocks[earlier] == superblock->blocks[slot]) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) {
                continue;
            }
            if (!avz_native_decoded_block_code_is_current(
                    cache,
                    superblock->blocks[slot]
                )) {
                superblock->valid = 0;
                return NULL;
            }
        }
        if (shared_code_changed) {
            superblock->shared_code_mutation_epoch =
                shared_code_mutation_epoch;
        }
    }
    if (superblock->requires_cache_residency &&
        superblock->mutation_epoch != mutation_epoch) {
        for (size_t slot = 0; slot < superblock->count; slot++) {
            if (!avz_native_serial_token_matches(
                    superblock->serial_tokens[slot],
                    superblock->serials[slot]
                )) {
                superblock->valid = 0;
                return NULL;
            }
        }
        superblock->mutation_epoch = mutation_epoch;
    }
    if (superblock->code_mutation_epoch != code_mutation_epoch) {
        for (size_t slot = 0;
             slot < superblock->code_page_count;
             slot++) {
            const uint64_t *token =
                superblock->code_page_generation_tokens[slot];
            if (token == NULL ||
                *token != superblock->code_page_generations[slot]) {
                superblock->valid = 0;
                return NULL;
            }
        }
        superblock->code_mutation_epoch = code_mutation_epoch;
    }
    return superblock;
}

static int avz_native_revalidate_execution_span(
    const AVZNativeExecutionSpan *span,
    uint64_t *code_epoch, uint64_t *shared_epoch
) {
    AVZNativeBlockCache *cache = span->cache;
    uint64_t reset = avz_native_block_cache_reset_epoch(cache);
    uint64_t mutation = avz_native_block_cache_mutation_epoch(cache);
    uint64_t code = avz_native_block_cache_code_mutation_epoch(cache);
    uint64_t shared = avz_native_block_cache_shared_code_mutation_epoch(cache);
    if (reset != span->reset_epoch) return 0;
    AVZNativeSuperblock *trace = (AVZNativeSuperblock *)span->superblock;
    int valid;
    if (trace != NULL) {
        valid = avz_native_validate_superblock(trace, cache, &span->key,
            mutation, code, shared, reset) != NULL;
    } else {
        valid = avz_native_serial_token_matches(span->serial_token, span->serial) &&
            avz_native_block_cache_validate_block(cache, span->block,
                span->serial, &span->key) &&
            avz_native_decoded_block_code_is_current(cache, span->block);
    }
    /* Translation validation can invoke host code. Never acknowledge an epoch
     * published during that validation, or a recycled selected entry. */
    if (!valid || reset != avz_native_block_cache_reset_epoch(cache) ||
        mutation != avz_native_block_cache_mutation_epoch(cache) ||
        code != avz_native_block_cache_code_mutation_epoch(cache) ||
        shared != avz_native_block_cache_shared_code_mutation_epoch(cache) ||
        (trace == NULL && !avz_native_serial_token_matches(
            span->serial_token, span->serial))) {
        if (trace != NULL) trace->valid = 0;
        return 0;
    }
    *code_epoch = code;
    *shared_epoch = shared;
    return 1;
}

static AVZNativeExecutionSpan avz_native_selected_execution_span(
    AVZNativeBlockCache *cache, const AVZNativeDecodedBlock *block,
    const AVZNativeBlockKey *key
) {
    const uint64_t *serial_token = avz_native_decoded_block_serial_token(cache, block);
    return (AVZNativeExecutionSpan) {
        .cache = cache, .block = block, .key = *key,
        .serial_token = serial_token,
        .serial = serial_token ? *serial_token : 0,
        .reset_epoch = avz_native_block_cache_reset_epoch(cache)
    };
}

__attribute__((noinline))
static AVZNativeSuperblock *avz_native_find_superblock_slow(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key,
    int *front_hit, size_t front_index
) {
    if (front_hit != NULL) {
        *front_hit = 0;
    }
    uint64_t mutation_epoch = avz_native_block_cache_mutation_epoch(cache);
    uint64_t code_mutation_epoch =
        avz_native_block_cache_code_mutation_epoch(cache);
    uint64_t shared_code_mutation_epoch =
        avz_native_block_cache_shared_code_mutation_epoch(cache);
    uint64_t reset_epoch = avz_native_block_cache_reset_epoch(cache);
    AVZNativeSuperblock *superblock = avz_native_validate_superblock(
        context->superblock_front[front_index],
        cache,
        key,
        mutation_epoch,
        code_mutation_epoch,
        shared_code_mutation_epoch,
        reset_epoch
    );
    if (superblock != NULL) {
        if (front_hit != NULL) {
            *front_hit = 1;
        }
        return superblock;
    }

    size_t base = avz_native_superblock_index(context, key);
    for (size_t way = 0; way < AVZ_NATIVE_SUPERBLOCK_WAYS; way++) {
        superblock = avz_native_validate_superblock(
            &context->superblocks[base + way],
            cache,
            key,
            mutation_epoch,
            code_mutation_epoch,
            shared_code_mutation_epoch,
            reset_epoch
        );
        if (superblock != NULL) {
            context->superblock_front[front_index] = superblock;
            return superblock;
        }
    }
    return NULL;
}

static AVZNativeSuperblock *avz_native_select_superblock_slot(
    AVZNativeExecutionContext *context,
    const AVZNativeBlockKey *key
) {
    size_t base = avz_native_superblock_index(context, key);
    for (size_t way = 0; way < AVZ_NATIVE_SUPERBLOCK_WAYS; way++) {
        AVZNativeSuperblock *candidate = &context->superblocks[base + way];
        if (!candidate->valid ||
            avz_native_block_keys_match(&candidate->key, key)) {
            return candidate;
        }
    }
    size_t set = base / AVZ_NATIVE_SUPERBLOCK_WAYS;
    size_t way = context->superblock_next_victim[set];
    context->superblock_next_victim[set] =
        (uint8_t)((way + 1u) % AVZ_NATIVE_SUPERBLOCK_WAYS);
    return &context->superblocks[base + way];
}

/* A reset advances the code epoch, so the original reset epoch suffices
 * for a front hit with matching live code epochs. Entries whose proof
 * relies on decoder residency also need the decoder mutation epoch. */
static inline AVZNativeSuperblock *avz_native_find_superblock(
    AVZNativeExecutionContext *context, AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key, int *front_hit, uint64_t reset_epoch,
    uint64_t code_epoch, uint64_t shared_epoch
) {
    const size_t index = avz_native_superblock_front_index(context, key);
    AVZNativeSuperblock *front = context->superblock_front[index];
    if (front && front->valid && !front->requires_cache_residency &&
        front->cache == cache && front->reset_epoch == reset_epoch &&
        front->code_mutation_epoch == code_epoch &&
        front->shared_code_mutation_epoch == shared_epoch &&
        avz_native_block_keys_match(&front->key, key)) {
        *front_hit = 1;
        return front;
    }
    return avz_native_find_superblock_slow(context, cache, key, front_hit, index);
}

/* Each composition receives fresh positions, even if the trace slot or its
 * backing allocation was reused. The counter belongs to the context and
 * survives disabling or restoring ACE. Zero disables hints on older traces. */
static uint32_t avz_ace_reserve_positions(AVZNativeExecutionContext *context, uint32_t count) {
    if (context->ace_trace_last > UINT32_MAX - count) {
        for (size_t i = 0; i < AVZ_NATIVE_SUPERBLOCK_COUNT; ++i)
            context->superblocks[i].ace_trace_first = 0;
        if (context->ace_cache)
            memset(context->ace_cache->hints, 0, sizeof(context->ace_cache->hints));
        context->ace_trace_last = 0;
    }
    uint32_t first = context->ace_trace_last + 1;
    context->ace_trace_last += count;
    return first;
}

static AVZNativeSuperblock *avz_native_compose_superblock(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key_template,
    const AVZNativeDecodedBlock *first_block,
    uint64_t first_serial
) {
    if (first_block == NULL || first_serial == 0 ||
        avz_native_block_is_chain_barrier(first_block)) {
        return NULL;
    }

    /* A composition attempt is one validation span. A repeated edge may use
     * its earlier result only while both local and shared epochs are stable.
     * Fetch/mapping callbacks and cross-vCPU writes can end the span. */
    uint64_t generation = avz_native_block_cache_generation(cache);
    uint64_t mutation_epoch = avz_native_block_cache_mutation_epoch(cache);
    uint64_t code_epoch = avz_native_block_cache_code_mutation_epoch(cache);
    uint64_t shared_epoch =
        avz_native_block_cache_shared_code_mutation_epoch(cache);
    if (avz_native_decoded_block_serial(cache, first_block) != first_serial ||
        !avz_native_decoded_block_code_is_current(cache, first_block)) {
        return NULL;
    }

    const AVZNativeDecodedBlock
        *blocks[AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS] = {first_block};
    uint64_t serials[AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS] = {first_serial};
    uint16_t block_offsets[AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS + 1] = {0};
    const AVZNativeInstruction *first_instructions =
        avz_native_decoded_block_instructions(first_block);
    size_t first_instruction_count =
        avz_native_decoded_block_instruction_count(first_block);
    if (first_instructions == NULL || first_instruction_count == 0 ||
        first_instruction_count > AVZ_NATIVE_SUPERBLOCK_MAX_INSTRUCTIONS) {
        return NULL;
    }
    size_t block_count = 1;
    size_t instruction_count = first_instruction_count;
    block_offsets[1] = (uint16_t)instruction_count;

    const AVZNativeDecodedBlock *source = first_block;
    uint64_t source_serial = first_serial;
    while (block_count < AVZ_NATIVE_SUPERBLOCK_MAX_BLOCKS) {
        if (generation != avz_native_block_cache_generation(cache) ||
            mutation_epoch != avz_native_block_cache_mutation_epoch(cache) ||
            code_epoch != avz_native_block_cache_code_mutation_epoch(cache) ||
            shared_epoch !=
                avz_native_block_cache_shared_code_mutation_epoch(cache)) {
            return NULL;
        }
        uint64_t target_serial = 0;
        const AVZNativeDecodedBlock *target = NULL;
        for (size_t earlier = 0; earlier + 1 < block_count; earlier++) {
            if (blocks[earlier] == source && serials[earlier] == source_serial) {
                target = blocks[earlier + 1];
                target_serial = serials[earlier + 1];
                break;
            }
        }
        if (target == NULL) {
            target = avz_native_decoded_block_find_recent_successor(
                cache,
                source,
                source_serial,
                key_template,
                &target_serial
            );
        }
        if (target == NULL) {
            AVZNativeDirectLink *link = avz_native_find_recent_direct_link(
                context,
                cache,
                source,
                source_serial,
                key_template
            );
            if (link != NULL) {
                target = link->target;
                target_serial = link->target_serial;
                avz_native_decoded_block_record_successor(
                    cache,
                    source,
                    source_serial,
                    target,
                    target_serial
                );
            }
        }
        if (target == NULL || target_serial == 0) {
            break;
        }
        if (avz_native_block_is_chain_barrier(target)) {
            break;
        }
        const AVZNativeInstruction *target_instructions =
            avz_native_decoded_block_instructions(target);
        size_t target_instruction_count =
            avz_native_decoded_block_instruction_count(target);
        if (target_instructions == NULL || target_instruction_count == 0 ||
            instruction_count + target_instruction_count >
                AVZ_NATIVE_SUPERBLOCK_MAX_INSTRUCTIONS) {
            break;
        }
        blocks[block_count] = target;
        serials[block_count] = target_serial;
        block_offsets[block_count] = (uint16_t)instruction_count;
        instruction_count += target_instruction_count;
        block_count++;
        block_offsets[block_count] = (uint16_t)instruction_count;
        source = target;
        source_serial = target_serial;
    }

    if (block_count < 2) {
        return NULL;
    }

    size_t instruction_bytes = instruction_count * sizeof(AVZNativeInstruction);
    size_t pc_bytes = instruction_count * sizeof(uint64_t);
    size_t hint_bytes = instruction_count * sizeof(uint8_t);
    size_t candidate_bytes = instruction_count * sizeof(uint8_t);
    size_t compact_bytes=context->sparse_ram?instruction_count*sizeof(AVZNativeCompactOp)+_Alignof(AVZNativeCompactOp)-1:0;
    AVZNativeInstruction *instructions = malloc(
        instruction_bytes + pc_bytes + hint_bytes + candidate_bytes + compact_bytes
    );
    if (instructions == NULL) {
        return NULL;
    }
    uint64_t *instruction_pcs = (uint64_t *)(
        (unsigned char *)instructions + instruction_bytes
    );
    uint8_t *semantic_hints = (uint8_t *)(instruction_pcs + instruction_count);
    uint8_t *semantic_candidates = semantic_hints + instruction_count;
    AVZNativeCompactOp *compact_ops=NULL;
    if(compact_bytes){uintptr_t start=(uintptr_t)(semantic_candidates+instruction_count);start=(start+_Alignof(AVZNativeCompactOp)-1)&~(uintptr_t)(_Alignof(AVZNativeCompactOp)-1);compact_ops=(AVZNativeCompactOp*)start;}

    memset(semantic_hints, 0, hint_bytes);
    memset(semantic_candidates, AVZ_NATIVE_SEMANTIC_NONE, candidate_bytes);
    size_t destination = 0;
    for (size_t slot = 0; slot < block_count; slot++) {
        const AVZNativeInstruction *block_instructions =
            avz_native_decoded_block_instructions(blocks[slot]);
        const uint8_t *block_semantic_candidates =
            avz_native_decoded_block_trace_semantic_candidates(blocks[slot]);
        size_t count = avz_native_decoded_block_instruction_count(blocks[slot]);
        uint64_t pc = avz_native_decoded_block_pc(blocks[slot]);
        /* Cached operands are PC-relative and use this context's fixed CPU
         * layout. Copy exactly the body, excluding its flat-stream sentinel.
         * A constituent's first-byte semantic marker is recomputed below for
         * the composed trace's own semantic-candidate policy. */
        const AVZNativeCompactOp *block_compact = compact_ops && count >= 4
            ? avz_native_decoded_block_compact_ops(cache, blocks[slot]) : NULL;
        if (block_compact != NULL) {
            memcpy(compact_ops + destination, block_compact,
                   count * sizeof(*compact_ops));
            compact_ops[destination].opcode &= 127u;
        } else if (compact_ops != NULL) {
            for (size_t index = 0; index < count; index++)
                compact_ops[destination + index] = compact_prepare(&block_instructions[index]);
        }
        for (size_t index = 0; index < count; index++, destination++) {
            instructions[destination] = block_instructions[index];
            instruction_pcs[destination] = pc + index * 4u;
            semantic_candidates[destination] = block_semantic_candidates == NULL
                ? AVZ_NATIVE_SEMANTIC_NONE
                : block_semantic_candidates[index];
            /* The compact interpreter uses a different stream and its own
             * eligibility checks. Preserve every existing semantic shortcut. */
            if (!compact_ops && semantic_candidates[destination] == AVZ_NATIVE_SEMANTIC_NONE &&
                count - index <= 5)
                semantic_candidates[destination] = avz_classify_trace_suffix(
                    block_instructions + index, count - index);
        }
    }
    if (generation != avz_native_block_cache_generation(cache) ||
        mutation_epoch != avz_native_block_cache_mutation_epoch(cache) ||
        code_epoch != avz_native_block_cache_code_mutation_epoch(cache) ||
        shared_epoch != avz_native_block_cache_shared_code_mutation_epoch(cache)) {
        free(instructions);
        return NULL;
    }

    const uint64_t
        *code_page_generation_tokens[AVZ_NATIVE_SUPERBLOCK_MAX_CODE_PAGES] = {0};
    uint64_t
        code_page_generations[AVZ_NATIVE_SUPERBLOCK_MAX_CODE_PAGES] = {0};
    uint64_t physical_code_pages[AVZ_NATIVE_SUPERBLOCK_MAX_CODE_PAGES] = {0};
    size_t physical_code_page_count = 0;
    size_t code_page_count = 0;
    int requires_cache_residency = 0;
    for (size_t block_slot = 0; block_slot < block_count; block_slot++) {
        size_t block_page_count =
            avz_native_decoded_block_code_page_count(blocks[block_slot]);
        for (size_t page_slot = 0;
             page_slot < block_page_count;
             page_slot++) {
            uint64_t physical_page =
                avz_native_decoded_block_physical_code_page(
                    blocks[block_slot],
                    page_slot
                );
            int duplicate = 0;
            for (size_t existing = 0;
                 existing < physical_code_page_count;
                 existing++) {
                if (physical_code_pages[existing] == physical_page) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) {
                continue;
            }
            if (physical_code_page_count >=
                AVZ_NATIVE_SUPERBLOCK_MAX_CODE_PAGES) {
                free(instructions);
                return NULL;
            }
            physical_code_pages[physical_code_page_count++] = physical_page;
        }
    }
    for (size_t slot = 0; slot < physical_code_page_count; slot++) {
        const uint64_t *token = NULL;
        uint64_t page_generation = 0;
        if (!avz_native_block_cache_register_trace_code_page(
                cache,
                physical_code_pages[slot],
                &token,
                &page_generation
            )) {
            requires_cache_residency = 1;
            continue;
        }
        code_page_generation_tokens[code_page_count] = token;
        code_page_generations[code_page_count] = page_generation;
        code_page_count++;
    }

    AVZNativeSuperblock *composed =
        avz_native_select_superblock_slot(context, key_template);
    composed->valid = 0;
    free(composed->instructions);
    composed->instructions = instructions;
    composed->instruction_pcs = instruction_pcs;
    composed->semantic_hints = semantic_hints;
    composed->semantic_candidates = semantic_candidates;
    composed->compact_ops=compact_ops;
    if(compact_ops){int semantic=0;for(size_t i=0;i<instruction_count;i++)semantic|=semantic_candidates[i]!=0;if(semantic)compact_ops[0].opcode|=128;}

    composed->key = *key_template;
    composed->cache = cache;
    composed->reset_epoch = avz_native_block_cache_reset_epoch(cache);
    composed->mutation_epoch = avz_native_block_cache_mutation_epoch(cache);
    composed->code_mutation_epoch = code_epoch;
    composed->shared_code_mutation_epoch = shared_epoch;
    composed->count = (uint8_t)block_count;
    composed->code_page_count = (uint8_t)code_page_count;
    composed->requires_cache_residency =
        (uint8_t)requires_cache_residency;
    composed->instruction_count = (uint16_t)instruction_count;
    composed->ace_trace_first = avz_ace_reserve_positions(context, (uint32_t)block_count);
    for (size_t slot = 0; slot < block_count; slot++) {
        composed->blocks[slot] = blocks[slot];
        composed->serial_tokens[slot] =
            avz_native_decoded_block_serial_token(cache, blocks[slot]);
        composed->serials[slot] = serials[slot];
    }
    for (size_t slot = 0; slot < code_page_count; slot++) {
        composed->code_page_generation_tokens[slot] =
            code_page_generation_tokens[slot];
        composed->code_page_generations[slot] =
            code_page_generations[slot];
    }
    for (size_t slot = 0; slot <= block_count; slot++) {
        composed->block_offsets[slot] = block_offsets[slot];
    }
    composed->miss_count = 0;
    composed->valid = 1;
    context->superblock_front[
        avz_native_superblock_front_index(context, key_template)
    ] = composed;
    return composed;
}

AVZNativeChainResult avz_native_execution_context_run_cached_chain(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key_template,
    uint64_t max_steps,
    uint64_t max_blocks,
    AVZNativeInstructionFetchCallback fetch_instruction,
    void *fetch_context,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *memory_context
) {
    AVZNativeChainResult chain = {
        .steps = 0,
        .blocks = 0,
        .direct_link_hits = 0,
        .direct_link_misses = 0,
        .superblock_hits = 0,
        .superblock_front_hits = 0,
        .superblock_blocks = 0,
        .superblock_dispatches = 0,
        .generic_dispatches = 0,
        .fast_path_steps = 0,
        .fast_path_hits = 0,
        .status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,
        .decode_status = AVZ_NATIVE_BLOCK_DECODE_OK,
        .unsupported_instruction = 0
    };
    if (context == 0 || cache == 0 || key_template == 0 ||
        fetch_instruction == 0 || max_steps == 0 || max_blocks == 0) {
        chain.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
        return chain;
    }

    /* Cache/token storage and memory binding outlive a slice;
     * avoid accessor calls per block. */
    const uint64_t *selected_code_token = avz_native_block_cache_code_mutation_epoch_token(cache);
    const uint64_t *selected_shared_token = avz_native_block_cache_shared_code_mutation_epoch_token(cache);
    while (chain.steps < max_steps && chain.blocks < max_blocks) {
        if (context->cpu.halted) {
            chain.status = AVZ_NATIVE_STATUS_HALTED;
            break;
        }
        AVZNativeBlockKey key = *key_template;
        key.pc = context->cpu.pc;
        key.current_el = (uint8_t)((context->cpu.pstate >> 2) & 0x3u);
        key = avz_native_canonical_block_key(&key);
        uint64_t selected_code_epoch = *selected_code_token;
        uint64_t selected_shared_epoch = selected_shared_token == NULL ? 0 :
            __atomic_load_n(selected_shared_token, __ATOMIC_ACQUIRE);
        uint32_t decode_status = AVZ_NATIVE_BLOCK_DECODE_FETCH_FAULT;
        uint32_t unsupported = 0;
        const AVZNativeDecodedBlock *block =
            avz_native_block_cache_get_or_decode(
                cache,
                &key,
                fetch_instruction,
                fetch_context,
                &decode_status,
                &unsupported
            );
        chain.decode_status = decode_status;
        if (block == 0) {
            chain.status = decode_status == AVZ_NATIVE_BLOCK_DECODE_RESOURCE_FAILURE
                ? AVZ_NATIVE_STATUS_RESOURCE_FAILURE
                : decode_status == AVZ_NATIVE_BLOCK_DECODE_UNSUPPORTED
                    ? AVZ_NATIVE_STATUS_UNSUPPORTED
                    : AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            chain.unsupported_instruction = unsupported;
            break;
        }

        AVZNativeExecutionSpan execution_span =
            avz_native_selected_execution_span(cache, block, &key);
        uint64_t remaining_steps = max_steps - chain.steps;
        AVZNativeBlockResult block_result;
        {
            block_result = avz_native_run_threaded_decoded_block_cpu_mapped_span(
                avz_native_decoded_block_instructions(block),
                avz_native_decoded_block_instruction_count(block),
                avz_native_decoded_block_pc(block),
                remaining_steps,
                &context->cpu,
                read_memory,
                write_memory,
                can_access_memory,
                fill_memory,
                read_system_register,
                write_system_register,
                execute_system_instruction,
                exception_return,
                synchronous_exception,
                wait,
                memory_context,
                NULL,
                avz_native_decoded_block_semantic_candidates(block),
                NULL, NULL, 0, 0, 0, cache, selected_code_epoch, selected_shared_epoch,
                0, &execution_span, context->sparse_ram?avz_native_decoded_block_compact_ops(cache,block):NULL, context
            );
        }
        chain.steps += block_result.steps;
        /* Generic callback contexts have no native clock state. */
        int native_irq_due =
            read_memory == avz_native_fast_memory_read &&
            write_memory == avz_native_fast_memory_write &&
            avz_native_memory_fast_path_advance_time(
                memory_context, block_result.steps, context->cpu.pstate);
        chain.generic_dispatches += block_result.generic_dispatches;
        chain.fast_path_steps += block_result.fast_path_steps;
        chain.fast_path_hits += block_result.fast_path_hits;
        chain.blocks++;
        chain.status = block_result.status;
        if (chain.status == AVZ_NATIVE_STATUS_REVALIDATE)
            chain.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
        if (native_irq_due &&
            chain.status != AVZ_NATIVE_STATUS_HALTED &&
            chain.status != AVZ_NATIVE_STATUS_UNSUPPORTED)
            chain.status = AVZ_NATIVE_STATUS_YIELDED;
        chain.unsupported_instruction = block_result.unsupported_instruction;

        if (chain.status == AVZ_NATIVE_STATUS_HALTED ||
            chain.status == AVZ_NATIVE_STATUS_UNSUPPORTED ||
            chain.status == AVZ_NATIVE_STATUS_YIELDED ||
            block_result.status == AVZ_NATIVE_STATUS_REVALIDATE ||
            block_result.status == AVZ_NATIVE_STATUS_MAX_STEPS ||
            block_result.steps == 0 ||
            avz_native_block_is_chain_barrier(block)) {
            break;
        }
    }

    if (chain.steps >= max_steps &&
        chain.status == AVZ_NATIVE_STATUS_OUTSIDE_BLOCK) {
        chain.status = AVZ_NATIVE_STATUS_MAX_STEPS;
    }
    return chain;
}


/* A composed trace predicts the same successor on every visit. Only retire a
 * prediction after a sustained run of identical, early branch exits. A budget
 * stop, fault, or partial block gives no evidence of a different successor. */
static inline int avz_native_retrain_superblock(
    AVZNativeSuperblock *trace, const AVZNativeBlockResult *result,
    size_t blocks, size_t limit, uint64_t next_pc
) {
    enum { early_blocks = 6, matching_exits = 24 };
    if (!blocks || blocks > early_blocks || blocks >= limit ||
        result->status != AVZ_NATIVE_STATUS_OUTSIDE_BLOCK ||
        result->steps != trace->block_offsets[blocks] ||
        next_pc == trace->instruction_pcs[trace->block_offsets[blocks]]) {
        trace->miss_count = 0;
        return 0;
    }
    if (!trace->miss_count || trace->miss_block != blocks ||
        trace->miss_pc != next_pc) {
        trace->miss_block = (uint8_t)blocks;
        trace->miss_pc = next_pc;
        trace->miss_count = 1;
        return 0;
    }
    if (++trace->miss_count < matching_exits) return 0;
    trace->miss_count = 0;
    /* Composition repeats the first edge of a cycle. Changing a later
     * occurrence of the same source would break its correct prefix. */
    const size_t source = blocks - 1;
    for (size_t i = 0; i < source; ++i) {
        if (trace->blocks[i] == trace->blocks[source]) return 0;
    }
    trace->valid = 0;
    return 1;
}

static AVZNativeChainResult avz_native_execution_context_run_cached_chain_checkpointed_impl(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key_template,
    uint64_t initial_block_step_limit,
    uint64_t max_steps,
    uint64_t max_blocks,
    uint64_t checkpoint_block_interval,
    AVZNativeChainCheckpointCallback checkpoint,
    void *checkpoint_context,
    AVZNativeInstructionFetchCallback fetch_instruction,
    void *fetch_context,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    int uses_fast_memory_context,
    void *memory_context
) {
    AVZNativeChainResult chain = {
        .steps = 0,
        .blocks = 0,
        .direct_link_hits = 0,
        .direct_link_misses = 0,
        .superblock_hits = 0,
        .superblock_front_hits = 0,
        .superblock_blocks = 0,
        .superblock_dispatches = 0,
        .generic_dispatches = 0,
        .fast_path_steps = 0,
        .fast_path_hits = 0,
        .status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,
        .decode_status = AVZ_NATIVE_BLOCK_DECODE_OK,
        .unsupported_instruction = 0
    };
    if (context == 0 || cache == 0 || key_template == 0 ||
        checkpoint == 0 || fetch_instruction == 0 ||
        initial_block_step_limit == 0 || max_steps == 0 ||
        max_blocks == 0 || checkpoint_block_interval == 0) {
        chain.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
        return chain;
    }

    int retrain_successor = 0;
    uint64_t block_step_limit = initial_block_step_limit;
    uint64_t checkpoint_steps = 0;
    uint64_t checkpoint_blocks = 0;
    const AVZNativeDecodedBlock *previous_block = context->last_block;
    uint64_t previous_serial = context->last_block_serial;
    AVZNativeSuperblock *active_superblock = NULL;
    const uint64_t *selected_code_token = avz_native_block_cache_code_mutation_epoch_token(cache);
    const uint64_t *selected_shared_token = avz_native_block_cache_shared_code_mutation_epoch_token(cache);
    const uint64_t reset_epoch = avz_native_block_cache_reset_epoch(cache);
    while (chain.steps < max_steps && chain.blocks < max_blocks) {
        if (context->cpu.halted) {
            chain.status = AVZ_NATIVE_STATUS_HALTED;
            break;
        }

        AVZNativeBlockKey key = *key_template;
        key.pc = context->cpu.pc;
        key.current_el = (uint8_t)((context->cpu.pstate >> 2) & 0x3u);
        key = avz_native_canonical_block_key(&key);
        uint64_t selected_code_epoch = *selected_code_token;
        uint64_t selected_shared_epoch = selected_shared_token == NULL ? 0 :
            __atomic_load_n(selected_shared_token, __ATOMIC_ACQUIRE);
        uint32_t decode_status = AVZ_NATIVE_BLOCK_DECODE_FETCH_FAULT;
        uint32_t unsupported = 0;
        const AVZNativeDecodedBlock *block = NULL;
        int superblock_front_hit = 0;
        active_superblock = NULL;
        const int prepared_chain = avz_use_hot_stream(context) && checkpoint_block_interval == 1 &&
            !context->hot_pc_profiling_enabled && context->cpu.cache_preserving_callbacks &&
            context->sparse_ram && context->sparse_ram->enabled && memory_context == context->sparse_ram &&
            read_memory == avz_native_sparse_ram_read && write_memory == avz_native_sparse_ram_write;
        AVZNativeResidentDispatch *resident=context->guard_window?context->resident_dispatch:NULL;
        AVZNativeDirectLink *resident_slot=resident&&resident->cache==cache
            ?avz_native_resident_slot(resident,key.pc):NULL;
        if(resident_slot&&avz_native_resident_is_current(resident_slot,key.pc,reset_epoch,
               selected_code_epoch,selected_shared_epoch)&&avz_native_block_keys_match(&resident_slot->target_key,&key)){
            resident->entry_hits++;
            block=resident_slot->target;
            decode_status=AVZ_NATIVE_BLOCK_DECODE_OK;
        }else if(!prepared_chain){
            active_superblock = avz_native_find_superblock(
                context,cache,&key,&superblock_front_hit,reset_epoch,
                selected_code_epoch,selected_shared_epoch);
        }
        if (active_superblock != NULL) {
            decode_status = AVZ_NATIVE_BLOCK_DECODE_OK;
            /* A trace hit bypasses normal successor learning. Use the same
             * serial and code validation as an ordinary decoded edge. */
            if (retrain_successor && previous_block && previous_serial) {
                avz_native_decoded_block_record_successor(
                    cache, previous_block, previous_serial,
                    active_superblock->blocks[0], active_superblock->serials[0]);
            }
            chain.superblock_hits++;
            chain.superblock_front_hits +=
                (uint64_t)superblock_front_hit;
        }
        retrain_successor = 0;
        if (active_superblock == NULL && block == NULL &&
            previous_block != NULL && previous_serial != 0) {
            uint64_t embedded_serial = 0;
            block = avz_native_decoded_block_find_successor(
                cache,
                previous_block,
                previous_serial,
                &key,
                &embedded_serial
            );
            if (block != NULL) {
                decode_status = AVZ_NATIVE_BLOCK_DECODE_OK;
                chain.direct_link_hits++;
            } else {
                AVZNativeDirectLink *link = avz_native_find_direct_link(
                    context,
                    cache,
                    previous_block,
                    previous_serial,
                    &key
                );
                if (link != NULL) {
                    block = link->target;
                    avz_native_decoded_block_record_successor(
                        cache,
                        previous_block,
                        previous_serial,
                        block,
                        link->target_serial
                    );
                    decode_status = AVZ_NATIVE_BLOCK_DECODE_OK;
                    chain.direct_link_hits++;
                } else {
                    chain.direct_link_misses++;
                }
            }
        }
        if (active_superblock == NULL && block == NULL) {
            block = avz_native_block_cache_get_or_decode(
                cache,
                &key,
                fetch_instruction,
                fetch_context,
                &decode_status,
                &unsupported
            );
            if (block != NULL && previous_block != NULL &&
                previous_serial != 0 &&
                avz_native_serial_token_matches(
                    avz_native_decoded_block_serial_token(
                        cache,
                        previous_block
                    ),
                    previous_serial
                ) &&
                avz_native_decoded_block_code_is_current(
                    cache,
                    previous_block
                )) {
                uint64_t target_serial =
                    avz_native_decoded_block_serial(cache, block);
                if (target_serial != 0) {
                    avz_native_decoded_block_record_successor(
                        cache,
                        previous_block,
                        previous_serial,
                        block,
                        target_serial
                    );
                    if(!prepared_chain)avz_native_record_direct_link(
                        context,
                        cache,
                        previous_block,
                        block,
                        previous_serial,
                        target_serial,
                        &key,1
                    );
                }
            }
        }
        chain.decode_status = decode_status;
        if (active_superblock == NULL && block == NULL) {
            previous_block = NULL;
            previous_serial = 0;
            chain.status = decode_status == AVZ_NATIVE_BLOCK_DECODE_RESOURCE_FAILURE
                ? AVZ_NATIVE_STATUS_RESOURCE_FAILURE
                : decode_status == AVZ_NATIVE_BLOCK_DECODE_UNSUPPORTED
                    ? AVZ_NATIVE_STATUS_UNSUPPORTED
                    : AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            chain.unsupported_instruction = unsupported;
            break;
        }
        AVZNativeExecutionSpan execution_span =
            avz_native_selected_execution_span(cache, block, &key);
        if(resident_slot){
            const AVZNativeDecodedBlock *head=active_superblock?active_superblock->blocks[0]:block;
            if(!resident_slot->prepared_ops||resident_slot->target!=head||
               !avz_native_resident_is_current(resident_slot,key.pc,reset_epoch,selected_code_epoch,selected_shared_epoch)){
                const AVZNativeCompactOp *ops=avz_native_decoded_block_compact_ops(cache,head);
                const uint64_t *serial=avz_native_decoded_block_serial_token(cache,head);
                if(ops&&(prepared_chain||!(ops[0].opcode&128))&&serial&&*serial){
                    *resident_slot=(AVZNativeDirectLink){
                        .target=head,.target_serial_token=serial,.target_serial=*serial,.target_key=key,
                        .code_mutation_epoch=selected_code_epoch,.shared_code_mutation_epoch=selected_shared_epoch,
                        .prepared_reset=reset_epoch,.prepared_ops=ops,
                        .prepared_instructions=avz_native_decoded_block_instructions(head),
                        .prepared_count=avz_native_decoded_block_instruction_count(head),
                        .prepared_barrier=avz_native_block_is_chain_barrier(head)|
                            (avz_native_block_requires_host_checkpoint(head)<<1)
                    };
                }
            }
        }
        if (!prepared_chain && active_superblock == NULL && (!resident_slot||
             !avz_native_resident_is_current(resident_slot,key.pc,reset_epoch,selected_code_epoch,selected_shared_epoch))) {
            uint64_t block_serial =
                avz_native_decoded_block_serial(cache, block);
            AVZNativeSuperblock *composed =
                avz_native_compose_superblock(
                    context,
                    cache,
                    &key,
                    block,
                    block_serial
                );
            if (composed != NULL) {
                active_superblock = composed;
            }
        }

        int chain_barrier = active_superblock == NULL
            ? avz_native_block_is_chain_barrier(block)
            : 0;
        int host_checkpoint_barrier = active_superblock == NULL
            ? avz_native_block_requires_host_checkpoint(block)
            : 0;
        if (host_checkpoint_barrier && checkpoint_steps != 0) {
            uint64_t remaining_steps = max_steps - chain.steps;
            block_step_limit = checkpoint(
                checkpoint_context,
                checkpoint_steps,
                checkpoint_blocks,
                chain.steps,
                context->cpu.pc,
                context->cpu.pstate,
                remaining_steps
            );
            checkpoint_steps = 0;
            checkpoint_blocks = 0;
            if (block_step_limit == 0) {
                break;
            }
            /* Host code may clear/recycle the selected entry or remap its PC. */
            previous_block = NULL;
            previous_serial = 0;
            continue;
        }

        uint64_t remaining_steps = max_steps - chain.steps;
        uint64_t checkpoint_remaining =
            block_step_limit > checkpoint_steps
                ? block_step_limit - checkpoint_steps
                : 0;
        if (checkpoint_remaining == 0) {
            block_step_limit = checkpoint(
                checkpoint_context,
                checkpoint_steps,
                checkpoint_blocks,
                chain.steps,
                context->cpu.pc,
                context->cpu.pstate,
                remaining_steps
            );
            checkpoint_steps = 0;
            checkpoint_blocks = 0;
            if (block_step_limit == 0) {
                break;
            }
            previous_block = NULL;
            previous_serial = 0;
            continue;
        }
        uint64_t requested_steps = checkpoint_remaining < remaining_steps
            ? checkpoint_remaining
            : remaining_steps;
        uint64_t executed_blocks = 1;
        uint64_t fused_block_limit = 0;
        uint64_t prefix_steps = 0;
        size_t first_c_block = 0;
        context->checkpoint_backedges=checkpoint_block_interval==1&&context->sparse_ram&&
            memory_context==context->sparse_ram&&read_memory==avz_native_sparse_ram_read&&write_memory==avz_native_sparse_ram_write;
        AVZNativeBlockResult block_result;
        AVZCompactContinuation continuation;continuation.used=0;continuation.stopped=0;
        const AVZNativeDecodedBlock *entry_block=active_superblock?active_superblock->blocks[0]:block;
        if(checkpoint_block_interval==1&&checkpoint_steps==0&&checkpoint_blocks==0&&
           requested_steps==remaining_steps&&(prepared_chain||requested_steps>(active_superblock?active_superblock->block_offsets[1]:avz_native_decoded_block_instruction_count(entry_block)))&&context->sparse_ram&&context->sparse_ram->enabled&&
           context->cpu.cache_preserving_callbacks&&!context->hot_pc_profiling_enabled&&
           memory_context==context->sparse_ram&&read_memory==avz_native_sparse_ram_read&&write_memory==avz_native_sparse_ram_write){
            uint64_t serial=avz_native_decoded_block_serial(cache,entry_block);
            if(previous_block&&previous_serial&&avz_native_serial_token_matches(avz_native_decoded_block_serial_token(cache,previous_block),previous_serial)&&avz_native_decoded_block_code_is_current(cache,previous_block))
                avz_native_record_direct_link(context,cache,previous_block,entry_block,previous_serial,serial,&key,!prepared_chain);
            continuation=(AVZCompactContinuation){.cache=cache,.ram=context->sparse_ram,.key_template=key_template,.checkpoint=checkpoint,.checkpoint_context=checkpoint_context,
                .prior_steps=chain.steps,.prior_blocks=chain.blocks,.max_steps=remaining_steps,.max_blocks=max_blocks-chain.blocks,.reset_epoch=reset_epoch,
                .code_token=selected_code_token,.shared_token=selected_shared_token,
                .started_blocks=1,.source=entry_block,.source_serial=serial,.source_barrier=avz_native_block_is_chain_barrier(entry_block)|(avz_native_block_requires_host_checkpoint(entry_block)<<1),.next_limit=block_step_limit};
            context->continuation=&continuation;
        }
        if (active_superblock != NULL && active_superblock->count >= 2) {
            fused_block_limit = active_superblock->count;
            uint64_t block_budget = max_blocks - chain.blocks;
            if (fused_block_limit > block_budget) {
                fused_block_limit = block_budget;
            }
            uint64_t checkpoint_block_budget =
                checkpoint_block_interval > checkpoint_blocks
                    ? checkpoint_block_interval - checkpoint_blocks
                    : 1;
            if (fused_block_limit > checkpoint_block_budget) {
                fused_block_limit = checkpoint_block_budget;
            }
            size_t c_block_limit = fused_block_limit;
            execution_span.block = NULL;
            execution_span.superblock = active_superblock;
            execution_span.reset_epoch = active_superblock->reset_epoch;
            execution_span.key = active_superblock->key;
            block_result = avz_native_run_threaded_decoded_block_cpu_mapped_span(
                active_superblock->instructions,
                active_superblock->block_offsets[c_block_limit],
                active_superblock->instruction_pcs[0],
                requested_steps - prefix_steps,
                &context->cpu,
                read_memory,
                write_memory,
                can_access_memory,
                fill_memory,
                read_system_register,
                write_system_register,
                execute_system_instruction,
                exception_return,
                synchronous_exception,
                wait,
                memory_context,
                active_superblock->semantic_hints,
                active_superblock->semantic_candidates,
                active_superblock->instruction_pcs,
                active_superblock->block_offsets,
                first_c_block,
                prefix_steps,
                c_block_limit,
                cache,
                active_superblock->code_mutation_epoch,
                active_superblock->shared_code_mutation_epoch,
                uses_fast_memory_context, &execution_span, active_superblock->compact_ops, context
            );
            chain.superblock_dispatches++;
            block_result.steps += prefix_steps;
            size_t last_c_block = first_c_block + block_result.mapped_blocks;
            if (last_c_block > fused_block_limit) last_c_block = fused_block_limit;
            if (!prefix_steps || last_c_block > executed_blocks) executed_blocks = last_c_block;
            for (uint64_t slot = first_c_block;
                 context->hot_pc_profiling_enabled && slot < last_c_block; slot++) {
                avz_native_sample_hot_pc(
                    context,
                    active_superblock->instruction_pcs[
                        active_superblock->block_offsets[slot]
                    ],
                    &active_superblock->instructions[
                        active_superblock->block_offsets[slot]
                    ],
                    (size_t)(
                        active_superblock->block_offsets[slot + 1] -
                        active_superblock->block_offsets[slot]
                    )
                );
            }
            chain.superblock_blocks += last_c_block - first_c_block;
            retrain_successor = avz_native_retrain_superblock(
                active_superblock, &block_result, last_c_block, c_block_limit,
                context->cpu.pc);
        }
        else {
            block_result = avz_native_run_threaded_decoded_block_cpu_mapped_span(
                avz_native_decoded_block_instructions(block),
                avz_native_decoded_block_instruction_count(block),
                avz_native_decoded_block_pc(block),
                requested_steps,
                &context->cpu,
                read_memory,
                write_memory,
                can_access_memory,
                fill_memory,
                read_system_register,
                write_system_register,
                execute_system_instruction,
                exception_return,
                synchronous_exception,
                wait,
                memory_context,
                NULL,
                avz_native_decoded_block_semantic_candidates(block),
                NULL, NULL, 0, 0, 0, cache, selected_code_epoch, selected_shared_epoch,
                uses_fast_memory_context, &execution_span, context->sparse_ram?avz_native_decoded_block_compact_ops(cache,block):NULL, context
            );
            avz_native_sample_block_hot_pc(context, block);
        }
        context->continuation=NULL;
        if(continuation.used){executed_blocks=continuation.started_blocks;block_step_limit=continuation.next_limit;chain.direct_link_hits+=continuation.hits;}
        context->checkpoint_backedges=0;
        chain.steps += block_result.steps;
        int native_irq_due = 0;
        if (uses_fast_memory_context)
            native_irq_due = avz_native_memory_fast_path_advance_time(
                memory_context, block_result.steps, context->cpu.pstate);
        chain.generic_dispatches += block_result.generic_dispatches;
        chain.fast_path_steps += block_result.fast_path_steps;
        chain.fast_path_hits += block_result.fast_path_hits;
        chain.blocks += executed_blocks;
        chain.status = block_result.status;
        if (chain.status == AVZ_NATIVE_STATUS_REVALIDATE)
            chain.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
        if (native_irq_due &&
            chain.status != AVZ_NATIVE_STATUS_HALTED &&
            chain.status != AVZ_NATIVE_STATUS_UNSUPPORTED &&
            chain.status != AVZ_NATIVE_STATUS_MEMORY_FAULT)
            chain.status = AVZ_NATIVE_STATUS_YIELDED;
        chain.unsupported_instruction = block_result.unsupported_instruction;
        if(!continuation.used){checkpoint_steps += block_result.steps;checkpoint_blocks += executed_blocks;}
        if(continuation.used){
            previous_block=continuation.source;previous_serial=continuation.source_serial;
            if(continuation.source_barrier||avz_native_block_cache_reset_epoch(cache)!=continuation.reset_epoch||
               !avz_native_serial_token_matches(avz_native_decoded_block_serial_token(cache,previous_block),previous_serial)) {previous_block=NULL;previous_serial=0;}
        }
        else if (fused_block_limit != 0 && executed_blocks != 0) {
            size_t last_slot = (size_t)(executed_blocks - 1);
            const uint64_t *serial_token =
                active_superblock->serial_tokens[last_slot];
            uint64_t block_serial = active_superblock->serials[last_slot];
            if (avz_native_serial_token_matches(
                    serial_token,
                    block_serial
                )) {
                previous_block = active_superblock->blocks[last_slot];
                previous_serial = block_serial;
            } else {
                previous_block = NULL;
                previous_serial = 0;
            }
        } else if (fused_block_limit != 0) {
            previous_block = NULL;
            previous_serial = 0;
        } else {
            uint64_t block_serial = execution_span.block == block && execution_span.serial_token
                ? *execution_span.serial_token : avz_native_decoded_block_serial(cache, block);
            previous_block = block_serial != 0 ? block : NULL;
            previous_serial = block_serial;
        }
        if (chain_barrier || block_result.status == AVZ_NATIVE_STATUS_REVALIDATE ||
            block_result.status == AVZ_NATIVE_STATUS_MEMORY_FAULT) {
            previous_block = NULL;
            previous_serial = 0;
        }
        active_superblock = NULL;

        remaining_steps = max_steps - chain.steps;
        int must_checkpoint =
            checkpoint_steps >= block_step_limit ||
            checkpoint_blocks >= checkpoint_block_interval ||
            block_result.status == AVZ_NATIVE_STATUS_REVALIDATE ||
            block_result.status == AVZ_NATIVE_STATUS_MEMORY_FAULT ||
            chain.status == AVZ_NATIVE_STATUS_HALTED ||
            chain.status == AVZ_NATIVE_STATUS_UNSUPPORTED ||
            chain.status == AVZ_NATIVE_STATUS_YIELDED ||
            block_result.steps == 0 ||
            chain.steps >= max_steps ||
            host_checkpoint_barrier;
        if (must_checkpoint && !continuation.used) {
            block_step_limit = checkpoint(
                checkpoint_context,
                checkpoint_steps,
                checkpoint_blocks,
                chain.steps,
                context->cpu.pc,
                context->cpu.pstate,
                remaining_steps
            );
            checkpoint_steps = 0;
            checkpoint_blocks = 0;
        }

        if (chain.status == AVZ_NATIVE_STATUS_HALTED ||
            chain.status == AVZ_NATIVE_STATUS_UNSUPPORTED ||
            chain.status == AVZ_NATIVE_STATUS_YIELDED ||
            block_result.status == AVZ_NATIVE_STATUS_MEMORY_FAULT ||
            block_result.steps == 0 ||
            continuation.stopped ||
            (must_checkpoint && block_step_limit == 0) ||
            chain.steps >= max_steps ||
            (block_result.status != AVZ_NATIVE_STATUS_MAX_STEPS &&
             host_checkpoint_barrier)) {
            break;
        }
    }

    if (checkpoint_steps != 0) {
        (void)checkpoint(
            checkpoint_context,
            checkpoint_steps,
            checkpoint_blocks,
            chain.steps,
            context->cpu.pc,
            context->cpu.pstate,
            max_steps - chain.steps
        );
    }
    context->last_block = previous_block;
    context->last_block_serial = previous_serial;
    if (chain.steps >= max_steps &&
        chain.status == AVZ_NATIVE_STATUS_OUTSIDE_BLOCK) {
        chain.status = AVZ_NATIVE_STATUS_MAX_STEPS;
    }
    return chain;
}

static AVZNativeChainResult avz_native_run_checkpointed_chain_with_memory_mode(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key_template,
    uint64_t initial_block_step_limit,
    uint64_t max_steps,
    uint64_t max_blocks,
    uint64_t checkpoint_block_interval,
    AVZNativeChainCheckpointCallback checkpoint,
    void *checkpoint_context,
    AVZNativeInstructionFetchCallback fetch_instruction,
    void *fetch_context,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    int uses_fast_memory_context,
    void *memory_context
) {
    return avz_native_execution_context_run_cached_chain_checkpointed_impl(
        context,
        cache,
        key_template,
        initial_block_step_limit,
        max_steps,
        max_blocks,
        checkpoint_block_interval,
        checkpoint,
        checkpoint_context,
        fetch_instruction,
        fetch_context,
        read_memory,
        write_memory,
        can_access_memory,
        fill_memory,
        read_system_register,
        write_system_register,
        execute_system_instruction,
        exception_return,
        synchronous_exception,
        wait,
        uses_fast_memory_context,
        memory_context
    );
}

AVZNativeChainResult avz_native_execution_context_run_cached_chain_checkpointed(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key_template,
    uint64_t initial_block_step_limit,
    uint64_t max_steps,
    uint64_t max_blocks,
    uint64_t checkpoint_block_interval,
    AVZNativeChainCheckpointCallback checkpoint,
    void *checkpoint_context,
    AVZNativeInstructionFetchCallback fetch_instruction,
    void *fetch_context,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *memory_context
) {
    return avz_native_run_checkpointed_chain_with_memory_mode(
        context, cache, key_template, initial_block_step_limit, max_steps,
        max_blocks, checkpoint_block_interval, checkpoint, checkpoint_context,
        fetch_instruction, fetch_context, read_memory, write_memory,
        can_access_memory, fill_memory, read_system_register,
        write_system_register, execute_system_instruction, exception_return,
        synchronous_exception, wait, 0, memory_context
    );
}

AVZNativeChainResult avz_native_execution_context_run_cached_chain_checkpointed_fast_memory(
    AVZNativeExecutionContext *context,
    AVZNativeBlockCache *cache,
    const AVZNativeBlockKey *key_template,
    uint64_t initial_block_step_limit,
    uint64_t max_steps,
    uint64_t max_blocks,
    uint64_t checkpoint_block_interval,
    AVZNativeChainCheckpointCallback checkpoint,
    void *checkpoint_context,
    AVZNativeInstructionFetchCallback fetch_instruction,
    void *fetch_context,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    AVZNativeSystemRegisterReadCallback read_system_register,
    AVZNativeSystemRegisterWriteCallback write_system_register,
    AVZNativeSystemInstructionCallback execute_system_instruction,
    AVZNativeExceptionReturnCallback exception_return,
    AVZNativeSynchronousExceptionCallback synchronous_exception,
    AVZNativeWaitCallback wait,
    void *memory_context
) {
    return avz_native_run_checkpointed_chain_with_memory_mode(
        context, cache, key_template, initial_block_step_limit, max_steps,
        max_blocks, checkpoint_block_interval, checkpoint, checkpoint_context,
        fetch_instruction, fetch_context, read_memory, write_memory,
        can_access_memory, fill_memory, read_system_register,
        write_system_register, execute_system_instruction, exception_return,
        synchronous_exception, wait, 1, memory_context
    );
}

AVZNativeBlockResult avz_native_run_threaded_decoded_block_registers(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    uint64_t *x31,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint8_t *halted,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context
) {
    return avz_native_run_threaded_decoded_block_full_registers(
        instructions,
        instruction_count,
        base_pc,
        max_steps,
        x31,
        0,
        0,
        sp,
        pc,
        pstate,
        0,
        0,
        halted,
        read_memory,
        write_memory,
        can_access_memory,
        fill_memory,
        memory_context
    );
}

AVZNativeBlockResult avz_native_run_decoded_block_registers(
    const AVZNativeInstruction *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    uint64_t *x31,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint8_t *halted,
    AVZNativeMemoryReadCallback read_memory,
    AVZNativeMemoryWriteCallback write_memory,
    AVZNativeMemoryCanAccessCallback can_access_memory,
    AVZNativeMemoryFillCallback fill_memory,
    void *memory_context
) {
    AVZNativeBlockResult result = {
        .steps = 0,
        .generic_dispatches = 0,
        .status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,
        .unsupported_instruction = 0
    };
    AVZNativeCPU cpu;
    for (size_t index = 0; index < 31; index++) {
        cpu.x[index] = x31[index];
    }
    for (size_t index = 0; index < 32; index++) {
        cpu.v[index] = (AVZNativeVectorRegister){0, 0};
    }
    cpu.sp = *sp;
    cpu.pc = *pc;
    cpu.pstate = *pstate;
    cpu.fpcr = 0;
    cpu.fpsr = 0;
    cpu.exclusive_address = 0;
    cpu.exclusive_generation = 0;
    cpu.exclusive_size = 0;
    cpu.exclusive_valid = 0;
    cpu.halted = *halted;

    while (result.steps < max_steps) {
        if (cpu.halted) {
            result.status = AVZ_NATIVE_STATUS_HALTED;
            break;
        }
        if (cpu.pc < base_pc || ((cpu.pc - base_pc) & 3) != 0) {
            result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            break;
        }
        uint64_t index64 = (cpu.pc - base_pc) >> 2;
        if (index64 >= instruction_count) {
            result.status = AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;
            break;
        }

        const AVZNativeInstruction *instruction = &instructions[index64];
        uint64_t fast_steps = 0;
        if (try_execute_store_pair_fill_loop(
            instructions,
            instruction_count,
            base_pc,
            max_steps - result.steps,
            &cpu,
            fill_memory,
            memory_context,
            &fast_steps
        )) {
            result.steps += fast_steps;
            result.fast_path_steps += fast_steps;
            result.fast_path_hits++;
            continue;
        }

        if (!execute_decoded_instruction(
            instruction,
            &cpu,
            read_memory,
            write_memory,
            can_access_memory,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            memory_context
        )) {
            result.status = AVZ_NATIVE_STATUS_UNSUPPORTED;
            result.unsupported_instruction = instruction->raw;
            break;
        }

        result.steps++;
        if (cpu.halted) {
            result.status = AVZ_NATIVE_STATUS_HALTED;
            break;
        }
    }

    if (result.steps >= max_steps && result.status == AVZ_NATIVE_STATUS_OUTSIDE_BLOCK) {
        result.status = AVZ_NATIVE_STATUS_MAX_STEPS;
    }

    for (size_t index = 0; index < 31; index++) {
        x31[index] = cpu.x[index];
    }
    *sp = cpu.sp;
    *pc = cpu.pc;
    *pstate = cpu.pstate;
    *halted = cpu.halted;
    return result;
}

AVZNativeBlockResult avz_native_run_block_registers(
    const uint32_t *instructions,
    size_t instruction_count,
    uint64_t base_pc,
    uint64_t max_steps,
    uint64_t *x31,
    uint64_t *sp,
    uint64_t *pc,
    uint64_t *pstate,
    uint8_t *halted
) {
    AVZNativeCPU cpu;
    for (size_t index = 0; index < 31; index++) {
        cpu.x[index] = x31[index];
    }
    cpu.sp = *sp;
    cpu.pc = *pc;
    cpu.pstate = *pstate;
    cpu.fpcr = 0;
    cpu.fpsr = 0;
    cpu.exclusive_address = 0;
    cpu.exclusive_generation = 0;
    cpu.exclusive_size = 0;
    cpu.exclusive_valid = 0;
    cpu.halted = *halted;

    AVZNativeBlockResult result = avz_native_run_block(
        instructions,
        instruction_count,
        base_pc,
        max_steps,
        &cpu
    );

    for (size_t index = 0; index < 31; index++) {
        x31[index] = cpu.x[index];
    }
    *sp = cpu.sp;
    *pc = cpu.pc;
    *pstate = cpu.pstate;
    *halted = cpu.halted;
    return result;
}
