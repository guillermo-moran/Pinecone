#ifndef ARM64VIZ_ACE_DICTIONARY_H
#define ARM64VIZ_ACE_DICTIONARY_H

#include <stdint.h>

typedef enum {
    ACE_UNKNOWN, ACE_ADDI, ACE_SUBI, ACE_ADD, ACE_SUB, ACE_AND,
    ACE_ORR, ACE_EOR, ACE_MUL, ACE_MOVZ, ACE_MOVK, ACE_SMULL, ACE_LSRI, ACE_ASRI, ACE_SUB_ASR,
    ACE_MOV, ACE_ADD_LSL, ACE_ADRP, ACE_CMPI, ACE_CMPR, ACE_BCOND, ACE_KIND_COUNT
} ace_kind;

typedef struct {
    uint16_t imm;
    uint8_t kind, rd, rn, rm, width, shift;
} ace_ir;

static inline ace_ir ace_normalize(uint32_t word) {
    ace_ir op = {0};
    op.rd = word & 31;
    op.rn = (word >> 5) & 31;
    op.rm = (word >> 16) & 31;
    op.width = (word >> 31) ? 64 : 32;
    // PC-relative instructions reuse rm:imm as one unsigned displacement.
    if ((word & 0xff000010u) == 0x54000000u) {
        unsigned displacement = (word >> 5) & 0x7ffffu;
        op.kind = ACE_BCOND;
        op.imm = (uint16_t)displacement;
        op.rm = displacement >> 16;
        op.rd = word & 15; // condition
        return op;
    }
    if ((word & 0x7f80001fu) == 0x7100001fu && op.rn != 31) {
        op.kind = ACE_CMPI;
        op.imm = (word >> 10) & 0xfff;
        op.shift = (word & (1u << 22)) ? 12 : 0;
        return op;
    }
    if ((word & 0x7fe0fc1fu) == 0x6b00001fu && op.rn != 31 && op.rm != 31) {
        op.kind = ACE_CMPR;
        return op;
    }
    // Exclude SP and discarded destinations. Recognize ZR only in explicit aliases.
    if (op.rd == 31) return op;
    if ((word & 0x9f000000u) == 0x90000000u) {
        unsigned displacement = (((word >> 5) & 0x7ffffu) << 2) | ((word >> 29) & 3);
        op.kind = ACE_ADRP;
        op.imm = (uint16_t)displacement;
        op.rm = displacement >> 16;
        return op;
    }
    uint32_t wide = word & 0x7f800000u;
    if (wide == 0x52800000u || wide == 0x72800000u) {
        op.shift = ((word >> 21) & 3) * 16;
        if (op.shift >= op.width) return op;
        op.imm = (word >> 5) & 0xffff;
        op.kind = wide == 0x52800000u ? ACE_MOVZ : ACE_MOVK;
        return op;
    }
    if ((word & 0x7fe0ffe0u) == 0x2a0003e0u && op.rm != 31) {
        op.kind = ACE_MOV; // ORR Rd, ZR, Rm
        return op;
    }
    if (op.rn == 31) return op;
    if ((word & 0x3f800000u) == 0x11000000u) {
        op.kind = (word & 0x40000000u) ? ACE_SUBI : ACE_ADDI;
        op.imm = (word >> 10) & 0xfff;
        op.shift = (word & (1u << 22)) ? 12 : 0;
        return op;
    }
    // Immediate right shifts are bitfield aliases with imms equal to width-1.
    // N must equal sf. The 32-bit encoding reserves immr[5].
    uint32_t bitfield = word & 0x7f800000u;
    if ((bitfield == 0x53000000u || bitfield == 0x13000000u)
        && ((word >> 22) & 1) == (word >> 31)
        && ((word >> 10) & 63) == (unsigned)(op.width - 1)) {
        op.shift = (word >> 16) & 63;
        if (op.shift < op.width)
            op.kind = bitfield == 0x53000000u ? ACE_LSRI : ACE_ASRI;
        return op;
    }
    if (op.rm == 31) return op;
    if ((word & 0xffe0fc00u) == 0x9b207c00u) {
        op.kind = ACE_SMULL;
        return op;
    }
    if ((word & 0x7fe00000u) == 0x4b800000u) {
        op.shift = (word >> 10) & 63;
        if (op.shift < op.width) op.kind = ACE_SUB_ASR;
        return op;
    }
    if ((word & 0x7fe00000u) == 0x0b000000u && ((word >> 10) & 63)) {
        op.shift = (word >> 10) & 63;
        if (op.shift < op.width) op.kind = ACE_ADD_LSL;
        return op;
    }
    // Shifted-register forms only match LSL #0. MUL is the MADD alias with Ra=31.
    switch (word & 0x7fe0fc00u) {
        case 0x0b000000u: op.kind = ACE_ADD; break;
        case 0x4b000000u: op.kind = ACE_SUB; break;
        case 0x0a000000u: op.kind = ACE_AND; break;
        case 0x2a000000u: op.kind = ACE_ORR; break;
        case 0x4a000000u: op.kind = ACE_EOR; break;
        case 0x1b007c00u: op.kind = ACE_MUL; break;
    }
    return op;
}

static inline uint64_t ace_immediate(ace_ir op) {
    return (uint64_t)op.imm << op.shift;
}

static inline uint64_t ace_insert_half(uint64_t value, ace_ir op) {
    return (value & ~(UINT64_C(0xffff) << op.shift)) | ace_immediate(op);
}

static inline uint64_t ace_narrow(uint64_t value, ace_ir op) {
    return op.width == 32 ? (uint32_t)value : value;
}

// Forward the first result through aliases, committing it only if it survives
// the pair. Each guest write still performs its own W/X narrowing.
static inline void ace_move_pair(const ace_ir *ops, uint64_t x[31]) {
    ace_ir first = ops[0], second = ops[1];
    uint64_t value = ace_narrow(x[first.rm], first);
    uint64_t next = second.rm == first.rd ? value : x[second.rm];
    if (first.rd != second.rd) x[first.rd] = value;
    x[second.rd] = ace_narrow(next, second);
}

static inline uint64_t ace_delta(ace_ir op) {
    uint64_t delta = ace_immediate(op);
    return op.kind == ACE_SUBI ? 0 - delta : delta;
}

static inline void ace_arithmetic_pair(const ace_ir *ops, uint64_t x[31]) {
    ace_ir first = ops[0], second = ops[1];
    uint64_t value = ace_narrow(x[first.rn] + ace_delta(first), first);
    uint64_t next = second.rn == first.rd ? value : x[second.rn];
    if (first.rd != second.rd) x[first.rd] = value;
    x[second.rd] = ace_narrow(next + ace_delta(second), second);
}

static inline uint64_t ace_sign_extend(uint64_t value, uint8_t width) {
    if (width == 64) return value;
    return ((uint32_t)value ^ UINT64_C(0x80000000)) - UINT64_C(0x80000000);
}

static inline uint64_t ace_asr(uint64_t value, ace_ir op) {
    uint64_t extended = ace_sign_extend(value, op.width);
    if (!op.shift) return extended;
    uint64_t sign = 0 - (extended >> 63);
    return (extended >> op.shift) | (sign << (64 - op.shift));
}

// Only call after ace_match has verified every MOVK uses the same width and rd.
static inline uint64_t ace_constant_value(const ace_ir *ops, unsigned length) {
    uint64_t value = ace_immediate(ops[0]);
    for (unsigned i = 1; i < length; ++i)
        value = ace_insert_half(value, ops[i]);
    return value;
}

#define ACE_MAX_PATTERN 4
enum {
    ACE_EFFECT_PC_READ = 1,
    ACE_EFFECT_NZCV = 2,
    ACE_EFFECT_BRANCH = 4
};
typedef struct {
    uint8_t length, cost, constant, kinds[ACE_MAX_PATTERN];
    uint8_t effects;
} ace_pattern;

static inline uint64_t ace_displacement(ace_ir op, unsigned bits, unsigned shift) {
    uint64_t sign = UINT64_C(1) << (bits - 1);
    uint64_t value = ((uint64_t)op.rm << 16) | op.imm;
    return ((value ^ sign) - sign) << shift;
}

static inline uint64_t ace_compare_flags(ace_ir op, uint64_t left, uint64_t right) {
    left = ace_narrow(left, op);
    right = ace_narrow(right, op);
    uint64_t difference = ace_narrow(left - right, op);
    uint64_t sign = UINT64_C(1) << (op.width - 1);
    unsigned n = (difference & sign) != 0;
    unsigned z = difference == 0;
    unsigned c = left >= right;
    unsigned v = ((left ^ right) & (left ^ difference) & sign) != 0;
    return (uint64_t)((n << 3) | (z << 2) | (c << 1) | v) << 28;
}

static inline int ace_condition(unsigned cond, uint64_t flags) {
    unsigned n = (flags >> 31) & 1, z = (flags >> 30) & 1;
    unsigned c = (flags >> 29) & 1, v = (flags >> 28) & 1;
    unsigned take;
    switch (cond >> 1) {
        case 0: take = z; break;
        case 1: take = c; break;
        case 2: take = n; break;
        case 3: take = v; break;
        case 4: take = c && !z; break;
        case 5: take = n == v; break;
        case 6: take = n == v && !z; break;
        default: return 1;
    }
    return take ^ (cond & 1);
}

#include "ace_dictionary_generated.inc"

static inline unsigned ace_match(uint16_t token, const ace_ir *ops, unsigned available) {
    if (!token || token > ACE_TOKEN_COUNT) return 0;
    const ace_pattern *p = &ace_patterns[token];
    if (p->length > available) return 0;
    for (unsigned i = 0; i < p->length; ++i) {
        if (ops[i].kind != p->kinds[i]) return 0;
    }
    return ace_operand_guards(token, ops) ? p->length : 0;
}

#endif
