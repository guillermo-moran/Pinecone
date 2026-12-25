/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Private, statically compiled handler-address stream. No executable allocation. */
_Static_assert(sizeof(AVZNativeHotRecord) == 32, "prepared handler stride");
_Static_assert(AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS <= UINT8_MAX, "prepared link count fits a byte");

AVZNativeHotStreamStats avz_native_execution_context_hot_stream_stats(const AVZNativeExecutionContext *c){return c?c->hot_stream_stats:(AVZNativeHotStreamStats){0};}
uint64_t avz_native_execution_context_hot_revocable_slices(const AVZNativeExecutionContext *c){return c?c->hot_revocable_slices:0;}
uint64_t avz_native_execution_context_hot_return_refills(const AVZNativeExecutionContext *c){return c?c->hot_returns.link_refills:0;}
/* Qualification binaries compare individual executors. Production always
 * attempts the prepared stream and fixed loop when their guards permit it. */
#if defined(AVZ_NATIVE_TEST_CONTROLS)
#define avz_use_hot_stream(c) ((c)->hot_stream_enabled)
#define avz_use_fixed_loop(c) ((c)->fixed_loop_enabled)
void avz_native_execution_context_set_hot_stream_disabled(AVZNativeExecutionContext *c,int disabled){if(c)c->hot_stream_enabled=!disabled;}
void avz_native_execution_context_set_fixed_loop_enabled(AVZNativeExecutionContext *c,int enabled){if(c)c->fixed_loop_enabled=!!enabled;}
#else
#define avz_use_hot_stream(c) 1
#define avz_use_fixed_loop(c) 1
#endif
AVZNativeFixedLoopStats avz_native_execution_context_fixed_loop_stats(const AVZNativeExecutionContext *c){return c?c->fixed_loop_stats:(AVZNativeFixedLoopStats){0};}
#include "ARM64VizFixedBridge.inc"
static void avz_native_hot_stream_release(void *payload){free(payload);}

/* These prepared handlers know the width and do not consume guest carry.
 * ADDS/SUBS supply the result and NZCV without seeding the host flags. */
static inline uint64_t avz_native_hot_add_sub_flags(
    uint64_t lhs, uint64_t rhs, unsigned bits, int subtract, uint64_t *value) {
#if defined(__aarch64__)
    uint64_t result, nzcv;
    if (bits == 32) {
        if (subtract)
            __asm__("subs %w0, %w2, %w3\n\tmrs %1, nzcv"
                : "=&r"(result), "=r"(nzcv) : "r"(lhs), "r"(rhs) : "cc");
        else
            __asm__("adds %w0, %w2, %w3\n\tmrs %1, nzcv"
                : "=&r"(result), "=r"(nzcv) : "r"(lhs), "r"(rhs) : "cc");
    } else if (subtract) {
        __asm__("subs %0, %2, %3\n\tmrs %1, nzcv"
            : "=&r"(result), "=r"(nzcv) : "r"(lhs), "r"(rhs) : "cc");
    } else {
        __asm__("adds %0, %2, %3\n\tmrs %1, nzcv"
            : "=&r"(result), "=r"(nzcv) : "r"(lhs), "r"(rhs) : "cc");
    }
    *value = result;
    return nzcv;
#else
    return add_with_carry_nzcv(lhs, subtract ? (~rhs)&mask_for_bits(bits) : rhs,
                              subtract, bits, value);
#endif
}

enum {
    AVZ_HOT_INPLACE_REGISTER_COUNT = 31,
    AVZ_HOT_INPLACE_ADD_B32 = 0,
    AVZ_HOT_INPLACE_ADD_B64,
    AVZ_HOT_INPLACE_SUBS_BRANCH32,
    AVZ_HOT_INPLACE_SUBS_BRANCH64,
    AVZ_HOT_INPLACE_ROW_COUNT
};

/* Offsets for SP and XZR are deliberately outside the general-register
 * bank. Their existing handlers preserve the architectural operand rules. */
static inline unsigned avz_native_hot_inplace_register(const AVZNativeCompactOp *op) {
    const uint32_t offset = op->a - offsetof(AVZNativeCPU, x);
    const unsigned reg = offset / sizeof(uint64_t);
    if (op->opcode >= C_I32 && op->opcode < C_R32 && op->a == op->dst &&
        (offset % sizeof(uint64_t)) == 0 && reg < AVZ_HOT_INPLACE_REGISTER_COUNT)
        return reg;
    return AVZ_HOT_INPLACE_REGISTER_COUNT;
}

#define AVZ_HOT_GENERAL_REGISTERS(ENTRY, ...) \
    ENTRY(0,__VA_ARGS__)  ENTRY(1,__VA_ARGS__)  ENTRY(2,__VA_ARGS__)  ENTRY(3,__VA_ARGS__) \
    ENTRY(4,__VA_ARGS__)  ENTRY(5,__VA_ARGS__)  ENTRY(6,__VA_ARGS__)  ENTRY(7,__VA_ARGS__) \
    ENTRY(8,__VA_ARGS__)  ENTRY(9,__VA_ARGS__)  ENTRY(10,__VA_ARGS__) ENTRY(11,__VA_ARGS__) \
    ENTRY(12,__VA_ARGS__) ENTRY(13,__VA_ARGS__) ENTRY(14,__VA_ARGS__) ENTRY(15,__VA_ARGS__) \
    ENTRY(16,__VA_ARGS__) ENTRY(17,__VA_ARGS__) ENTRY(18,__VA_ARGS__) ENTRY(19,__VA_ARGS__) \
    ENTRY(20,__VA_ARGS__) ENTRY(21,__VA_ARGS__) ENTRY(22,__VA_ARGS__) ENTRY(23,__VA_ARGS__) \
    ENTRY(24,__VA_ARGS__) ENTRY(25,__VA_ARGS__) ENTRY(26,__VA_ARGS__) ENTRY(27,__VA_ARGS__) \
    ENTRY(28,__VA_ARGS__) ENTRY(29,__VA_ARGS__) ENTRY(30,__VA_ARGS__)

/* Prepare one fixed-offset handler per fused terminal and guest register. */
#define AVZ_HOT_INPLACE_ROWS(ROW) \
    ROW(AVZ_HOT_INPLACE_ADD_B32, add_b32, 32, 0, 0, branch) \
    ROW(AVZ_HOT_INPLACE_ADD_B64, add_b64, 64, 0, 0, branch) \
    ROW(AVZ_HOT_INPLACE_SUBS_BRANCH32, subs_bcond32, 32, 1, 1, conditional) \
    ROW(AVZ_HOT_INPLACE_SUBS_BRANCH64, subs_bcond64, 64, 1, 1, conditional)

enum { AVZ_NATIVE_HOT_SLICE_LINKS = 64, AVZ_HOT_PROGRESS_SHIFT = 16 };
_Static_assert(AVZ_NATIVE_HOT_SLICE_LINKS * AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS <
               (1u << AVZ_HOT_PROGRESS_SHIFT), "slice increments remain independent");

/* Cache immutable dispatch operands when the target is learned. Binding
 * later only supplies the current page proof and publishes the cursor. */
static inline AVZNativeHotDispatch avz_native_hot_unbound_dispatch(
    const AVZNativeHotStream *target) {
    return (AVZNativeHotDispatch){
        .handler=target->records[0].handler,
        .advance=(1u<<AVZ_HOT_PROGRESS_SHIFT)+(uint32_t)target->count,
        .chain_operand=target->chain_operand,
        .mixed_signature=target->mixed_signature,
    };
}

/* These decoded handlers only read and write CPU registers. They cannot
 * call the memory, system-register, or exception providers. */
static inline int avz_native_hot_register_only(uint16_t kind) {
    switch (kind) {
    case AVZ_NATIVE_OP_DATA_PROCESSING_ONE_SOURCE:
    case AVZ_NATIVE_OP_DATA_PROCESSING_TWO_SOURCE:
    case AVZ_NATIVE_OP_SIMD_COMPARE_EQUAL_VECTOR:
        return 1;
    default:
        return 0;
    }
}

static __attribute__((noinline)) void avz_native_hot_learn_edge(
    AVZNativeExecutionContext *context, AVZNativeHotStream *source,
    const AVZNativeHotStreamEdge *edge) {
    unsigned slots = source->direct_successors;
    if (!slots) {
        const unsigned slot = source->next[0].target && source->next[0].target_pc != edge->target_pc;
        slots = 1u << slot;
    }

    int changed = 0;
    for (unsigned slot = 0; slot < 2; ++slot) {
        AVZNativeHotStreamEdge *link = &source->next[slot];
        if (!(slots & (1u << slot))) continue;
        /* A checkpoint may redirect control. Direct slots name an architectural
         * outcome and only learn that destination. Both can name the same PC. */
        if (source->direct_successors && link->target_pc != edge->target_pc) continue;
        changed |= link->target != edge->target || link->target_serial != edge->target_serial ||
                   link->target_pc != edge->target_pc;
        *link = *edge;
    }
    if (changed && ++context->fixed_graph_epoch == 0) context->fixed_graph_epoch = 1;
}

/* A non-null cursor marks a resolved edge while this invocation owns the
 * borrowed proofs. Clear it before a callback can refresh the guard window
 * or before returning the continuation to its owner. */
/* The interrupt polling interval and the number of distinct links in a
 * loop are independent. Keep a dense list across slices, indexed in each
 * edge's padding so an indirect refill can remove one entry in O(1). */
enum { AVZ_HOT_BINDINGS = 256 };
_Static_assert(AVZ_HOT_BINDINGS - 1 <= UINT8_MAX, "binding index fits in an edge");
typedef struct {
    AVZNativeHotStreamEdge *edges[AVZ_HOT_BINDINGS];
    unsigned count;
} AVZNativeHotBindings;

static __attribute__((noinline)) void avz_native_hot_trim_bindings(
    AVZNativeHotBindings *bindings, unsigned keep) {
    for (unsigned i = keep; i < bindings->count; i++)
        bindings->edges[i]->dispatch.records = NULL;
    bindings->count = keep;
}

/* Exact payloads belong to this CPU until it reaches an observer. The lease
 * pins the page token. A provider stamp can certify reuse after the page
 * version passes, and other callers continue to check the token per edge. */
static __attribute__((noinline)) int avz_native_hot_bind_edge(
    const AVZNativeHotStream *source, AVZNativeHotStreamEdge *edge,
    const AVZNativeGuardWindow *guard, const AVZCompactContinuation *c,
    uint64_t flags, AVZNativeHotBindings *bindings, int aggregate) {
    if (!edge->target || !edge->count || edge->reset != c->reset_epoch ||
        edge->code != *c->code_token || edge->current_el != ((flags >> 2) & 3) ||
        !avz_native_serial_token_matches(source->serial_token,source->serial) ||
        !avz_native_serial_token_matches(edge->target_serial_token,edge->target_serial)) return 0;
    uint64_t version;
    const uint64_t *token = avz_native_guard_source_token(guard,edge->target_pc,&version);
    if (!token || __atomic_load_n(token,__ATOMIC_ACQUIRE)!=version) return 0;
    /* Retain the loop prefix on overflow. Clearing the whole list here
     * made a loop just over capacity revalidate every edge every lap. */
    if (bindings->count == AVZ_HOT_BINDINGS)
        avz_native_hot_trim_bindings(bindings, AVZ_HOT_BINDINGS * 3 / 4);
    edge->binding_index = (uint8_t)bindings->count;
    bindings->edges[bindings->count++] = edge;
    if (!aggregate) {
        edge->page_version_token = token;
        edge->page_version = version;
    }
    edge->dispatch.records = (AVZNativeHotRecord *)(edge->target+1);
    return 1;
}

static __attribute__((noinline)) int avz_native_hot_scalar_edge_current(
    const AVZNativeGuardWindow *guard, const AVZCompactContinuation *c,
    const AVZNativeHotStreamEdge *edge) {
    if (!avz_native_guard_header_matches(guard,1)) return 0;
    const uint64_t *page=edge->dispatch.records ? edge->page_version_token : NULL;
    return (!page||__atomic_load_n(page,__ATOMIC_ACQUIRE)==edge->page_version)&&
           (!c->shared_token||__atomic_load_n(c->shared_token,__ATOMIC_ACQUIRE)==edge->shared);
}

static __attribute__((noinline)) int avz_native_hot_requests_current(const AVZNativeGuardWindow *guard) {
    return avz_native_guard_requests_current(guard);
}

static inline void avz_native_hot_push_return(AVZNativeHotReturns *returns, uint64_t pc,
                                               AVZNativeHotStreamEdge *link) {
    const unsigned slot = returns->next;
    returns->pcs[slot] = pc;
    returns->call_links[slot] = link;
    const unsigned borrowed = 1u << slot;
    returns->borrowed_calls = (returns->borrowed_calls & ~borrowed) | (link ? borrowed : 0);
    returns->next = (slot + 1) & (AVZ_NATIVE_HOT_RETURN_DEPTH - 1);
    if (returns->depth < AVZ_NATIVE_HOT_RETURN_DEPTH)
        returns->depth++;
}

/* Predict the usual call/return without writing the deeper return ring.
 * Save the deferred entry when nesting, or before publishing an observer. */
static __attribute__((noinline)) void avz_native_hot_save_return(
    AVZNativeHotReturns *returns, AVZNativeHotStreamEdge *link) {
    avz_native_hot_push_return(returns,link->target_pc,link);
}

static inline unsigned avz_native_hot_pop_return(AVZNativeHotReturns *returns, uint64_t actual) {
    const unsigned last = (returns->next - 1u) & (AVZ_NATIVE_HOT_RETURN_DEPTH - 1);
    if (!returns->depth || returns->pcs[last] != actual)
        return AVZ_NATIVE_HOT_RETURN_DEPTH;
    returns->next = last;
    returns->depth--;
    return last;
}

static inline AVZNativeHotStreamEdge *avz_native_hot_find_edge(
    AVZNativeHotStream *stream, uint64_t pc) {
    AVZNativeHotStreamEdge *edge = &stream->next[0];
    if (edge->target && edge->target_pc == pc) return edge;
    edge = &stream->next[1];
    return edge->target && edge->target_pc == pc ? edge : NULL;
}

/* Translate the stack restores into ordered loads relative to the entry SP.
 * The prepared handler then needs only one read-page proof for the whole span. */
static __attribute__((noinline)) AVZNativeHotEpilogue avz_native_hot_epilogue(
    const AVZNativeCompactOp *ops, unsigned end, AVZNativeHotStackLoad *loads) {
    const unsigned sp_offset = offsetof(AVZNativeCPU, sp);
    unsigned start = end;
    while (start) {
        const AVZNativeCompactOp *op = &ops[start - 1];
        if (op->a != sp_offset) break;
        const unsigned opcode = op->opcode & 127;
        const int pair = opcode == C_PAIR64 && (op->aux & 1);
        const int single = opcode == C_LD64;
        const int adjust = opcode == C_I64 && op->dst == sp_offset;
        if (!pair && !single && !adjust) break;
        if (op->immediate & ((adjust || (pair && (op->aux & 8))) ? 15 : 7)) break;
        start--;
    }

    int32_t low = INT32_MAX, high = INT32_MIN, stack_delta = 0;
    unsigned count = 0;
    for (unsigned i = start; i < end; i++) {
        const AVZNativeCompactOp *op = &ops[i];
        const unsigned opcode = op->opcode & 127;
        if (opcode == C_I64) {
            stack_delta += op->immediate;
            continue;
        }
        const int pair = opcode == C_PAIR64;
        const int32_t offset = stack_delta + ((pair && (op->aux & 16)) ? 0 : op->immediate);
        loads[count++] = (AVZNativeHotStackLoad){op->dst, offset};
        if (offset < low) low = offset;
        const int32_t end_byte = offset + (pair ? 16 : 8);
        if (end_byte > high) high = end_byte;
        if (pair) {
            loads[count++] = (AVZNativeHotStackLoad){op->b, offset + 8};
            if (op->aux & 8) stack_delta += op->immediate;
        }
    }
    if (!count || high - low > 4096) return (AVZNativeHotEpilogue){0};
    for (unsigned i = 0; i < count; i++) loads[i].displacement -= low;
    return (AVZNativeHotEpilogue){.first_byte=low, .stack_delta=stack_delta,
        .length=(uint16_t)(high-low), .start=(uint8_t)start, .load_count=(uint8_t)count,
        .frame_pair=(count==2||count==3)&&loads[0].displacement==0&&loads[1].displacement==8&&
                    loads[0].destination==offsetof(AVZNativeCPU,x[29])&&
                    loads[1].destination==offsetof(AVZNativeCPU,x[30])&&
                    (count==2||loads[2].destination!=offsetof(AVZNativeCPU,x[30]))};
}

/* Refill an indirect edge from the generation's resident blocks. Borrowed
 * cursors remain subject to the same guarded C handoff as local links. */
static __attribute__((noinline)) AVZNativeHotStreamEdge *avz_native_hot_target_refill(
    AVZNativeExecutionContext *context, AVZCompactContinuation *c,
    AVZNativeHotStreamEdge *edge, uint64_t pc, uint64_t flags, AVZNativeHotBindings *bindings) {
    AVZNativeResidentDispatch *resident = context->resident_dispatch;
    if (!resident || resident->cache != c->cache) return NULL;

    AVZNativeDirectLink *slot = avz_native_resident_slot(resident,pc);
    if (!slot->prepared_ops || slot->prepared_reset != c->reset_epoch ||
        slot->prepared_barrier || slot->target_key.pc != pc ||
        slot->code_mutation_epoch != *c->code_token ||
        !avz_native_guard_window_accepts(context,c,pc,flags)) return NULL;
    AVZNativeBlockKey key = *c->key_template;
    key.pc = pc;
    key.current_el = (uint8_t)((flags >> 2) & 3);
    key = avz_native_canonical_block_key(&key);
    if (!avz_native_block_keys_match(&slot->target_key,&key)) return NULL;
    /* Check that the token belongs to the live cache before loading it. */
    const uint64_t *serial = avz_native_decoded_block_serial_token(c->cache,slot->target);
    const uint64_t shared = c->shared_token ? __atomic_load_n(c->shared_token,__ATOMIC_ACQUIRE) : 0;
    if (!serial || serial != slot->target_serial_token ||
        !avz_native_resident_is_current(slot,pc,c->reset_epoch,*c->code_token,shared)) return NULL;
    AVZNativeHotStream *target = avz_native_decoded_block_owned_stream(c->cache,slot->target);
    if (!target || target->cache != c->cache || target->block != slot->target ||
        target->serial != slot->target_serial || target->reset != c->reset_epoch ||
        target->pc != pc || target->count != slot->prepared_count) return NULL;

    /* Replacing this slot invalidates its own borrowed page proof. Keep the
     * rest of the bound slice live, with no duplicate pointer to this slot. */
    if (edge->dispatch.records) {
        const unsigned i = edge->binding_index;
        AVZNativeHotStreamEdge *last = bindings->edges[--bindings->count];
        bindings->edges[i] = last;
        last->binding_index = (uint8_t)i;
    }
    *edge = (AVZNativeHotStreamEdge){
        .dispatch=avz_native_hot_unbound_dispatch(target),
        .target=target,
        .target_pc=pc,.shared=shared,.count=(uint8_t)target->count,.current_el=key.current_el,
        .target_serial_token=serial,.target_serial=slot->target_serial,
        .code=slot->code_mutation_epoch,.reset=c->reset_epoch
    };
    return edge;
}

static __attribute__((noinline)) int avz_native_hot_stream_run(
 AVZNativeExecutionContext *native_context,const AVZNativeCompactOp *ops,
 size_t instruction_count,uint64_t base_pc,
 uint64_t max_steps,AVZNativeBlockResult result,const AVZInstructionCallbacks *cb,AVZNativeBlockResult *out){
 AVZCompactContinuation *c=native_context->continuation;
 if(!avz_use_hot_stream(native_context)||!c||!native_context->checkpoint_backedges||
 !native_context->cpu.cache_preserving_callbacks||native_context->sparse_ram!=cb->memory_context||
 !ops||!instruction_count||instruction_count>AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS||
 native_context->cpu.pc!=base_pc||result.status!=AVZ_NATIVE_STATUS_OUTSIDE_BLOCK||
 result.steps>=max_steps)return 0;
 if(instruction_count>max_steps-result.steps)instruction_count=(size_t)(max_steps-result.steps);
 AVZNativeCPU *cpu_state=&native_context->cpu;
 uint64_t pc=cpu_state->pc,flags=cpu_state->pstate,steps=result.steps;
 uint32_t status=result.status;
 AVZNativeHotRecord *ip=NULL;
 AVZInstructionHandler instruction_handler = NULL;
 AVZNativeHotStream *stream=NULL;
 int entered=0;
 AVZNativeHotStream *previous=NULL;
 AVZNativeHotStreamEdge learned_edge={0};
 const AVZNativeDecodedBlock *prior_source=NULL;uint64_t prior_serial=0;uint8_t prior_barrier=0;
 const uint64_t *prior_token=NULL;
 const uint64_t *reset_token=avz_native_block_cache_reset_epoch_token(c->cache);
 const AVZNativeGuardWindow *hot_guard=NULL;
 const uint64_t *slice_revocation=NULL;
 uint64_t slice_stamp=0;
 int check_requests=0,force_checkpoint=0;
 int return_lookup=0;
 AVZNativeHotStreamEdge *next_edge=NULL;
 /* Publish the PC to the ring before any observer can revoke the link. */
 AVZNativeHotStreamEdge *pending_return=NULL;
 AVZNativeHotBindings bindings;
 bindings.count=0;
 uint32_t slice_progress=0,slice_limit=0;
 uint64_t live_started=0,block_end_steps=0,published_started=0;
 uint8_t live_barrier=0,stored=0;
 /* Keep a single pair of deltas in the linked loop. Only slice renewal,
  * callbacks and exits merge them into the full-width counters. */
#define H_END() (block_end_steps+(slice_progress&UINT16_MAX))
#define H_STARTED() (live_started+(slice_progress>>AVZ_HOT_PROGRESS_SHIFT))
#define H_SETTLE() do { \
 block_end_steps=H_END();live_started=H_STARTED();slice_progress=0; \
}while(0)
#if defined(__aarch64__) && defined(__APPLE__)
#define H_FIXED_ADMIT() (avz_use_fixed_loop(native_context)&&stream->fixed_eligibility!=2&& \
 (stream->fixed_reject_epoch!=native_context->fixed_graph_epoch||!native_context->fixed_graph_epoch)&& \
 max_steps-(H_END()-instruction_count)>=64&&c->max_blocks-H_STARTED()>=7&& \
 (stream->fixed_eligibility==1||avz_fixed_stream_eligible(stream)))
#else
#define H_FIXED_ADMIT() 0
#endif
#define memory_context (cb->memory_context)
    static void *const dispatch[C_END+1]={[C_COLD]=&&thread_instruction,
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
[C_LD8]=&&thread_C_LD8,
[C_LD16]=&&thread_C_LD16,
[C_ST8]=&&thread_C_ST8,
[C_ST16]=&&thread_C_ST16,
[C_REGOFF8]=&&thread_C_REGOFF8,
[C_REGOFF16]=&&thread_C_REGOFF16,
[C_LOGI32]=&&thread_C_LOGI32,
[C_LOGI64]=&&thread_C_LOGI64,
[C_BFM32]=&&thread_C_BFM32,
[C_BFM64]=&&thread_C_BFM64,
[C_VLOG]=&&thread_C_VLOG,
[C_END]=&&thread_C_END};
 static const struct {
  void *handler;
  uint8_t width, writing;
 } same_base[C_END]={
  [C_LD8]={&&thread_C_LD8_same_base,1,0},
  [C_LD16]={&&thread_C_LD16_same_base,2,0},
  [C_LD32]={&&thread_C_LD32_same_base,4,0},
  [C_LD64]={&&thread_C_LD64_same_base,8,0},
  [C_ST8]={&&thread_C_ST8_same_base,1,1},
  [C_ST16]={&&thread_C_ST16_same_base,2,1},
  [C_ST32]={&&thread_C_ST32_same_base,4,1},
  [C_ST64]={&&thread_C_ST64_same_base,8,1},
 };
 static void *const forwarded_store[C_END]={
  [C_ST8]=&&thread_forward_st8,[C_ST16]=&&thread_forward_st16,
  [C_ST32]=&&thread_forward_st32,[C_ST64]=&&thread_forward_st64,
 };

#define H_INPLACE_ADDRESS(reg, name) &&thread_inplace_##name##_##reg,
#define H_INPLACE_TABLE_ROW(row, name, width, subtract, flags, terminal) \
    [row]={AVZ_HOT_GENERAL_REGISTERS(H_INPLACE_ADDRESS,name)},
 static void *const inplace[AVZ_HOT_INPLACE_ROW_COUNT][AVZ_HOT_INPLACE_REGISTER_COUNT]={
     AVZ_HOT_INPLACE_ROWS(H_INPLACE_TABLE_ROW)
 };
#undef H_INPLACE_TABLE_ROW
#undef H_INPLACE_ADDRESS

hot_select:;
 /* Source serial/reset guards are checked before borrowing operands. */
 if(native_context->continuation!=c||!native_context->cpu.cache_preserving_callbacks||
 native_context->sparse_ram!=c->ram||!c->ram||!c->ram->enabled||
 avz_native_block_cache_reset_epoch(c->cache)!=c->reset_epoch||
 !avz_native_serial_token_matches(avz_native_decoded_block_serial_token(c->cache,c->source),c->source_serial))goto hot_unavailable;
 stream=avz_native_decoded_block_owned_stream(c->cache,c->source);
 size_t full_count=avz_native_decoded_block_instruction_count(c->source);
 if(!full_count||full_count>AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS||instruction_count>full_count)goto hot_unavailable;
 if(!stream){
  const AVZNativeInstruction *decoded=avz_native_decoded_block_instructions(c->source);
  const AVZNativeCompactOp *end=&ops[full_count-1];
  const int indirect_call=(end->opcode&127)==C_BR&&(end->aux&1);
  AVZNativeHotEpilogue epilogue={0};
  AVZNativeHotStackLoad restores[2*(AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS-1)];
  if(decoded[full_count-1].raw==UINT32_C(0xd65f03c0))
   epilogue=avz_native_hot_epilogue(ops,(unsigned)full_count-1,restores);
  const size_t restore_size=epilogue.load_count*sizeof(*restores);
  const size_t epilogue_size=restore_size?sizeof(epilogue)+restore_size:0;
  const size_t records_size=(full_count+1)*sizeof(AVZNativeHotRecord);
  stream=malloc(sizeof(*stream)+records_size+epilogue_size+(indirect_call?sizeof(AVZNativeHotStreamEdge):0));
  if(!stream)goto hot_unavailable;
  *stream=(AVZNativeHotStream){.cache=c->cache,.block=c->source,.serial=c->source_serial,
      .reset=c->reset_epoch,.pc=pc,.serial_token=avz_native_decoded_block_serial_token(c->cache,c->source),.count=full_count,.records=(AVZNativeHotRecord*)(stream+1)};
  if(indirect_call){
   stream->indirect_return=(AVZNativeHotStreamEdge *)(stream->records+full_count+1);
   *stream->indirect_return=(AVZNativeHotStreamEdge){.target_pc=pc+4*full_count};
  }
  stream->decoded=decoded;
  for(size_t i=0;i<full_count;i++){
   unsigned opcode=ops[i].opcode&127;
   if(opcode>C_COLD&&opcode<C_END){
    stream->records[i]=(AVZNativeHotRecord){.handler=dispatch[opcode],.op=ops[i]};
    AVZNativeCompactOp *prepared=&stream->records[i].op;
    prepared->opcode=opcode;
    if ((opcode==C_PAIR32||opcode==C_PAIR64)&&!(prepared->aux&1))
        stream->records[i].handler=opcode==C_PAIR32?&&thread_C_STORE_PAIR32:&&thread_C_STORE_PAIR64;
    /* These control operations do not use the indicated operand slots. */
    if (opcode == C_BCOND || (opcode >= C_CCMP32 && opcode <= C_CCMPI64))
        prepared->dst=condition_mask(prepared->condition & 15);
    else if (opcode == C_CSEL32 || opcode == C_CSEL64)
        prepared->immediate=condition_mask(prepared->condition);
    /* Keep the instruction-relative displacement for existing consumers. */
    if (opcode >= C_B && opcode <= C_TBZ)
        prepared->b=(uint32_t)(4*(int64_t)i+prepared->immediate);
    if (opcode == C_BR && (stream->decoded[i].raw & UINT32_C(0xfffffc1f)) == UINT32_C(0xd65f0000))
        stream->records[i].handler=&&thread_C_RET;
    if ((opcode == C_ADC32 || opcode == C_ADC64) && (prepared->aux & 2) && i+1 < full_count) {
     /* The next non-faulting ADD/SUB writes all four flags without reading
      * them. A budget prefix that ends here restores the full handler. */
     const unsigned following=(ops[i+1].opcode&127)-C_I32;
     if (following < 16 && (following & 2)){
      stream->records[i].handler=opcode==C_ADC32?&&thread_C_ADC32_dead:&&thread_C_ADC64_dead;
      stream->records[i].group_length=2;
     }
    }
   }else{
    const uint16_t kind=stream->decoded[i].kind;
    void *handler=dispatch[C_COLD];
    if(avz_native_hot_register_only(kind))
        handler=&&thread_register_instruction;
    else if(kind==AVZ_NATIVE_OP_SIMD_FP_LOAD_STORE_PAIR&&stream->decoded[i].width>=8)
        handler=&&thread_vector_pair;
    stream->records[i]=(AVZNativeHotRecord){
        .handler=handler,
        .instruction={.opcode=C_COLD,.handler=avz_instruction_handler(kind)}};
   }
   stream->records[i].instruction_index=(uint32_t)i;
  }
  /* Only the first handler changes. The ordinary follower is still a valid
   * destination when the two addresses fall on different pages. */
  for (size_t i=0;i+1<full_count;i++) {
   AVZNativeHotRecord *leader=&stream->records[i];
   const AVZNativeCompactOp *a=&leader->op,*b=&stream->records[i+1].op;
   const unsigned opcode=a->opcode;
   const unsigned width=same_base[opcode].width;
   const int mixed=(opcode==C_LD64&&b->opcode==C_ST64)||(opcode==C_ST64&&b->opcode==C_LD64);
   if(!width||(opcode!=b->opcode&&!mixed)||a->a!=b->a||
      (!same_base[opcode].writing&&a->a==a->dst))continue;
   const int64_t delta=(int64_t)b->immediate-a->immediate;
   if(delta<=-4096||delta>=4096||((uint64_t)delta&(width-1)))continue;
   leader->handler=mixed
       ? (opcode==C_LD64?&&thread_C_LD64_ST64:&&thread_C_ST64_LD64)
       : same_base[opcode].handler;
   leader->group_length=2;
   i++;
  }
  for(size_t i=0;i+1<full_count;i++){
   AVZNativeHotRecord *producer=&stream->records[i];
   const AVZNativeHotRecord *store=&stream->records[i+1];
   const unsigned opcode=producer->op.opcode;
   /* A successful page proof covers the two memory operations. If it
    * fails, the separate ADD still runs before either access can fault. */
   if(opcode==C_I64 && store->handler==&&thread_C_LD64_ST64 &&
      producer->op.dst!=store->op.a){
    producer->handler=&&thread_add_mixed64;
    const AVZNativeCompactOp *end=i+3<full_count?&stream->records[i+3].op:NULL;
    producer->group_length=end&&end->opcode==C_B&&!(end->aux&1)?4:3;
    const int countdown=i==0&&full_count==5&&end&&end->opcode==C_I64+3&&
        stream->records[4].op.opcode==C_BCOND&&stream->records[4].op.condition==1;
    if(i==0&&(producer->group_length==4||countdown)&&producer->op.a==producer->op.dst&&
       store->op.immediate>=-32768&&store->op.immediate<=32760&&!(store->op.immediate&7)&&
       producer->op.dst!=store->op.dst&&stream->records[2].op.b==producer->op.dst){
     const int32_t relative=stream->records[2].op.immediate-store->op.immediate;
     /* Pack the decoded register IDs, 24-bit ADD immediate, signed
      * load offset and same-page store delta. Both offsets are in eight-byte units. */
     stream->mixed_signature=UINT64_C(1)<<63 |
         (uint32_t)producer->op.immediate |
         ((uint64_t)stream->decoded[0].rd<<24) |
         ((uint64_t)stream->decoded[1].rn<<29) |
         ((uint64_t)stream->decoded[1].rt<<34) |
         (((uint64_t)(store->op.immediate/8)&8191)<<39) |
         (((uint64_t)(relative/8)&1023)<<52);
     /* The countdown marker keeps this terminal out of the ordinary
      * four-instruction chain. Only a complete cycle may consume it. */
     if(countdown)stream->mixed_signature|=UINT64_C(1)<<62;
     else producer->handler=&&thread_chain_mixed64;
    }
    continue;
   }
   if(opcode!=C_I32&&opcode!=C_I32+1&&opcode!=C_I64&&opcode!=C_I64+1)continue;
   if(!forwarded_store[store->op.opcode]||store->group_length||
      producer->op.dst!=store->op.b||producer->op.dst==store->op.a)continue;
   producer->handler=forwarded_store[store->op.opcode];
   producer->group_length=2;
  }
  for(size_t i=0;i+1<full_count;i++){
   AVZNativeHotRecord *first=&stream->records[i];
   const AVZNativeCompactOp *a=&first->op,*b=&stream->records[i+1].op;
   if(a->opcode!=C_VLOG||b->opcode!=C_VLOG)continue;
   const unsigned dependencies=(b->a==a->dst) | ((b->b==a->dst)<<1) |
       ((avz_native_logical_reads_destination(b->aux>>1)&&b->dst==a->dst)<<2);
   if(!dependencies)continue;
   /* A full-width pair that only forwards the left source can skip the
    * alias and upper-lane checks in the execution loop. */
   const int full_width_binary=dependencies==1&&(a->aux&b->aux&1)&&
       !avz_native_logical_reads_destination(a->aux>>1)&&
       !avz_native_logical_reads_destination(b->aux>>1);
   first->op.condition=(uint8_t)dependencies;
   first->handler=full_width_binary?&&thread_forward_binary:&&thread_forward_vector;
   first->group_length=2;
   i++;
  }
  const AVZNativeCompactOp *terminal = &stream->records[full_count - 1].op;
  if (terminal->opcode >= C_B && terminal->opcode <= C_TBZ) {
   stream->direct_successors = terminal->opcode == C_B ? 1 : 3;
   stream->next[0].target_pc = pc + (int32_t)terminal->b;
   stream->next[1].target_pc = pc + 4 * full_count;
  }
  if(full_count==4 && terminal->opcode==C_BCOND && terminal->condition==1 &&
     stream->next[0].target_pc==pc && stream->records[0].handler==&&thread_forward_binary){
   AVZNativeHotRecord *first=&stream->records[0];
   const AVZNativeCompactOp *a=&first->op,*b=&stream->records[1].op,*sub=&stream->records[2].op;
   /* The inputs stay invariant only when neither vector output aliases them. */
   if(sub->opcode==C_I64+3 && sub->a==sub->dst && sub->immediate>0 &&
      a->a!=a->dst && a->b!=a->dst && a->a!=b->dst && a->b!=b->dst && b->b!=b->dst){
    first->group_length=4;
   }
  }
  if (full_count > 1) {
   AVZNativeHotRecord *before=&stream->records[full_count-2];
   const unsigned inplace_reg=avz_native_hot_inplace_register(&before->op);
   const int fixed_operand=inplace_reg < AVZ_HOT_INPLACE_REGISTER_COUNT;
   if (terminal->opcode == C_B && !(terminal->aux & 1)) {
    if (before->op.opcode == C_I32){
     before->handler=fixed_operand ? inplace[AVZ_HOT_INPLACE_ADD_B32][inplace_reg] : &&thread_C_I32_B;
     before->group_length=2;
    }
    if (before->op.opcode == C_I64){
     before->handler=fixed_operand && full_count==2 ? &&thread_C_CHAIN_ADD64 :
         fixed_operand ? inplace[AVZ_HOT_INPLACE_ADD_B64][inplace_reg] : &&thread_C_I64_B;
     before->group_length=2;
    }
   }
   if (terminal->opcode == C_B && (terminal->aux & 1) &&
       before->op.opcode >= C_I64 && before->op.opcode <= C_I64+1 &&
       before->op.a == offsetof(AVZNativeCPU, sp) && before->op.dst == before->op.a) {
    /* The standalone immediate handler does not use op.b. A shorter
     * instruction budget can still execute the adjustment on its own. */
    before->op.b=(uint32_t)(before->op.opcode==C_I64 ? before->op.immediate : -before->op.immediate);
    before->handler=&&thread_stack_call;
    before->group_length=2;
   }
   if (stream->records[full_count-1].handler==&&thread_C_RET && before->op.opcode==C_I64){
    before->handler=&&thread_add_ret64;
    before->group_length=2;
   }
   if (terminal->opcode == C_BCOND) {
    if (before->op.opcode == C_I32+3){
     before->handler=fixed_operand ? inplace[AVZ_HOT_INPLACE_SUBS_BRANCH32][inplace_reg] : &&thread_C_I32_SUBS_BCOND;
     before->group_length=2;
    }
    if (before->op.opcode == C_I64+3){
     before->handler=fixed_operand ? inplace[AVZ_HOT_INPLACE_SUBS_BRANCH64][inplace_reg] : &&thread_C_I64_SUBS_BCOND;
     before->group_length=2;
    }
   }
  }
  if(epilogue_size){
   /* RET and indirect calls are disjoint, so each can use the storage
    * immediately after the stream's end record. */
   AVZNativeHotEpilogue *plan=(AVZNativeHotEpilogue *)(stream->records+full_count+1);
   *plan=epilogue;
   memcpy(plan+1,restores,restore_size);
   stream->epilogue=plan;
   AVZNativeHotRecord *head=&stream->records[epilogue.start];
   head->handler=&&thread_epilogue;
   head->group_length=(uint8_t)(full_count-epilogue.start);
  }
  stream->records[full_count]=(AVZNativeHotRecord){.handler=dispatch[C_END],.op={.opcode=C_END}};
  if(stream->records[0].handler==&&thread_C_CHAIN_ADD64){
   const AVZNativeCompactOp *add=&stream->records[0].op;
   /* ADD immediate has 12 bits with an optional left shift of 12.
    * Register plus one reserves token zero for ordinary successors. */
   stream->chain_operand=((1u+avz_native_hot_inplace_register(add))<<24)|(uint32_t)add->immediate;
  }
  if(!avz_native_decoded_block_install_owned_stream(c->cache,c->source,stream,avz_native_hot_stream_release)){
   free(stream);stream=NULL;goto hot_unavailable;
  }
  native_context->hot_stream_stats.prepared++;
 }
 if(stream->cache!=c->cache||stream->block!=c->source||stream->serial!=c->source_serial||
    stream->reset!=c->reset_epoch||stream->pc!=pc||stream->count!=full_count)goto hot_unavailable;
 if(previous){
  learned_edge.dispatch=avz_native_hot_unbound_dispatch(stream);
  learned_edge.target=stream;
  learned_edge.count=(uint8_t)stream->count;
  avz_native_hot_learn_edge(native_context,previous,&learned_edge);
 }
 previous=NULL;
 live_started=published_started=c->started_blocks;
 block_end_steps=steps+instruction_count;
 live_barrier=c->source_barrier;slice_limit=0;
 if(!entered){native_context->hot_stream_stats.entries++;entered=1;}
 ip=stream->records;
 if(instruction_count<stream->count){
  memcpy(native_context->hot_tail_records,ip,instruction_count*sizeof(*ip));
  for(size_t i=0;i<instruction_count;i++){
   AVZNativeHotRecord *record=&native_context->hot_tail_records[i];
   if(record->group_length>instruction_count-i)record->handler=dispatch[record->op.opcode];
  }
  native_context->hot_tail_records[instruction_count]=(AVZNativeHotRecord){.handler=dispatch[C_END],.op={.opcode=C_END}};
  ip=native_context->hot_tail_records;
 }
 if(H_FIXED_ADMIT())goto hot_fixed_entry;
 goto *ip->handler;
/* Each inline handoff advances one block counter. Derive the duplicate
 * hit and budget fields from its delta when publishing the continuation. */
#define H_FLUSH_STATS() do { \
 native_context->hot_stream_stats.linked_blocks+=live_started-published_started; \
 published_started=live_started; \
}while(0)
#define H_REVOKE() do { \
 if(bindings.count)avz_native_hot_trim_bindings(&bindings,0); \
 if(pending_return){ \
     avz_native_hot_save_return(&native_context->hot_returns,pending_return); \
     pending_return=NULL; \
 } \
 native_context->hot_returns.borrowed_calls=0; \
 native_context->hot_stack_read.base=NULL; \
 slice_limit=0; \
 slice_revocation=NULL; \
}while(0)
/* Ordinary stores invalidate the guest reservation. Publish the clear before
 * an observer, atomic instruction, or exit can read the reservation. */
#define H_FLUSH_STORE() do { \
 if(stored){clear_exclusive_reservation(cpu_state);stored=0;} \
}while(0)
#define H_OBSERVER() do {H_SETTLE();H_FLUSH_STORE();H_FLUSH_STATS();H_REVOKE();}while(0)
#define H_EXPORT() do { \
 H_SETTLE(); \
 H_FLUSH_STORE(); \
 H_FLUSH_STATS(); \
 H_REVOKE(); \
 const uint64_t block_start_steps=block_end_steps-instruction_count; \
 if(live_started!=c->started_blocks){ \
     c->hits+=live_started-c->started_blocks;c->used=1; \
     c->next_limit=max_steps-block_start_steps; \
 } \
 c->started_blocks=live_started; \
 c->accounted_steps=block_start_steps;c->accounted_blocks=live_started-1; \
 c->source=stream->block;c->source_serial=stream->serial;c->source_barrier=live_barrier; \
 result.steps=steps;result.status=status; \
}while(0)
#define H_OP (&ip->op)
#define C_READ(offset) (*(uint64_t*)((unsigned char*)native_context+(offset)))
#define C_WRITE(offset,v) (C_READ(offset)=(v))
#define C_FLAGS(n) (flags=(flags&~UINT64_C(0xf0000000))|((n)&UINT64_C(0xf0000000)))
#define C_HOT_ALU(bits,subtract,setflags,a,b,destination) do { \
    uint64_t v; \
    if(setflags){const uint64_t n=avz_native_hot_add_sub_flags(a,b,bits,subtract,&v);C_FLAGS(n);} \
    else v=(subtract)?(a)-(b):(a)+(b); \
    (destination)=(bits)==32?(uint32_t)v:v; \
} while(0)
#define C_ALU_IMM(bits,subtract,setflags) do { \
    const uint64_t a=(bits)==32?(uint32_t)C_READ(H_OP->a):C_READ(H_OP->a),b=(uint32_t)H_OP->immediate; \
    C_HOT_ALU(bits,subtract,setflags,a,b,C_READ(H_OP->dst)); \
} while(0)
#define C_ALU_REG(bits,subtract,setflags) do { \
    const uint64_t a=(bits)==32?(uint32_t)C_READ(H_OP->a):C_READ(H_OP->a); \
    uint64_t b=C_READ(H_OP->b)<<H_OP->shift; \
    if((bits)==32)b=(uint32_t)b; \
    C_HOT_ALU(bits,subtract,setflags,a,b,C_READ(H_OP->dst)); \
} while(0)
#define C_SYNC() do { \
    const size_t here=ip->instruction_index; \
    steps=H_END()-instruction_count+here; \
    pc=stream->pc+4*here; \
} while(0)
#define C_ADVANCE() do {ip++;goto *ip->handler;}while(0)
/* A block reserves its end count at entry. A terminal record retires the
 * entire block; observers derive the exact executed prefix from ip. */
#define C_BRANCH_PC() (stream->pc + 4 * (instruction_count - 1))
#define C_FINISH_BRANCH(target) do { \
    pc=(target);goto compact_block_done; \
} while (0)
#define C_LINK_BRANCH(taken) do { \
    H_WARM_CONTINUE(&stream->next[(taken)?0:1]); \
} while (0)
/* The borrowed cursor names the first record, just past its owner. */
#define H_ENTER_LINK(target) do { \
    instruction_count=(target).advance&UINT16_MAX; \
    slice_progress+=(target).advance; \
    ip=(target).records;stream=(AVZNativeHotStream *)(void *)ip-1; \
    goto *(target).handler; \
}while(0)
/* A warm call or return already identifies its destination. Keep its
 * handoff and request check local to the handler. The edge metadata is
 * owned by this CPU. The target records are usable after the live poll. */
#define H_WARM_CONTINUE(edge) do { \
    next_edge=(edge); \
    if(slice_progress>=slice_limit||!slice_revocation)goto hot_follow; \
    const AVZNativeHotDispatch target=next_edge->dispatch; \
    if(!target.records)goto hot_follow; \
    if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp)goto hot_revoked; \
    if(check_requests&&!avz_native_guard_requests_current(hot_guard))goto hot_revoked; \
    H_ENTER_LINK(target); \
}while(0)
hot_fixed_entry:;
#if defined(__aarch64__) && defined(__APPLE__)
 H_SETTLE();H_REVOKE();
 steps=block_end_steps-instruction_count;
 if(avz_use_fixed_loop(native_context)&&instruction_count==stream->count&&
    !live_barrier&&max_steps-steps>=64&&c->max_blocks-live_started>=7){
  AVZFixedFrame *fixed=avz_native_fixed_prepare(native_context,c,stream,stream->pc,flags,
      max_steps-steps,c->max_blocks-live_started+1,reset_token);
  if(fixed){
   H_FLUSH_STORE();
   native_context->fixed_loop_stats.calls++;
   avz_native_fixed_loop(fixed);
   native_context->fixed_loop_stats.blocks+=fixed->blocks;
   native_context->fixed_loop_stats.instructions+=fixed->retired;
   if(fixed->stored)clear_exclusive_reservation(cpu_state);
   pc=fixed->pc;flags=fixed->pstate;H_REVOKE();
   if(fixed->retired&&fixed->last_node){
    size_t last=(size_t)(fixed->last_node-native_context->fixed_nodes);
    AVZNativeHotStream *last_stream=native_context->fixed_owners[last];
    const int resume_record=fixed->exit_reason==AVZ_FIXED_EXIT_RAM_MISS||
                            fixed->exit_reason==AVZ_FIXED_EXIT_COLD;
    size_t last_retired=(fixed->node==fixed->last_node&&(fixed->index||resume_record))?(size_t)fixed->index:(size_t)fixed->last_node->count;
    if(last_retired>fixed->last_node->count)last_retired=(size_t)fixed->last_node->count;
    steps+=fixed->retired;
    live_started+=fixed->blocks-1;
    stream=last_stream;instruction_count=stream->count;
    block_end_steps=steps-last_retired+instruction_count;
    ip=stream->records+last_retired;
    /* A RAM miss has retired no part of the transfer. Continue at the same
     * record so the established C path can fill or take a precise fault. */
    if(resume_record)goto *ip->handler;
    if(steps>=max_steps)status=AVZ_NATIVE_STATUS_MAX_STEPS;
    next_edge=NULL;goto hot_edge_checkpoint;
   }
   /* A live-token failure before the first instruction must reach the slow
    * checkpoint rather than executing the stale prepared C block. */
   if(fixed->exit_reason==AVZ_FIXED_EXIT_GUARD)goto compact_done;
  }
 }
#endif
 goto *ip->handler;

        thread_C_I32_0:;C_ALU_IMM(32,0,0);C_ADVANCE();thread_C_I32_1:;C_ALU_IMM(32,1,0);C_ADVANCE();thread_C_I32_2:;C_ALU_IMM(32,0,1);C_ADVANCE();thread_C_I32_3:;C_ALU_IMM(32,1,1);C_ADVANCE();
        thread_C_I64_0:;C_ALU_IMM(64,0,0);C_ADVANCE();thread_C_I64_1:;C_ALU_IMM(64,1,0);C_ADVANCE();thread_C_I64_2:;C_ALU_IMM(64,0,1);C_ADVANCE();thread_C_I64_3:;C_ALU_IMM(64,1,1);C_ADVANCE();
        thread_C_R32_0:;C_ALU_REG(32,0,0);C_ADVANCE();thread_C_R32_1:;C_ALU_REG(32,1,0);C_ADVANCE();thread_C_R32_2:;C_ALU_REG(32,0,1);C_ADVANCE();thread_C_R32_3:;C_ALU_REG(32,1,1);C_ADVANCE();
        thread_C_R64_0:;C_ALU_REG(64,0,0);C_ADVANCE();thread_C_R64_1:;C_ALU_REG(64,1,0);C_ADVANCE();thread_C_R64_2:;C_ALU_REG(64,0,1);C_ADVANCE();thread_C_R64_3:;C_ALU_REG(64,1,1);C_ADVANCE();
        thread_C_I32_B:;C_ALU_IMM(32,0,0);C_LINK_BRANCH(1);
        thread_C_I64_B:;C_ALU_IMM(64,0,0);C_LINK_BRANCH(1);
        thread_C_CHAIN_ADD64: {
            /* A sequence of the same in-place ADD/B keeps its one guest
             * register in a host local. Poll before each next guest block. */
            uint32_t operand=stream->chain_operand;
            const unsigned reg=operand>>24;
            const uint32_t offset=compact_read(reg-1,0);
            uint64_t value=C_READ(offset);
            /* A bound ring with three arithmetic links followed by an
             * arithmetic countdown can retire a whole callback-free turn. */
            if(slice_revocation&&!check_requests&&
               slice_limit>slice_progress+(3u<<AVZ_HOT_PROGRESS_SHIFT)&&
               __atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)==slice_stamp){
                AVZNativeHotStream *ring[4]={stream};
                unsigned length=1;
                for(;length<4;length++){
                    const AVZNativeHotDispatch edge=ring[length-1]->next[0].dispatch;
                    if(!edge.records)break;
                    if(length<3&&(edge.chain_operand>>24)!=reg)break;
                    if(length==3 && (edge.advance&UINT16_MAX)!=3)break;
                    ring[length]=(AVZNativeHotStream *)(void *)edge.records-1;
                }
                if(length==4){
                    const AVZNativeCompactOp *last=&ring[3]->records[0].op;
                    const AVZNativeCompactOp *sub=&ring[3]->records[1].op;
                    const AVZNativeCompactOp *branch=&ring[3]->records[2].op;
                    if(last->opcode==C_I64&&last->a==offset&&last->dst==offset&&
                       sub->opcode==C_I64+3&&sub->a==sub->dst&&sub->dst!=offset&&
                       branch->opcode==C_BCOND&&branch->condition==1&&
                       ring[3]->next[0].dispatch.records==ring[0]->records){
                        const uint64_t a=operand&UINT32_C(0xffffff);
                        const uint64_t b=ring[1]->chain_operand&UINT32_C(0xffffff);
                        const uint64_t c_delta=ring[2]->chain_operand&UINT32_C(0xffffff);
                        const uint64_t d=(uint32_t)last->immediate;
                        const uint64_t decrement=(uint32_t)sub->immediate;
                        uint64_t count=C_READ(sub->a), previous=count;
                        unsigned completed=0, at=0, taken=1, revoked=0;
                        const uint32_t two=(1u<<AVZ_HOT_PROGRESS_SHIFT)+2;
                        const uint32_t three=(1u<<AVZ_HOT_PROGRESS_SHIFT)+3;
                        do {
                            value+=a; at=0;
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            value+=b; at=1; slice_progress+=two;
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            value+=c_delta; at=2; slice_progress+=two;
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            value+=d; at=3; slice_progress+=three;
                            previous=count;count-=decrement;completed=1;
                            taken=count!=0;
                            if(!taken||slice_progress+two*3>=slice_limit)break;
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            slice_progress+=two;
                        }while(1);
                        C_WRITE(offset,value);
                        if(completed){
                            uint64_t result;
                            const uint64_t nzcv=avz_native_hot_add_sub_flags(previous,decrement,64,1,&result);
                            C_WRITE(sub->dst,result);
                            C_FLAGS(nzcv);
                        }
                        stream=ring[at];ip=stream->records;instruction_count=stream->count;
                        next_edge=&stream->next[at==3&&!taken];
                        if(revoked)goto hot_revoked;
                        H_WARM_CONTINUE(next_edge);
                    }
                }
            }
            do {
                value+=operand&UINT32_C(0xffffff);
                next_edge=&stream->next[0];
                if(slice_progress>=slice_limit||!slice_revocation)break;
                /* Leave other targets to hot_follow, which polls its own
                 * guard. Only inspect the target's records after our poll. */
                const AVZNativeHotDispatch target=next_edge->dispatch;
                if(!target.records||(target.chain_operand>>24)!=reg)break;
                if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp||
                   (check_requests&&!avz_native_hot_requests_current(hot_guard))){
                    C_WRITE(offset,value);
                    goto hot_revoked;
                }
                operand=target.chain_operand;
                /* This handler is installed only on full ADD/B blocks. */
                slice_progress+=(1u<<AVZ_HOT_PROGRESS_SHIFT)+2;
                ip=target.records;stream=(AVZNativeHotStream *)(void *)ip-1;
            }while(1);
            C_WRITE(offset,value);
            H_WARM_CONTINUE(next_edge);
        }
        thread_C_I32_SUBS_BCOND:;C_ALU_IMM(32,1,1);C_LINK_BRANCH(condition_mask_holds(ip[1].op.dst,flags));
        thread_C_I64_SUBS_BCOND:;C_ALU_IMM(64,1,1);C_LINK_BRANCH(condition_mask_holds(ip[1].op.dst,flags));
#define H_INPLACE_END_branch() C_LINK_BRANCH(1)
#define H_INPLACE_END_conditional() C_LINK_BRANCH(condition_mask_holds(ip[1].op.dst,flags))
#define H_INPLACE_LABEL(reg, name, bits, subtract, setflags, terminal) \
        thread_inplace_##name##_##reg: { \
            const uint64_t a=(bits)==32 ? (uint32_t)cpu_state->x[reg] : cpu_state->x[reg]; \
            const uint64_t b=(uint32_t)H_OP->immediate; \
            C_HOT_ALU(bits,subtract,setflags,a,b,cpu_state->x[reg]); \
            H_INPLACE_END_##terminal(); \
        }
#define H_INPLACE_LABEL_ROW(row, name, bits, subtract, setflags, terminal) \
        AVZ_HOT_GENERAL_REGISTERS(H_INPLACE_LABEL,name,bits,subtract,setflags,terminal)
        AVZ_HOT_INPLACE_ROWS(H_INPLACE_LABEL_ROW)
#undef H_INPLACE_LABEL_ROW
#undef H_INPLACE_LABEL
#undef H_INPLACE_END_conditional
#undef H_INPLACE_END_branch
#undef AVZ_HOT_INPLACE_ROWS
#undef AVZ_HOT_GENERAL_REGISTERS
        thread_stack_call: {
            AVZNativeHotStream *caller=stream;
            const int32_t adjustment=(int32_t)H_OP->b;
            AVZNativeHotStreamEdge *continuation=&stream->next[1];
            const AVZNativeHotDispatch callee=stream->next[0].dispatch;
            if(slice_progress+callee.advance<slice_limit&&slice_revocation&&!check_requests&&
               continuation->dispatch.records&&callee.records&&callee.handler==&&thread_epilogue&&
               __atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)==slice_stamp){
                AVZNativeHotStream *leaf=(AVZNativeHotStream *)(void *)callee.records-1;
                const AVZNativeHotEpilogue *plan=leaf->epilogue;
                AVZNativeSparseRAM *ram=memory_context;
                const uint64_t sp=cpu_state->sp+(int64_t)adjustment;
                const uint64_t address=avz_native_sparse_ram_address(ram,sp+(int64_t)plan->first_byte);
                if(plan->frame_pair&&!(sp&15)&&(address&4095)+plan->length<=4096){
                    /* H_REVOKE clears this page before any observer. */
                    AVZNativeSparseRAMLane *cached=&native_context->hot_stack_read;
                    const uint64_t page_address=address&~UINT64_C(4095);
                    const unsigned offset=address&4095;
                    const uint8_t *page=NULL;
                    if(ram->enabled&&cached->base&&cached->tag==page_address)page=cached->base+offset;
                    else{
                        uint8_t *start=avz_native_sparse_ram_pointer(ram,address,8,0);
                        if(start){
                            *cached=(AVZNativeSparseRAMLane){.tag=page_address,.base=start-offset};
                            page=start;
                        }
                    }
                    if(page){
                        const AVZNativeHotStackLoad *loads=(const AVZNativeHotStackLoad *)(plan+1);
frame_restore_again:;
                        const uint64_t fp=__atomic_load_n((const uint64_t *)page,__ATOMIC_RELAXED);
                        const uint64_t lr=__atomic_load_n((const uint64_t *)(page+8),__ATOMIC_RELAXED);
                        cpu_state->x[29]=fp;
                        cpu_state->x[30]=lr;
                        if(plan->load_count==3)C_WRITE(loads[2].destination,__atomic_load_n(
                            (const uint64_t *)(page+loads[2].displacement),__ATOMIC_RELAXED));
                        pc=lr;
                        /* The intermediate SP and BL's X30 are unobserved
                         * when the leaf completes on the proved RAM page. */
                        if(adjustment!=-(int64_t)plan->stack_delta)cpu_state->sp=sp+(int64_t)plan->stack_delta;
                        slice_progress+=callee.advance;
                        instruction_count=callee.advance&UINT16_MAX;
                        ip=callee.records;
                        stream=leaf;
                        if(pc!=continuation->target_pc){
                            if(pending_return)avz_native_hot_save_return(&native_context->hot_returns,pending_return);
                            pending_return=continuation;
                            goto hot_return;
                        }
                        next_edge=continuation;
                        if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp)goto hot_revoked;
                        const AVZNativeHotDispatch resume=continuation->dispatch;
                        /* If the continuation leads back to this caller,
                         * the frame addresses are invariant. Keep the
                         * proved page while checking all three edges. */
                        if(caller->count==2&&adjustment==-(int64_t)plan->stack_delta&&
                           (resume.advance&UINT16_MAX)==2&&resume.records[0].op.opcode==C_I64+3&&
                           resume.records[1].op.opcode==C_BCOND){
                            instruction_count=2;
                            slice_progress+=resume.advance;
                            ip=resume.records;
                            stream=(AVZNativeHotStream *)(void *)ip-1;
                            C_ALU_IMM(64,1,1);
                            const int taken=condition_mask_holds(ip[1].op.dst,flags);
                            next_edge=&stream->next[!taken];
                            if(slice_progress>=slice_limit||next_edge->dispatch.records!=caller->records)
                                goto hot_follow;
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp)goto hot_revoked;
                            slice_progress+=next_edge->dispatch.advance;
                            ip=caller->records;
                            stream=caller;
                            if(slice_progress+callee.advance>=slice_limit||
                               __atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp)
                                /* The caller is admitted. Let it publish
                                 * SP and LR before the next edge can exit. */
                                goto thread_stack_call;
                            goto frame_restore_again;
                        }
                        H_ENTER_LINK(resume);
                    }
                }
            }
            cpu_state->sp+=(int64_t)adjustment;
            cpu_state->x[30]=continuation->target_pc;
            goto hot_record_call;
        }
        thread_C_B:
            if(!(H_OP->aux&1))C_LINK_BRANCH(1);
        {
            cpu_state->x[30]=stream->next[1].target_pc;
            /* A bound ADD/RET leaf can return directly when it leaves
             * the architectural link register unchanged. Each edge
             * still uses its own budget and live revocation check. */
            AVZNativeHotStreamEdge *continuation=&stream->next[1];
            const AVZNativeHotDispatch callee=stream->next[0].dispatch;
            /* Reserve both links before entering the leaf. The callback
             * boundary on the return edge still has its own live poll. */
            const uint32_t leaf_advance=(1u<<AVZ_HOT_PROGRESS_SHIFT)+2;
            if(slice_progress+leaf_advance<slice_limit&&slice_revocation&&!check_requests&&
               continuation->dispatch.records&&callee.records&&callee.handler==&&thread_add_ret64&&
               __atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)==slice_stamp){
                const AVZNativeCompactOp *add=&callee.records[0].op;
                const uint32_t lr=offsetof(AVZNativeCPU,x[30]);
                if(add->dst!=lr&&callee.records[1].op.a==lr){
                    C_WRITE(add->dst,C_READ(add->a)+(uint32_t)add->immediate);
                    /* At entry, the fused handler identifies a complete
                     * two-instruction ADD/RET block. */
                    slice_progress+=leaf_advance;
                    instruction_count=2;
                    ip=callee.records;
                    stream=(AVZNativeHotStream *)(void *)ip-1;
                    next_edge=continuation;
                    if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp)goto hot_revoked;
                    H_ENTER_LINK(continuation->dispatch);
                }
            }
hot_record_call:;
            /* BL reserves slot 0 for the callee and slot 1 for its return. */
            if(pending_return)avz_native_hot_save_return(&native_context->hot_returns,pending_return);
            pending_return=&stream->next[1];
            H_WARM_CONTINUE(&stream->next[0]);
        }
        thread_C_BCOND:
            C_LINK_BRANCH(condition_mask_holds(H_OP->dst,flags));
        thread_C_CBZ32:;thread_C_CBZ64: {
            uint64_t value=C_READ(H_OP->a);
            if(H_OP->opcode==C_CBZ32)value=(uint32_t)value;
            const int taken=(value!=0)==!!(H_OP->aux&1);
            C_LINK_BRANCH(taken);
        }
        thread_C_TBZ: {
            const int taken=((C_READ(H_OP->a)>>H_OP->shift)&1)==!!(H_OP->aux&1);
            C_LINK_BRANCH(taken);
        }
        thread_C_BR: {
            pc=C_READ(H_OP->a);
            if(H_OP->aux&1){
                AVZNativeHotReturns *returns=&native_context->hot_returns;
                cpu_state->x[30]=C_BRANCH_PC()+4;
                if(pending_return)avz_native_hot_save_return(returns,pending_return);
                pending_return=stream->indirect_return;
                if(!pending_return)avz_native_hot_push_return(returns,cpu_state->x[30],NULL);
            }
            goto hot_indirect;
        }
        thread_add_ret64:
            C_ALU_IMM(64,0,0);
            pc=C_READ(ip[1].op.a);
            goto hot_return;
        thread_C_RET: {
            pc=C_READ(H_OP->a);
hot_return:;
            AVZNativeHotReturns *returns=&native_context->hot_returns;
            AVZNativeHotStreamEdge *call_link=pending_return;
            if(call_link&&call_link->target_pc==pc){
                pending_return=NULL;
            }else{
                if(call_link){
                    avz_native_hot_save_return(returns,call_link);
                    pending_return=NULL;
                }
                const unsigned slot=avz_native_hot_pop_return(returns,pc);
                call_link=slot<AVZ_NATIVE_HOT_RETURN_DEPTH&&
                    (returns->borrowed_calls&(1u<<slot))?returns->call_links[slot]:NULL;
            }
            if(call_link&&call_link->dispatch.records)H_WARM_CONTINUE(call_link);
            next_edge=avz_native_hot_find_edge(stream,pc);
            if(!next_edge&&call_link){
                if(call_link->target&&call_link->reset==c->reset_epoch&&
                   call_link->code==*c->code_token&&
                   avz_native_serial_token_matches(call_link->target_serial_token,call_link->target_serial))
                    next_edge=call_link;
                else {
                    next_edge=avz_native_hot_target_refill(native_context,c,call_link,pc,flags,&bindings);
                    if(next_edge)returns->link_refills++;
                }
            }
            if(next_edge)H_WARM_CONTINUE(next_edge);
            return_lookup=1;
            goto hot_indirect_table;
        }
hot_indirect:
        next_edge=avz_native_hot_find_edge(stream,pc);
        if(next_edge)H_WARM_CONTINUE(next_edge);
        return_lookup=0;
hot_indirect_table: {
        /* The execution context belongs to this address-space generation.
         * A bound cursor survived only within this callback-free interval. */
        const uint64_t word=pc>>2;
        const unsigned index=(word^(word>>10)^(word>>20))&(AVZ_NATIVE_HOT_INDIRECT_TARGETS-1);
        AVZNativeHotStreamEdge *edge=&native_context->hot_returns.targets[index];
        if(edge->target_pc==pc&&edge->dispatch.records)H_WARM_CONTINUE(edge);
        next_edge=avz_native_hot_target_refill(native_context,c,edge,pc,flags,&bindings);
        if(!next_edge)goto hot_edge_miss;
        if(return_lookup)native_context->hot_returns.link_refills++;
        goto hot_follow;
        }
        thread_epilogue: {
            AVZNativeSparseRAM *ram=memory_context;
            const AVZNativeHotEpilogue *plan=stream->epilogue;
            const uint64_t initial_sp=cpu_state->sp;
            const uint64_t address=avz_native_sparse_ram_address(ram,initial_sp+(int64_t)plan->first_byte);
            if((initial_sp&15)||(address&4095)+plan->length>4096)
                goto *dispatch[H_OP->opcode];
            const uint8_t *page=avz_native_sparse_ram_pointer(ram,address,8,0);
            if(!page)goto *dispatch[H_OP->opcode];

            const AVZNativeHotStackLoad *loads=(const AVZNativeHotStackLoad *)(plan+1);
            for(unsigned i=0;i<plan->load_count;i++){
                const uint64_t *source=(const uint64_t *)(page+loads[i].displacement);
                C_WRITE(loads[i].destination,__atomic_load_n(source,__ATOMIC_RELAXED));
            }
            cpu_state->sp=initial_sp+(int64_t)plan->stack_delta;
            pc=cpu_state->x[30];
            goto hot_return;
        }
        thread_C_UDIV32:;thread_C_UDIV64:;{uint64_t a=C_READ(H_OP->a),b=C_READ(H_OP->b);if(H_OP->opcode==C_UDIV32){a=(uint32_t)a;b=(uint32_t)b;}C_WRITE(H_OP->dst,b?a/b:0);C_ADVANCE();}
        thread_C_SDIV32:;thread_C_SDIV64:;C_WRITE(H_OP->dst,signed_divide_width(C_READ(H_OP->a),C_READ(H_OP->b),H_OP->opcode==C_SDIV64?64:32));C_ADVANCE();
#define C_CARRY(bits,observe_flags) do { \
    const uint64_t mask=mask_for_bits(bits),a=C_READ(H_OP->a)&mask,b=C_READ(H_OP->b)&mask; \
    const unsigned carry=(unsigned)((flags>>29)&1); \
    const int subtract=H_OP->aux&1; \
    uint64_t v; \
    if(observe_flags&&(H_OP->aux&2)){ \
        const uint64_t n=add_with_carry_nzcv(a,subtract?(~b)&mask:b,carry,bits,&v); \
        C_FLAGS(n); \
    }else v=(subtract?a-b-(1u-carry):a+b+carry)&mask; \
    C_WRITE(H_OP->dst,v);C_ADVANCE(); \
}while(0)
        thread_C_ADC32:;C_CARRY(32,1);
        thread_C_ADC64:;C_CARRY(64,1);
        thread_C_ADC32_dead:;C_CARRY(32,0);
        thread_C_ADC64_dead:;C_CARRY(64,0);
#undef C_CARRY
/* A translation-only miss can resume the same scalar handler. Publish
 * architectural state before a fault or an observer-capable provider. */
#define HOT_LOAD(bits) do { \
    uint64_t address=C_READ(H_OP->a)+(int64_t)H_OP->immediate; \
    AVZNativeSparseRAM *ram=memory_context; \
    const uint64_t normalized=avz_native_sparse_ram_address(ram,address); \
    uint8_t *pointer=avz_native_sparse_ram_pointer(ram,normalized,bits/8,0); \
    if(!pointer){ \
        const int preserve=ram->fill_preserves_execution; \
        if(preserve)pointer=avz_native_sparse_ram_refill_pointer(ram,normalized,bits/8,0); \
        if(!pointer){ \
            C_SYNC();H_OBSERVER();cpu_state->pc=pc;cpu_state->pstate=flags; \
            uint64_t value; \
            const int ok=preserve?ram->slow_read(ram,normalized,bits/8,&value): \
                avz_native_sparse_ram_read_miss##bits(ram,address,&value); \
            if(!ok)goto compact_done; \
            C_WRITE(H_OP->dst,value);C_ADVANCE(); \
        } \
    } \
    C_WRITE(H_OP->dst,__atomic_load_n((uint##bits##_t*)pointer,__ATOMIC_RELAXED));C_ADVANCE(); \
}while(0)
#define HOT_STORE(bits) do { \
    uint64_t address=C_READ(H_OP->a)+(int64_t)H_OP->immediate; \
    AVZNativeSparseRAM *ram=memory_context; \
    const uint64_t normalized=avz_native_sparse_ram_address(ram,address); \
    uint8_t *pointer=avz_native_sparse_ram_pointer(ram,normalized,bits/8,1); \
    if(!pointer){ \
        const int preserve=ram->fill_preserves_execution; \
        if(preserve)pointer=avz_native_sparse_ram_refill_pointer(ram,normalized,bits/8,1); \
        if(!pointer){ \
            C_SYNC();H_OBSERVER();cpu_state->pc=pc;cpu_state->pstate=flags; \
            const uint64_t value=(uint##bits##_t)C_READ(H_OP->b); \
            const int ok=preserve?ram->slow_write(ram,normalized,bits/8,value): \
                avz_native_sparse_ram_write_miss##bits(ram,address,value); \
            if(!ok)goto compact_done; \
            stored=1;C_ADVANCE(); \
        } \
    } \
    __atomic_store_n((uint##bits##_t*)pointer,(uint##bits##_t)C_READ(H_OP->b),__ATOMIC_RELAXED); \
    stored=1;C_ADVANCE(); \
}while(0)
        thread_C_LD8:;HOT_LOAD(8);
        thread_C_LD16:;HOT_LOAD(16);
        thread_C_ST8:;HOT_STORE(8);
        thread_C_ST16:;HOT_STORE(16);
        thread_C_LD32:;HOT_LOAD(32);
        thread_C_LD64:;HOT_LOAD(64);
        thread_C_ST32:;HOT_STORE(32);
        thread_C_ST64:;HOT_STORE(64);
#undef HOT_LOAD
#undef HOT_STORE

/* Keep a non-flag-setting arithmetic result in a host temporary until the
 * store consumes it. A miss starts at the original producer so the store's
 * observer still sees the exact producer result and guest PC. */
#define HOT_FORWARD_STORE(type) do { \
    const AVZNativeCompactOp *store=&ip[1].op; \
    AVZNativeSparseRAM *ram=memory_context; \
    const uint64_t address=avz_native_sparse_ram_address(ram,C_READ(store->a)+(int64_t)store->immediate); \
    uint8_t *pointer=avz_native_sparse_ram_pointer(ram,address,sizeof(type),1); \
    if(!pointer)goto *dispatch[H_OP->opcode]; \
    uint64_t value=C_READ(H_OP->a); \
    const uint64_t immediate=(uint32_t)H_OP->immediate; \
    value=((H_OP->opcode-C_I32)&1) ? value-immediate : value+immediate; \
    if(H_OP->opcode<C_I64)value=(uint32_t)value; \
    C_WRITE(H_OP->dst,value); \
    __atomic_store_n((type *)pointer,(type)value,__ATOMIC_RELAXED);stored=1; \
    ip++;C_ADVANCE(); \
}while(0)
        thread_forward_st8:;HOT_FORWARD_STORE(uint8_t);
        thread_forward_st16:;HOT_FORWARD_STORE(uint16_t);
        thread_forward_st32:;HOT_FORWARD_STORE(uint32_t);
        thread_forward_st64:;HOT_FORWARD_STORE(uint64_t);
#undef HOT_FORWARD_STORE

/* The first transfer grants the page for both. Neither transfer changes the
 * address base before the follower, calls an observer, or crosses a prepared
 * block boundary. A miss executes the unchanged ordinary C handlers. */
#define HOT_SAME_BASE(bits,type,writing,first_miss) do { \
    const AVZNativeCompactOp *follower=&ip[1].op; \
    AVZNativeSparseRAM *ram=memory_context; \
    const uint64_t address=avz_native_sparse_ram_address(ram,C_READ(H_OP->a)+(int64_t)H_OP->immediate); \
    uint8_t *first=avz_native_sparse_ram_pointer(ram,address,bits/8,writing); \
    if(!first)goto first_miss; \
    const int64_t delta=(int64_t)follower->immediate-H_OP->immediate; \
    uint8_t *second=avz_native_sparse_ram_follow_pointer(first,address,delta,bits/8); \
    if(writing){ \
        __atomic_store_n((type*)first,(type)C_READ(H_OP->b),__ATOMIC_RELAXED);stored=1; \
        if(second)__atomic_store_n((type*)second,(type)C_READ(follower->b),__ATOMIC_RELAXED); \
    }else{ \
        C_WRITE(H_OP->dst,__atomic_load_n((type*)first,__ATOMIC_RELAXED)); \
        if(second)C_WRITE(follower->dst,__atomic_load_n((type*)second,__ATOMIC_RELAXED)); \
    } \
    if(second)ip++; \
    C_ADVANCE(); \
}while(0)
        thread_C_LD8_same_base:;HOT_SAME_BASE(8,uint8_t,0,thread_C_LD8);
        thread_C_LD16_same_base:;HOT_SAME_BASE(16,uint16_t,0,thread_C_LD16);
        thread_C_LD32_same_base:;HOT_SAME_BASE(32,uint32_t,0,thread_C_LD32);
        thread_C_LD64_same_base:;HOT_SAME_BASE(64,uint64_t,0,thread_C_LD64);
        thread_C_ST8_same_base:;HOT_SAME_BASE(8,uint8_t,1,thread_C_ST8);
        thread_C_ST16_same_base:;HOT_SAME_BASE(16,uint16_t,1,thread_C_ST16);
        thread_C_ST32_same_base:;HOT_SAME_BASE(32,uint32_t,1,thread_C_ST32);
        thread_C_ST64_same_base:;HOT_SAME_BASE(64,uint64_t,1,thread_C_ST64);
#undef HOT_SAME_BASE

/* Both permissions have separate tags. On a miss, the first original
 * operation retires before the second can fault. */
#define HOT_MIXED_PAGE(load_first,add_first) do { \
    const AVZNativeCompactOp *first=&ip[add_first].op; \
    const AVZNativeCompactOp *second=&ip[add_first+1].op; \
    AVZNativeSparseRAM *ram=memory_context; \
    const uint64_t address=avz_native_sparse_ram_address(ram,C_READ(first->a)+(int64_t)first->immediate); \
    const uint64_t offset=address&4095; \
    const int64_t delta=(int64_t)second->immediate-first->immediate; \
    const uint64_t next_offset=offset+(uint64_t)delta; \
    if(!ram->enabled||(address&7)||next_offset>4088)goto *dispatch[H_OP->opcode]; \
    const uint64_t page=address>>12,tag=avz_native_sparse_ram_tag(ram,address); \
    const AVZNativeSparseRAMPage *entry=&ram->pages[(page^(page>>8))&(AVZ_NATIVE_SPARSE_RAM_SLOTS-1)]; \
    if(entry->read.tag!=tag||entry->write.tag!=tag||!entry->read.base||!entry->write.base)goto *dispatch[H_OP->opcode]; \
    if(add_first)C_ALU_IMM(64,0,0); \
    if(load_first){ \
        C_WRITE(first->dst,__atomic_load_n((uint64_t *)(entry->read.base+offset),__ATOMIC_RELAXED)); \
        __atomic_store_n((uint64_t *)(entry->write.base+next_offset),C_READ(second->b),__ATOMIC_RELAXED); \
    }else{ \
        __atomic_store_n((uint64_t *)(entry->write.base+offset),C_READ(first->b),__ATOMIC_RELAXED); \
        C_WRITE(second->dst,__atomic_load_n((uint64_t *)(entry->read.base+next_offset),__ATOMIC_RELAXED)); \
    } \
    stored=1; \
    if(add_first&&ip->group_length==4)H_WARM_CONTINUE(&stream->next[0]); \
    ip+=add_first+1;C_ADVANCE(); \
}while(0)
        thread_C_LD64_ST64:;HOT_MIXED_PAGE(1,0);
        thread_C_ST64_LD64:;HOT_MIXED_PAGE(0,0);
        thread_add_mixed64:;HOT_MIXED_PAGE(1,1);
#undef HOT_MIXED_PAGE
        thread_chain_mixed64: {
            const AVZNativeCompactOp add=ip[0].op,load=ip[1].op,store=ip[2].op;
            AVZNativeSparseRAM *ram=memory_context;
            const uint64_t address=avz_native_sparse_ram_address(ram,C_READ(load.a)+(int64_t)load.immediate);
            const uint64_t offset=address&4095;
            const uint64_t write_offset=offset+(uint64_t)((int64_t)store.immediate-load.immediate);
            if(!ram->enabled||(address&7)||write_offset>4088)goto *dispatch[H_OP->opcode];
            const uint64_t page=address>>12,tag=avz_native_sparse_ram_tag(ram,address);
            const AVZNativeSparseRAMPage *entry=&ram->pages[(page^(page>>8))&(AVZ_NATIVE_SPARSE_RAM_SLOTS-1)];
            if(entry->read.tag!=tag||entry->write.tag!=tag||!entry->read.base||!entry->write.base)
                goto *dispatch[H_OP->opcode];
            const uint64_t *read=(const uint64_t *)(entry->read.base+offset);
            uint64_t *write=(uint64_t *)(entry->write.base+write_offset);
            const uint64_t signature=stream->mixed_signature;
            uint64_t value=C_READ(add.a);
            uint64_t loaded;
            /* Matching operands keep both addresses invariant. The page
             * proofs are usable only inside this callback-free slice.
             * The load still executes each time, including aliased stores.
             * Only its guest-register write is deferred. */
            if(slice_revocation&&!check_requests&&
               slice_limit>slice_progress+(3u<<AVZ_HOT_PROGRESS_SHIFT)&&
               __atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)==slice_stamp){
                AVZNativeHotStream *ring[4]={stream};
                unsigned length=1;
                for(;length<4;length++){
                    const AVZNativeHotDispatch edge=ring[length-1]->next[0].dispatch;
                    const uint64_t key=signature|(length==3?UINT64_C(1)<<62:0);
                    if(!edge.records||edge.mixed_signature!=key)break;
                    ring[length]=(AVZNativeHotStream *)(void *)edge.records-1;
                }
                if(length==4&&ring[3]->next[0].dispatch.records==ring[0]->records){
                    const AVZNativeCompactOp *sub=&ring[3]->records[3].op;
                    if(sub->a==sub->dst&&sub->dst!=add.dst&&sub->dst!=load.dst&&sub->dst!=load.a){
                        const uint64_t increment=(uint32_t)add.immediate;
                        const uint64_t decrement=(uint32_t)sub->immediate;
                        uint64_t count=C_READ(sub->a),previous=count;
                        unsigned completed=0,at=0,taken=1,revoked=0;
                        const uint32_t four=(1u<<AVZ_HOT_PROGRESS_SHIFT)+4;
                        const uint32_t five=(1u<<AVZ_HOT_PROGRESS_SHIFT)+5;
#define H_MIXED_CYCLE_STEP(index,advance) do { \
    at=(index); slice_progress+=(advance); \
    value+=increment; \
    loaded=__atomic_load_n(read,__ATOMIC_RELAXED); \
    __atomic_store_n(write,value,__ATOMIC_RELAXED); \
}while(0)
                        do {
                            H_MIXED_CYCLE_STEP(0,0);
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            H_MIXED_CYCLE_STEP(1,four);
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            H_MIXED_CYCLE_STEP(2,four);
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            H_MIXED_CYCLE_STEP(3,five);
                            previous=count;count-=decrement;completed=1;taken=count!=0;
                            if(!taken||slice_progress+four*3>=slice_limit)break;
                            if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp){revoked=1;break;}
                            slice_progress+=four;
                        }while(1);
#undef H_MIXED_CYCLE_STEP
                        stored=1;
                        C_WRITE(add.dst,value);
                        C_WRITE(load.dst,loaded);
                        if(completed){
                            uint64_t result;
                            const uint64_t nzcv=avz_native_hot_add_sub_flags(previous,decrement,64,1,&result);
                            C_WRITE(sub->dst,result);
                            C_FLAGS(nzcv);
                        }
                        stream=ring[at];ip=stream->records;instruction_count=stream->count;
                        next_edge=&stream->next[at==3&&!taken];
                        if(revoked)goto hot_revoked;
                        H_WARM_CONTINUE(next_edge);
                    }
                }
            }
            do {
                value+=(uint32_t)add.immediate;
                loaded=__atomic_load_n(read,__ATOMIC_RELAXED);
                __atomic_store_n(write,value,__ATOMIC_RELAXED);
                stored=1;
                next_edge=&stream->next[0];
                if(slice_progress>=slice_limit||!slice_revocation)break;
                const AVZNativeHotDispatch target=next_edge->dispatch;
                if(!target.records||target.mixed_signature!=signature)break;
                if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp ||
                   (check_requests&&!avz_native_hot_requests_current(hot_guard))){
                    C_WRITE(add.dst,value);
                    C_WRITE(load.dst,loaded);
                    goto hot_revoked;
                }
                AVZNativeHotStream *next=(AVZNativeHotStream *)(void *)target.records-1;
                slice_progress+=(1u<<AVZ_HOT_PROGRESS_SHIFT)+4;
                ip=target.records;
                stream=next;
            }while(1);
            C_WRITE(add.dst,value);
            C_WRITE(load.dst,loaded);
            H_WARM_CONTINUE(next_edge);
        }

        thread_C_LOG32:;thread_C_LOG64:;{unsigned bits=H_OP->opcode==C_LOG64?64:32;uint64_t mask=mask_for_bits(bits),a=C_READ(H_OP->a)&mask,b=shifted_register_value(C_READ(H_OP->b),H_OP->condition,H_OP->shift,bits),v;if(H_OP->aux&4)b=(~b)&mask;switch(H_OP->aux&3){case 0:v=a&b;break;case 1:v=a|b;break;case 2:v=a^b;break;default:v=a&b;C_FLAGS(((v&sign_bit_for_bits(bits))?UINT64_C(0x80000000):0)|(v==0?UINT64_C(0x40000000):0));break;}C_WRITE(H_OP->dst,v);C_ADVANCE();}
        thread_C_CCMP32:;thread_C_CCMP64:;thread_C_CCMPI32:;thread_C_CCMPI64:;{unsigned bits=(H_OP->opcode==C_CCMP64||H_OP->opcode==C_CCMPI64)?64:32;uint64_t n=(uint64_t)(H_OP->condition>>4)<<28;if(condition_mask_holds(H_OP->dst,flags)){uint64_t mask=mask_for_bits(bits),a=C_READ(H_OP->a)&mask,b=(H_OP->opcode==C_CCMPI32||H_OP->opcode==C_CCMPI64)?(uint32_t)H_OP->immediate:C_READ(H_OP->b)&mask,v;if(H_OP->aux&1)b=(~b)&mask;n=add_with_carry_nzcv(a,b,H_OP->aux&1,bits,&v);}C_FLAGS(n);C_ADVANCE();}
        thread_C_CSEL32:;thread_C_CSEL64:;{uint64_t v=C_READ(H_OP->a);if(!condition_mask_holds(H_OP->immediate,flags)){v=C_READ(H_OP->b);if((H_OP->aux&3)==0){if(H_OP->aux&4)v=~v;}else if((H_OP->aux&3)==1)v=(H_OP->aux&4)?-v:v+1;else {instruction_handler=avz_execute_CONDITIONAL_SELECT;goto run_instruction;}}if(H_OP->opcode==C_CSEL32)v=(uint32_t)v;C_WRITE(H_OP->dst,v);C_ADVANCE();}
        thread_C_ADR:;C_SYNC();C_WRITE(H_OP->dst,pc+(int64_t)H_OP->immediate);C_ADVANCE();thread_C_ADRP:;C_SYNC();C_WRITE(H_OP->dst,(pc&~UINT64_C(4095))+(int64_t)H_OP->immediate);C_ADVANCE();
        thread_C_MOV32:;thread_C_MOV64:;{uint64_t mask=H_OP->opcode==C_MOV64?UINT64_MAX:UINT32_MAX,imm=(uint64_t)(uint32_t)H_OP->immediate<<H_OP->shift,v;if(H_OP->aux==0)v=~imm;else if(H_OP->aux==2)v=imm;else if(H_OP->aux==3)v=(C_READ(H_OP->a)&~(UINT64_C(65535)<<H_OP->shift))|imm;else {instruction_handler=avz_execute_MOVE_WIDE;goto run_instruction;}C_WRITE(H_OP->dst,v&mask);C_ADVANCE();}
        thread_C_BFM32:;thread_C_BFM64:;{unsigned bits=H_OP->opcode==C_BFM64?64:32,r=H_OP->shift,s=H_OP->condition;uint64_t mask=mask_for_bits(bits),source=C_READ(H_OP->a)&mask,v,fieldmask;
            if(s>=r){unsigned count=s-r+1;fieldmask=mask_for_bits(count);v=(source>>r)&fieldmask;if(H_OP->aux==0&&count<bits&&(v&(UINT64_C(1)<<(count-1))))v|=~fieldmask;}
            else{unsigned count=s+1,shift=bits-r;fieldmask=mask_for_bits(count)<<shift;v=(source<<shift)&fieldmask;if(H_OP->aux==0){unsigned top=count+shift;if(top<bits&&(source&(UINT64_C(1)<<s)))v|=~mask_for_bits(top);}}
            if(H_OP->aux==1)v=(C_READ(H_OP->b)&~fieldmask)|v;C_WRITE(H_OP->dst,v&mask);C_ADVANCE();}
        thread_C_LOGI32:;thread_C_LOGI64:;{unsigned bits=H_OP->opcode==C_LOGI64?64:32;uint64_t mask=mask_for_bits(bits),a=C_READ(H_OP->a)&mask,b=((uint64_t)H_OP->b<<32)|(uint32_t)H_OP->immediate,v;
            switch(H_OP->aux){case 0:v=a&b;break;case 1:v=a|b;break;case 2:v=a^b;break;default:v=a&b;C_FLAGS(((v&sign_bit_for_bits(bits))?UINT64_C(0x80000000):0)|(v==0?UINT64_C(0x40000000):0));break;}C_WRITE(H_OP->dst,v&mask);C_ADVANCE();}
        thread_C_NOP:;C_ADVANCE();

        thread_forward_binary: {
            const AVZNativeCompactOp *first=H_OP,*second=&ip[1].op;
            const AVZNativeLogicalVector zero={0,0};
            const AVZNativeLogicalVector lhs=avz_native_logical_vector_read(cpu_state,first->a);
            const AVZNativeLogicalVector rhs=avz_native_logical_vector_read(cpu_state,first->b);
            const AVZNativeLogicalVector other=avz_native_logical_vector_read(cpu_state,second->b);
            const AVZNativeLogicalVector forwarded=avz_native_logical_vector_bits(first->aux>>1,zero,lhs,rhs);
            const AVZNativeLogicalVector final=avz_native_logical_vector_bits(second->aux>>1,zero,forwarded,other);
            avz_native_logical_vector_write(cpu_state,first->dst,forwarded);
            avz_native_logical_vector_write(cpu_state,second->dst,final);
            if(ip->group_length==4){
                const AVZNativeCompactOp *sub=&ip[2].op;
                const uint64_t delta=(uint32_t)sub->immediate;
                uint64_t value=C_READ(sub->a), previous;
                int revoked=0;
                /* Only Z controls this backedge. Publish the exact final
                 * NZCV and counter before leaving the callback-free slice. */
                do {
                    previous=value;
                    value-=delta;
                    if(!value || slice_progress>=slice_limit || !slice_revocation)break;
                    if(stream->next[0].dispatch.records!=ip)break;
                    if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp ||
                       (check_requests&&!avz_native_hot_requests_current(hot_guard))){
                        revoked=1;
                        break;
                    }
                    slice_progress+=(1u<<AVZ_HOT_PROGRESS_SHIFT)+4;
                }while(1);
                C_FLAGS(avz_native_hot_add_sub_flags(previous,delta,64,1,&value));
                C_WRITE(sub->dst,value);
                if(revoked){next_edge=&stream->next[0];goto hot_revoked;}
                C_LINK_BRANCH(value!=0);
            }
            ip++;C_ADVANCE();
        }

        thread_forward_vector: {
            const AVZNativeCompactOp *first=H_OP,*second=&ip[1].op;
            const unsigned aliases=first->condition;
            AVZNativeLogicalVector previous=avz_native_logical_reads_destination(first->aux>>1)?
                avz_native_logical_vector_read(cpu_state,first->dst):(AVZNativeLogicalVector){0,0};
            const AVZNativeLogicalVector forwarded=avz_native_logical_vector_value(first->aux,previous,
                avz_native_logical_vector_read(cpu_state,first->a),avz_native_logical_vector_read(cpu_state,first->b));
            previous=avz_native_logical_reads_destination(second->aux>>1)?
                (aliases&4?forwarded:avz_native_logical_vector_read(cpu_state,second->dst)):(AVZNativeLogicalVector){0,0};
            const AVZNativeLogicalVector final=avz_native_logical_vector_value(second->aux,previous,
                aliases&1?forwarded:avz_native_logical_vector_read(cpu_state,second->a),
                aliases&2?forwarded:avz_native_logical_vector_read(cpu_state,second->b));
            avz_native_logical_vector_write(cpu_state,first->dst,forwarded);
            avz_native_logical_vector_write(cpu_state,second->dst,final);
            ip++;C_ADVANCE();
        }

        thread_C_VLOG:;avz_native_logical_vector_execute(cpu_state,H_OP);C_ADVANCE();

thread_vector_pair: {
            const AVZNativeInstruction *insn=stream->decoded+ip->instruction_index;
            const uint64_t base=read_base_register(cpu_state,insn->rn);
            AVZNativeSparseRAM *ram=memory_context;
            const uint64_t address=avz_native_sparse_ram_address(ram,base+(uint64_t)insn->immediate);
            const unsigned width=insn->width;
            const int load=insn->flags&1;
            uint64_t *lanes=NULL;
            if((address&4095)<=4096-2*width)
                lanes=(uint64_t *)avz_native_sparse_ram_pointer(ram,address,8,!load);
            if(!lanes){
                instruction_handler=ip->instruction.handler;
                goto run_instruction;
            }
            const unsigned second=width/8;
            if(load){
                AVZNativeVectorRegister first={__atomic_load_n(lanes,__ATOMIC_RELAXED),0};
                if(width==16)first.high=__atomic_load_n(lanes+1,__ATOMIC_RELAXED);
                AVZNativeVectorRegister last={__atomic_load_n(lanes+second,__ATOMIC_RELAXED),0};
                if(width==16)last.high=__atomic_load_n(lanes+3,__ATOMIC_RELAXED);
                cpu_state->v[insn->rt]=first;
                cpu_state->v[insn->rd]=last;
            }else{
                const AVZNativeVectorRegister first=cpu_state->v[insn->rt];
                const AVZNativeVectorRegister last=cpu_state->v[insn->rd];
                __atomic_store_n(lanes,first.low,__ATOMIC_RELAXED);
                if(width==16)__atomic_store_n(lanes+1,first.high,__ATOMIC_RELAXED);
                __atomic_store_n(lanes+second,last.low,__ATOMIC_RELAXED);
                if(width==16)__atomic_store_n(lanes+3,last.high,__ATOMIC_RELAXED);
                stored=1;
            }
            if(insn->flags&8)
                write_base_register(cpu_state,insn->rn,base+(uint64_t)insn->immediate2);
            C_ADVANCE();
        }

thread_instruction:
            instruction_handler=ip->instruction.handler;
run_instruction:
            C_SYNC();
            H_OBSERVER();
            goto execute_instruction;
thread_register_instruction:
            instruction_handler=ip->instruction.handler;
            C_SYNC();
execute_instruction: {
            const AVZNativeInstruction *insn=stream->decoded+ip->instruction_index;
            cpu_state->pc=pc;cpu_state->pstate=flags;
            int execution_status=instruction_handler?instruction_handler(insn,cpu_state,cb):0;
            if(!execution_status){
                pc=cpu_state->pc;flags=cpu_state->pstate;status=AVZ_NATIVE_STATUS_UNSUPPORTED;result.unsupported_instruction=insn->raw;goto compact_done;
            }
            native_context->hot_stream_stats.instruction_handlers++;
            uint64_t next=cpu_state->pc;flags=cpu_state->pstate;
            if(execution_status==AVZ_NATIVE_WAIT_YIELD){pc=next;steps++;status=AVZ_NATIVE_STATUS_YIELDED;goto compact_done;}
            if(cpu_state->halted){pc=next;steps++;status=AVZ_NATIVE_STATUS_HALTED;goto compact_done;}
            if(next!=pc+4){steps++;pc=next;next_edge=NULL;goto hot_edge_checkpoint;}
            C_ADVANCE();
        }

/* Decode direction and width once. Keep translated pairs in the handler and
 * take the authoritative C path from the original instruction on a miss. */
#define HOT_PAIR(type, load) do { \
    const unsigned mode=H_OP->aux; \
    const uint64_t base=C_READ(H_OP->a); \
    const int64_t delta=H_OP->immediate; \
    AVZNativeSparseRAM *ram=memory_context; \
    const uint64_t address=avz_native_sparse_ram_address(ram,base+((mode&16)?0:delta)); \
    if((address&4095)>4096-2*sizeof(type))goto pair_miss; \
    uint8_t *pointer=avz_native_sparse_ram_pointer(ram,address,sizeof(type),!load); \
    if(!pointer)goto pair_miss; \
    type *values=(type *)pointer; \
    if(load){ \
        uint64_t a=__atomic_load_n(values,__ATOMIC_RELAXED); \
        uint64_t b=__atomic_load_n(values+1,__ATOMIC_RELAXED); \
        if(sizeof(type)==4&&(mode&2)){a=(uint64_t)(int64_t)(int32_t)a;b=(uint64_t)(int64_t)(int32_t)b;} \
        C_WRITE(H_OP->dst,a);C_WRITE(H_OP->b,b); \
    }else{ \
        __atomic_store_n(values,(type)C_READ(H_OP->dst),__ATOMIC_RELAXED); \
        __atomic_store_n(values+1,(type)C_READ(H_OP->b),__ATOMIC_RELAXED);stored=1; \
    } \
    if(mode&8)C_WRITE(H_OP->a,base+delta); \
    C_ADVANCE(); \
}while(0)
        thread_C_PAIR32:;HOT_PAIR(uint32_t,1);
        thread_C_PAIR64:;HOT_PAIR(uint64_t,1);
        thread_C_STORE_PAIR32:;HOT_PAIR(uint32_t,0);
        thread_C_STORE_PAIR64:;HOT_PAIR(uint64_t,0);
#undef HOT_PAIR

pair_miss:
        if(H_OP->opcode==C_PAIR64&&(H_OP->aux&1)){
            AVZNativeSparseRAM *ram=memory_context;
            const uint64_t base=C_READ(H_OP->a);
            const int64_t delta=H_OP->immediate;
            const uint64_t address=avz_native_sparse_ram_address(ram,base+((H_OP->aux&16)?0:delta));
            if((address&4095)<=4080){
                /* A successful fill authorizes both loads on this page.
                 * Publish the exact pair's state before calling the provider. */
                C_SYNC();H_OBSERVER();cpu_state->pc=pc;cpu_state->pstate=flags;
                const uint64_t *page=(const uint64_t *)avz_native_sparse_ram_refill_read64(ram,address);
                if(page){
                    const uint64_t first=__atomic_load_n(page,__ATOMIC_RELAXED);
                    const uint64_t second=__atomic_load_n(page+1,__ATOMIC_RELAXED);
                    C_WRITE(H_OP->dst,first);
                    C_WRITE(H_OP->b,second);
                    if(H_OP->aux&8)C_WRITE(H_OP->a,base+delta);
                    C_ADVANCE();
                }
            }
        }
        instruction_handler=avz_execute_LOAD_STORE_PAIR;
        goto run_instruction;
#define HOT_INDEXED(bits) do { \
    uint64_t offset; \
    if(!avz_native_hot_register_offset(C_READ(H_OP->b),H_OP->condition,H_OP->shift,&offset)){ \
        instruction_handler=avz_execute_LOAD_STORE_REGISTER_OFFSET;goto run_instruction; \
    } \
    uint64_t address=C_READ(H_OP->a)+offset; \
    AVZNativeSparseRAM *ram=memory_context; \
    uint8_t *pointer=avz_native_sparse_ram_pointer(ram,avz_native_sparse_ram_address(ram,address),bits/8,!(H_OP->aux&1)); \
    if(pointer){ \
        if(H_OP->aux&1)C_WRITE(H_OP->dst,__atomic_load_n((uint##bits##_t*)pointer,__ATOMIC_RELAXED)); \
        else {__atomic_store_n((uint##bits##_t*)pointer,(uint##bits##_t)C_READ(H_OP->dst),__ATOMIC_RELAXED);stored=1;} \
        C_ADVANCE(); \
    } \
    C_SYNC();H_OBSERVER();cpu_state->pc=pc;cpu_state->pstate=flags; \
    if(H_OP->aux&1){uint64_t value;if(!avz_native_sparse_ram_read_miss##bits(ram,address,&value))goto compact_done;C_WRITE(H_OP->dst,value);} \
    else {if(!avz_native_sparse_ram_write_miss##bits(ram,address,(uint##bits##_t)C_READ(H_OP->dst)))goto compact_done;stored=1;} \
    C_ADVANCE(); \
}while(0)
        thread_C_REGOFF8:;HOT_INDEXED(8);
        thread_C_REGOFF16:;HOT_INDEXED(16);
        thread_C_REGOFF32:;HOT_INDEXED(32);
        thread_C_REGOFF64:;HOT_INDEXED(64);
#undef HOT_INDEXED

thread_C_END:;
 pc=stream->pc+4*instruction_count;
 if(H_END()>=max_steps){status=AVZ_NATIVE_STATUS_MAX_STEPS;next_edge=NULL;goto hot_edge_miss;}
compact_block_done:;
 next_edge=avz_native_hot_find_edge(stream,pc);
 if(!next_edge)goto hot_edge_miss;
hot_follow:;
 if(slice_progress>=slice_limit)goto hot_slice_begin;
hot_link_guard:;
 /* On an aggregate lease, enter the bound cursor after polling its live
  * stamp. Callers with independent page proofs use the scalar check. */
 if(!slice_revocation)goto hot_link_scalar;
 if(__atomic_load_n(slice_revocation,__ATOMIC_ACQUIRE)!=slice_stamp)goto hot_revoked;
 if(check_requests&&!avz_native_guard_requests_current(hot_guard))goto hot_revoked;
hot_link_enter:;
 {
  const AVZNativeHotDispatch target=next_edge->dispatch;
  if(!target.records)goto hot_link_bind;
  H_ENTER_LINK(target);
 }

hot_link_scalar:;
 if(!avz_native_hot_scalar_edge_current(hot_guard,c,next_edge))goto hot_edge_miss;
 goto hot_link_enter;

hot_slice_begin:;
 H_SETTLE();
 /* Barrier blocks always enter with an unopened slice. Resolved edges
  * are learned only for targets without a barrier. */
 if(live_barrier||live_started>=c->max_blocks)goto hot_edge_miss;
 hot_guard=native_context->guard_window;
 {
  /* A generic shared guest-memory cache has independent publication words.
   * Only the native provider may certify the aggregate covers this slice. */
  const uint64_t *token=hot_guard&&!c->shared_token?hot_guard->revocation_token:NULL;
  const uint64_t stamp=token?__atomic_load_n(token,__ATOMIC_ACQUIRE):0;
  if(!avz_native_guard_revocation_idle(stamp)||
     (slice_revocation&&(slice_revocation!=token||slice_stamp!=stamp)))goto hot_revoked;
  if(!avz_native_guard_header_current(hot_guard)||native_context->continuation!=c||
     cpu_state->halted||!avz_native_guard_owner_current(native_context,c,hot_guard,flags)||
     !reset_token||*reset_token!=c->reset_epoch)goto hot_edge_miss;
  slice_revocation=token;slice_stamp=stamp;
  check_requests=hot_guard->request_token||hot_guard->stop_token;
  uint64_t left=c->max_blocks-live_started;
  /* Reserve a worst-case instruction budget for the slice so warm links
   * only test the block counter. Near the deadline, admit one exact link. */
  const uint64_t remaining=max_steps-block_end_steps;
  const uint64_t complete_blocks=remaining/AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS;
  if(left>complete_blocks){
   if(complete_blocks)left=complete_blocks;
   else {
    if(!next_edge->count||next_edge->count>remaining)goto hot_edge_miss;
    left=1;
   }
  }
  slice_limit=(uint32_t)(left<AVZ_NATIVE_HOT_SLICE_LINKS?left:AVZ_NATIVE_HOT_SLICE_LINKS)<<AVZ_HOT_PROGRESS_SHIFT;
  if(token){
   if(__atomic_load_n(token,__ATOMIC_ACQUIRE)!=stamp)goto hot_revoked;
   native_context->hot_revocable_slices++;
  }
 }
 goto hot_link_guard;
hot_link_bind:;
 if(!avz_native_hot_bind_edge(stream,next_edge,hot_guard,c,flags,&bindings,slice_revocation!=NULL))goto hot_edge_miss;
 /* Validate the same slice stamp again after validating a new page proof. */
 goto hot_link_guard;
hot_revoked:;
 force_checkpoint=1;
hot_edge_miss:;
 steps=H_END();
hot_edge_checkpoint:;
 if(next_edge)pc=next_edge->target_pc;
 H_EXPORT();
 c->last_edge=NULL;
 {prior_source=c->source;prior_serial=c->source_serial;prior_barrier=c->source_barrier;
  prior_token=avz_native_decoded_block_serial_token(c->cache,prior_source);
  uint64_t checkpoint_pc=pc,checkpoint_flags=flags;
  AVZNativeDirectLink *edge=avz_compact_checkpoint_edge(native_context,c,&result,&checkpoint_pc,&checkpoint_flags,status==AVZ_NATIVE_STATUS_OUTSIDE_BLOCK,force_checkpoint);
  force_checkpoint=0;
  pc=checkpoint_pc;flags=checkpoint_flags;
  if(edge){
   if(edge->prepared_ops&&edge->prepared_count&&edge->prepared_count<=AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS&&
    max_steps>steps){
    previous=avz_native_block_cache_reset_epoch(c->cache)==c->reset_epoch&&
        prior_token&&*prior_token==prior_serial?stream:NULL;
    if(edge->prepared_barrier)previous=NULL;
    learned_edge=(AVZNativeHotStreamEdge){.target_serial_token=edge->target_serial_token,.target_serial=edge->target_serial,
      .target_pc=edge->target_key.pc,.current_el=edge->target_key.current_el,
      .reset=c->reset_epoch,.code=edge->code_mutation_epoch,
      .shared=edge->shared_code_mutation_epoch};
    ops=edge->prepared_ops;instruction_count=edge->prepared_count;
    if(instruction_count>max_steps-steps)instruction_count=(size_t)(max_steps-steps);
    status=AVZ_NATIVE_STATUS_OUTSIDE_BLOCK;goto hot_select;
   }
   /* Roll back selection only; completed source checkpoint remains accounted. */
   c->source=prior_source;c->source_serial=prior_serial;c->source_barrier=prior_barrier;
   c->started_blocks--;c->hits--;c->last_edge=NULL;
  }
 }
 goto hot_finish;
compact_done:
 H_EXPORT();
 c->last_edge=NULL;
 {
  uint64_t checkpoint_pc=pc,checkpoint_flags=flags;
  (void)avz_compact_checkpoint_edge(native_context,c,&result,&checkpoint_pc,&checkpoint_flags,0,0);
  pc=checkpoint_pc;flags=checkpoint_flags;
 }
 goto hot_finish;
hot_unavailable:
 if(!entered)return 0;
 /* Re-enter checked dispatch at the selected target without charging a block. */
 if(c->started_blocks>c->accounted_blocks){c->source=prior_source;c->source_serial=prior_serial;c->source_barrier=prior_barrier;c->started_blocks--;c->hits--;c->last_edge=NULL;}
hot_finish:
 cpu_state->pc=pc;cpu_state->pstate=flags;result.steps=steps;result.status=status;*out=result;
#undef H_WARM_CONTINUE
#undef H_ENTER_LINK
#undef H_FIXED_ADMIT
#undef H_SETTLE
#undef H_STARTED
#undef H_END
#undef H_EXPORT
#undef H_OBSERVER
#undef H_FLUSH_STORE
#undef H_REVOKE
#undef H_FLUSH_STATS
#undef memory_context

#undef C_SYNC
#undef C_ADVANCE
#undef C_BRANCH_PC
#undef C_FINISH_BRANCH
#undef C_LINK_BRANCH
#undef H_OP
#undef C_READ
#undef C_WRITE
#undef C_FLAGS
#undef C_ALU_IMM
#undef C_ALU_REG
#undef C_HOT_ALU
 return 1;
}
