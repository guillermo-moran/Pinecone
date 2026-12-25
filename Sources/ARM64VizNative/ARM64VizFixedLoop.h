/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_FIXED_LOOP_H
#define ARM64VIZ_FIXED_LOOP_H
/* Private A64 leaf ABI. Descriptors and their token storage remain borrowed
 * under the native mapping lease for the entire call. No callbacks occur.
 * The admission owner validates opcodes, branch endpoints, context-relative
 * register offsets and direct edge descriptors before invoking the leaf.
 * All ring instruction PCs exclude the owner's known signal predicate target.
 * Native mapping must be compared BEFORE any borrowed source-version token.
 * Source serials must be compared BEFORE any borrowed instruction payload.
 * All descriptors themselves are immutable and pinned until return. */
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct AVZFixedBlock AVZFixedBlock;
struct AVZFixedBlock {
    const void *ops;                      /* 0: first operand in the threaded stream */
    uint64_t count;                       /* 8 */
    uint64_t pc;                          /* 16 */
    const uint64_t *serial_token;         /* 24 */
    uint64_t serial;                      /* 32 */
    const uint64_t *source_token0;        /* 40: native code-page version */
    uint64_t source_version0;             /* 48 */
    const uint64_t *source_token1;        /* 56: optional second source page */
    uint64_t source_version1;             /* 64 */
    const AVZFixedBlock *taken;           /* 72 */
    const AVZFixedBlock *fallthrough;     /* 80 */
    uint64_t pattern;                      /* 88: 0 generic,1 ADD+B,2 ADD+SUBS+BNE,3 SUBS+BNE */
};
enum {
    AVZ_FIXED_EXIT_BUDGET=1,
    AVZ_FIXED_EXIT_GUARD=2,
    AVZ_FIXED_EXIT_COLD=3,
    AVZ_FIXED_EXIT_EDGE=4,
    AVZ_FIXED_EXIT_BLOCK_BUDGET=5,
    AVZ_FIXED_EXIT_RAM_MISS=6
};
typedef struct {
    void *context;                       /* 0: compact offsets use this base */
    const AVZFixedBlock *node;            /* 8: current/next node on return */
    uint64_t pc;                          /* 16 */
    uint64_t pstate;                      /* 24 */
    uint64_t remaining;                   /* 32: instruction budget */
    uint64_t retired;                     /* 40: additive */
    uint64_t blocks;                      /* 48: additive entered blocks */
    uint64_t exit_reason;                 /* 56 */
    const uint64_t *mapping_token;        /* 64: required */
    uint64_t mapping_snapshot;            /* 72 */
    const uint64_t *interrupt_token;      /* 80: required */
    uint64_t interrupt_snapshot;          /* 88 */
    const uint32_t *request_token;        /* 96: optional */
    uint64_t request_snapshot;            /* 104: low 32 bits */
    const uint8_t *stop_token;            /* 112: optional */
    const uint64_t *reset_token;          /* 120: required */
    uint64_t reset_snapshot;              /* 128 */
    const uint64_t *code_token;           /* 136: required */
    uint64_t code_snapshot;               /* 144 */
    const uint64_t *shared_token;         /* 152: optional */
    uint64_t shared_snapshot;             /* 160 */
    uint64_t max_blocks;                  /* 168: absolute blocks limit */
    const uint8_t *enabled_token;         /* 176: required guard enabled */
    uint64_t index;                       /* 184: exact cold instruction */
    const AVZFixedBlock *last_node;       /* 192: last accepted source */
    struct AVZNativeSparseRAM *ram;       /* 200: lease-owned RAM descriptor */
    uint64_t stored;                     /* 208: at least one store committed */
} AVZFixedFrame;
/* Scalar integer operations and hit-only RAM. Faulting accesses and unsupported
 * operations are not retired; PC/NZCV/GPR prefix is returned exactly. */
/* The sole native caller proves every ring descriptor has nonnull copied
 * ops, 1..16 operations and an accurate immutable pattern/count before entry.
 * Unsupported opcodes still exit cold without retiring that instruction. */
void avz_native_fixed_loop(AVZFixedFrame *);
#ifdef __cplusplus
}
#define AVZ_FIXED_ASSERT static_assert
#else
#define AVZ_FIXED_ASSERT _Static_assert
#endif
AVZ_FIXED_ASSERT(sizeof(AVZFixedBlock)==96,"fixed block ABI");
AVZ_FIXED_ASSERT(sizeof(AVZFixedFrame)==216,"fixed frame ABI");
AVZ_FIXED_ASSERT(offsetof(AVZFixedFrame,ram)==200,"fixed RAM ABI");
AVZ_FIXED_ASSERT(offsetof(AVZFixedFrame,stored)==208,"fixed store ABI");
AVZ_FIXED_ASSERT(offsetof(AVZFixedFrame,mapping_token)==64,"fixed mapping ABI");
AVZ_FIXED_ASSERT(offsetof(AVZFixedFrame,enabled_token)==176,"fixed guard ABI");
AVZ_FIXED_ASSERT(offsetof(AVZFixedBlock,taken)==72,"fixed edge ABI");
#undef AVZ_FIXED_ASSERT
#endif
