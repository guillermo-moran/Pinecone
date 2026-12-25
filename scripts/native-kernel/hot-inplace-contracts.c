/* SPDX-License-Identifier: GPL-2.0-or-later */
#define main compact_core_main
#include "compact-core-harness.c"
#undef main
#include "ARM64VizBlockStorage.h"
#include "ARM64VizHotStreamAPI.h"
#include "ARM64VizNativeGuard.h"

static int identity_mapping(void *opaque, uint64_t address, uint64_t physical) {
    (void)opaque;
    return address == physical;
}

static void check_state(const State *actual, const State *expected) {
    CHECK(!memcmp(actual->x, expected->x, sizeof(actual->x)));
    CHECK(!memcmp(actual->low, expected->low, sizeof(actual->low)));
    CHECK(!memcmp(actual->high, expected->high, sizeof(actual->high)));
    CHECK(actual->pc == expected->pc && actual->sp == expected->sp);
    CHECK(actual->pstate == expected->pstate && actual->halted == expected->halted);
    CHECK(actual->fpcr == expected->fpcr && actual->fpsr == expected->fpsr);
}

int main(void) {
    Fixture engines[2];
    AVZNativeBlockKey key = {.pc=BASE};
    uint64_t mapping = 1, interrupt = 0, version = 1, revocation = 0;
    AVZNativeGuardWindow guard = {
        .mapping_token=&mapping, .mapping_snapshot=1,
        .execution_interrupt_token=&interrupt, .source_version_token=&version,
        .source_version_snapshot=1, .pc_low=BASE, .pc_high=BASE+4096-64,
        .enabled=1, .revocation_token=&revocation,
    };
    for (unsigned mode = 0; mode < 2; ++mode) {
        init(&engines[mode]);
        CHECK(avz_native_block_cache_enable_exact_payloads(engines[mode].cache));
        avz_native_block_cache_set_mapping_validator(engines[mode].cache, identity_mapping, NULL);
        avz_native_execution_context_set_hot_stream_disabled(engines[mode].cpu, !mode);
    }

    unsigned checked = 0;
    /* Register 31 is the SP/XZR control for the general-register bank. */
    for (unsigned reg = 0; reg < 32; ++reg) {
        for (unsigned width = 0; width < 2; ++width) {
            for (unsigned variant = 0; variant < 4; ++variant) {
                for (unsigned shift = 0; shift < 2; ++shift) {
                    const uint32_t arithmetic = UINT32_C(0x11000400) |
                        width << 31 | variant << 29 | shift << 22 | reg << 5 | reg;
                    /* SUBS/B.NE and ADD/B select the terminal fusion. */
                    const uint32_t branch = variant == 3 ? UINT32_C(0x54ffffe1) : UINT32_C(0x17ffffff);
                    for (unsigned mode = 0; mode < 2; ++mode) {
                        program(&engines[mode], arithmetic, branch);
                        engines[mode].words[2] = UINT32_C(0x17fffffe);
                    }
                    const uint64_t initial_values[] = {UINT64_MAX, UINT64_C(1) << (shift ? 12 : 0)};
                    const unsigned budgets[] = {16, 1, 2, 3, 4, 7};
                    for (unsigned value = 0; value < 2; ++value) {
                        State seed = initial(BASE);
                        if (reg == 31) seed.sp = initial_values[value];
                        else seed.x[reg] = initial_values[value];
                        for (size_t i = 0; i < sizeof(budgets)/sizeof(*budgets); ++i) {
                            State output[2];
                            AVZNativeChainResult result[2];
                            for (unsigned mode = 0; mode < 2; ++mode) {
                                Fixture *f = &engines[mode];
                                load(f, &seed, 1);
                                avz_native_execution_context_enable_resident_dispatch(f->cpu, f->cache, &key);
                                avz_native_execution_context_bind_guard_window(f->cpu, &guard);
                                result[mode] = run(f, budgets[i]);
                                output[mode] = store(f);
                                CHECK(result[mode].steps == budgets[i]);
                            }
                            CHECK(result[0].status == result[1].status && result[0].blocks == result[1].blocks);
                            check_state(&output[1], &output[0]);
                            ++checked;
                        }
                    }
                }
            }
        }
    }
    const AVZNativeHotStreamStats hot = avz_native_execution_context_hot_stream_stats(engines[1].cpu);
    CHECK(hot.prepared > 0 && hot.linked_blocks > 0);
    for (unsigned mode = 0; mode < 2; ++mode) destroy(&engines[mode]);
    printf("PASS in-place arithmetic and fixed-offset branch fusions: %u exact-state and budget cases\n", checked);
    return 0;
}
