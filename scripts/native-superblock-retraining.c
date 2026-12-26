#define _POSIX_C_SOURCE 200809L
#include "../Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizNative.c"

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #test); exit(1); \
} } while (0)

enum { HEAD = 0x8000, ORIGINAL = 0x9000, ALT = 0xa000, OTHER = 0xb000 };

typedef struct {
    AVZNativeExecutionContext *context;
    AVZNativeBlockCache *cache;
    uint32_t branch, original_op;
    uint64_t steps, blocks;
} Fixture;

static int fetch(void *opaque, uint64_t pc, uint64_t *physical, uint32_t *word) {
    Fixture *f = opaque;
    *physical = pc;
    switch (pc) {
    case HEAD: *word = f->branch; break;                  /* br x2 */
    case ORIGINAL: *word = f->original_op; break;
    case ORIGINAL + 4: *word = 0x17fffbff; break;         /* b HEAD */
    case ALT: *word = 0x91000421; break;                  /* add x1, x1, #1 */
    case OTHER: *word = 0x91000821; break;                /* add x1, x1, #2 */
    case ALT + 4:
    case OTHER + 4: *word = 0x14000001; break;            /* b .+4 */
    case ALT + 8:
    case OTHER + 8: *word = 0x17fffffe; break;            /* b .-8 */
    default: return 0;
    }
    return 1;
}

static uint64_t checkpoint(void *opaque, uint64_t steps, uint64_t blocks,
    uint64_t total, uint64_t pc, uint64_t pstate, uint64_t remaining) {
    Fixture *f = opaque;
    (void)pc; (void)pstate;
    f->steps += steps;
    f->blocks += blocks;
    CHECK(f->steps == total);
    return remaining;
}

static AVZNativeChainResult run(Fixture *f, uint64_t start, uint64_t target,
    uint64_t budget, uint64_t interval) {
    f->steps = f->blocks = 0;
    f->context->last_block = NULL;
    f->context->last_block_serial = 0;
    f->context->cpu = (AVZNativeCPU){.pc = start, .pstate = 5};
    f->context->cpu.x[2] = target;
    f->context->cpu.x[3] = ORIGINAL;
    AVZNativeBlockKey key = {.current_el = 1};
    AVZNativeChainResult r = avz_native_execution_context_run_cached_chain_checkpointed(
        f->context, f->cache, &key, budget, budget, 128, interval, checkpoint, f,
        fetch, f, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, f);
    CHECK(r.steps == budget && f->steps == r.steps && f->blocks == r.blocks);
    return r;
}

static AVZNativeSuperblock *head_trace(Fixture *f) {
    AVZNativeBlockKey key = {.current_el = 1, .pc = HEAD};
    int hit = 0;
    AVZNativeSuperblock *trace = avz_native_find_superblock(
        f->context, f->cache, &key, &hit,
        avz_native_block_cache_reset_epoch(f->cache),
        avz_native_block_cache_code_mutation_epoch(f->cache),
        avz_native_block_cache_shared_code_mutation_epoch(f->cache));
    CHECK(trace && trace->count > 2);
    return trace;
}

static void test_retraining(int ace) {
    Fixture f = {
        .context = ace ? avz_native_execution_context_create_full_system()
                       : avz_native_execution_context_create(),
        .cache = avz_native_block_cache_create(),
        .branch = 0xd61f0040, /* br x2 */
        .original_op = 0x91000400 /* add x0, x0, #1 */
    };
    CHECK(f.context && f.cache);
    CHECK((f.context->ace_cache != NULL) == ace);
    CHECK(run(&f, HEAD, ORIGINAL, 96, 128).superblock_dispatches);
    CHECK(run(&f, ALT, 0, 96, 128).superblock_dispatches);
    CHECK(run(&f, OTHER, 0, 96, 128).superblock_dispatches);
    AVZNativeSuperblock *trace = head_trace(&f);
    CHECK(trace->instruction_pcs[1] == ORIGINAL);

    /* Neither alternating targets nor an interrupted streak can replace the trace. */
    for (unsigned i = 0; i < 80; ++i) {
        const uint64_t target = (i & 1) ? ALT : OTHER;
        CHECK(run(&f, HEAD, target, 3, 128).superblock_dispatches == 2);
        CHECK(f.context->cpu.pc == target + 8 && f.context->cpu.x[1] == (i & 1 ? 1 : 2));
        CHECK(trace->valid && trace->miss_count == 1);
    }
    CHECK(run(&f, HEAD, ORIGINAL, 3, 128).superblock_dispatches == 1);
    CHECK(f.context->cpu.pc == HEAD && f.context->cpu.x[0] == 1);
    CHECK(!trace->miss_count);
    for (unsigned i = 0; i < 23; ++i) run(&f, HEAD, ALT, 3, 128);
    CHECK(trace->miss_count == 23);
    CHECK(run(&f, HEAD, ALT, 1, 128).blocks == 1);
    CHECK(f.context->cpu.pc == ALT && !trace->miss_count);
    CHECK(run(&f, HEAD, ALT, 3, 1).blocks == 2);
    CHECK(!trace->miss_count);

    /* ALT is already a warm trace, so learning requires the trace-to-trace edge. */
    for (unsigned i = 0; i < 24; ++i) {
        CHECK(run(&f, HEAD, ALT, 3, 128).superblock_dispatches == 2);
        CHECK(f.context->cpu.pc == ALT + 8 && f.context->cpu.x[1] == 1);
    }
    CHECK(!trace->valid);
    CHECK(run(&f, HEAD, ALT, 3, 128).superblock_dispatches == 1);
    trace = head_trace(&f);
    CHECK(trace->instruction_pcs[1] == ALT && !trace->miss_count);
    CHECK(f.context->cpu.pc == ALT + 8 && f.context->cpu.x[1] == 1);

    /* A pending prediction cannot survive replacement of the source code. */
    for (unsigned i = 0; i < 23; ++i) run(&f, HEAD, OTHER, 3, 128);
    CHECK(trace->miss_count == 23);
    f.branch = 0xd61f0060; /* br x3 */
    avz_native_block_cache_invalidate_physical_range(f.cache, HEAD, 4);
    run(&f, HEAD, OTHER, 3, 128);
    CHECK(f.context->cpu.pc == HEAD && f.context->cpu.x[0] == 1 && !f.context->cpu.x[1]);

    /* A loop exit on its second visit must preserve the first, correct edge. */
    avz_native_block_cache_clear(f.cache);
    f.branch = 0xd61f0040;
    f.original_op = 0xd2940002; /* mov x2, #ALT */
    run(&f, HEAD, ORIGINAL, 96, 128);
    trace = head_trace(&f);
    CHECK(trace->blocks[0] == trace->blocks[2] && trace->instruction_pcs[1] == ORIGINAL);
    for (unsigned i = 0; i < 48; ++i) {
        run(&f, HEAD, ORIGINAL, 6, 128);
        CHECK(f.context->cpu.pc == ALT + 8 && f.context->cpu.x[1] == 1);
        CHECK(trace->valid && trace->instruction_pcs[1] == ORIGINAL);
    }
    avz_native_execution_context_destroy(f.context);
    avz_native_block_cache_destroy(f.cache);
}

int main(void) {
    test_retraining(0);
    test_retraining(1);
    puts("PASS superblock retraining with and without ACE");
    return 0;
}
