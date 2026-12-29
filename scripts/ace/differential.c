#ifdef __APPLE__
/* Use the same high-resolution clock as the production interpreter. */
#define _DARWIN_C_SOURCE 1
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include "../../Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizNative.c"
#include "fixtures.inc"
#include <inttypes.h>
#include <stdio.h>

#define REQUIRE(condition) do { if (!(condition)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); exit(1); \
} } while (0)

static void dictionary_cases(void) {
    const AVZNativeInstruction scalar[] = {
        {.raw = 0xd503201f}, /* nop */
        {.raw = 0x17ffffff}, /* b .-4 */
    };
    REQUIRE(!avz_native_classify_ace_candidate(scalar, 0));
    REQUIRE(!avz_native_classify_ace_candidate(scalar, 1));
    REQUIRE(!avz_native_classify_ace_candidate(scalar, 2));
    for (size_t i = 0; i < sizeof ace_fixtures / sizeof ace_fixtures[0]; i++) {
        const unsigned count = ace_fixtures[i].length;
        AVZNativeCPU reference = {0}, fused = {0};
        ace_ir ops[4];
        AVZNativeInstruction block[AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS] = {0};
        REQUIRE(count <= 4);
        for (unsigned r = 0; r < 31; r++)
            reference.x[r] = UINT64_MAX - UINT64_C(0x123456789abcdef) * r;
        reference.pstate = UINT64_C(0x12345678f00003c5);
        reference.pc = (i & 1) ? UINT64_MAX - 3 : UINT64_C(0x123456789abc0ffc);
        fused = reference;
        for (unsigned j = 0; j < count; j++) {
            uint32_t raw = ace_fixtures[i].words[j];
            AVZNativeInstruction decoded;
            REQUIRE(avz_native_decode_instruction(raw, &decoded));
            block[AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS - count + j] = decoded;
            ops[j] = ace_normalize(raw);
            REQUIRE(execute_decoded_instruction(&decoded, &reference, NULL, NULL,
                NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, NULL) == 1);
        }
        REQUIRE(ace_match(ace_fixtures[i].token, ops, count) == count);
        /* No dictionary token can be filtered out, even at the last legal offset. */
        REQUIRE(avz_native_classify_ace_candidate(block, AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS));
        REQUIRE(avz_native_classify_ace_candidate(
            block + AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS - count, count));
        REQUIRE(ace_match(ace_fixtures[i].token, ops, count - 1) == 0);
        fused.pc = ace_execute_arch(ace_fixtures[i].token, ops, fused.x, fused.pc, &fused.pstate);
        REQUIRE(memcmp(&reference, &fused, sizeof fused) == 0);
    }
}

enum { ENTRY = 0x8000, DATA = 0x10000 };

static void compare_branch_cases(void) {
    const uint64_t inputs[] = {0, 1, UINT32_MAX, UINT64_MAX,
        UINT64_C(0x80000000), UINT64_C(0x7fffffff),
        UINT64_C(1) << 63, UINT64_MAX >> 1};
    for (unsigned width64 = 0; width64 < 2; ++width64) {
        const uint32_t cmp = (width64 << 31) | UINT32_C(0x6b04007f); // cmp [xw]3,[xw]4
        AVZNativeInstruction decoded[2];
        REQUIRE(avz_native_decode_instruction(cmp, &decoded[0]));
        for (unsigned condition = 0; condition < 16; ++condition) {
            const uint32_t branch = UINT32_C(0x54ffffe0) | condition;
            ace_ir ops[] = {ace_normalize(cmp), ace_normalize(branch)};
            unsigned token = 1;
            while (token <= ACE_TOKEN_COUNT && !ace_match(token, ops, 2)) ++token;
            REQUIRE(token <= ACE_TOKEN_COUNT);
            REQUIRE(avz_native_decode_instruction(branch, &decoded[1]));
            for (unsigned a = 0; a < sizeof inputs / sizeof inputs[0]; ++a) {
                for (unsigned b = 0; b < sizeof inputs / sizeof inputs[0]; ++b) {
                    AVZNativeCPU expected = {.pc = ENTRY, .pstate = UINT64_C(0x420003c5)};
                    expected.x[3] = inputs[a];
                    expected.x[4] = inputs[b];
                    AVZNativeCPU actual = expected;
                    for (unsigned i = 0; i < 2; ++i)
                        REQUIRE(execute_decoded_instruction(&decoded[i], &expected,
                            NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, NULL) == 1);
                    actual.pc = ace_execute_arch(token, ops, actual.x, actual.pc, &actual.pstate);
                    REQUIRE(memcmp(&actual, &expected, sizeof actual) == 0);
                }
            }
        }
    }
    // ADRP writes X3. A consumer of X2, a W-register ADD, or a discarded
    // ADRP destination cannot use the folded address calculation.
    const uint32_t rejected[][2] = {
        {0x90000003, 0x91000044}, {0x90000003, 0x11000064}, {0x9000001f, 0x910003e4},
        {0xf10003ff, 0x54000000}, // CMPI using SP
        {0xeb1f007f, 0x54000000}, // CMPR using XZR
        {0xeb04007f, 0x54000010}  // BC.cond is a different encoding
    };
    for (unsigned i = 0; i < sizeof rejected / sizeof rejected[0]; ++i) {
        ace_ir ops[] = {ace_normalize(rejected[i][0]), ace_normalize(rejected[i][1])};
        for (unsigned token = 1; token <= ACE_TOKEN_COUNT; ++token)
            REQUIRE(!ace_match(token, ops, 2));
    }
}

/* The multiply can overwrite either side of the comparison, and the CMP
 * width need not match the MUL width. Check the branch PC, not just NZCV. */
static void multiply_compare_branch_cases(void) {
    const uint64_t values[] = {0, 1, UINT32_MAX, UINT64_MAX,
        UINT64_C(0x80000000), UINT64_C(1) << 63, UINT64_C(0x100000001)};
    for (unsigned widths = 0; widths < 4; ++widths) {
        for (unsigned rd = 3; rd <= 5; ++rd) {
            for (unsigned cond = 0; cond < 16; ++cond) {
                const uint32_t words[] = {
                    ((widths & 1u) << 31) | 0x1b047c60u | rd, // mul Rd, R3, R4
                    ((widths >> 1) << 31) | 0x6b04007fu,     // cmp R3, R4
                    0x54ffffc0u | cond                        // b.cond .-8
                };
                AVZNativeInstruction decoded[3];
                ace_ir ops[3];
                for (unsigned i = 0; i < 3; ++i) {
                    REQUIRE(avz_native_decode_instruction(words[i], &decoded[i]));
                    ops[i] = ace_normalize(words[i]);
                }
                unsigned token = 1;
                while (token <= ACE_TOKEN_COUNT && !ace_match(token, ops, 3)) ++token;
                REQUIRE(token <= ACE_TOKEN_COUNT);
                for (unsigned i = 0; i < sizeof values / sizeof *values; ++i) {
                    AVZNativeCPU expected = {.pc = ENTRY, .pstate = UINT64_C(0xf00003c5)};
                    expected.x[3] = values[i];
                    expected.x[4] = UINT64_C(0x100000003);
                    AVZNativeCPU actual = expected;
                    for (unsigned j = 0; j < 3; ++j)
                        REQUIRE(execute_decoded_instruction(&decoded[j], &expected,
                            NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, NULL) == 1);
                    actual.pc = ace_execute_arch(token, ops, actual.x, actual.pc, &actual.pstate);
                    REQUIRE(memcmp(&actual, &expected, sizeof actual) == 0);
                }
            }
        }
    }
}

static void counted_loop_cases(void) {
    const uint32_t words[] = {0x91400400, 0xf1000421, 0x54ffffc1};
    AVZNativeInstruction instructions[3];
    for (unsigned i = 0; i < 3; ++i)
        REQUIRE(avz_native_decode_instruction(words[i], &instructions[i]));
    const uint64_t counters[] = {0, 1, 2, 64, 65, UINT64_MAX, UINT64_C(1) << 63};
    for (unsigned c = 0; c < sizeof counters / sizeof counters[0]; ++c) {
        for (unsigned budget = 0; budget <= 196; ++budget) {
            for (unsigned checkpoints = 0; checkpoints <= 1; ++checkpoints) {
                AVZNativeCPU reference = {0};
                reference.pc = ENTRY;
                reference.x[0] = UINT64_MAX - 1024;
                reference.x[1] = counters[c];
                reference.pstate = 0xf00003c5;
                AVZNativeCPU actual = reference;
                unsigned retired = avz_ace_counted_loop(instructions, 3, budget, checkpoints, &actual);
                unsigned iterations = budget / 3;
                if (iterations > 64) iterations = 64;
                if (checkpoints && iterations > 1) iterations = 1;
                if (counters[c] && counters[c] < iterations) iterations = (unsigned)counters[c];
                REQUIRE(retired == 3 * iterations);
                for (unsigned i = 0; i < retired; ++i) {
                    unsigned slot = (unsigned)((reference.pc - ENTRY) / 4);
                    REQUIRE(slot < 3);
                    REQUIRE(execute_decoded_instruction(&instructions[slot], &reference,
                        NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, NULL) == 1);
                }
                REQUIRE(memcmp(&actual, &reference, sizeof actual) == 0);
            }
        }
    }
}

typedef struct {
    uint32_t words[8];
    uint64_t data, reads, writes;
    int fault_reads;
    AVZNativeBlockCache *cache;
    AVZNativeExecutionContext *cpu;
} Machine;

static int fetch(void *context, uint64_t pc, uint64_t *physical, uint32_t *word) {
    Machine *machine = context;
    if (pc < ENTRY || pc >= ENTRY + sizeof machine->words || (pc & 3)) return 0;
    *physical = pc;
    *word = machine->words[(pc - ENTRY) / 4];
    return 1;
}

static int read_data(void *context, uint64_t address, uint8_t width, uint64_t *value) {
    Machine *machine = context;
    if (address != DATA || width != 8 || machine->fault_reads) return 0;
    *value = machine->data;
    machine->reads++;
    return 1;
}

static int write_data(void *context, uint64_t address, uint8_t width, uint64_t value) {
    Machine *machine = context;
    if (address != DATA || width != 8) return 0;
    machine->data = value;
    machine->writes++;
    return 1;
}

static uint64_t checkpoint(void *context, uint64_t steps, uint64_t blocks,
        uint64_t total_steps, uint64_t pc, uint64_t pstate, uint64_t remaining) {
    (void)context; (void)steps; (void)blocks; (void)total_steps; (void)pc; (void)pstate;
    return remaining;
}

static AVZNativeChainResult advance(Machine *machine, unsigned budget, unsigned interval) {
    AVZNativeBlockKey key = {.pc = avz_native_execution_context_pc(machine->cpu)};
    if (interval)
        return avz_native_execution_context_run_cached_chain_checkpointed(machine->cpu,
            machine->cache, &key, budget, budget, budget, interval, checkpoint, NULL, fetch,
            machine, read_data, write_data, NULL, NULL, NULL, NULL, NULL, NULL,
            NULL, NULL, machine);
    return avz_native_execution_context_run_cached_chain(machine->cpu, machine->cache,
        &key, budget, budget, fetch, machine, read_data, write_data, NULL, NULL,
        NULL, NULL, NULL, NULL, NULL, NULL, machine);
}

typedef struct {
    uint64_t x[31], lo[32], hi[32], sp, pc, pstate, fpcr, fpsr, address, generation;
    uint8_t size, valid, halted;
} State;

static void snapshot(Machine *machine, State *s) {
    avz_native_execution_context_store_with_exclusive_generation(machine->cpu,
        s->x, s->lo, s->hi, &s->sp, &s->pc, &s->pstate, &s->fpcr, &s->fpsr,
        &s->address, &s->generation, &s->size, &s->valid, &s->halted);
}

static void chain_cases(void) {
    const uint32_t program[] = {
        0xd2824680, 0xf2aacf00,  // movz/movk x0
        0x91000400, 0x91000402,  // add x0,x0,#1; add x2,x0,#1
        0xf9000022, 0xf9400023,  // str x2,[x1]; ldr x3,[x1]
        0x17fffffa               // b start
    };
    Machine machines[2] = {0};
    for (unsigned i = 0; i < 2; i++) {
        Machine *machine = &machines[i];
        uint64_t x[31] = {[1] = DATA};
        memcpy(machine->words, program, sizeof program);
        machine->cpu = i ? avz_native_execution_context_create_full_system()
                         : avz_native_execution_context_create();
        machine->cache = avz_native_block_cache_create();
        REQUIRE(machine->cpu && machine->cache);
        avz_native_execution_context_load(machine->cpu, x, NULL, NULL, DATA + 16,
            ENTRY, 0xa0000000, 0, 0, 0, 0, 0, 0);
        if (i) REQUIRE(machine->cpu->ace_cache);
    }
    for (unsigned round = 0; round < 1024; round++) {
        if (round == 128) {
            AVZNativeExecutionContext *cpu = machines[1].cpu;
            AVZNativeACEStatistics stats = avz_native_execution_context_ace_statistics(cpu);
            REQUIRE(stats.hint_hits && stats.cache_hits >= stats.hint_hits);
            REQUIRE(stats.lookup_samples >= stats.miss_samples);
            REQUIRE(stats.scalar_samples && stats.fused_samples);
            /* Simulate a cold plan cache while keeping the decoded traces. */
            ace_plan_cache_free(cpu->ace_cache);
            cpu->ace_cache = ace_plan_cache_create();
            REQUIRE(cpu->ace_cache);
            for (size_t i = 0; i < ACE_TRACE_HINTS; ++i)
                REQUIRE(!cpu->ace_cache->hints[i].position);
        }
        if (round == 512) {
            for (unsigned i = 0; i < 2; i++) {
                machines[i].words[1] ^= 0x20;
                avz_native_block_cache_invalidate_physical_range(machines[i].cache, ENTRY, sizeof program);
            }
        }
        unsigned budget = round < 128 ? 70 : 1 + round % 17;
        unsigned interval = round < 128 || round % 4 == 2 ? 32 : (round & 1);
        AVZNativeChainResult ref = advance(&machines[0], budget, interval);
        AVZNativeChainResult ace = advance(&machines[1], budget, interval);
        REQUIRE(ref.steps == budget && ace.steps == ref.steps && ace.status == ref.status);
        State state[2];
        memset(state, 0, sizeof state);
        snapshot(&machines[0], &state[0]);
        snapshot(&machines[1], &state[1]);
        REQUIRE(memcmp(state, state + 1, sizeof(State)) == 0);
        REQUIRE(machines[0].data == machines[1].data);
        REQUIRE(machines[0].reads == machines[1].reads && machines[0].writes == machines[1].writes);
    }
    REQUIRE(avz_native_execution_context_ace_statistics(machines[1].cpu).token_dispatches > 0);
    for (unsigned i = 0; i < 2; i++) {
        machines[i].fault_reads = 1;
        AVZNativeChainResult fault = advance(&machines[i], 100, 1);
        REQUIRE(fault.steps < 100);
        REQUIRE(avz_native_execution_context_pc(machines[i].cpu) == ENTRY + 20);
    }
    State faultState[2] = {0};
    snapshot(&machines[0], &faultState[0]);
    snapshot(&machines[1], &faultState[1]);
    REQUIRE(memcmp(faultState, faultState + 1, sizeof(State)) == 0);
    /* A scalar-only replacement at the same PC must be measured as a miss. */
    Machine *machine = &machines[1];
    machine->words[0] = 0xd503201f; /* nop */
    machine->words[1] = 0x17ffffff; /* b start */
    avz_native_block_cache_invalidate_physical_range(machine->cache, ENTRY, sizeof program);
    avz_native_execution_context_load(machine->cpu, faultState[1].x, NULL, NULL, DATA + 16,
        ENTRY, 0xa0000000, 0, 0, 0, 0, 0, 0);
    AVZNativeACEStatistics before = avz_native_execution_context_ace_statistics(machine->cpu);
    for (unsigned i = 0; i < 64; ++i) REQUIRE(advance(machine, 64, 32).steps == 64);
    AVZNativeACEStatistics after = avz_native_execution_context_ace_statistics(machine->cpu);
    REQUIRE(after.negative_hint_hits > before.negative_hint_hits);
    REQUIRE(after.constructions == before.constructions);
    REQUIRE(after.miss_samples > before.miss_samples);
    REQUIRE(after.miss_block_samples > before.miss_block_samples);
    REQUIRE(after.token_dispatches == before.token_dispatches);
    /* Refill the same address with a matching pair. Neither a decoded slot
     * nor a copied trace may keep the previous negative classification. */
    machine->fault_reads = 0;
    memcpy(machine->words, program, sizeof program);
    avz_native_block_cache_invalidate_physical_range(machine->cache, ENTRY, sizeof program);
    /* Isolate eligibility from any timing-based demotion in the earlier run. */
    ace_plan_cache_free(machine->cpu->ace_cache);
    machine->cpu->ace_cache = ace_plan_cache_create();
    REQUIRE(machine->cpu->ace_cache);
    for (unsigned i = 0; i < 64; ++i) REQUIRE(advance(machine, 70, 32).steps == 70);
    REQUIRE(avz_native_execution_context_ace_statistics(machine->cpu).constructions > 0);
    /* Reusing a trace position after wrap must invalidate both sides. */
    AVZNativeExecutionContext *cpu = machines[1].cpu;
    cpu->ace_trace_last = UINT32_MAX;
    cpu->superblocks[3].ace_trace_first = 1;
    cpu->ace_cache->hints[1].position = 1;
    REQUIRE(avz_ace_reserve_positions(cpu, 3) == 1 && cpu->ace_trace_last == 3);
    REQUIRE(!cpu->superblocks[3].ace_trace_first && !cpu->ace_cache->hints[1].position);
    for (unsigned i = 0; i < 2; i++) {
        avz_native_execution_context_destroy(machines[i].cpu);
        avz_native_block_cache_destroy(machines[i].cache);
    }
}

int main(void) {
    dictionary_cases();
    compare_branch_cases();
    multiply_compare_branch_cases();
    counted_loop_cases();
    chain_cases();
    puts("ACE dictionary and cached execution agree with the C interpreter.");
    return 0;
}
