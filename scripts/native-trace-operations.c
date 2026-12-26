/* Compare composed traces with the independent, single-instruction handlers.
 * Run with scripts/run-native-trace-operations.sh [--ubsan]. */
#include "../Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizNative.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "line %d, case %u: %s\n", __LINE__, cases, #x); exit(1); \
} } while (0)

enum { ENTRY = 0x8000, DATA = 0x400000, SIZE = 8192 };
static unsigned cases;
typedef struct {
    AVZNativeExecutionContext *ctx;
    AVZNativeBlockCache *cache;
    AVZNativeMemoryFastPath *path;
    AVZGuestMemory *memory;
    const uint32_t *code;
    size_t count;
} Fixture;

static int translate(void *opaque, uint64_t va, uint8_t width, uint8_t write, uint64_t *pa) {
    (void)opaque; (void)write;
    *pa = va;
    return va >= DATA && va <= DATA + SIZE - width;
}

static int fetch(void *opaque, uint64_t pc, uint64_t *pa, uint32_t *raw) {
    Fixture *f = opaque;
    size_t i = (pc - ENTRY) / 4;
    if (i > f->count) return 0;
    *raw = i == f->count ? 0x14000001 : f->code[i]; /* fallthrough block */
    *pa = pc;
    return 1;
}

static const AVZNativeSuperblock *compose(Fixture *f, const uint32_t *words, size_t n) {
    avz_native_block_cache_clear(f->cache);
    f->code = words;
    f->count = n;
    AVZNativeBlockKey key = {.pc = ENTRY, .current_el = 1};
    uint32_t status, unsupported;
    const AVZNativeDecodedBlock *a = avz_native_block_cache_get_or_decode(
        f->cache, &key, fetch, f, &status, &unsupported);
    CHECK(a && avz_native_decoded_block_instruction_count(a) == n);
    key.pc += 4 * n;
    const AVZNativeDecodedBlock *b = avz_native_block_cache_get_or_decode(
        f->cache, &key, fetch, f, &status, &unsupported);
    CHECK(b);
    uint64_t serial = avz_native_decoded_block_serial(f->cache, a);
    avz_native_decoded_block_record_successor(f->cache, a, serial, b,
        avz_native_decoded_block_serial(f->cache, b));
    key.pc = ENTRY;
    const AVZNativeSuperblock *trace = avz_native_compose_superblock(
        f->ctx, f->cache, &key, a, serial);
    CHECK(trace && trace->count == 2 && trace->block_offsets[1] == n);
    return trace;
}

enum Mode { HOT, OBSERVED, FAULT, UNALIGNED, COLD, CHECKPOINT };
static void check(Fixture *f, const AVZNativeSuperblock *t, AVZNativeCPU start,
                  size_t budget, enum Mode mode, unsigned fused) {
    AVZNativeCPU cpu = start, ref = start;
    AVZNativeExecutionSpan span = {.cache = f->cache, .superblock = t,
        .reset_epoch = t->reset_epoch, .key = t->key};
    if (mode == COLD)
        avz_guest_memory_publish_tlbi(f->memory, (AVZNativeTLBI){.kind = AVZ_TLBI_ALL});
    f->ctx->checkpoint_backedges = mode == CHECKPOINT;
    AVZNativeBlockResult result = avz_native_run_threaded_decoded_block_cpu_mapped_span(
        t->instructions, t->instruction_count, ENTRY, budget, &cpu,
        avz_native_fast_memory_read, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        f->path, NULL, t->semantic_candidates, t->instruction_pcs, t->block_offsets,
        0, 0, t->count, f->cache, t->code_mutation_epoch, t->shared_code_mutation_epoch,
        1, &span, NULL, f->ctx);
    size_t steps = 0, blocks = 0;
    while (steps < budget && steps < t->instruction_count &&
           ref.pc == t->instruction_pcs[steps]) {
        if (steps == t->block_offsets[blocks]) blocks++;
        if (!execute_decoded_instruction(t->instructions + steps, &ref,
                avz_native_fast_memory_read, NULL, NULL, NULL, NULL, NULL,
                NULL, NULL, NULL, 1, f->path)) break;
        steps++;
    }
    CHECK(result.steps == steps && result.mapped_blocks == blocks);
    int backedge = mode == CHECKPOINT && steps && ref.pc <= t->instruction_pcs[steps - 1];
    CHECK(result.status == (steps == budget && !backedge ? AVZ_NATIVE_STATUS_MAX_STEPS :
                            AVZ_NATIVE_STATUS_OUTSIDE_BLOCK));
    CHECK(!memcmp(&cpu, &ref, sizeof(cpu)));
    if (budget < f->count || mode == FAULT || mode == CHECKPOINT) CHECK(!result.fast_path_steps);
    else if (mode == HOT) CHECK(result.fast_path_steps == fused);
    else CHECK(result.fast_path_steps < fused);
    cases++;
}

static void exercise(Fixture *f, const uint32_t *words, size_t n,
                     size_t prefix, unsigned kind) {
    const AVZNativeSuperblock *trace = compose(f, words, n);
    CHECK(trace->semantic_candidates[prefix] == kind);
    const uint32_t values[] = {0, 1, 0x7f, 0x80, 255, 0x80000000, 0xffffffff, 4 * n};
    for (size_t i = 0; i < sizeof(values)/sizeof(*values); i++) {
        AVZNativeCPU cpu = {.pc = ENTRY, .pstate = 0xf00003c5, .sp = 0x1234};
        for (unsigned j = 0; j < 31; j++) cpu.x[j] = 0xabcdef0000000000ull + j;
        cpu.x[13] = UINT64_C(0xabcdef0000000000) | values[i];
        for (enum Mode mode = HOT; mode <= CHECKPOINT; mode++) {
            if (kind == AVZ_NATIVE_SEMANTIC_COMPARE_BRANCH && mode != HOT && mode != CHECKPOINT) continue;
            if (mode == UNALIGNED && kind != AVZ_NATIVE_SEMANTIC_RELATIVE_JUMP) continue;
            unsigned offset = mode == UNALIGNED ? 4095 : 0;
            uint64_t address = mode == FAULT ? DATA + SIZE : DATA + offset;
            /* Keep the effective address fixed for different table indices
             * and for both pre-indexed and post-indexed byte loads. */
            cpu.x[16] = i;
            cpu.x[8] = address - 4 * i;
            cpu.x[12] = address - (uint64_t)trace->instructions[prefix].immediate;
            memcpy(f->memory->bytes + offset, values + i, 4);
            uint64_t ignored;
            CHECK(avz_native_fast_memory_read(f->path, DATA, 4, &ignored));
            if (mode == OBSERVED) CHECK(avz_guest_memory_register_host_range(f->memory, 0, 4));
            for (size_t budget = 0; budget <= n + 2; budget++)
                check(f, trace, cpu, budget, mode, n - prefix);
            if (mode == OBSERVED) avz_guest_memory_clear_host_observations(f->memory);
        }
    }
}

static void branches(Fixture *f) {
    for (unsigned cond = 0; cond < 16; cond++) {
        /* CMP, optional dependent 32/64-bit MOV aliases, B.cond. */
        uint32_t cmp[] = {0xd503201f, 0x710001bf, 0x2a0d03ee, 0xaa0e03ef, 0};
        for (unsigned moves = 0; moves <= 2; moves++) {
            uint32_t branch = 0x54000080 | cond;
            uint32_t saved = cmp[2 + moves];
            cmp[2 + moves] = branch;
            exercise(f, cmp, 3 + moves, 1, AVZ_NATIVE_SEMANTIC_COMPARE_BRANCH);
            cmp[2 + moves] = saved;
        }
        uint32_t bytes[] = {0x38401590, 0x7102021f, 0x54000080 | cond};
        exercise(f, bytes, 3, 0, AVZ_NATIVE_SEMANTIC_BYTE_COMPARE);
    }
    /* Signed and unsigned byte loads, then a subtract and TBZ/TBNZ. */
    for (unsigned opcode = 1; opcode <= 3; opcode++) {
        for (unsigned nz = 0; nz < 2; nz++) {
            uint32_t test[] = {0x3800158e | (opcode << 22), 0x510005ad,
                               0x3600004e | (nz << 24) | (7 << 19)};
            exercise(f, test, 3, 0, AVZ_NATIVE_SEMANTIC_BYTE_TEST);
            /* Pre-decrement X12, then add to the updated base and test
             * bit 39 to distinguish 32-bit from 64-bit sign extension. */
            test[0] = 0x381ffd8e | (opcode << 22);
            test[1] = 0x9100058c;
            test[2] |= UINT32_C(1) << 31;
            exercise(f, test, 3, 0, AVZ_NATIVE_SEMANTIC_BYTE_TEST);
        }
    }
    /* The optional SUB overwrites the table displacement after it is used. */
    uint32_t table[] = {0x10000011, 0xb8b0790d, 0x8b0d0231, 0x510005cd, 0xd61f0220};
    exercise(f, table, 5, 0, AVZ_NATIVE_SEMANTIC_RELATIVE_JUMP);
    table[0] = 0x10fffff1; /* ADR X17, .-4 */
    table[3] = table[4];
    exercise(f, table, 4, 0, AVZ_NATIVE_SEMANTIC_RELATIVE_JUMP);
    table[1] = 0xb8b07a2d; /* LDRSW base aliases the ADR destination */
    CHECK(compose(f, table, 4)->semantic_candidates[0] == AVZ_NATIVE_SEMANTIC_NONE);
    uint32_t overwrite[] = {0x38c0158e, 0x510005ae, 0x37ffffce};
    CHECK(compose(f, overwrite, 3)->semantic_candidates[0] == AVZ_NATIVE_SEMANTIC_NONE);
}

static void arithmetic(Fixture *f) {
    /* Exercise both widths and every legal shift with high register bits set.
     * Compare against the unfused instruction handlers on aliased operands. */
    for (unsigned wide = 0; wide < 2; wide++) {
        unsigned width = wide ? 64 : 32;
        for (unsigned shift = 0; shift < width; shift++) {
            uint32_t fields = (wide << 31) | (13u << 16) | (shift << 10) | (14u << 5) | 13u;
            uint32_t words[] = {0, 0x14000001};
            AVZNativeCPU cpu = {.pc = ENTRY, .pstate = 0x900003c5};
            cpu.x[13] = UINT64_C(0x80010001b00b0021);
            cpu.x[14] = UINT64_C(0xffffeeeeffffc0de);
            words[0] = 0x13800000u | (wide << 22) | fields; /* EXTR */
            check(f, compose(f, words, 2), cpu, 2, HOT, 0);
            for (unsigned op = 0; op < 8; op++) {
                words[0] = 0x0a000000u | fields | ((op & 3u) << 29) | ((op >> 2) << 21);
                check(f, compose(f, words, 2), cpu, 2, HOT, 0);
            }
            for (unsigned sub = 0; sub < 2; sub++) {
                words[0] = 0x0b000000u | fields | (sub << 30);
                check(f, compose(f, words, 2), cpu, 2, HOT, 0);
            }
        }
    }
}

int main(void) {
    Fixture f = {.memory = avz_guest_memory_create(SIZE),
        .cache = avz_native_block_cache_create(), .ctx = avz_native_execution_context_create()};
    CHECK(f.memory && f.cache && f.ctx);
    f.path = avz_native_memory_fast_path_create(f.memory->bytes, DATA, SIZE, NULL,
        &f, translate, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    CHECK(f.path && avz_native_memory_fast_path_set_guest_memory(f.path, f.memory));
    branches(&f);
    arithmetic(&f);
    avz_native_memory_fast_path_destroy(f.path);
    avz_native_execution_context_destroy(f.ctx);
    avz_native_block_cache_destroy(f.cache);
    avz_guest_memory_destroy(f.memory);
    printf("PASS %u trace operation comparisons\n", cases);
    return 0;
}
