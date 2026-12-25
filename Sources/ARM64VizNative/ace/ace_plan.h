#ifndef PINECONE_ACE_PLAN_H
#define PINECONE_ACE_PLAN_H

#include "ace_dictionary.h"
#include "../include/ARM64VizNative.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Cache ownership follows the interpreter thread. No guest addresses, host
 * pointers, timing assumptions, or translation proofs enter a plan. The caller
 * obtains the current decoded block under its ordinary execution guards. */
enum {
    ACE_PLAN_LIMIT = AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS,
    ACE_PLAN_SLOTS = 512,
    ACE_PLAN_WAYS = 4,
    ACE_PROBATION_SLOTS = 1024,
    ACE_TRACE_HINTS = 2048,
    ACE_SCALAR_COST = 8,
    ACE_WARMUP = 8
};

typedef struct {
    uint16_t token;
    uint8_t offset;
    uint8_t length;
} ACEPlanStep;

typedef struct {
    ace_ir ops[ACE_PLAN_LIMIT];
    ACEPlanStep steps[ACE_PLAN_LIMIT];
    uint8_t step_at[ACE_PLAN_LIMIT];
    uint8_t count;
    uint8_t step_count;
    uint16_t slot;
} ACEPlan;

typedef struct {
    ACEPlan plan;
    uint32_t words[ACE_PLAN_LIMIT];
    unsigned visits;
    unsigned threshold;
    unsigned penalty;
    unsigned samples;
    uint64_t retired;
    uint64_t dispatches;
    uint64_t last_used;
    uint32_t hash;
    uint32_t unmatched_samples;
    uint64_t scalar_total_ns, fused_total_ns, timing_exit;
    unsigned scalar_count, fused_count;
    uint16_t generation;
    bool compiled;
    bool active;
    bool timing_trace;
} ACEPlanEntry;

/* A position identifies one immutable block in a composed trace. A slot may
 * outlive that trace or be recycled underneath it. Both identities must match. */
typedef struct {
    uint32_t position;
    uint16_t slot, generation;
} ACETraceHint;

typedef struct {
    ACEPlanEntry entries[ACE_PLAN_SLOTS];
    ACETraceHint hints[ACE_TRACE_HINTS];
    struct { uint32_t hash; uint8_t observations; } probation[ACE_PROBATION_SLOTS];
    uint8_t learned_cost[ACE_TOKEN_COUNT + 1];
    uint64_t admission_skips, construction_ns;
    uint64_t scalar_samples, fused_samples, scalar_ns, fused_ns, timing_demotions;
    uint64_t lookups, hits, constructions, promotions, demotions, evictions;
    uint64_t hint_hits, negative_hint_hits;
    uint64_t lookup_samples, lookup_ns, miss_samples, miss_lookup_ns;
    uint64_t miss_block_samples, miss_block_ns;
} ACEPlanCache;

_Static_assert(sizeof(ACEPlanCache) <= 256 * 1024, "bound per-interpreter ACE cache");

static inline ACEPlanCache *ace_plan_cache_create(void) {
    return calloc(1, sizeof(ACEPlanCache));
}

static inline void ace_plan_cache_free(ACEPlanCache *cache) {
    free(cache);
}

static inline uint32_t ace_plan_hash(const uint32_t *words, unsigned count) {
    uint32_t hash = UINT32_C(2166136261) ^ count;
    for (unsigned i = 0; i < count; ++i)
        hash = (hash ^ words[i]) * UINT32_C(16777619);
    hash ^= hash >> 16;
    return hash;
}

/* Only exact word equality establishes identity. The hash indexes four ways;
 * a tiny probation filter keeps one-shot blocks out of those resident ways. */
static inline unsigned ace_plan_way(const ACEPlanCache *cache, uint32_t hash,
                                    const uint32_t *words, unsigned count, bool *found) {
    unsigned base = hash % (ACE_PLAN_SLOTS / ACE_PLAN_WAYS) * ACE_PLAN_WAYS;
    unsigned victim = base;
    *found = false;
    for (unsigned way = 0; way < ACE_PLAN_WAYS; ++way) {
        unsigned slot = base + way;
        const ACEPlanEntry *entry = &cache->entries[slot];
        const ACEPlanEntry *oldest = &cache->entries[victim];
        if (entry->plan.count == count && entry->hash == hash &&
            !memcmp(entry->words, words, count * sizeof(*words))) {
            *found = true;
            return slot;
        }
        if (!entry->plan.count ||
            (oldest->plan.count && entry->last_used < oldest->last_used)) victim = slot;
    }
    return victim;
}

static inline uint64_t ace_clock_ns(void) {
#if defined(__APPLE__) && defined(CLOCK_UPTIME_RAW)
    /* CLOCK_MONOTONIC may round sub-microsecond blocks to zero on Darwin. */
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec now;
#if defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
#else
    if (!timespec_get(&now, TIME_UTC)) return 0;
#endif
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
#endif
}

/* After matching, constant chains need only their destination and the folded
 * value. Their second operand slot holds that value as object bytes. */
static inline void ace_plan_prepare_step(ACEPlan *plan, unsigned index) {
    const ACEPlanStep *step = &plan->steps[index];
    plan->step_at[step->offset] = (uint8_t)(index + 1);
    if (ace_patterns[step->token].constant) {
        _Static_assert(sizeof(ace_ir) >= sizeof(uint64_t), "constant payload fits an operand");
        uint64_t value = ace_constant_value(plan->ops + step->offset, step->length);
        memcpy(&plan->ops[step->offset + 1], &value, sizeof(value));
    }
}

static inline uint64_t ace_plan_execute_arch(const ACEPlan *plan, const ACEPlanStep *step,
                                             uint64_t x[31], uint64_t pc, uint64_t *pstate) {
    const ace_ir *ops = plan->ops + step->offset;
    if (ace_patterns[step->token].constant) {
        memcpy(&x[ops->rd], &ops[1], sizeof(uint64_t));
        return pc + 4u * step->length;
    }
    return ace_execute_arch(step->token, ops, x, pc, pstate);
}

static inline void ace_plan_execute(const ACEPlan *plan, const ACEPlanStep *step,
                                    uint64_t x[31]) {
    const ace_ir *ops = plan->ops + step->offset;
    if (ace_patterns[step->token].constant)
        memcpy(&x[ops->rd], &ops[1], sizeof(uint64_t));
    else
        ace_execute(step->token, ops, x);
}

/* Costs are estimated host work units. Score the complete suffix, including
 * scalar escapes, to allow short overlapping matches to beat longer ones. */
static inline void ace_plan_build(ACEPlanCache *cache, ACEPlanEntry *entry) {
    ACEPlan *plan = &entry->plan;
    unsigned costs[ACE_PLAN_LIMIT + 1];
    ACEPlanStep choices[ACE_PLAN_LIMIT];
    unsigned n = plan->count;
    for (unsigned i = 0; i < n; ++i)
        plan->ops[i] = ace_normalize(entry->words[i]);
    costs[n] = 0;
    for (unsigned end = n; end; --end) {
        unsigned i = end - 1;
        choices[i] = (ACEPlanStep){0, (uint8_t)i, 1};
        costs[i] = ACE_SCALAR_COST + costs[end];
        if (!plan->ops[i].kind) continue;
        for (unsigned id = 1; id <= ACE_TOKEN_COUNT; ++id) {
            unsigned length = ace_match(id, plan->ops + i, n - i);
            if (!length || length > n - i) continue;
            unsigned token_cost = cache->learned_cost[id];
            if (!token_cost) token_cost = ace_patterns[id].cost;
            unsigned cost = token_cost + costs[i + length];
            if (cost < costs[i]) {
                costs[i] = cost;
                choices[i] = (ACEPlanStep){(uint16_t)id, (uint8_t)i, (uint8_t)length};
            }
        }
    }
    plan->step_count = 0;
    memset(plan->step_at, 0, n);
    for (unsigned i = 0; i < n; i += choices[i].length) {
        plan->steps[plan->step_count++] = choices[i];
        ace_plan_prepare_step(plan, plan->step_count - 1);
    }
    unsigned saving = n * ACE_SCALAR_COST - costs[0];
    /* Amortize matching, reconstruction and the expanded operand footprint.
     * Zero expected savings leaves the block permanently scalar until evicted. */
    unsigned investment = 32 + n * 4 + plan->step_count * 2;
    entry->threshold = saving ? ACE_WARMUP + (investment + saving - 1) / saving : 0;
    entry->compiled = true;
}

static inline const ACEPlan *ace_plan_lookup_words(ACEPlanCache *cache, const uint32_t *words,
                                                   unsigned count, uint32_t position) {
    if (!cache || !words || count < 2 || count > ACE_PLAN_LIMIT) return NULL;
    ++cache->lookups;
    uint32_t hash = ace_plan_hash(words, count);
    bool found;
    unsigned slot = ace_plan_way(cache, hash, words, count, &found);
    ACEPlanEntry *entry = &cache->entries[slot];
    if (!found) {
        unsigned probe = (hash ^ (hash >> 12)) % ACE_PROBATION_SLOTS;
        if (cache->probation[probe].hash != hash) {
            cache->probation[probe].hash = hash;
            cache->probation[probe].observations = 0;
        }
        if (++cache->probation[probe].observations < 4) {
            ++cache->admission_skips;
            return NULL;
        }
        cache->probation[probe].observations = 0;
        /* Invalidate all prior uses of this slot before reusing a generation. */
        if (++entry->generation == 0)
            memset(cache->hints, 0, sizeof(cache->hints));
        entry->hash = hash;
        entry->unmatched_samples = entry->scalar_count = entry->fused_count = 0;
        entry->scalar_total_ns = entry->fused_total_ns = 0;
        if (entry->plan.count) ++cache->evictions;
        /* Only reset bookkeeping. The count bounds every read of old payload. */
        entry->visits = entry->penalty = entry->samples = 0;
        entry->retired = entry->dispatches = 0;
        entry->active = entry->compiled = false;
        entry->threshold = ACE_WARMUP;
        entry->plan.count = (uint8_t)count;
        entry->plan.slot = (uint16_t)slot;
        memcpy(entry->words, words, count * sizeof(*words));
    }
    if (position) {
        cache->hints[position % ACE_TRACE_HINTS] = (ACETraceHint){
            position, (uint16_t)slot, entry->generation
        };
    }
    entry->last_used = cache->lookups;
    if (!entry->active) {
        if (!entry->threshold || ++entry->visits < entry->threshold) return NULL;
        if (!entry->compiled) {
            uint64_t start = ace_clock_ns();
            ace_plan_build(cache, entry);
            uint64_t end = ace_clock_ns();
            if (start && end >= start) cache->construction_ns += end - start;
            ++cache->constructions;
            if (!entry->threshold || entry->visits < entry->threshold) return NULL;
        }
        entry->active = true;
        ++cache->promotions;
    }
    ++cache->hits;
    return &entry->plan;
}

static inline const ACEPlan *ace_plan_lookup(ACEPlanCache *cache, const uint32_t *words,
                                              unsigned count) {
    return ace_plan_lookup_words(cache, words, count, 0);
}

/* Build the raw-word key only when the position hint misses. */
#if defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
static const ACEPlan *ace_plan_lookup_unhinted(ACEPlanCache *cache,
        const AVZNativeInstruction *instructions, unsigned count, uint32_t position) {
    uint32_t words[ACE_PLAN_LIMIT];
    for (unsigned i = 0; i < count; ++i) words[i] = instructions[i].raw;
    return ace_plan_lookup_words(cache, words, count, position);
}

static inline const ACEPlan *ace_plan_lookup_decoded(ACEPlanCache *cache,
        const AVZNativeInstruction *instructions, unsigned count, uint32_t position) {
    if (!cache || !instructions || count < 2 || count > ACE_PLAN_LIMIT) return NULL;
    if (position) {
        const ACETraceHint hint = cache->hints[position % ACE_TRACE_HINTS];
        if (hint.position == position) {
            ACEPlanEntry *entry = &cache->entries[hint.slot];
            /* A demoted or warming plan must still advance its admission
             * counter. Only permanently scalar entries are negative hits. */
            if (entry->generation == hint.generation && entry->plan.count == count &&
                (entry->active || (entry->compiled && !entry->threshold))) {
                entry->last_used = ++cache->lookups;
                if (!entry->active) {
                    ++cache->negative_hint_hits;
                    return NULL;
                }
                ++cache->hint_hits;
                ++cache->hits;
                return &entry->plan;
            }
        }
    }
    return ace_plan_lookup_unhinted(cache, instructions, count, position);
}

typedef struct {
    uint64_t begin;
    unsigned arm; /* 0 = no active plan, 1 = scalar reference, 2 = fused */
} ACEPlanTrial;

/* Sample before selection, including misses. Measure lookup alone on 1/256
 * of visits and entire blocks on a separate 1/128, so no intermediate
 * timer read is charged to fusion. The multiplicative stride avoids always
 * sampling the same position in a power-of-two loop. */
static inline const ACEPlan *ace_plan_sampled_lookup(ACEPlanCache *cache,
        const AVZNativeInstruction *instructions, unsigned count, uint32_t position,
        ACEPlanTrial *trial) {
    *trial = (ACEPlanTrial){0};
    if (count < 2 || count > ACE_PLAN_LIMIT) return NULL;
    uint32_t sample = (uint32_t)cache->lookups * UINT32_C(0x9e3779b9);
    uint64_t start = sample < (3u << 24) ? ace_clock_ns() : 0;
    const ACEPlan *plan = ace_plan_lookup_decoded(cache, instructions, count, position);
    if (!start) return plan;
    if (sample < (1u << 24)) {
        uint64_t end = ace_clock_ns();
        if (end < start || end - start > UINT64_C(1000000)) return plan;
        ++cache->lookup_samples;
        cache->lookup_ns += end - start;
        if (!plan) {
            ++cache->miss_samples;
            cache->miss_lookup_ns += end - start;
        }
        return plan;
    }
    if (plan) {
        const ACEPlanEntry *entry = &cache->entries[plan->slot];
        /* A non-ACE reference would not pay the lookup cost. Only the fused
         * measurement includes selection. Both execute the guest once. */
        trial->arm = entry->scalar_count <= entry->fused_count ? 1 : 2;
    }
    trial->begin = trial->arm == 1 ? ace_clock_ns() : start;
    return plan;
}

static inline void ace_plan_deactivate(ACEPlanCache *cache, ACEPlanEntry *entry) {
    if (entry->penalty < 8) ++entry->penalty;
    entry->visits = 0;
    entry->threshold = ACE_WARMUP << entry->penalty;
    entry->active = false;
    entry->scalar_count = entry->fused_count = 0;
    entry->scalar_total_ns = entry->fused_total_ns = 0;
    entry->samples = entry->retired = entry->dispatches = 0;
    ++cache->demotions;
}

static inline void ace_plan_observe_time(ACEPlanCache *cache, const ACEPlan *plan,
        unsigned trial, uint64_t elapsed, uint64_t relative_exit, bool trace) {
    if (!elapsed || elapsed > UINT64_C(1000000)) return;
    if (!plan) {
        ++cache->miss_block_samples;
        cache->miss_block_ns += elapsed;
        return;
    }
    ACEPlanEntry *entry = &cache->entries[plan->slot];
    if (!entry->active) return;
    /* A trace may replace ordinary execution after warmup. Discard an
     * unmatched window instead of leaving this plan permanently unmeasured. */
    if (!entry->scalar_count && !entry->fused_count) {
        entry->timing_exit = relative_exit;
        entry->timing_trace = trace;
    }
    if (entry->timing_exit != relative_exit || entry->timing_trace != trace) {
        if (++entry->unmatched_samples >= 16) {
            entry->scalar_count = entry->fused_count = entry->unmatched_samples = 0;
            entry->scalar_total_ns = entry->fused_total_ns = 0;
        }
        return;
    }
    entry->unmatched_samples = 0;
    if (trial == 1) {
        entry->scalar_total_ns += elapsed;
        ++entry->scalar_count;
        cache->scalar_ns += elapsed;
        ++cache->scalar_samples;
    } else {
        entry->fused_total_ns += elapsed;
        ++entry->fused_count;
        cache->fused_ns += elapsed;
        ++cache->fused_samples;
    }
    if (entry->scalar_count < 8 || entry->fused_count < 8) return;
    double scalar = (double)entry->scalar_total_ns / entry->scalar_count;
    double fused = (double)entry->fused_total_ns / entry->fused_count;
    /* A whole-block single token has an identifiable cost. Mixed plans still
     * train block selection, without attributing a cache miss to a random op. */
    if (plan->step_count == 1 && plan->steps[0].token) {
        unsigned token = plan->steps[0].token;
        double estimate = (fused / scalar) * ACE_SCALAR_COST * plan->count;
        unsigned measured = estimate >= 255.0 ? 255 : (unsigned)(estimate + 0.5);
        unsigned previous = cache->learned_cost[token];
        if (!previous) previous = ace_patterns[token].cost;
        cache->learned_cost[token] = (uint8_t)((previous + (measured ? measured : 1) + 1) / 2);
    }
    if (fused > 1.05 * scalar) {
        ++cache->timing_demotions;
        ace_plan_deactivate(cache, entry);
    }
    entry->scalar_count = entry->fused_count = 0;
    entry->scalar_total_ns = entry->fused_total_ns = 0;
}

/* Repeated budget exits or scalar escapes can erase the expected dispatch
 * savings. Back off exponentially and retry as workload boundaries change. */
static inline void ace_plan_feedback(ACEPlanCache *cache, const ACEPlan *plan,
                                      unsigned retired, unsigned dispatches) {
    if (!cache || !plan || plan->slot >= ACE_PLAN_SLOTS) return;
    ACEPlanEntry *entry = &cache->entries[plan->slot];
    if (&entry->plan != plan || !entry->active) return;
    entry->retired += retired;
    entry->dispatches += dispatches;
    if (++entry->samples < 32) return;
    if (entry->retired <= entry->dispatches + entry->samples / 2) {
        ace_plan_deactivate(cache, entry);
    } else if (entry->penalty) {
        --entry->penalty;
    }
    entry->samples = entry->retired = entry->dispatches = 0;
}

#include "ace_plan_store.h"
#endif
