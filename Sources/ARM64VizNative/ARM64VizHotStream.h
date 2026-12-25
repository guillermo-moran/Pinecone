/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARM64VIZ_HOT_STREAM_H
#define ARM64VIZ_HOT_STREAM_H
#include "ARM64VizCompactInternal.h"
#include "ARM64VizHotStreamAPI.h"
#ifdef AVZ_NATIVE_HOT_STREAM_IMPLEMENTATION
typedef struct {
    void *handler;
    union {
        struct {
            AVZNativeCompactOp op;
            /* Use the record's padding so only observers need an index. */
            uint16_t instruction_index;
            uint8_t group_length;
        };
        struct {
            uint8_t opcode;
            AVZInstructionHandler handler;
        } instruction;
    };
} AVZNativeHotRecord;
typedef struct {
 uintptr_t handler;
 AVZNativeCompactOp op;
} AVZFixedOp;
typedef struct AVZNativeHotStream AVZNativeHotStream;
typedef struct {
 void *handler;
 AVZNativeHotRecord *records;
 uint32_t advance;
 uint32_t chain_operand;
 uint64_t mixed_signature;
} AVZNativeHotDispatch;
/* A source owns each link record for the life of its prepared stream. A
 * non-null record cursor publishes the pair for the active lease only. */
typedef struct {
 AVZNativeHotDispatch dispatch;
 uint8_t count, current_el, binding_index;
 AVZNativeHotStream *target;
 uint64_t target_pc;
 const uint64_t *page_version_token;
 uint64_t page_version, shared;
 const uint64_t *target_serial_token;
 uint64_t target_serial, code, reset;
} AVZNativeHotStreamEdge;
enum { AVZ_NATIVE_HOT_RETURN_DEPTH = 16, AVZ_NATIVE_HOT_INDIRECT_TARGETS = 128 };
typedef struct {
 uint64_t pcs[AVZ_NATIVE_HOT_RETURN_DEPTH];
 AVZNativeHotStreamEdge *call_links[AVZ_NATIVE_HOT_RETURN_DEPTH];
 uint64_t link_refills;
 /* These source-owned pointers are usable only until the next observer. */
 uint16_t borrowed_calls;
 uint8_t next, depth;
 /* Only the executing stream owns occupancy and can borrow these edges. */
 AVZNativeHotStreamEdge targets[AVZ_NATIVE_HOT_INDIRECT_TARGETS];
} AVZNativeHotReturns;
typedef struct {
 uint32_t destination;
 int32_t displacement;
} AVZNativeHotStackLoad;
typedef struct {
 int32_t first_byte;
 int32_t stack_delta;
 uint16_t length;
 uint8_t start, load_count, frame_pair;
} AVZNativeHotEpilogue;
struct AVZNativeHotStream {
 const AVZNativeBlockCache *cache;
 const AVZNativeDecodedBlock *block;
 uint64_t serial,reset,pc;
 const uint64_t *serial_token;
 size_t count;
 AVZNativeHotRecord *records;
 AVZNativeHotStreamEdge next[2];
 AVZNativeHotStreamEdge *indirect_return;
 uint64_t fixed_reject_epoch;
 uint8_t fixed_eligibility;
 uint8_t direct_successors; /* Bit 0 is taken, bit 1 is fallthrough. */
 uint32_t chain_operand;
 const AVZNativeHotEpilogue *epilogue;
 const AVZNativeInstruction *decoded;
 uint64_t mixed_signature;
};
#endif /* implementation */
#endif
