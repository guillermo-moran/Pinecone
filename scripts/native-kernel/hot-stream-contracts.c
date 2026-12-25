/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Differential qualification of the private linked prepared handler stream. */
#define main retained_compact_main
#include "compact-core-harness.c"
#undef main
#include "ARM64VizHotStreamAPI.h"
#include "ARM64VizNativeGuard.h"
#include "ARM64VizBlockStorage.h"
#include <pthread.h>
#include <sched.h>
#include <time.h>

typedef struct {
    Fixture f;
    uint64_t a, b, c;
    uint32_t add;
    unsigned mutation;
    int guarded_mode;
    int single_block;
    int store_progress;
    size_t ring_blocks;
    uint64_t first_checkpoint_steps, first_checkpoint_pc;
} LinkedFixture;

static int linked_fetch(void *opaque, uint64_t pc, uint64_t *physical,
                        uint32_t *word) {
    LinkedFixture *q = opaque;
    *physical = pc;
    if (q->ring_blocks) {
        const uint64_t offset = pc - q->a;
        if (offset >= q->ring_blocks * 8 || (offset & 3)) return 0;
        if (!(offset & 4)) *word = !offset&&q->store_progress
            ? 0xf9000020 : 0x91000400; /* STR X0,[X1] or ADD X0,X0,#1 */
        else if (offset + 4 == q->ring_blocks * 8)
            *word = 0x14000000 | ((uint32_t)(0 - offset / 4) & 0x3ffffff);
        else *word = 0x14000001; /* B to the following block */
        return 1;
    }
    if (pc == q->a) *word = 0xb1000400; /* ADDS X0,X0,#1 */
    else if (q->store_progress && pc == q->b) *word = 0xf9000020; /* STR X0,[X1] */
    else if (q->store_progress && pc == q->b + 4) *word = 0x140003ff; /* B C */
    else if (pc == q->b) *word = q->single_block ? 0x17ffffff : 0x14000400; /* B C */
    else if (pc == q->c) *word = q->add;
    else if (pc == q->c + 4) *word = 0xf9400023; /* LDR X3,[X1] */
    else if (pc == q->c + 8) *word = 0x17fffbfd; /* B A */
    else return 0;
    return 1;
}

static uint64_t linked_checkpoint(void *opaque, uint64_t steps, uint64_t blocks,
                                 uint64_t total, uint64_t pc, uint64_t flags,
                                 uint64_t remaining) {
    LinkedFixture *q = opaque;
    uint64_t result;
    if (q->guarded_mode) {
        q->f.checkpoints++;
        q->f.checkpoint_steps = total;
        if (q->f.checkpoints == 1) {
            q->first_checkpoint_steps = total;
            q->first_checkpoint_pc = pc;
        }
        result = q->f.stop ? 0 : remaining;
    } else {
        result = checkpoint(&q->f, steps, blocks, total, pc, flags, remaining);
    }
    if (q->f.checkpoints == 1) {
        if (q->mutation == 1) {
            q->add = 0xb1001c00; /* ADDS X0,X0,#7 */
            avz_native_block_cache_invalidate_physical_range(q->f.cache, q->c, 12);
        } else if (q->mutation == 2) {
            avz_native_block_cache_clear(q->f.cache);
        } else if (q->mutation == 3) {
            q->f.stop = 1;
            result = 0; /* A pending interrupt must prevent linked continuation. */
        } else if (q->mutation == 4) {
            avz_native_execution_context_set_cache_preserving_callbacks(q->f.cpu, 0);
        }
    }
    return result;
}

static AVZNativeChainResult linked_run(LinkedFixture *q, uint64_t budget,
                                      uint64_t blocks) {
    AVZNativeBlockKey key = {.pc=avz_native_execution_context_pc(q->f.cpu)};
    return avz_native_execution_context_run_cached_chain_checkpointed(
        q->f.cpu, q->f.cache, &key, budget, budget, blocks, 1,
        linked_checkpoint, q, linked_fetch, q,
        avz_native_sparse_ram_read, avz_native_sparse_ram_write, can_access,
        NULL, NULL, NULL, NULL, NULL, NULL, NULL, &q->f.ram);
}

static int linked_mapping_current(void *opaque, uint64_t virtual_address,
                                  uint64_t physical_address) {
    (void)opaque;
    return virtual_address == physical_address;
}

static void linked_init(LinkedFixture *q, int disabled, uint64_t displacement) {
    memset(q, 0, sizeof(*q));
    init(&q->f);
    CHECK(avz_native_block_cache_enable_exact_payloads(q->f.cache));
    avz_native_block_cache_set_mapping_validator(q->f.cache, linked_mapping_current, q);
    q->a = BASE + 4092 + displacement;
    q->b = q->a + 4;
    q->c = q->b + 4096;
    q->add = 0xb1000800;
    memset(q->f.page, 0x88, 4096);
    avz_native_execution_context_set_hot_stream_disabled(q->f.cpu, disabled);
}

static State linked_seed(const LinkedFixture *q) {
    State s = initial(q->a);
    s.x[0] = UINT64_MAX;
    s.x[1] = DATA;
    s.x[3] = 0xdedededededededeULL;
    return s;
}

typedef struct {
    const uint64_t *progress;
    uint64_t *leaf;
    uint64_t *revocation;
    uint32_t *request;
    uint8_t *stop;
    uint8_t done;
} SliceRevocation;

enum { REVOCATION_STRIDE = 1u << 16 };
typedef enum {
    SLICE_INTERRUPT,
    SLICE_CODE,
    SLICE_AGGREGATE_CODE,
    SLICE_AGGREGATE_UNRELATED,
    SLICE_AGGREGATE_REQUEST,
    SLICE_AGGREGATE_STOP,
} SliceEvent;

static void *revoke_after_progress(void *opaque) {
    SliceRevocation *event = opaque;
    while (!__atomic_load_n(&event->done, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(event->progress, __ATOMIC_RELAXED) >= 1024) {
            if (event->revocation)
                __atomic_add_fetch(event->revocation, REVOCATION_STRIDE + 1, __ATOMIC_ACQ_REL);
            if (event->leaf) __atomic_add_fetch(event->leaf, 1, __ATOMIC_RELEASE);
            if (event->request) __atomic_add_fetch(event->request, 1, __ATOMIC_RELEASE);
            if (event->stop) __atomic_store_n(event->stop, 1, __ATOMIC_RELEASE);
            if (event->revocation) __atomic_sub_fetch(event->revocation, 1, __ATOMIC_RELEASE);
            break;
        }
        sched_yield();
    }
    return NULL;
}

static void check_slice_revocation(SliceEvent kind) {
    LinkedFixture q;
    linked_init(&q, 0, 0);
    q.guarded_mode = q.store_progress = 1;
    q.a = BASE; q.b = BASE + 4; q.c = BASE + 4100;
    uint64_t mapping = 1, interrupt = 0, version_a = 1, version_c = 1;
    uint64_t revocation = 0;
    uint32_t request = 0;
    uint8_t stop = 0;
    AVZNativeSourceProof pages[AVZ_NATIVE_GUARD_PROOF_COUNT] = {0};
    pages[avz_native_guard_proof_index(q.c)] = (AVZNativeSourceProof){
        .page=q.c >> 12, .lease=1, .version_token=&version_c, .version=1
    };
    AVZNativeGuardWindow window = {
        .mapping_token=&mapping, .mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,
        .source_version_token=&version_a, .source_version_snapshot=1,
        .pc_low=q.a, .pc_high=q.a+4096-64, .enabled=1,
        .page_proofs=pages, .proof_lease=1,
        .revocation_token=kind >= SLICE_AGGREGATE_CODE ? &revocation : NULL,
        .request_token=kind == SLICE_AGGREGATE_REQUEST ? &request : NULL,
        .stop_token=kind == SLICE_AGGREGATE_STOP ? &stop : NULL,
    };
    State seed = linked_seed(&q);
    seed.x[0] = 0;
    AVZNativeBlockKey key = {.pc=q.a};
    avz_native_execution_context_enable_resident_dispatch(q.f.cpu, q.f.cache, &key);
    for (unsigned i = 0; i < 3; i++) {
        load(&q.f, &seed, 1);
        avz_native_execution_context_bind_guard_window(q.f.cpu, &window);
        CHECK(linked_run(&q, 600, 129).steps == 387);
    }

    load(&q.f, &seed, 1);
    avz_native_execution_context_bind_guard_window(q.f.cpu, &window);
    uint64_t *progress = (uint64_t *)q.f.page;
    __atomic_store_n(progress, 0, __ATOMIC_RELAXED);
    SliceRevocation event = {
        .progress=progress,
        .leaf=kind == SLICE_INTERRUPT ? &interrupt :
            (kind == SLICE_CODE || kind == SLICE_AGGREGATE_CODE ? &version_c : NULL),
        .revocation=kind == SLICE_AGGREGATE_CODE || kind == SLICE_AGGREGATE_UNRELATED ? &revocation : NULL,
        .request=kind == SLICE_AGGREGATE_REQUEST ? &request : NULL,
        .stop=kind == SLICE_AGGREGATE_STOP ? &stop : NULL,
    };
    pthread_t writer;
    CHECK(pthread_create(&writer, NULL, revoke_after_progress, &event) == 0);
    /* An unrelated publication revokes the running proof, but its checkpoint
     * may revalidate unchanged code and finish the exact original budget. */
    const int resume = kind == SLICE_AGGREGATE_UNRELATED;
    q.mutation = resume ? 0 : 3;
    const uint64_t before = avz_native_execution_context_hot_stream_stats(q.f.cpu).linked_blocks;
    const uint64_t admitted = avz_native_execution_context_hot_revocable_slices(q.f.cpu);
    const uint64_t budget = 12000000;
    AVZNativeChainResult result = linked_run(&q, budget, budget);
    __atomic_store_n(&event.done, 1, __ATOMIC_RELEASE);
    CHECK(pthread_join(writer, NULL) == 0);
    CHECK(resume ? q.f.checkpoints >= 1 : q.f.checkpoints == 1);
    CHECK(q.first_checkpoint_steps >= 2049 && q.first_checkpoint_steps < budget && q.first_checkpoint_steps % 3 == 0);
    CHECK(q.first_checkpoint_pc == (q.first_checkpoint_steps % 6 ? q.c : q.a));
    CHECK(resume ? result.steps == budget : result.steps == q.first_checkpoint_steps);
    CHECK(avz_native_execution_context_hot_stream_stats(q.f.cpu).linked_blocks - before >= 128);
    const uint64_t new_slices = avz_native_execution_context_hot_revocable_slices(q.f.cpu) - admitted;
    CHECK(kind >= SLICE_AGGREGATE_CODE ? new_slices > 0 : new_slices == 0);
    State actual = store(&q.f);
    CHECK(actual.pc == (result.steps % 6 ? q.c : q.a));
    CHECK(kind != SLICE_CODE || actual.pc == q.c);
    CHECK(actual.x[0] == result.steps / 6 * 3 + (result.steps % 6 != 0));

    if (kind == SLICE_AGGREGATE_CODE) {
        /* A newly quiet epoch cannot bless links resolved from the old page
         * version. The first source block can execute, the stale target can't. */
        CHECK(revocation == REVOCATION_STRIDE && version_c == 2);
        load(&q.f, &seed, 1);
        avz_native_execution_context_bind_guard_window(q.f.cpu, &window);
        result = linked_run(&q, 100, 100);
        actual = store(&q.f);
        CHECK(result.steps == 3 && actual.pc == q.c && actual.x[0] == 1);
        CHECK(actual.x[3] == seed.x[3] && q.f.checkpoints == 1);
    }
    if (resume) {
        /* A writer interval, reserved marker, and disabled token must each
         * refuse inline links even when the individual proofs still match. */
        CHECK(revocation == REVOCATION_STRIDE);
        q.mutation = 3;
        const uint64_t unavailable[] = {
            2 * REVOCATION_STRIDE + 1, AVZ_NATIVE_REVOCATION_UNBOUND, UINT64_MAX,
        };
        for (size_t i = 0; i < sizeof(unavailable) / sizeof(*unavailable); ++i) {
            revocation = unavailable[i];
            load(&q.f, &seed, 1);
            avz_native_execution_context_bind_guard_window(q.f.cpu, &window);
            const uint64_t linked = avz_native_execution_context_hot_stream_stats(q.f.cpu).linked_blocks;
            const uint64_t entered = avz_native_execution_context_hot_revocable_slices(q.f.cpu);
            result = linked_run(&q, 100, 100);
            actual = store(&q.f);
            CHECK(result.steps == 0 || result.steps == 3);
            CHECK(actual.pc == (result.steps ? q.c : q.a) && actual.x[0] == (result.steps ? 1u : 0u));
            CHECK(actual.x[3] == seed.x[3] && q.f.checkpoints == 1);
            CHECK(avz_native_execution_context_hot_stream_stats(q.f.cpu).linked_blocks == linked);
            CHECK(avz_native_execution_context_hot_revocable_slices(q.f.cpu) == entered);
        }
    }
    destroy(&q.f);
}

static void check_binding_capacity(unsigned blocks, int aggregate) {
    LinkedFixture q;
    linked_init(&q, 0, 0);
    q.a = BASE;
    q.ring_blocks = blocks;
    uint64_t revocation = 0;
    q.guarded_mode = 1;
    uint64_t mapping = 1, interrupt = 0, version = 1;
    AVZNativeGuardWindow window = {
        .revocation_token=aggregate ? &revocation : NULL,
        .mapping_token=&mapping, .mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,
        .source_version_token=&version, .source_version_snapshot=1,
        .pc_low=BASE, .pc_high=BASE+4096-64, .enabled=1
    };
    State seed = linked_seed(&q);
    seed.x[0] = 0;
    AVZNativeBlockKey key = {.pc=q.a};
    avz_native_execution_context_enable_resident_dispatch(q.f.cpu, q.f.cache, &key);
    for (unsigned i = 0; i < 2; i++) {
        load(&q.f, &seed, 1);
        avz_native_execution_context_bind_guard_window(q.f.cpu, &window);
        const uint64_t before = avz_native_execution_context_hot_stream_stats(q.f.cpu).linked_blocks;
        CHECK(linked_run(&q, 2*q.ring_blocks*5, 5*q.ring_blocks+1).steps == 2*q.ring_blocks*5);
        State actual = store(&q.f);
        CHECK(actual.pc == q.a && actual.x[0] == q.ring_blocks*5);
        if (i) CHECK(avz_native_execution_context_hot_stream_stats(q.f.cpu).linked_blocks - before >= 4*q.ring_blocks);
    }

    /* Rebind to a different proof while the old token still matches. */
    uint64_t replacement = 2;
    window.source_version_token = &replacement;
    /* The replacement proof fails even with the original aggregate stamp. */
    q.mutation = 3;
    seed.pc = q.a + 8*(q.ring_blocks-2);
    load(&q.f, &seed, 1);
    avz_native_execution_context_bind_guard_window(q.f.cpu, &window);
    CHECK(linked_run(&q, 100, 100).steps == 2);
    CHECK(store(&q.f).pc == seed.pc+8 && q.f.checkpoints == 1);
    destroy(&q.f);
    puts("PASS resolved link binding capacity and revoked lease reuse");
}

static void compare_result(AVZNativeChainResult a, AVZNativeChainResult b,
                           const State *sa, const State *sb) {
    CHECK(a.status == b.status && a.steps == b.steps && a.blocks == b.blocks);
    CHECK(!memcmp(sa, sb, sizeof(*sa)));
}

typedef struct {
    const uint64_t *stamp;
    uint64_t snapshot, cutoff;
} LinkedRunRevocation;

static uint64_t stop_on_linked_run_revocation(void *opaque,uint64_t steps,uint64_t blocks,
    uint64_t total,uint64_t pc,uint64_t flags,uint64_t remaining) {
    LinkedRunRevocation *event=opaque;
    (void)steps;(void)blocks;(void)pc;(void)flags;
    if(__atomic_load_n(event->stamp,__ATOMIC_ACQUIRE)==event->snapshot)return remaining;
    event->cutoff=total;
    return 0;
}

static void check_warm_run_revocation(void) {
    LinkedFixture q[2];
    uint64_t mapping=1,interrupt=0,version=1,stamp=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,.execution_interrupt_token=&interrupt,
        .source_version_token=&version,.source_version_snapshot=1,
        .pc_low=BASE,.pc_high=BASE+4096-64,.enabled=1,.revocation_token=&stamp,
    };
    const AVZNativeBlockKey key={.pc=BASE};
    for(unsigned mode=0;mode<2;mode++){
        linked_init(&q[mode],!mode,0);
        q[mode].a=BASE;
        q[mode].ring_blocks=10;
        q[mode].guarded_mode=q[mode].store_progress=1;
        avz_native_execution_context_enable_resident_dispatch(q[mode].f.cpu,q[mode].f.cache,&key);
    }
    State seed=linked_seed(&q[1]);seed.x[0]=0;
    load(&q[1].f,&seed,1);
    avz_native_execution_context_bind_guard_window(q[1].f.cpu,&window);
    CHECK(linked_run(&q[1],2048,2048).steps==2048);

    load(&q[1].f,&seed,1);
    avz_native_execution_context_bind_guard_window(q[1].f.cpu,&window);
    uint64_t *progress=(uint64_t *)q[1].f.page;
    __atomic_store_n(progress,0,__ATOMIC_RELAXED);
    SliceRevocation writer={.progress=progress,.leaf=&version,.revocation=&stamp};
    LinkedRunRevocation event={.stamp=&stamp,.snapshot=stamp};
    const uint64_t budget=12000000;
    const uint64_t linked=avz_native_execution_context_hot_stream_stats(q[1].f.cpu).linked_blocks;
    pthread_t thread;
    CHECK(pthread_create(&thread,NULL,revoke_after_progress,&writer)==0);
    AVZNativeChainResult result=avz_native_execution_context_run_cached_chain_checkpointed(
        q[1].f.cpu,q[1].f.cache,&key,budget,budget,budget,1,
        stop_on_linked_run_revocation,&event,linked_fetch,&q[1],
        avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
        NULL,NULL,NULL,NULL,NULL,NULL,NULL,&q[1].f.ram);
    __atomic_store_n(&writer.done,1,__ATOMIC_RELEASE);
    CHECK(pthread_join(thread,NULL)==0);
    CHECK(result.steps==event.cutoff&&result.steps>2048&&result.steps<budget);
    CHECK(avz_native_execution_context_hot_stream_stats(q[1].f.cpu).linked_blocks-linked>128);
    CHECK(version==2&&stamp==REVOCATION_STRIDE);
    State actual=store(&q[1].f);
    load(&q[0].f,&seed,1);
    CHECK(linked_run(&q[0],result.steps,result.steps).steps==result.steps);
    State expected=store(&q[0].f);
    CHECK(!memcmp(&actual,&expected,sizeof(actual)));
    CHECK(!memcmp(q[0].f.page,q[1].f.page,8));
    for(unsigned mode=0;mode<2;mode++)destroy(&q[mode].f);
    puts("PASS active revocation during a repeated linked ADD and branch run");
}

static void check_warm_slice_budgets(void) {
    LinkedFixture q[2];
    uint64_t mapping = 1, interrupt = 0, version = 1, revocation = 0;
    AVZNativeGuardWindow window = {
        .mapping_token=&mapping, .mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,
        .source_version_token=&version, .source_version_snapshot=1,
        .pc_low=BASE, .pc_high=BASE+4096-64, .enabled=1,
        .revocation_token=&revocation,
    };
    for (unsigned mode = 0; mode < 2; mode++) {
        linked_init(&q[mode], !mode, 0);
        q[mode].a = BASE;
        q[mode].ring_blocks = 10;
        q[mode].guarded_mode = 1;
        AVZNativeBlockKey key = {.pc=BASE};
        avz_native_execution_context_enable_resident_dispatch(q[mode].f.cpu, q[mode].f.cache, &key);
        State seed = linked_seed(&q[mode]);
        load(&q[mode].f, &seed, 1);
        avz_native_execution_context_bind_guard_window(q[mode].f.cpu, &window);
        CHECK(linked_run(&q[mode], 2048, 2048).steps == 2048);
    }
    const unsigned last = 64 * AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS + 16;
    for (unsigned budget = last - 32; budget <= last; budget++) {
        State out[2];
        AVZNativeChainResult result[2];
        for (unsigned mode = 0; mode < 2; mode++) {
            State seed = linked_seed(&q[mode]);
            load(&q[mode].f, &seed, 1);
            avz_native_execution_context_bind_guard_window(q[mode].f.cpu, &window);
            result[mode] = linked_run(&q[mode], budget, budget);
            out[mode] = store(&q[mode].f);
        }
        CHECK(result[1].steps == budget);
        compare_result(result[0], result[1], &out[0], &out[1]);
    }
    CHECK(avz_native_execution_context_hot_revocable_slices(q[1].f.cpu) != 0);
    for (unsigned mode = 0; mode < 2; mode++) destroy(&q[mode].f);
    puts("PASS exact retirement across warm guarded-slice budget boundaries");
}

static void check_alternating_successors(void) {
    static const uint32_t words[] = {
        0xb1000400, /* ADDS X0,X0,#1 */
        0x36000060, /* TBZ X0,#0,even */
        0x91001cc6, /* ADD X6,X6,#7 */
        0x14000002, /* B call */
        0x91002ce7, /* even: ADD X7,X7,#11 */
        0x94000002, /* call: BL sub */
        0x17fffffa, /* B start */
        0x91000529, /* sub: ADD X9,X9,#1 */
        0xd65f03c0, /* RET */
    };
    Fixture f[2];
    uint64_t mapping = 1, interrupt = 0, version = 1, revocation = 0;
    AVZNativeGuardWindow window = {
        .mapping_token=&mapping, .mapping_snapshot=1, .execution_interrupt_token=&interrupt,
        .source_version_token=&version, .source_version_snapshot=1,
        .pc_low=BASE, .pc_high=BASE+4096-64, .enabled=1, .revocation_token=&revocation,
    };
    State seed = initial(BASE);
    seed.x[0] = seed.x[6] = seed.x[7] = seed.x[9] = 0;
    for (unsigned mode = 0; mode < 2; mode++) {
        init(&f[mode]);
        CHECK(avz_native_block_cache_enable_exact_payloads(f[mode].cache));
        avz_native_block_cache_set_mapping_validator(f[mode].cache, linked_mapping_current, NULL);
        memcpy(f[mode].words, words, sizeof(words));
        avz_native_execution_context_set_hot_stream_disabled(f[mode].cpu, !mode);
    }
    /* Warm both destinations of a single TBZ site, then compare the CPU state
     * at every instruction budget across two taken/not-taken pairs. */
    for (unsigned trial = 0; trial <= 30; trial++) {
        const uint64_t budget = trial ? trial : 300;
        State out[2];
        AVZNativeChainResult result[2];
        for (unsigned mode = 0; mode < 2; mode++) {
            load(&f[mode], &seed, 1);
            avz_native_execution_context_bind_guard_window(f[mode].cpu, &window);
            result[mode] = run(&f[mode], budget);
            out[mode] = store(&f[mode]);
        }
        compare_result(result[0], result[1], &out[0], &out[1]);
        CHECK(result[1].steps == budget);
        if (!trial)
            CHECK(out[1].pc == BASE && out[1].x[6] == 140 && out[1].x[7] == 220 &&
                  out[1].x[9] == 40 && out[1].x[30] == BASE+24);
    }
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks > 100);
    for (unsigned mode = 0; mode < 2; mode++) destroy(&f[mode]);
    puts("PASS alternating direct branch targets, BL/RET and exact instruction prefixes");
}

static void check_prepared_conditions(void) {
    const uint32_t words[] = {
        0x9a890103, /* CSEL X3,X8,X9,EQ */
        0xfa470800, /* CCMP X0,#7,#0,EQ */
        0x9a890104, /* CSEL X4,X8,X9,EQ */
        0x54000040, /* B.EQ skips the next ADD */
        0x910004a5, 0x910004c6, 0x17fffffa
    };
    Fixture f[2];
    for (unsigned prepared = 0; prepared < 2; prepared++) {
        init(&f[prepared]);
        CHECK(avz_native_block_cache_enable_exact_payloads(f[prepared].cache));
        avz_native_block_cache_set_mapping_validator(f[prepared].cache, linked_mapping_current, NULL);
        memcpy(f[prepared].words, words, sizeof(words));
        avz_native_execution_context_set_hot_stream_disabled(f[prepared].cpu, !prepared);
    }
    for (unsigned equal = 0; equal < 2; equal++) {
        for (unsigned budget = 1; budget <= 18; budget++) {
            State seed = initial(BASE), out[2];
            seed.pstate = equal ? UINT64_C(0x40000000) : 0;
            seed.x[0] = 7; seed.x[8] = 31; seed.x[9] = 97;
            AVZNativeChainResult result[2];
            for (unsigned prepared = 0; prepared < 2; prepared++) {
                load(&f[prepared], &seed, 1);
                result[prepared] = run(&f[prepared], budget);
                out[prepared] = store(&f[prepared]);
            }
            compare_result(result[0], result[1], &out[0], &out[1]);
            CHECK(result[1].steps == budget);
            CHECK(out[1].x[3] == (equal ? 31 : 97));
            if (budget == 4) CHECK(out[1].pc == BASE + (equal ? 20 : 16));
        }
    }
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).prepared > 0);
    for (unsigned prepared = 0; prepared < 2; prepared++) destroy(&f[prepared]);
    puts("PASS prepared CSEL, CCMP and conditional branch with exact budgets");
}

static void check_carry_flag_prefixes(void) {
    for (unsigned width = 0; width < 2; width++) {
        for (unsigned subtract = 0; subtract < 2; subtract++) {
            const uint32_t words[] = {
                0x3a1f0084U | (width << 31) | (subtract << 30), /* ADCS/SBCS X4/W4, X4/W4, XZR/WZR */
                0xf1000400, /* SUBS X0,X0,#1 overwrites NZCV */
                0x17fffffe  /* B to the first instruction */
            };
            Fixture f[2];
            for (unsigned mode = 0; mode < 2; mode++) {
                init(&f[mode]);
                CHECK(avz_native_block_cache_enable_exact_payloads(f[mode].cache));
                memcpy(f[mode].words, words, sizeof(words));
                avz_native_execution_context_set_hot_stream_disabled(f[mode].cpu, !mode);
            }
            for (unsigned carry = 0; carry < 2; carry++) {
                State seed = initial(BASE);
                seed.pstate = (uint64_t)carry << 29;
                seed.x[0] = 0;
                seed.x[4] = width ? UINT64_MAX : UINT32_MAX;
                for (unsigned budget = 1; budget <= 11; budget++) {
                    State out[2];
                    AVZNativeChainResult result[2];
                    for (unsigned mode = 0; mode < 2; mode++) {
                        load(&f[mode], &seed, 1);
                        result[mode] = run(&f[mode], budget);
                        out[mode] = store(&f[mode]);
                    }
                    compare_result(result[0], result[1], &out[0], &out[1]);
                    CHECK(result[1].steps == budget);
                }
            }
            CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).prepared > 0);
            for (unsigned mode = 0; mode < 2; mode++) destroy(&f[mode]);
        }
    }
    puts("PASS prepared ADC/SBC with overwritten flags and exact prefixes");
}

static void check_reservation(Fixture *f, int reserved) {
    State state = {0};
    uint64_t address = UINT64_MAX, generation = UINT64_MAX;
    uint8_t size = UINT8_MAX, valid = UINT8_MAX;
    avz_native_execution_context_store_with_exclusive_generation(
        f->cpu, state.x, NULL, NULL, &state.sp, &state.pc, &state.pstate,
        NULL, NULL, &address, &generation, &size, &valid, &state.halted);
    CHECK(address == (reserved ? DATA : 0) && generation == (reserved ? 19 : 0));
    CHECK(size == (reserved ? 8 : 0) && valid == reserved);
}

static int observe_store_reservation(void *opaque, uint32_t raw, uint64_t pc,
                                     uint64_t flags, uint64_t sp, uint64_t *value) {
    check_reservation(owner(opaque), 0);
    return read_system(opaque, raw, pc, flags, sp, value);
}

static void check_store_reservation_boundary(void) {
    Fixture f;
    init(&f);
    CHECK(avz_native_block_cache_enable_exact_payloads(f.cache));
    avz_native_execution_context_set_hot_stream_disabled(f.cpu, 0);
    f.words[0] = 0xf9000020; /* STR X0,[X1] */
    f.words[1] = 0xd53bd043; /* MRS X3,TPIDR_EL0 invokes an observer */
    f.words[2] = 0x17fffffe;
    State seed = initial(BASE);
    seed.x[0] = 44;
    seed.x[1] = DATA;
    for (unsigned fault = 0; fault < 2; fault++) {
        avz_native_execution_context_load_with_exclusive_generation(
            f.cpu, seed.x, seed.low, seed.high, seed.sp, seed.pc, seed.pstate,
            seed.fpcr, seed.fpsr, DATA, 19, 8, 1, seed.halted);
        avz_native_execution_context_set_cache_preserving_callbacks(f.cpu, 1);
        avz_native_execution_context_set_local_el0_registers(f.cpu, 1);
        avz_native_sparse_ram_begin(&f.ram, 0);
        avz_native_execution_context_bind_sparse_ram(f.cpu, &f.ram);
        f.checkpoints = f.checkpoint_steps = f.checkpoint_blocks = f.stop = f.observe = 0;
        f.deny = fault;
        if (!fault) CHECK(avz_native_sparse_ram_write(&f.ram, DATA, 8, 0));
        f.expected_pc = fault ? BASE : BASE+4;
        f.expected_flags = seed.pstate;
        f.observe = 1;
        AVZNativeBlockKey key = {.pc=BASE};
        const AVZNativeChainResult result = avz_native_execution_context_run_cached_chain_checkpointed(
            f.cpu, f.cache, &key, 2, 2, 2, 1, checkpoint, &f, fetch, &f,
            avz_native_sparse_ram_read, avz_native_sparse_ram_write, can_access, NULL,
            observe_store_reservation, NULL, NULL, NULL, synchronous, NULL, &f.ram);
        CHECK(result.steps == (fault ? 0 : 2));
        CHECK(store(&f).pc == (fault ? BASE : BASE+8));
        check_reservation(&f, fault);
        uint64_t memory;
        memcpy(&memory, f.page, sizeof memory);
        CHECK(memory == 44);
    }
    CHECK(avz_native_execution_context_hot_stream_stats(f.cpu).prepared > 0);
    destroy(&f);
    puts("PASS store reservation state at observer, exact exit and fault");
}

typedef struct {
    Fixture *fixture;
    uint64_t *revocation, stamp, cut;
} ReturnRevocation;

static uint64_t stop_on_return_revocation(void *opaque, uint64_t steps, uint64_t blocks,
                                          uint64_t total, uint64_t pc, uint64_t flags,
                                          uint64_t remaining) {
    ReturnRevocation *event = opaque;
    (void)steps; (void)blocks; (void)pc; (void)flags;
    if (__atomic_load_n(event->revocation, __ATOMIC_ACQUIRE) == event->stamp)
        return remaining;
    event->cut = total;
    event->fixture->words[3] = 0x91001929; /* Replace the second return destination with ADD #6. */
    avz_native_block_cache_invalidate_physical_range(event->fixture->cache, BASE+12, 4);
    return 0;
}

static void check_live_return_revocation(Fixture f[2], const State *seed, AVZNativeGuardWindow *window,
                                         uint64_t *revocation, uint64_t *version) {
    load(&f[1], seed, 1);
    avz_native_execution_context_bind_guard_window(f[1].cpu, window);
    uint64_t *progress = (uint64_t *)f[1].page;
    __atomic_store_n(progress, 0, __ATOMIC_RELAXED);
    SliceRevocation writer_event = {.progress=progress, .leaf=version, .revocation=revocation};
    ReturnRevocation checkpoint_event = {.fixture=&f[1], .revocation=revocation, .stamp=*revocation};
    const uint64_t linked = avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks;
    const uint64_t refills = avz_native_execution_context_hot_return_refills(f[1].cpu);
    pthread_t writer;
    CHECK(pthread_create(&writer, NULL, revoke_after_progress, &writer_event) == 0);

    const uint64_t budget = 12000000;
    const AVZNativeBlockKey key = {.pc=BASE};
    AVZNativeChainResult result = avz_native_execution_context_run_cached_chain_checkpointed(
        f[1].cpu, f[1].cache, &key, budget, budget, budget, 1,
        stop_on_return_revocation, &checkpoint_event, fetch, &f[1],
        avz_native_sparse_ram_read, avz_native_sparse_ram_write, can_access,
        NULL, NULL, NULL, NULL, NULL, NULL, NULL, &f[1].ram);
    __atomic_store_n(&writer_event.done, 1, __ATOMIC_RELEASE);
    CHECK(pthread_join(writer, NULL) == 0);
    CHECK(*version == window->source_version_snapshot + 1);
    CHECK(result.steps == checkpoint_event.cut && result.steps >= 1024 && result.steps < budget);
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks - linked >= 128);
    const uint64_t new_refills = avz_native_execution_context_hot_return_refills(f[1].cpu) - refills;
    CHECK(new_refills <= 2);

    /* The stopped state is exactly the prefix of the code before publication.
     * The next run below installs the new page proof and checks new code. */
    const State actual = store(&f[1]);
    load(&f[0], seed, 1);
    const AVZNativeChainResult checked = run(&f[0], result.steps);
    const State expected = store(&f[0]);
    CHECK(checked.steps == result.steps && checked.blocks == result.blocks);
    CHECK(!memcmp(&actual, &expected, sizeof(actual)));
}

static void check_return_prediction(void) {
    const uint32_t words[] = {
        0x9400000b, /* BL callee */
        0x91000529, /* ADD X9,X9,#1 */
        0xd63f0160, /* BLR X11 */
        0x91000929, /* ADD X9,X9,#2 */
        0x94000007, /* BL callee */
        0x91001129, /* ADD X9,X9,#4 */
        0xd63f0160, /* BLR X11 */
        0x91002129, /* ADD X9,X9,#8 */
        0x94000003, /* BL callee */
        0x91004129, /* ADD X9,X9,#16 */
        0x17fffff6, /* B start */
        0x9100054a, /* callee: ADD X10,X10,#1 */
        0xf900018a, /* STR X10,[X12] */
        0xd65f03c0, /* RET X30 */
    };
    const unsigned loops = 32, steps_per_loop = 26;
    Fixture f[2];
    uint64_t mapping = 1, interrupt = 0, version = 1, revocation = 0;
    AVZNativeGuardWindow window = {
        .mapping_token=&mapping, .mapping_snapshot=1, .execution_interrupt_token=&interrupt,
        .source_version_token=&version, .source_version_snapshot=1,
        .pc_low=BASE, .pc_high=BASE+4096-64, .enabled=1, .revocation_token=&revocation,
    };
    AVZNativeBlockKey entry = {.pc=BASE};
    State seed = initial(BASE);
    seed.x[9] = seed.x[10] = 0;
    seed.x[11] = BASE + 44;
    seed.x[12] = DATA;
    for (unsigned mode = 0; mode < 2; mode++) {
        init(&f[mode]);
        CHECK(avz_native_block_cache_enable_exact_payloads(f[mode].cache));
        avz_native_block_cache_set_mapping_validator(f[mode].cache, linked_mapping_current, NULL);
        memcpy(f[mode].words, words, sizeof(words));
        avz_native_execution_context_set_hot_stream_disabled(f[mode].cpu, !mode);
        avz_native_execution_context_enable_resident_dispatch(f[mode].cpu, f[mode].cache, &entry);
        /* Make all five architectural destinations resident and let the site
         * learn its ordinary links before measuring refill reuse. */
        for (unsigned offset = 4; offset <= 36; offset += 8) {
            State warm = seed;
            warm.pc += offset;
            load(&f[mode], &warm, 1);
            avz_native_execution_context_bind_guard_window(f[mode].cpu, &window);
            CHECK(run(&f[mode], 1).steps == 1);
        }
        load(&f[mode], &seed, 1);
        avz_native_execution_context_bind_guard_window(f[mode].cpu, &window);
        CHECK(run(&f[mode], 4*steps_per_loop).steps == 4*steps_per_loop);
    }
    for (unsigned test = 0; test < 3; test++) {
        if (test != 0) {
            unsigned word_index = test == 1 ? 3 : 13;
            uint32_t replacement = test == 1 ? 0x91001929 : 0xd61f03c0; /* ADD #6 or BR X30 */
            for (unsigned mode = 0; mode < 2; mode++) {
                f[mode].words[word_index] = replacement;
                avz_native_block_cache_invalidate_physical_range(f[mode].cache, BASE+4*word_index, 4);
            }
            window.source_version_snapshot = ++version;
            revocation += UINT64_C(0x10000);
        }
        const uint64_t before = avz_native_execution_context_hot_return_refills(f[1].cpu);
        State out[2];
        AVZNativeChainResult result[2];
        for (unsigned mode = 0; mode < 2; mode++) {
            load(&f[mode], &seed, 1);
            avz_native_execution_context_bind_guard_window(f[mode].cpu, &window);
            result[mode] = run(&f[mode], steps_per_loop*loops);
            out[mode] = store(&f[mode]);
        }
        compare_result(result[0], result[1], &out[0], &out[1]);
        CHECK(result[1].steps == steps_per_loop*loops && out[1].pc == BASE);
        CHECK(out[1].x[9] == (test ? 35 : 31)*loops && out[1].x[10] == 5*loops);
        CHECK(out[1].x[30] == BASE+36);
        const uint64_t after = avz_native_execution_context_hot_return_refills(f[1].cpu);
        if (test == 0) {
            /* Five destinations exceed both site cells. Warm call records
             * should carry the other return links through the loops. */
            CHECK(after-before <= 2);
            check_live_return_revocation(f, &seed, &window, &revocation, &version);
        }
        if (test == 2) CHECK(after == before); /* BR through LR is still an ordinary indirect branch. */
    }
    for (unsigned mode = 0; mode < 2; mode++) destroy(&f[mode]);
    puts("PASS five return targets, bounded RET refills, live code revocation and BR through LR");
}

static void init_prepared_pair(Fixture f[2], const uint32_t *words, size_t count) {
    for (unsigned mode=0; mode<2; mode++) {
        init(&f[mode]);
        CHECK(avz_native_block_cache_enable_exact_payloads(f[mode].cache));
        avz_native_block_cache_set_mapping_validator(f[mode].cache, linked_mapping_current, NULL);
        memcpy(f[mode].words,words,count*sizeof(*words));
        avz_native_execution_context_set_hot_stream_disabled(f[mode].cpu,!mode);
        memset(f[mode].page,0,4096);
    }
}

static uint64_t nested_checkpoint(void *opaque,uint64_t steps,uint64_t blocks,
    uint64_t total,uint64_t pc,uint64_t flags,uint64_t remaining) {
    Fixture *f=opaque;
    (void)blocks;(void)pc;(void)flags;
    /* Guarded dispatch can account for intervening instructions internally. */
    CHECK(total>=f->checkpoint_steps+steps);
    f->checkpoint_steps=total;
    return f->stop?0:remaining;
}

static void check_nested_call_continuations(void) {
    static const uint32_t words[] = {
        0xd10043ff, /* SUB SP,SP,#16 */
        0x94000003, /* BL outer */
        0x910043ff, /* ADD SP,SP,#16 */
        0x14000000, /* B . */
        0xaa1e03f3, /* outer: MOV X19,X30 */
        0x94000005, /* BL inner */
        0xaa1303fe, /* MOV X30,X19 */
        0xd65f03c0, /* RET */
        0xd503201f, 0xd503201f,
        0xf9400187, /* inner: LDR X7,[X12] */
        0x910004a5, /* ADD X5,X5,#1 */
        0xd65f03c0, /* RET */
    };
    static const unsigned normal_pc[]={4,16,20,40,44,48,24,28,8,12,12};
    static const unsigned redirected_pc[]={4,16,20,40,44,48,8,12,12,12,12};
    uint64_t mapping=1, interrupt=0, version=1, revocation=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,
        .source_version_token=&version,.source_version_snapshot=1,
        .pc_low=BASE,.pc_high=BASE+4096-64,.enabled=1,.revocation_token=&revocation,
    };
    const AVZNativeBlockKey entry={.pc=BASE};
    const uint64_t saved=UINT64_C(0x123456789abcdef0);
    State seed=initial(BASE);
    seed.sp=DATA+64;
    seed.x[5]=17;
    seed.x[11]=BASE+40;
    seed.x[12]=DATA;
    seed.x[20]=BASE+8;
    for(unsigned scenario=0;scenario<4;scenario++){
        Fixture f[2];
        init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
        for(unsigned mode=0;mode<2;mode++){
            avz_native_execution_context_enable_resident_dispatch(f[mode].cpu,f[mode].cache,&entry);
            if(scenario==2)f[mode].words[5]=0xd63f0160; /* BLR X11 */
            if(scenario==3)f[mode].words[11]=0xaa1403fe; /* MOV X30,X20 */
            memcpy(f[mode].page,&saved,sizeof(saved));
        }
        const int cold=scenario==1||scenario==2;
        for(unsigned budget=11;budget>0;budget--){
            AVZNativeChainResult result[2]; State states[2];
            for(unsigned mode=0;mode<2;mode++){
                Fixture *q=&f[mode];
                load(q,&seed,1);
                avz_native_execution_context_bind_guard_window(q->cpu,&window);
                uint64_t ignored;
                if(!cold)CHECK(avz_native_sparse_ram_read(&q->ram,DATA,8,&ignored));
                q->observe=cold;
                q->observed=0;
                q->expected_pc=BASE+40;
                q->expected_flags=seed.pstate;
                result[mode]=avz_native_execution_context_run_cached_chain_checkpointed(
                    q->cpu,q->cache,&entry,budget,budget,budget,1,nested_checkpoint,q,fetch,q,
                    avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
                    NULL,read_system,NULL,NULL,NULL,synchronous,NULL,&q->ram);
                states[mode]=store(q);
                if(cold&&budget>=5)CHECK(q->observed>0);
            }
            compare_result(result[0],result[1],&states[0],&states[1]);
            const unsigned *pcs=scenario==3?redirected_pc:normal_pc;
            CHECK(result[1].steps==budget&&states[1].pc==BASE+pcs[budget-1]);
            CHECK(states[1].x[7]==(budget>=5?saved:seed.x[7]));
            CHECK(states[1].sp==(budget>=(scenario==3?8:10)?seed.sp:seed.sp-16));
        }
        for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    }
    puts("PASS nested BL and BLR, cold observers, modified LR and exact call prefixes");
}

static void check_warm_add_ret_link(void) {
    static const uint32_t words[]={
        0x94000004, /* BL leaf */
        0xf1000463, /* SUBS X3,X3,#1 */
        0x54ffffc1, /* B.NE start */
        0x14000000, /* B . */
        0x910013c0, /* ADD X0,X30,#4 */
        0xd65f03c0, /* RET */
    };
    Fixture f[2];
    init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
    const AVZNativeBlockKey key={.pc=BASE};
    uint64_t mapping=1,interrupt=0,version=1,stamp=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,.execution_interrupt_snapshot=0,
        .source_version_token=&version,.source_version_snapshot=1,
        .pc_low=BASE,.pc_high=BASE+4096-64,.enabled=1,.revocation_token=&stamp,
    };
    State seed=initial(BASE),out[2];
    seed.x[3]=128;
    AVZNativeChainResult result[2];
    for(unsigned mode=0;mode<2;mode++){
        Fixture *q=&f[mode];
        avz_native_execution_context_enable_resident_dispatch(q->cpu,q->cache,&key);
        load(q,&seed,1);
        avz_native_execution_context_bind_guard_window(q->cpu,&window);
        result[mode]=avz_native_execution_context_run_cached_chain_checkpointed(
            q->cpu,q->cache,&key,640,640,640,1,nested_checkpoint,q,fetch,q,
            avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
            NULL,NULL,NULL,NULL,NULL,NULL,NULL,&q->ram);
        out[mode]=store(q);
    }
    compare_result(result[0],result[1],&out[0],&out[1]);
    CHECK(result[1].steps==640&&out[1].pc==BASE+12&&out[1].x[3]==0);
    CHECK(out[1].x[0]==BASE+8&&out[1].x[30]==BASE+4);
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks>256);
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS warm ADD/RET leaf reads architectural link register");
}

static void check_add_ret_target(void) {
    static const uint32_t words[]={
        0x94000004, /* BL callee */
        0xd2800120, /* MOV X0,#9, skipped by the return */
        0x91000400, /* ADD X0,X0,#1 */
        0x14000000, /* B . */
        0x910013de, /* ADD X30,X30,#4 */
        0xd65f03c0, /* RET */
    };
    static const unsigned pcs[]={16,20,8,12,12};
    Fixture f[2];
    init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
    State seed=initial(BASE);
    seed.x[0]=0;
    for(unsigned budget=5;budget>0;budget--){
        AVZNativeChainResult result[2];
        State out[2];
        for(unsigned mode=0;mode<2;mode++){
            load(&f[mode],&seed,1);
            result[mode]=run(&f[mode],budget);
            out[mode]=store(&f[mode]);
        }
        compare_result(result[0],result[1],&out[0],&out[1]);
        CHECK(result[1].steps==budget&&out[1].pc==BASE+pcs[budget-1]);
        CHECK(out[1].x[30]==BASE+(budget==1?4:8));
        CHECK(out[1].x[0]==(budget>=4));
    }
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS ADD/RET modified target and exact prefixes");
}

static void check_guarded_add_countdown(void) {
    static const uint32_t words[]={
        0x91000400,0x14000001, /* ADD X0,X0,#1; B next */
        0x91400400,0x14000001, /* ADD X0,X0,#1,LSL #12; B next */
        0x91000c00,0x14000001, /* ADD X0,X0,#3; B next */
        0x91001000,0xf1000463,0x54ffff01, /* ADD #4; SUBS X3,X3,#1; B.NE */
        0x14000000,
    };
    Fixture f[2];
    init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
    const AVZNativeBlockKey key={.pc=BASE};
    uint64_t mapping=1,interrupt=0,version=1,stamp=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,.source_version_token=&version,
        .source_version_snapshot=1,.pc_low=BASE,.pc_high=BASE+4096-64,
        .enabled=1,.revocation_token=&stamp,
    };
    State seed=initial(BASE);
    seed.x[0]=0;
    seed.x[3]=128;
    for(unsigned mode=0;mode<2;mode++)
        avz_native_execution_context_enable_resident_dispatch(f[mode].cpu,f[mode].cache,&key);
    for(unsigned cut=0;cut<9;cut++){
        const uint64_t budget=128*9-cut;
        State out[2];
        AVZNativeChainResult result[2];
        for(unsigned mode=0;mode<2;mode++){
            Fixture *q=&f[mode];
            load(q,&seed,1);
            avz_native_execution_context_bind_guard_window(q->cpu,&window);
            result[mode]=avz_native_execution_context_run_cached_chain_checkpointed(
                q->cpu,q->cache,&key,budget,budget,budget,1,nested_checkpoint,q,fetch,q,
                avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
                NULL,NULL,NULL,NULL,NULL,NULL,NULL,&q->ram);
            out[mode]=store(q);
        }
        compare_result(result[0],result[1],&out[0],&out[1]);
        CHECK(result[1].steps==budget);
        if(!cut){
            CHECK(out[1].pc==BASE+36&&out[1].x[0]==128*4104);
            CHECK(out[1].x[3]==0&&out[1].pstate==0x60000000);
        }
    }
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks>256);
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS guarded ADD countdown immediates, flags and exact prefixes");
}

static void check_linked_add_operands(void) {
    static const uint32_t words[]={
        0x91000000,0x14000001, /* ADD X0,X0,#0; B next */
        0x917ffc00,0x14000001, /* ADD X0,X0,#0xfff,LSL #12; B next */
        0x91000421,0x14000001, /* ADD X1,X1,#1; B next */
        0x91000c00,0x17fffff9, /* ADD X0,X0,#3; B start */
    };
    Fixture f[2];
    init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
    const AVZNativeBlockKey entry={.pc=BASE};
    uint64_t mapping=1,interrupt=0,version=1,stamp=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,.execution_interrupt_token=&interrupt,
        .source_version_token=&version,.source_version_snapshot=1,
        .pc_low=BASE,.pc_high=BASE+4096-64,.enabled=1,.revocation_token=&stamp,
    };
    State seed=initial(BASE);
    seed.x[0]=seed.x[1]=0;
    State out[2];
    AVZNativeChainResult result[2];
    for(unsigned mode=0;mode<2;mode++){
        Fixture *q=&f[mode];
        avz_native_execution_context_enable_resident_dispatch(q->cpu,q->cache,&entry);
        load(q,&seed,1);
        avz_native_execution_context_bind_guard_window(q->cpu,&window);
        result[mode]=avz_native_execution_context_run_cached_chain_checkpointed(
            q->cpu,q->cache,&entry,1024,1024,1024,1,nested_checkpoint,q,fetch,q,
            avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
            NULL,NULL,NULL,NULL,NULL,NULL,NULL,&q->ram);
        out[mode]=store(q);
    }
    compare_result(result[0],result[1],&out[0],&out[1]);
    CHECK(result[1].steps==1024&&out[1].pc==BASE);
    CHECK(out[1].x[0]==128*(UINT64_C(0xfff000)+3)&&out[1].x[1]==128);
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks>256);
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS linked ADD zero and shifted immediates and register changes");
}

static int fetch_mixed_countdown(void *opaque,uint64_t pc,uint64_t *physical,uint32_t *word) {
    (void)opaque;
    static const uint32_t words[]={
        0x91000400,0xf9400025,0xf9000020,0x14000001,
        0x91000400,0xf9400025,0xf9000020,0x14000001,
        0x91000400,0xf9400025,0xf9000020,0x14000001,
        0x91000400,0xf9400025,0xf9000020,0xf1000463,0x54fffe01,
        0x14000000,
    };
    if(pc<BASE||pc-BASE>=sizeof(words)||(pc&3))return 0;
    *physical=pc;
    *word=words[(pc-BASE)/4];
    return 1;
}

static void check_guarded_mixed_countdown(void) {
    const uint32_t placeholder=0x14000000;
    Fixture f[2];
    init_prepared_pair(f,&placeholder,1);
    const AVZNativeBlockKey key={.pc=BASE};
    uint64_t mapping=1,interrupt=0,version=1,stamp=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,.source_version_token=&version,
        .source_version_snapshot=1,.pc_low=BASE,.pc_high=BASE+4096-64,
        .enabled=1,.revocation_token=&stamp,
    };
    State seed=initial(BASE);
    seed.x[0]=0;
    seed.x[1]=DATA;
    seed.x[3]=128;
    for(unsigned mode=0;mode<2;mode++)
        avz_native_execution_context_enable_resident_dispatch(f[mode].cpu,f[mode].cache,&key);
    for(unsigned cut=0;cut<17;cut++){
        const uint64_t budget=17*128-cut;
        State out[2];
        AVZNativeChainResult result[2];
        for(unsigned mode=0;mode<2;mode++){
            Fixture *q=&f[mode];
            load(q,&seed,1);
            avz_native_execution_context_bind_guard_window(q->cpu,&window);
            uint64_t ignored;
            CHECK(avz_native_sparse_ram_write(&q->ram,DATA,8,0));
            CHECK(avz_native_sparse_ram_read(&q->ram,DATA,8,&ignored));
            result[mode]=avz_native_execution_context_run_cached_chain_checkpointed(
                q->cpu,q->cache,&key,budget,budget,budget,1,nested_checkpoint,q,fetch_mixed_countdown,q,
                avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
                NULL,NULL,NULL,NULL,NULL,NULL,NULL,&q->ram);
            out[mode]=store(q);
        }
        compare_result(result[0],result[1],&out[0],&out[1]);
        CHECK(result[1].steps==budget&&!memcmp(f[0].page,f[1].page,4096));
        if(!cut){
            CHECK(out[1].pc==BASE+68&&out[1].x[0]==512&&out[1].x[5]==511);
            CHECK(out[1].x[3]==0&&out[1].pstate==0x60000000);
        }
    }
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks>256);
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS guarded mixed-memory countdown, aliased transfers and exact prefixes");
}

static void check_linked_mixed_operands(void) {
    static const uint32_t words[]={
        0x91000400,0xf9400025,0xf9000020,0x14000001,
        0x91000400,0xf9400025,0xf9000020,0x14000001,
        0x91000400,0xf9400026,0xf9000020,0x14000001,
        0x91000400,0xf9400825,0xf9000c20,0x17fffff1,
    };
    Fixture f[2];
    init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
    const AVZNativeBlockKey key={.pc=BASE};
    uint64_t mapping=1,interrupt=0,version=1,stamp=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,.execution_interrupt_token=&interrupt,
        .source_version_token=&version,.source_version_snapshot=1,
        .pc_low=BASE,.pc_high=BASE+4096-64,.enabled=1,.revocation_token=&stamp,
    };
    State seed=initial(BASE), out[2];
    seed.x[0]=0;
    seed.x[1]=DATA;
    AVZNativeChainResult result[2];
    for(unsigned mode=0;mode<2;mode++){
        Fixture *q=&f[mode];
        avz_native_execution_context_enable_resident_dispatch(q->cpu,q->cache,&key);
        load(q,&seed,1);
        avz_native_execution_context_bind_guard_window(q->cpu,&window);
        uint64_t ignored;
        CHECK(avz_native_sparse_ram_write(&q->ram,DATA,8,11));
        CHECK(avz_native_sparse_ram_write(&q->ram,DATA+16,8,22));
        CHECK(avz_native_sparse_ram_read(&q->ram,DATA,8,&ignored));
        result[mode]=avz_native_execution_context_run_cached_chain_checkpointed(
            q->cpu,q->cache,&key,1024,1024,1024,1,nested_checkpoint,q,fetch,q,
            avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
            NULL,NULL,NULL,NULL,NULL,NULL,NULL,&q->ram);
        out[mode]=store(q);
    }
    compare_result(result[0],result[1],&out[0],&out[1]);
    CHECK(!memcmp(f[0].page,f[1].page,4096));
    CHECK(result[1].steps==1024&&out[1].pc==BASE&&out[1].x[0]==256);
    CHECK(out[1].x[5]==22&&out[1].x[6]==254);
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks>128);
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS linked mixed-memory aliased loads and stores, address and register changes");
}

static void check_add_mixed_prefixes(void) {
    static const uint32_t words[]={0x91000400,0xf9400025,0xf9000420,0x14000001,0x14000000};
    Fixture f[2];
    init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
    for(unsigned denied=0;denied<2;denied++)for(unsigned budget=1;budget<=5;budget++){
        State seed=initial(BASE), out[2];
        seed.x[0]=41;
        seed.x[1]=DATA;
        AVZNativeChainResult result[2];
        for(unsigned mode=0;mode<2;mode++){
            Fixture *q=&f[mode];
            load(q,&seed,1);
            q->deny=denied;
            if(!denied){
                uint64_t ignored;
                CHECK(avz_native_sparse_ram_write(&q->ram,DATA+8,8,0));
                CHECK(avz_native_sparse_ram_read(&q->ram,DATA,8,&ignored));
            }
            result[mode]=run(q,budget);
            out[mode]=store(q);
        }
        compare_result(result[0],result[1],&out[0],&out[1]);
        CHECK(!memcmp(f[0].page,f[1].page,4096));
        CHECK(out[1].x[0]==42);
        CHECK(result[1].steps==(denied?1:budget));
    }
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS ADD and mixed memory prefixes and faults");
}

static void check_warm_frame_continuation(void) {
    static const uint32_t words[]={
        0xd10083ff,0x94000005,0xf1000463,0x54ffffa1,0x14000000,0xd503201f,
        0xa8c17bfd,0xf94007e7,0x910043ff,0xd65f03c0,
    };
    const AVZNativeBlockKey key={.pc=BASE};
    uint64_t mapping=1,interrupt=0,version=1,stamp=0;
    AVZNativeGuardWindow window={
        .mapping_token=&mapping,.mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,.source_version_token=&version,
        .source_version_snapshot=1,.pc_low=BASE,.pc_high=BASE+4096-64,
        .enabled=1,.revocation_token=&stamp,
    };
    State seed=initial(BASE);
    seed.sp=DATA+32;
    seed.x[3]=128;
    for(unsigned extra=0;extra<2;extra++){
        Fixture f[2];
        init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
        const unsigned cycle=7+extra;
        for(unsigned mode=0;mode<2;mode++){
            Fixture *q=&f[mode];
            if(!extra){
                q->words[7]=words[8]; /* ADD SP,SP,#16 */
                q->words[8]=words[9]; /* RET */
            }
            const uint64_t saved[]={0x11,BASE+8,0,0x22};
            memcpy(q->page,saved,sizeof(saved));
            avz_native_execution_context_enable_resident_dispatch(q->cpu,q->cache,&key);
        }
        for(unsigned cut=0;cut<cycle;cut++){
            const uint64_t budget=cycle*128-cut;
            State out[2];
            AVZNativeChainResult result[2];
            for(unsigned mode=0;mode<2;mode++){
                Fixture *q=&f[mode];
                load(q,&seed,1);
                avz_native_execution_context_bind_guard_window(q->cpu,&window);
                uint64_t ignored;
                CHECK(avz_native_sparse_ram_read(&q->ram,DATA,8,&ignored));
                result[mode]=avz_native_execution_context_run_cached_chain_checkpointed(
                    q->cpu,q->cache,&key,budget,budget,budget,1,nested_checkpoint,q,fetch,q,
                    avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,
                    NULL,NULL,NULL,NULL,NULL,NULL,NULL,&q->ram);
                out[mode]=store(q);
            }
            compare_result(result[0],result[1],&out[0],&out[1]);
            CHECK(result[1].steps==budget);
            if(!cut){
                CHECK(out[1].pc==BASE+16&&out[1].sp==seed.sp);
                CHECK(out[1].x[29]==0x11&&out[1].x[30]==BASE+8);
                CHECK(out[1].x[7]==(extra?UINT64_C(0x22):seed.x[7]));
            }
        }
        CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).linked_blocks>256);
        for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    }
    puts("PASS warm two- and three-register frame continuations and exact prefixes");
}

static void check_prepared_epilogue(void) {
    static const uint32_t words[] = {
        0xa8c17bfd, /* LDP X29,X30,[SP],#16 */
        0xf94007e7, /* LDR X7,[SP,#8] */
        0x910043ff, /* ADD SP,SP,#16 */
        0xd65f03c0, /* RET X30 */
        0x14000000, /* B . */
    };
    Fixture f[2];
    init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
    for (unsigned scenario=0; scenario<6; scenario++) {
        State seed=initial(BASE);
        const unsigned offset=scenario==2?4080:scenario==3?8:0;
        const uint64_t tag=scenario==4?UINT64_C(0xab00000000000000):0;
        seed.sp=(DATA+offset)|tag;
        const uint64_t saved[]={0xa1,BASE+16,0,0xb2};
        for(unsigned budget=1;budget<=5;budget++){
            AVZNativeChainResult result[2];State states[2];
            for(unsigned mode=0;mode<2;mode++){
                Fixture *q=&f[mode];
                memcpy(q->page+offset,saved,offset==4080?16:sizeof(saved));
                load(q,&seed,1);
                q->ram.tbi=tag!=0;
                q->deny=scenario==5;
                q->observe=scenario==1;
                q->observed=0;
                q->expected_pc=BASE;
                q->expected_flags=seed.pstate;
                uint64_t ignored;
                if(scenario!=1&&scenario!=5)CHECK(avz_native_sparse_ram_read(&q->ram,seed.sp,8,&ignored));
                const uint64_t handlers=avz_native_execution_context_hot_stream_stats(q->cpu).instruction_handlers;
                result[mode]=run(q,budget);
                states[mode]=store(q);
                if(mode&&scenario==1){
                    CHECK(q->observed>0);
                    CHECK(avz_native_execution_context_hot_stream_stats(q->cpu).instruction_handlers==handlers);
                }
            }
            compare_result(result[0],result[1],&states[0],&states[1]);
            const State *out=&states[1];
            if(scenario==5){
                CHECK(result[1].steps==0&&out->pc==BASE&&out->sp==seed.sp);
                CHECK(out->x[29]==seed.x[29]&&out->x[30]==seed.x[30]&&out->x[7]==seed.x[7]);
                continue;
            }
            CHECK(out->x[29]==saved[0]&&out->x[30]==saved[1]);
            if(scenario==2){
                CHECK(result[1].steps==1&&out->pc==BASE+4&&out->x[7]==seed.x[7]&&out->sp==seed.sp+16);
            }else{
                CHECK(result[1].steps==budget&&out->x[7]==(budget>1?saved[3]:seed.x[7]));
                CHECK(out->sp==seed.sp+(budget>2?32:16));
            }
        }
    }
    CHECK(avz_native_execution_context_hot_stream_stats(f[1].cpu).prepared>0);
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);

    static const uint32_t overlapping[] = {
        0xd503201f, /* NOP before the epilogue suffix */
        0xa9ff7bf3, /* LDP X19,X30,[SP,#-16]! */
        0xf85f83fe, /* LDUR X30,[SP,#-8] */
        0xf9400fff, /* LDR XZR,[SP,#24] */
        0xa9415bf5, /* LDP X21,X22,[SP,#16] */
        0x9100c3ff, /* ADD SP,SP,#48 */
        0xd65f03c0, /* RET X30 */
        0x14000000, /* B . */
    };
    init_prepared_pair(f,overlapping,sizeof(overlapping)/sizeof(*overlapping));
    const uint64_t saved[]={BASE+28,0xa1,BASE+4,0xb2,0xc3};
    State seed=initial(BASE);
    seed.sp=DATA+128;
    for(unsigned budget=1;budget<=8;budget++){
        AVZNativeChainResult result[2]; State states[2];
        for(unsigned mode=0;mode<2;mode++){
            Fixture *q=&f[mode];
            memcpy(q->page+104,saved,sizeof(saved));
            load(q,&seed,1);
            uint64_t ignored;
            CHECK(avz_native_sparse_ram_read(&q->ram,seed.sp,8,&ignored));
            result[mode]=run(q,budget);
            states[mode]=store(q);
            CHECK(result[mode].generic_dispatches==0);
        }
        compare_result(result[0],result[1],&states[0],&states[1]);
        const State *out=&states[1];
        CHECK(result[1].steps==budget);
        CHECK(out->pc==BASE+4*(budget<7?budget:7));
        CHECK(out->x[30]==(budget>=3?saved[0]:budget>=2?saved[2]:seed.x[30]));
        CHECK(out->x[19]==(budget>=2?saved[1]:seed.x[19]));
        CHECK(out->x[21]==(budget>=5?saved[3]:seed.x[21]));
        CHECK(out->x[22]==(budget>=5?saved[4]:seed.x[22]));
        CHECK(out->sp==(budget>=6?seed.sp+32:budget>=2?seed.sp-16:seed.sp));
    }
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS stack epilogues, exact prefixes, tagged/unaligned SP and cross-page fault state");
}

static void check_prepared_forwarding(void) {
    Fixture f[2];
    for(unsigned width=0;width<4;width++)for(unsigned flags=0;flags<4;flags++){
        const uint32_t words[]={
            0x11000443 | ((flags&1)<<31) | ((flags&2)<<29), /* ADD/SUB W/X3,W/X2,#1 */
            0x39000023 | (width<<30), /* STR W/X3,[X1] */
            0x14000000,
        };
        init_prepared_pair(f,words,sizeof(words)/sizeof(*words));
        /* The control stores the same value from an independent register,
         * which exercises the ordinary prepared store and its fault status. */
        avz_native_execution_context_set_hot_stream_disabled(f[0].cpu,0);
        f[0].words[1]=(f[0].words[1]&~31u)|4u;
        for(unsigned scenario=0;scenario<4;scenario++)for(unsigned budget=1;budget<=3;budget++){
            State seed=initial(BASE),out[2];
            seed.x[1]=scenario==3?DATA+4096:DATA;
            seed.x[2]=UINT64_C(0x0102030405060708);
            seed.x[4]=(flags&2)?seed.x[2]-1:seed.x[2]+1;
            if(!(flags&1))seed.x[4]=(uint32_t)seed.x[4];
            AVZNativeChainResult result[2];
            for(unsigned mode=0;mode<2;mode++){
                Fixture *q=&f[mode];
                memset(q->page,0,4096);
                load(q,&seed,1);
                q->deny=scenario==2;
                if(scenario==0)CHECK(avz_native_sparse_ram_write(&q->ram,DATA,1u<<width,0));
                q->observe=scenario>=2&&budget>1;
                q->expected_pc=BASE+4;q->expected_flags=seed.pstate;
                result[mode]=run(q,budget);
                out[mode]=store(q);
            }
            compare_result(result[0],result[1],&out[0],&out[1]);
            CHECK(!memcmp(f[0].page,f[1].page,4096));
            CHECK(result[1].steps==(scenario>=2?1:budget));
        }
        for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    }

    static const uint32_t logical[]={0x0ea01c00,0x2e201c00,0x2e601c00,0x2ea01c00,
                                     0x2ee01c00,0x0e201c00,0x0e601c00,0x0ee01c00};
    static const struct { unsigned dst,lhs,rhs; } consumers[]={
        {5,0,4},{5,3,0},{5,0,0},{0,3,4},{0,0,4},{0,3,0},{0,0,0},{5,3,4},{1,0,4},
    };
    const uint32_t empty[]={0x14000000};
    init_prepared_pair(f,empty,1);
    for(unsigned first=0;first<8;first++)for(unsigned second=0;second<8;second++)
    for(unsigned alias=0;alias<sizeof(consumers)/sizeof(*consumers);alias++)for(unsigned wide=0;wide<4;wide++){
        for(unsigned mode=0;mode<2;mode++){
            f[mode].words[0]=logical[first] | ((wide&1)<<30) | (1u<<5) | (2u<<16);
            f[mode].words[1]=logical[second] | ((wide&2)<<29) |
                (consumers[alias].lhs<<5) | (consumers[alias].rhs<<16) | consumers[alias].dst;
            f[mode].words[2]=0x14000000;
            avz_native_block_cache_invalidate_physical_range(f[mode].cache,BASE,12);
        }
        for(unsigned budget=1;budget<=3;budget++){
            const State seed=initial(BASE);
            State out[2]; AVZNativeChainResult result[2];
            for(unsigned mode=0;mode<2;mode++){
                load(&f[mode],&seed,1);
                const uint64_t handlers=avz_native_execution_context_hot_stream_stats(f[mode].cpu).instruction_handlers;
                result[mode]=run(&f[mode],budget);out[mode]=store(&f[mode]);
                CHECK(avz_native_execution_context_hot_stream_stats(f[mode].cpu).instruction_handlers==handlers);
                CHECK(result[mode].generic_dispatches==0);
            }
            compare_result(result[0],result[1],&out[0],&out[1]);
        }
    }
    for(unsigned mode=0;mode<2;mode++)destroy(&f[mode]);
    puts("PASS scalar store forwarding and SIMD operand forwarding, aliases, lanes, faults and prefixes");
}

static void check_cached_vector_pairs(void) {
    Fixture f;
    init(&f);
    CHECK(avz_native_block_cache_enable_exact_payloads(f.cache));
    avz_native_execution_context_set_hot_stream_disabled(f.cpu,0);
    State seed=initial(BASE);
    seed.x[1]=DATA;
    f.words[0]=0xad000420; /* STP Q0,Q1,[X1] */
    f.words[1]=0xad400c22; /* LDP Q2,Q3,[X1] */
    f.words[2]=0x14000000;
    load(&f,&seed,1);
    uint64_t scratch;
    CHECK(avz_native_sparse_ram_write64(&f.ram,DATA,0));
    CHECK(avz_native_sparse_ram_read64(&f.ram,DATA,&scratch));
    const AVZNativeChainResult r=run(&f,2);
    const State out=store(&f);
    CHECK(r.steps==2&&r.generic_dispatches==0&&out.pc==BASE+8);
    const AVZNativeHotStreamStats stats=avz_native_execution_context_hot_stream_stats(f.cpu);
    CHECK(stats.entries>0&&stats.instruction_handlers==0);
    for(unsigned i=0;i<2;i++)
        CHECK(out.low[i+2]==seed.low[i]&&out.high[i+2]==seed.high[i]);
    destroy(&f);
}

static uint8_t *translation_fill(void *opaque, uint64_t address, uint8_t width,
                                 uint8_t writing) {
    Fixture *f=opaque;
    (void)writing;
    f->observed++;
    return !f->deny && range_ok(address,width) ? f->page+(address-DATA) : NULL;
}

static void check_scalar_translation_refill(void) {
    Fixture f;
    init(&f);
    CHECK(avz_native_block_cache_enable_exact_payloads(f.cache));
    avz_native_execution_context_set_hot_stream_disabled(f.cpu,0);
    f.ram.fill=translation_fill;
    f.ram.fill_preserves_execution=1;
    f.observe=1;
    f.expected_pc=BASE+4;
    f.expected_flags=0x60000000;
    f.words[2]=0x14000000;
    const uint64_t source=UINT64_C(0xab9876543210fedc);
    const uint64_t previous=UINT64_C(0xcc554433221100ff);
    for(unsigned size=0;size<4;size++){
        const unsigned width=1u<<size;
        const uint64_t mask=UINT64_MAX>>(64-width*8);
        for(unsigned reading=0;reading<2;reading++){
            const uint32_t memory=0x39000023u|(size<<30)|(reading<<22);
            program(&f,0xb1000400,memory); /* ADDS X0,X0,#1, then transfer R3. */
            for(unsigned deny=0;deny<2;deny++){
                State seed=initial(BASE);
                seed.x[1]=UINT64_C(0xab00000000000000)|DATA;
                seed.x[3]=source;
                memcpy(f.page,&previous,sizeof previous);
                f.deny=deny;
                f.observed=0;
                load(&f,&seed,1);
                f.ram.tbi=1;
                const uint64_t before=avz_native_execution_context_hot_stream_stats(f.cpu).entries;
                const AVZNativeChainResult result=run(&f,2);
                const State out=store(&f);
                uint64_t data;
                memcpy(&data,f.page,sizeof data);
                CHECK(avz_native_execution_context_hot_stream_stats(f.cpu).entries>before);
                CHECK(result.steps==2-deny && out.pc==BASE+4*(2-deny));
                CHECK(out.x[0]==0 && out.pstate==f.expected_flags);
                CHECK(out.x[3]==(reading&&!deny ? previous&mask : source));
                CHECK(data==(reading||deny ? previous : (previous&~mask)|(source&mask)));
                /* A successful fill completes locally. A denied grant calls
                 * the observing fault handler once with the original PC. */
                CHECK(f.observed==1+deny && f.stop==(int)deny);
            }
        }
    }
    destroy(&f);
    puts("PASS lease-local scalar RAM refills and precise denied-access state");
}

/* Use the same checked two-instruction ring as the capacity tests. Exclude
 * initial decoding and report per-block samples without timing assertions. */
static void benchmark_bindings(void) {
    puts("ringBlocks,nsPerBlock");
    const unsigned sizes[] = {16, 64, 96, 160, 256, 320};
    for (unsigned k = 0; k < sizeof sizes/sizeof *sizes; ++k) {
        LinkedFixture q;
        linked_init(&q, 0, 0);
        q.a = BASE;
        q.ring_blocks = sizes[k];
        q.guarded_mode = 1;
        uint64_t mapping = 1, interrupt = 0, version = 1, revocation = 0;
        AVZNativeGuardWindow window = {
            .mapping_token=&mapping, .mapping_snapshot=1,
            .execution_interrupt_token=&interrupt,
            .source_version_token=&version, .source_version_snapshot=1,
            .revocation_token=&revocation,
            .pc_low=BASE, .pc_high=BASE+4096-64, .enabled=1
        };
        State seed = linked_seed(&q);
        seed.x[0] = 0;
        AVZNativeBlockKey key = {.pc=q.a};
        avz_native_execution_context_enable_resident_dispatch(q.f.cpu, q.f.cache, &key);
        size_t blocks = q.ring_blocks * (32768 / q.ring_blocks);
        for (unsigned i = 0; i < 121; i++) {
            load(&q.f, &seed, 1);
            avz_native_execution_context_bind_guard_window(q.f.cpu, &window);
            const uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            CHECK(linked_run(&q, 2*blocks, blocks+1).steps == 2*blocks);
            const uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
            State actual = store(&q.f);
            CHECK(actual.pc == q.a && actual.x[0] == blocks);
            if (i) printf("%zu,%.4f\n",q.ring_blocks, (double)elapsed / blocks);
        }
        destroy(&q.f);
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--benchmark-bindings")) {
        benchmark_bindings();
        return 0;
    }
    CHECK(argc == 1);
    check_cached_vector_pairs();
    check_scalar_translation_refill();
    check_prepared_conditions();
    check_carry_flag_prefixes();
    check_store_reservation_boundary();
    check_return_prediction();
    check_nested_call_continuations();
    check_add_ret_target();
    check_warm_add_ret_link();
    check_linked_add_operands();
    check_guarded_add_countdown();
    check_linked_mixed_operands();
    check_guarded_mixed_countdown();
    check_add_mixed_prefixes();
    check_prepared_epilogue();
    check_warm_frame_continuation();
    check_prepared_forwarding();
    check_warm_slice_budgets();
    check_warm_run_revocation();
    unsigned checked = 0;
    for (unsigned mutation = 0; mutation < 5; mutation++) {
        LinkedFixture q[2];
        for (unsigned mode = 0; mode < 2; mode++) {
            linked_init(&q[mode], !mode, 0);
            State seed = linked_seed(&q[mode]);
            load(&q[mode].f, &seed, 1);
            CHECK(linked_run(&q[mode], 100, 100).steps == 100);
        }
        for (unsigned budget = 1; budget <= 37; budget++) {
            for (unsigned blocks = 1; blocks <= 8; blocks++) {
                AVZNativeChainResult r[2]; State out[2];
                for (unsigned mode = 0; mode < 2; mode++) {
                    q[mode].add = 0xb1000800;
                    avz_native_block_cache_invalidate_physical_range(q[mode].f.cache, q[mode].c, 12);
                    q[mode].mutation = mutation;
                    State seed = linked_seed(&q[mode]);
                    load(&q[mode].f, &seed, 1);
                    r[mode] = linked_run(&q[mode], budget, blocks);
                    out[mode] = store(&q[mode].f);
                    CHECK(q[mode].f.checkpoint_steps == r[mode].steps);
                    CHECK(q[mode].f.checkpoint_blocks == r[mode].blocks);
                }
                compare_result(r[0], r[1], &out[0], &out[1]); checked++;
            }
        }
        for (unsigned mode = 0; mode < 2; mode++) destroy(&q[mode].f);
    }
    /* A denied load must leave its destination and all unrelated state intact. */
    LinkedFixture q[2]; State out[2]; AVZNativeChainResult r[2];
    for (unsigned mode = 0; mode < 2; mode++) {
        linked_init(&q[mode], !mode, 0);
        State seed = linked_seed(&q[mode]);
        load(&q[mode].f, &seed, 1);
        CHECK(linked_run(&q[mode], 100, 100).steps == 100);
        q[mode].f.deny = 1; q[mode].f.observe = 1;
        q[mode].f.expected_pc = q[mode].c + 4;
        q[mode].f.expected_flags = 0;
        load(&q[mode].f, &seed, 1);
        r[mode] = linked_run(&q[mode], 40, 40);
        out[mode] = store(&q[mode].f);
        CHECK(r[mode].steps == 3 && out[mode].pc == q[mode].c + 4);
        CHECK(out[mode].x[3] == seed.x[3] && q[mode].f.observed);
        AVZNativeHotStreamStats stats = avz_native_execution_context_hot_stream_stats(q[mode].f.cpu);
        if (mode) CHECK(stats.entries && stats.prepared);
        else CHECK(!stats.entries && !stats.prepared && !stats.linked_blocks);
    }
    compare_result(r[0], r[1], &out[0], &out[1]); checked++;
    for (unsigned mode = 0; mode < 2; mode++) destroy(&q[mode].f);
    /* More roots than the bounded owned-stream pool; old edges must never
     * dereference recycled records or adopt a new source serial. */
    LinkedFixture recycled[2];
    for (unsigned mode = 0; mode < 2; mode++)
        linked_init(&recycled[mode], !mode, 0);
    for (unsigned root = 0; root < 80; root++) {
        for (unsigned mode = 0; mode < 2; mode++) {
            LinkedFixture *t = &recycled[mode];
            t->a = BASE + 4092 + (uint64_t)root * 0x10000;
            t->b = t->a + 4; t->c = t->b + 4096;
            State seed = linked_seed(t);
            load(&t->f, &seed, 1);
            r[mode] = linked_run(t, 100, 100);
            out[mode] = store(&t->f);
        }
        compare_result(r[0], r[1], &out[0], &out[1]); checked++;
    }
    const uint64_t stable_prepared = avz_native_execution_context_hot_stream_stats(recycled[1].f.cpu).prepared;
    const uint64_t stable_decodes = avz_native_block_cache_statistics(recycled[1].f.cache).decodes;
    for (unsigned root = 0; root < 80; root++) {
        LinkedFixture *t = &recycled[1];
        t->a = BASE + 4092 + (uint64_t)root * 0x10000;
        t->b = t->a + 4; t->c = t->b + 4096;
        State reuse_seed = linked_seed(t);
        load(&t->f, &reuse_seed, 1);
        CHECK(linked_run(t, 100, 100).steps == 100);
    }
    CHECK(avz_native_execution_context_hot_stream_stats(recycled[1].f.cpu).prepared == stable_prepared);
    CHECK(avz_native_block_cache_statistics(recycled[1].f.cache).decodes == stable_decodes);
    const uint64_t translation_serial = avz_native_block_cache_reset_epoch(recycled[1].f.cache);
    avz_native_block_cache_invalidate_translation_mappings(recycled[1].f.cache);
    for (unsigned budget = 1; budget <= 37; budget++) {
        State reuse_seed = linked_seed(&recycled[1]);
        load(&recycled[1].f, &reuse_seed, 1);
        CHECK(linked_run(&recycled[1], budget, budget).steps == budget);
    }
    CHECK(avz_native_block_cache_reset_epoch(recycled[1].f.cache) == translation_serial);
    CHECK(avz_native_block_cache_statistics(recycled[1].f.cache).decodes == stable_decodes);
    CHECK(avz_native_execution_context_hot_stream_stats(recycled[1].f.cpu).prepared == stable_prepared);
    for (unsigned mode = 0; mode < 2; mode++) destroy(&recycled[mode].f);
    /* Only a genuine lease-protected native window may bypass callbacks.
     * Require the actual inline-linked counter, independently of old hints. */
    LinkedFixture guarded;
    linked_init(&guarded, 0, 0);
    guarded.guarded_mode = 1;
    guarded.single_block = 1;
    guarded.a = BASE; guarded.b = BASE + 4; guarded.c = BASE;
    uint64_t mapping = 1, interrupt = 0, version = 7;
    AVZNativeSourceProof pages[AVZ_NATIVE_GUARD_PROOF_COUNT] = {0};
    const uint64_t source_pages[] = {guarded.a >> 12, guarded.b >> 12,
                                     guarded.c >> 12};
    for (unsigned i = 0; i < 3; i++)
        pages[avz_native_guard_proof_index(source_pages[i] << 12)] =
            (AVZNativeSourceProof){.page=source_pages[i], .lease=17,
                                   .version_token=&version, .version=7};
    AVZNativeGuardWindow window = {
        .mapping_token=&mapping, .mapping_snapshot=1,
        .execution_interrupt_token=&interrupt,
        .source_version_token=&version, .source_version_snapshot=7,
        .pc_low=guarded.c, .pc_high=guarded.c+4096-64,
        .enabled=1, .page_proofs=pages, .proof_lease=17
    };
    State seed = linked_seed(&guarded);
    for (unsigned repeat = 0; repeat < 3; repeat++) {
        load(&guarded.f, &seed, 1);
        AVZNativeBlockKey key = {.pc=guarded.a};
        avz_native_execution_context_enable_resident_dispatch(
            guarded.f.cpu, guarded.f.cache, &key);
        avz_native_execution_context_bind_guard_window(guarded.f.cpu, &window);
        CHECK(linked_run(&guarded, 100, 100).steps == 100);
    }
    AVZNativeHotStreamStats hot =
        avz_native_execution_context_hot_stream_stats(guarded.f.cpu);
    CHECK(hot.entries && hot.prepared && hot.linked_blocks);
    /* The positive case must include a successor descriptor, not only a
     * self-loop. Both source pages have independent lease proofs. */
    guarded.single_block = 0;
    guarded.a = BASE; guarded.b = BASE + 4; guarded.c = BASE + 4100;
    window.pc_low = guarded.c; window.pc_high = BASE + 8192 - 64;
    pages[avz_native_guard_proof_index(BASE + 4096)] =
        (AVZNativeSourceProof){.page=(BASE+4096)>>12, .lease=17,
                               .version_token=&version, .version=7};
    avz_native_block_cache_clear(guarded.f.cache);
    seed = linked_seed(&guarded);
    uint64_t linked_before = hot.linked_blocks;
    for (unsigned repeat = 0; repeat < 3; repeat++) {
        load(&guarded.f, &seed, 1);
        AVZNativeBlockKey key = {.pc=guarded.a};
        avz_native_execution_context_enable_resident_dispatch(
            guarded.f.cpu, guarded.f.cache, &key);
        avz_native_execution_context_bind_guard_window(guarded.f.cpu, &window);
        CHECK(linked_run(&guarded, 100, 100).steps == 100);
    }
    hot = avz_native_execution_context_hot_stream_stats(guarded.f.cpu);
    CHECK(hot.linked_blocks > linked_before);
    /* Rebind the same window to a destination with an invalid proof. The
     * prior version token remains readable with the old matching value. */
    uint64_t replacement_version = version + 1;
    window.source_version_token = &replacement_version;
    guarded.mutation = 3;
    load(&guarded.f, &seed, 1);
    avz_native_execution_context_bind_guard_window(guarded.f.cpu, &window);
    AVZNativeChainResult rebound = linked_run(&guarded, 100, 100);
    CHECK(rebound.steps == 2 && store(&guarded.f).pc == guarded.c);
    CHECK(guarded.f.checkpoints == 1);
    window.source_version_token = &version;
    puts("PASS linked destination proof expires with the execution window");
    /* Interrupted lease cannot execute the cached successor. */
    interrupt++;
    guarded.mutation = 3;
    load(&guarded.f, &seed, 1);
    avz_native_execution_context_bind_guard_window(guarded.f.cpu, &window);
    AVZNativeChainResult interrupted = linked_run(&guarded, 100, 100);
    CHECK(interrupted.steps == 2 && store(&guarded.f).pc == guarded.c);
    printf("PASS actual prepared warm links=%" PRIu64 " (self-loop and cross-page successor)\n", hot.linked_blocks);
    destroy(&guarded.f); checked++;
    for (SliceEvent kind = SLICE_INTERRUPT; kind <= SLICE_AGGREGATE_STOP; ++kind)
        check_slice_revocation(kind);
    check_alternating_successors();
    for (int aggregate = 0; aggregate <= 1; ++aggregate) {
        check_binding_capacity(96, aggregate);
        check_binding_capacity(256, aggregate);
        check_binding_capacity(320, aggregate);
    }
    puts("PASS bounded prepared slices: legacy and aggregate revocation, active writer, sentinels, stale proof and optional request/stop");
    printf("PASS linked prepared streams: %u exact-state budget, cross-page, publication, clear, interrupt and fault cases\n", checked);
    return 0;
}
