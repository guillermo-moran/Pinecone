/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ARM64VizNativeGuard.h"
#define main retained_core_main
#define init retained_fixture_init
#include "compact-core-harness.c"
#undef init
#undef main
#include "ARM64VizHotStreamAPI.h"
#include "ARM64VizBlockStorage.h"
static void init(Fixture *fixture) {
    retained_fixture_init(fixture);
    CHECK(avz_native_block_cache_enable_exact_payloads(fixture->cache));
}
#include <sys/mman.h>
typedef struct {Fixture*f;unsigned calls;int stop_on_slow;} GuardFixture;
static uint64_t slow(void*opaque,uint64_t steps,uint64_t blocks,uint64_t total,uint64_t pc,uint64_t flags,uint64_t remaining){GuardFixture*g=opaque;(void)steps;(void)blocks;(void)total;CHECK(avz_native_execution_context_pc(g->f->cpu)==pc&&avz_native_execution_context_pstate(g->f->cpu)==flags);g->calls++;return g->stop_on_slow?0:remaining;}
static AVZNativeChainResult run_resident(
    Fixture *fixture, GuardFixture *observer, AVZNativeBlockKey *key,
    AVZNativeGuardWindow *window, const State *seed, uint64_t budget) {
    load(fixture, seed, 1);
    avz_native_execution_context_enable_resident_dispatch(fixture->cpu, fixture->cache, key);
    avz_native_execution_context_bind_guard_window(fixture->cpu, window);
    return avz_native_execution_context_run_cached_chain_checkpointed(
        fixture->cpu, fixture->cache, key, budget, budget, budget, 1,
        slow, observer, fetch, fixture, avz_native_sparse_ram_read,
        avz_native_sparse_ram_write, can_access, NULL, read_system,
        NULL, NULL, NULL, synchronous, NULL, &fixture->ram);
}

static void resident_dispatch_contract(void) {
    Fixture fixture;
    init(&fixture);
    fixture.words[0] = 0x91000400; // ADD X0, X0, #1
    fixture.words[1] = 0x14000003; // B BASE+16
    fixture.words[4] = 0x91000800; // ADD X0, X0, #2
    fixture.words[5] = 0x17fffffb; // B BASE
    State seed = initial(BASE);
    seed.x[0] = 0;
    AVZNativeBlockKey key = {.pc = BASE};
    uint64_t mapping = 1, interrupt = 0, version = 7;
    AVZNativeGuardWindow window = {
        .mapping_token = &mapping, .mapping_snapshot = 1,
        .execution_interrupt_token = &interrupt,
        .source_version_token = &version, .source_version_snapshot = 7,
        .pc_low = BASE, .pc_high = BASE + 4096 - 64, .enabled = 1
    };
    GuardFixture observer = {.f = &fixture};
    for (unsigned i = 0; i < 3; i++)
        CHECK(run_resident(&fixture, &observer, &key, &window, &seed, 32).steps == 32);

    const uint64_t decodes = avz_native_block_cache_statistics(fixture.cache).decodes;
    const uint64_t entry_hits = avz_native_execution_context_resident_entry_hits(fixture.cpu);
    AVZNativeChainResult warm = run_resident(&fixture, &observer, &key, &window, &seed, 17);
    State state = store(&fixture);
    CHECK(warm.steps == 17 && warm.direct_link_hits >= 7 && warm.superblock_hits == 0);
    CHECK(avz_native_execution_context_resident_entry_hits(fixture.cpu) > entry_hits);
    CHECK(state.pc == BASE + 4 && state.x[0] == 13);
    CHECK(avz_native_block_cache_statistics(fixture.cache).decodes == decodes);

    // A changed code epoch and serial must reject the old borrowed stream.
    fixture.words[4] = 0x91001c00; // ADD X0, X0, #7
    avz_native_block_cache_invalidate_physical_range(fixture.cache, BASE, 4096);
    version++;
    window.source_version_snapshot = version;
    CHECK(run_resident(&fixture, &observer, &key, &window, &seed, 17).steps == 17);
    state = store(&fixture);
    CHECK(state.pc == BASE + 4 && state.x[0] == 33);

    // A pending interrupt still forces the observable checkpoint before the
    // resident successor can retire any work.
    observer.calls = 0;
    observer.stop_on_slow = 1;
    interrupt++;
    CHECK(run_resident(&fixture, &observer, &key, &window, &seed, 17).steps == 2);
    state = store(&fixture);
    CHECK(observer.calls == 1 && state.pc == BASE + 16 && state.x[0] == 1);
    destroy(&fixture);
    puts("PASS resident dispatch: warm reuse, partial budget, invalidation and interrupt exit");
}

static int fetch_cross_page(void *opaque, uint64_t pc, uint64_t *physical,
                            uint32_t *word) {
    if (pc == BASE + 4096 || pc == BASE + 4100) {
        *physical = pc;
        *word = pc == BASE + 4096 ? 0x91000800 : 0x17fffbff;
        return 1;
    }
    return fetch(opaque, pc, physical, word);
}

static void linked_page_contract(void) {
    Fixture fixture;
    init(&fixture);
    fixture.words[0] = 0x91000400; // ADD X0, X0, #1
    fixture.words[1] = 0x140003ff; // B BASE+4096
    State seed = initial(BASE);
    seed.x[0] = 0;
    AVZNativeBlockKey key = {.pc = BASE};
    uint64_t mapping = 1, interrupt = 0, current = 7, other = 8;
    AVZNativeSourceProof pages[AVZ_NATIVE_GUARD_PROOF_COUNT] = {0};
    AVZNativeSourceProof *proof = &pages[avz_native_guard_proof_index(BASE + 4096)];
    AVZNativeGuardWindow window = {
        .mapping_token = &mapping, .mapping_snapshot = mapping,
        .execution_interrupt_token = &interrupt,
        .source_version_token = &current, .source_version_snapshot = current,
        .pc_low = BASE, .pc_high = BASE + 4096 - 64, .enabled = 1,
        .page_proofs = pages, .proof_lease = 17
    };
    const void *unreadable = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(unreadable != MAP_FAILED);
    for (unsigned mode = 0; mode < 7; mode++) {
        *proof = (AVZNativeSourceProof) {
            .page = (BASE + 4096) >> 12, .lease = 17,
            .version_token = &other, .version = 8
        };
        switch (mode) {
            case 2: proof->version--; break;                // shared publication
            case 3: proof->lease--; proof->version_token = unreadable; break;
            case 4: proof->page++; proof->version_token = unreadable; break;
            case 5: mapping++; proof->version_token = unreadable; break;
            case 6: mapping--; window.has_signal_pc = 1;
                    window.signal_pc = BASE + 4096;
                    proof->version_token = unreadable; break;
        }
        GuardFixture observer = {.f = &fixture, .stop_on_slow = mode >= 2};
        load(&fixture, &seed, 1);
        avz_native_execution_context_enable_resident_dispatch(fixture.cpu, fixture.cache, &key);
        avz_native_execution_context_bind_guard_window(fixture.cpu, &window);
        AVZNativeChainResult result = avz_native_execution_context_run_cached_chain_checkpointed(
            fixture.cpu, fixture.cache, &key, 17, 17, 17, 1, slow, &observer,
            fetch_cross_page, &fixture, avz_native_sparse_ram_read,
            avz_native_sparse_ram_write, can_access, NULL, read_system,
            NULL, NULL, NULL, synchronous, NULL, &fixture.ram);
        State state = store(&fixture);
        if (mode < 2) {
            CHECK(!observer.calls && result.steps == 17);
            CHECK(state.pc == BASE + 4 && state.x[0] == 13);
        } else {
            CHECK(observer.calls == 1 && result.steps == 2);
            CHECK(state.pc == BASE + 4096 && state.x[0] == 1);
        }
    }
    munmap((void *)unreadable, 4096);
    destroy(&fixture);
    puts("PASS linked pages: same lease, publication, old lease, collision, remap, signal");
}

int main(void){resident_dispatch_contract();linked_page_contract();unsigned tests=0;for(unsigned mode=0;mode<13;mode++){
 Fixture f;init(&f);f.words[0]=0x91000400;f.words[1]=0x14000003;f.words[4]=0x91000800;f.words[5]=0x17fffffb;State seed=initial(BASE);seed.x[0]=0;load(&f,&seed,1);CHECK(run(&f,32).steps==32);load(&f,&seed,1);
 uint64_t mapping=1,interrupt=0,version=7;uint32_t request=2;uint8_t stop=0;AVZNativeGuardWindow window={.mapping_token=&mapping,.execution_interrupt_token=&interrupt,.mapping_snapshot=1,.execution_interrupt_snapshot=0,.request_token=&request,.request_snapshot=2,.stop_token=&stop,.source_version_token=&version,.source_version_snapshot=7,.pc_low=BASE,.pc_high=BASE+4096-64,.enabled=1};
 GuardFixture g={.f=&f,.stop_on_slow=mode>=2};void*denied=mmap(NULL,4096,PROT_NONE,MAP_PRIVATE|MAP_ANON,-1,0);CHECK(denied!=MAP_FAILED);
 switch(mode){case 0:break;case 1:avz_native_execution_context_bind_guard_window(f.cpu,&window);load(&f,&seed,1);break;case 2:mapping=2;window.source_version_token=denied;break;case 3:interrupt=1;break;case 4:request=3;break;case 5:stop=1;break;case 6:version=8;break;case 7:window.pc_high=BASE+12;break;case 8:window.signal_pc=BASE+16;window.has_signal_pc=1;break;case 9:window.key_template.sctlr_el1=4;break;case 10:window.key_template.current_el=1;break;case 11:window.enabled=0;window.mapping_token=denied;break;case 12:f.words[1]=0xd61f0040;avz_native_block_cache_invalidate_physical_range(f.cache,BASE,64);seed.x[2]=BASE+1;load(&f,&seed,1);break;}
 if(mode!=0&&mode!=1)avz_native_execution_context_bind_guard_window(f.cpu,&window);
 if(mode==0)avz_native_execution_context_bind_guard_window(f.cpu,&window);
 AVZNativeBlockKey key={.pc=BASE};AVZNativeChainResult r=avz_native_execution_context_run_cached_chain_checkpointed(f.cpu,f.cache,&key,8,8,8,1,slow,&g,fetch,&f,avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,NULL,read_system,NULL,NULL,NULL,synchronous,NULL,&f.ram);State out=store(&f);
 CHECK(r.steps==(mode>=2?2:8)&&out.x[0]==(mode>=2?1:6));CHECK(g.calls==(mode==0?0:mode==1?4:1));CHECK(out.pc==(mode==12?BASE+1:mode>=2?BASE+16:BASE));CHECK(out.pstate==seed.pstate);munmap(denied,4096);destroy(&f);tests++;
 }printf("PASS native guard window cases=%u (token/stop/key/PC/signal gates, stale-page ordering, load unbind, slow observer state)\n",tests);}
