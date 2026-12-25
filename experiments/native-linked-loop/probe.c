/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

typedef struct Block Block;
struct Block {
    void (*handler)(void);
    uint64_t count;
    const uint64_t *version;
    uint64_t snapshot;
    Block *taken;
    Block *fallthrough;
};
typedef struct {
    uint64_t x0, x3, retired;
    uint32_t nzcv;
} State;
_Static_assert(offsetof(Block, taken) == 32, "assembly layout");
_Static_assert(offsetof(State, nzcv) == 24, "assembly layout");
extern void avz_probe_add_b(void), avz_probe_add_subs_bne(void);
extern const Block *avz_probe_linked(const Block *, State *, uint64_t,
                                     const uint64_t *, uint64_t);

int main(void) {
    uint64_t version[4] = {1, 1, 1, 1};
    uint64_t interrupt = 5;
    // The harness models the exact ADD/B and ADD/SUBS/B.NE blocks from
    // the four-page benchmark. C retains the terminating SVC.
    struct Page { Block block; unsigned char padding[4096 - sizeof(Block)]; };
    _Static_assert(sizeof(struct Page) == 4096, "page stride");
    _Alignas(4096) struct Page pages[4] = {0};
    Block *b[4];
    for (unsigned i = 0; i < 4; ++i)
        b[i] = &pages[i].block;
    for (unsigned i = 0; i < 4; ++i)
        *b[i] = (Block){i == 3 ? avz_probe_add_subs_bne : avz_probe_add_b,
                        i == 3 ? 3 : 2, &version[i], 1, b[(i + 1) % 4], NULL};

    State interrupted = {.x3 = 1};
    assert(avz_probe_linked(b[0], &interrupted, 9, &interrupt, 4) == b[0]);
    assert(interrupted.retired == 0);
    version[2] = 2;
    State stale = {.x3 = 1};
    assert(avz_probe_linked(b[0], &stale, 9, &interrupt, 5) == b[2]);
    assert(stale.x0 == 2 && stale.retired == 4);
    version[2] = 1;
    State short_budget = {.x3 = 1};
    assert(avz_probe_linked(b[0], &short_budget, 8, &interrupt, 5) == b[3]);
    assert(short_budget.x0 == 3 && short_budget.retired == 6);

    for (int sample = 0; sample < 5; ++sample) {
        State state = {.x3 = 1500000};
        const Block *block = b[0];
        uint64_t retired = 0;
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        do {
            block = avz_probe_linked(block, &state, 4096, &interrupt, 5);
            retired += state.retired;
        } while (block);
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        assert(retired == 13500000 && state.x0 == 6000000 &&
               state.x3 == 0 && state.nzcv == 0x60000000);
        printf("sample %d: %.6f s, %llu retired before SVC\n", sample,
               (double)elapsed / 1e9, (unsigned long long)retired);
    }
}
