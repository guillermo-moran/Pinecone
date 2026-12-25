/* Compare callback-observable state at an exclusive load, store and barrier
 * surrounded by hot integer tokens. Exercise every possible step budget. */
#include "ARM64VizNative.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>

enum { START = 0x8000 };
static const uint32_t code[] = {
    0x91000400, 0x91000400,  // add x0,x0,#1 twice
    0xc85f7c23,              // ldxr x3,[x1]
    0x91000463, 0x91000463,  // add x3,x3,#1 twice
    0xc8027c23,              // stxr w2,x3,[x1]
    0xd5033bbf,              // dmb ish
    0x17fffff9               // b START
};

typedef struct {
    AVZNativeExecutionContext *context;
    AVZNativeBlockCache *cache;
    uint64_t memory, digest, events;
    int fail_store;
} Fixture;

static int fetch(void *unused, uint64_t pc, uint64_t *physical, uint32_t *word) {
    (void)unused;
    if (pc < START || pc - START >= sizeof(code) || (pc & 3)) return 0;
    *physical = pc;
    *word = code[(pc - START) / 4];
    return 1;
}

static int exclusive(void *opaque, const AVZNativeInstruction *op, AVZNativeCPU *cpu) {
    Fixture *f = opaque;
    uint64_t pc = cpu->pc;
    assert(pc == START + 8 || pc == START + 20);
    assert(op->raw == code[(pc - START) / 4]);
    f->digest = (f->digest * 131 + pc) ^ cpu->x[0] ^ (cpu->x[3] << 17);
    f->events++;
    if (pc == START + 8) {
        cpu->x[3] = f->memory;
        cpu->exclusive_address = cpu->x[1];
        cpu->exclusive_valid = 1;
        cpu->exclusive_size = 8;
    } else {
        if (f->fail_store) return -1;
        cpu->x[2] = !cpu->exclusive_valid;
        if (!cpu->x[2]) f->memory = cpu->x[3];
        cpu->exclusive_valid = 0;
    }
    cpu->pc += 4;
    return 1;
}

static AVZNativeChainResult run(Fixture *f, unsigned budget) {
    AVZNativeBlockKey key = {.pc = avz_native_execution_context_pc(f->context)};
    return avz_native_execution_context_run_cached_chain(f->context, f->cache, &key,
        budget, budget, fetch, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        NULL, NULL, NULL, f);
}

typedef struct {
    uint64_t x[31], lo[32], hi[32], sp, pc, flags, fpcr, fpsr, address, generation;
    uint8_t size, valid, halted;
} State;

static void snapshot(Fixture *f, State *s) {
    avz_native_execution_context_store_with_exclusive_generation(f->context, s->x,
        s->lo, s->hi, &s->sp, &s->pc, &s->flags, &s->fpcr, &s->fpsr, &s->address,
        &s->generation, &s->size, &s->valid, &s->halted);
}

int main(void) {
    Fixture f[2] = {0};
    uint64_t x[31] = {[0] = UINT64_MAX, [1] = 0x1000};
    for (unsigned i = 0; i < 2; ++i) {
        f[i].context = i ? avz_native_execution_context_create_full_system()
                         : avz_native_execution_context_create();
        f[i].cache = avz_native_block_cache_create();
        assert(f[i].context && f[i].cache);
        avz_native_execution_context_load(f[i].context, x, NULL, NULL, 0, START,
            0xf0000000, 0, 0, 0, 0, 0, 0);
        avz_native_execution_context_set_atomic_callback(f[i].context, exclusive, &f[i]);
        if (i) assert(avz_native_execution_context_ace_statistics(f[i].context).cache_bytes);
    }
    for (unsigned round = 0; round < 257; round++) {
        unsigned budget = round < 128 ? 32 : round == 256 ? 32 : 1 + round % 9;
        f[1].fail_store = f[0].fail_store = round == 256;
        AVZNativeChainResult ref = run(f, budget), ace = run(f + 1, budget);
        assert(ref.status == ace.status && ref.steps == ace.steps);
        if (round < 256) assert(ref.steps == budget);
        else assert(avz_native_execution_context_pc(f[0].context) == START + 20);
        State states[2];
        memset(states, 0, sizeof states);
        snapshot(f, states);
        snapshot(f + 1, states + 1);
        assert(!memcmp(states, states + 1, sizeof(State)));
        assert(f[0].digest == f[1].digest && f[0].events == f[1].events && f[0].memory == f[1].memory);
    }
    assert(f[0].events && f[0].memory);
    for (unsigned i = 0; i < 2; i++) {
        avz_native_execution_context_destroy(f[i].context);
        avz_native_block_cache_destroy(f[i].cache);
    }
    puts("ACE exclusive callbacks, fences, faults and step boundaries agree.");
}
