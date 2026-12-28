#include "ace/ace_plan.h"
#include <assert.h>
#include <stdio.h>
#include "fixtures.inc"

static const ACEPlan *promote(ACEPlanCache *cache, const uint32_t *words, unsigned count) {
    const ACEPlan *plan = NULL;
    for (unsigned i = 0; !plan && i < 1024; ++i)
        plan = ace_plan_lookup(cache, words, count);
    assert(plan);
    return plan;
}

static void overwrite_byte(const char *path, long offset, unsigned byte) {
    FILE *file = fopen(path, "r+b");
    assert(file && !fseek(file, offset, SEEK_SET));
    assert(fputc(byte, file) != EOF && !fclose(file));
}

static void dictionary_index(void) {
    /* Every pair must yield exactly the ordered subset from a full scan,
     * including empty buckets, shared prefixes and guarded patterns. */
    for (unsigned a = 0; a < ACE_KIND_COUNT; ++a) {
        for (unsigned b = 0; b < ACE_KIND_COUNT; ++b) {
            unsigned id = ace_pair_head[a][b];
            for (unsigned i = 1; i <= ACE_TOKEN_COUNT; ++i) {
                const ace_pattern *p = &ace_patterns[i];
                if (p->kinds[0] != a || p->kinds[1] != b) continue;
                assert(id == i);
                id = ace_pair_next[id];
            }
            assert(!id);
        }
    }
}

static void trace_hints(void) {
    ACEPlanCache *cache = ace_plan_cache_create();
    assert(cache);
    const AVZNativeInstruction pair[] = {{.raw = 0xd2824682}, {.raw = 0xf2aacf02}};
    const AVZNativeInstruction unknown[2] = {0};
    const ACEPlan *plan = NULL;
    for (unsigned i = 0; !plan && i < 1024; ++i)
        plan = ace_plan_lookup_decoded(cache, pair, 2, 1);
    assert(plan && cache->admission_skips == 3 && !cache->hint_hits);
    assert(ace_plan_lookup_decoded(cache, pair, 2, 1) == plan && cache->hint_hits == 1);
    for (unsigned i = 0; i < 32; ++i) ace_plan_feedback(cache, plan, 1, 1);
    assert(!ace_plan_lookup_decoded(cache, pair, 2, 1));
    for (unsigned i = 1; i < 2 * ACE_WARMUP; ++i)
        plan = ace_plan_lookup_decoded(cache, pair, 2, 1);
    assert(plan && cache->promotions == 2 && !cache->negative_hint_hits);

    /* An alias in the hint table must resolve to the new position's words. */
    for (unsigned i = 0; i < 32; ++i)
        assert(!ace_plan_lookup_decoded(cache, unknown, 2, 1 + ACE_TRACE_HINTS));
    assert(cache->negative_hint_hits && ace_plan_lookup_decoded(cache, pair, 2, 1) == plan);
    assert(cache->hint_hits == 1);

    /* Fill the same set and evict this plan for another active two-word plan. */
    unsigned slot = plan->slot;
    unsigned set = slot / ACE_PLAN_WAYS;
    unsigned found = 0;
    for (unsigned n = 0; found < ACE_PLAN_WAYS; ++n) {
        uint32_t other[] = {0xd2800002 | (n << 5), pair[1].raw};
        if (other[0] == pair[0].raw ||
            ace_plan_hash(other, 2) % (ACE_PLAN_SLOTS / ACE_PLAN_WAYS) != set) continue;
        promote(cache, other, 2);
        ++found;
    }
    assert(cache->entries[slot].generation != cache->hints[1].generation);
    assert(!ace_plan_lookup_decoded(cache, pair, 2, 1));
    /* Force this same slot to wrap. All previous generations must be forgotten. */
    cache->entries[slot].generation = UINT16_MAX;
    cache->entries[slot].last_used = 0;
    for (unsigned i = 0; i < 3; ++i)
        assert(!ace_plan_lookup_decoded(cache, pair, 2, 0));
    assert(cache->entries[slot].generation == 0 && !cache->hints[1].position);
    ace_plan_cache_free(cache);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    dictionary_index();
    trace_hints();
    ACEPlanCache *cache = ace_plan_cache_create(), *restored = ace_plan_cache_create();
    assert(cache && restored);
    /* Two pairs cost 18 units. A greedy triple followed by a scalar costs 19. */
    uint32_t words[] = {0x91000400, 0x91000400, 0x91000400, 0x91000400};
    assert(!ace_plan_lookup(cache, words, 4));
    const ACEPlan *plan = promote(cache, words, 4);
    assert(plan->step_count == 2 && plan->steps[0].length == 2 && plan->steps[1].length == 2);
    assert(plan->step_at[0] == 1 && plan->step_at[1] == 0 && plan->step_at[2] == 2);
    assert(ace_plan_cache_save(cache, argv[1]));
    restored->hints[1].position = 1;
    assert(ace_plan_cache_load(restored, argv[1]));
    assert(!restored->hints[1].position);
    plan = ace_plan_lookup(restored, words, 4);
    assert(plan && restored->constructions == 0);
    uint64_t registers[31] = {0};
    for (unsigned i = 0; i < plan->step_count; ++i)
        ace_plan_execute(plan, plan->steps + i, registers);
    assert(registers[0] == 4);

    /* A valid token ID for another opcode must still be rejected. Loading a
     * bad snapshot cannot replace the last usable cache. */
    ace_ir prefix[4];
    for (unsigned i = 0; i < 4; ++i) prefix[i] = ace_normalize(words[i]);
    unsigned incompatible = 1;
    while (incompatible <= ACE_TOKEN_COUNT && ace_match(incompatible, prefix, 4)) ++incompatible;
    assert(incompatible <= ACE_TOKEN_COUNT && incompatible <= UINT8_MAX);
    overwrite_byte(argv[1], ACE_STORE_HEADER + 2 + sizeof(words), incompatible);
    assert(ace_plan_lookup_words(restored, words, 4, 1));
    assert(!ace_plan_cache_load(restored, argv[1]));
    assert(restored->hints[1].position == 1);
    assert(ace_plan_lookup(restored, words, 4));
    assert(ace_plan_cache_save(cache, argv[1]));
    overwrite_byte(argv[1], 8, (unsigned)((ACE_DICTIONARY_VERSION ^ 1) & 255));
    assert(!ace_plan_cache_load(restored, argv[1]));
    uint32_t changed[] = {0x91000800, 0x91000400, 0x91000400, 0x91000400};
    assert(!ace_plan_lookup(restored, changed, 4));
    plan = promote(restored, changed, 4);
    for (unsigned i = 0; i < 32; ++i)
        ace_plan_feedback(restored, plan, 1, 1);
    assert(restored->demotions == 1 && !ace_plan_lookup(restored, changed, 4));
    assert(promote(restored, changed, 4));

    uint32_t constant[] = {0xd2824682, 0xf2aacf02}; /* x2 = 0x56781234 */
    plan = promote(cache, constant, 2);
    assert(plan->step_count == 1);
    assert(ace_plan_cache_save(cache, argv[1]) && ace_plan_cache_load(restored, argv[1]));
    plan = ace_plan_lookup(restored, constant, 2);
    assert(plan);
    ace_plan_execute(plan, plan->steps, registers);
    assert(registers[2] == UINT64_C(0x56781234));

    /* One-use code sharing a set must not evict the resident plan. */
    unsigned target_set = ace_plan_hash(constant, 2) % (ACE_PLAN_SLOTS / ACE_PLAN_WAYS);
    uint64_t evictions = cache->evictions;
    unsigned colliders = 0;
    for (unsigned n = 1; colliders < 32; ++n) {
        uint32_t cold[2] = {n, n + 1};
        if (ace_plan_hash(cold, 2) % (ACE_PLAN_SLOTS / ACE_PLAN_WAYS) != target_set)
            continue;
        assert(!ace_plan_lookup(cache, cold, 2));
        ++colliders;
    }
    assert(cache->evictions == evictions && ace_plan_lookup(cache, constant, 2));

    /* Relearn the reference after a transition to trace execution. Match
     * observed exit, execution path and sample count before changing policy. */
    plan = ace_plan_lookup(cache, constant, 2);
    ace_plan_observe_time(cache, plan, 1, 40, 8, false);
    for (unsigned i = 0; i < 16; ++i)
        ace_plan_observe_time(cache, plan, 2, 80, 8, true);
    assert(!cache->fused_samples && !cache->entries[plan->slot].scalar_count);
    for (unsigned i = 0; i < 8; ++i) {
        ace_plan_observe_time(cache, plan, 1, 40, 8, true);
        ace_plan_observe_time(cache, plan, 2, 80, 12, true);
        ace_plan_observe_time(cache, plan, 2, 80, 8, true);
    }
    assert(cache->timing_demotions == 1 && cache->fused_samples == 8);
    assert(cache->learned_cost[plan->steps[0].token] > ace_patterns[plan->steps[0].token].cost);
    assert(!ace_plan_lookup(cache, constant, 2));
    ace_plan_observe_time(cache, NULL, 0, 72, 8, true);
    assert(cache->miss_block_samples == 1 && cache->miss_block_ns == 72);
    uint32_t unknown[] = {0, 0};
    for (unsigned i = 0; i < 128; ++i) assert(!ace_plan_lookup(cache, unknown, 2));
    assert(!ace_plan_lookup(cache, words, ACE_PLAN_LIMIT + 1));

    /* Exercise the highest ID through planning, serialization and reload. */
    size_t last = sizeof(ace_fixtures) / sizeof(ace_fixtures[0]) - 1;
    const uint32_t *tail = ace_fixtures[last].words;
    unsigned length = ace_fixtures[last].length;
    plan = promote(cache, tail, length);
    assert(plan->step_count == 1 && plan->steps[0].token == ACE_TOKEN_COUNT);
    assert(ace_plan_cache_save(cache, argv[1]) && ace_plan_cache_load(restored, argv[1]));
    plan = ace_plan_lookup(restored, tail, length);
    assert(plan && plan->steps[0].token == ACE_TOKEN_COUNT);

    ace_plan_cache_free(cache);
    ace_plan_cache_free(restored);
    puts("ACE planner and persistence checks passed");
    return 0;
}
