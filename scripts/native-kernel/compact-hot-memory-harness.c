/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bound prepared memory versus the retained unbound handlers, all CPU fields
 * and full guest page compared. This is a semantic gate, not a timing claim. */
#define main original_compact_contract_main
#include "compact-core-harness.c"
#undef main
#include "ARM64VizBlockStorage.h"
#include "ARM64VizHotStreamAPI.h"
static unsigned hot_cases;
static int tagged_access(void *opaque,uint64_t address,uint8_t width,uint8_t writing){Fixture*f=owner(opaque);return can_access(opaque,avz_native_sparse_ram_address(&f->ram,address),width,writing);}
static AVZNativeChainResult hot_run(Fixture*f,uint64_t budget){AVZNativeBlockKey key={.pc=avz_native_execution_context_pc(f->cpu)};return avz_native_execution_context_run_cached_chain_checkpointed(f->cpu,f->cache,&key,budget,budget,budget,1,checkpoint,f,fetch,f,avz_native_sparse_ram_read,avz_native_sparse_ram_write,tagged_access,NULL,read_system,NULL,NULL,NULL,synchronous,NULL,&f->ram);}
static void prime_ram(Fixture*f){
 const uint64_t page=DATA>>12;
 const AVZNativeSparseRAMLane lane={avz_native_sparse_ram_tag(&f->ram,DATA),f->page};
 f->ram.pages[(page^(page>>8))&(AVZ_NATIVE_SPARSE_RAM_SLOTS-1)]=(AVZNativeSparseRAMPage){lane,lane};
}
static void equal_state(const State*a,const State*b){CHECK(!memcmp(a->x,b->x,sizeof a->x));CHECK(!memcmp(a->low,b->low,sizeof a->low)&&!memcmp(a->high,b->high,sizeof a->high));CHECK(a->sp==b->sp&&a->pc==b->pc&&a->pstate==b->pstate&&a->fpcr==b->fpcr&&a->fpsr==b->fpsr&&a->halted==b->halted);}
static void differential(Fixture*ref,Fixture*fast,uint32_t word,State seed,int warm,int tagged,int deny,int prefix,int expect_fast){
 for(unsigned i=0;i<4096;i++)ref->page[i]=(uint8_t)(i*37u+0x88u);memcpy(fast->page,ref->page,4096);
 Fixture*fs[]={ref,fast};for(unsigned j=0;j<2;j++){
  Fixture*f=fs[j];program(f,prefix?0xb1000400:word,prefix?word:0x14000000);if(prefix)f->words[2]=0x14000000;
  f->deny=deny;f->observe=!warm&&!deny;f->observed=0;f->expected_pc=BASE+(prefix?4:0);f->expected_flags=prefix?0x60000000:seed.pstate;
  load(f,&seed,j==1);f->ram.tbi=tagged;if(warm)prime_ram(f);
 }
 AVZNativeChainResult a=hot_run(ref,prefix?2:1),b=hot_run(fast,prefix?2:1);State x=store(ref),y=store(fast);
 equal_state(&x,&y);CHECK(!memcmp(ref->page,fast->page,4096));CHECK(a.steps==b.steps&&ref->stop==fast->stop);
 CHECK(x.pc==BASE+a.steps*4);CHECK(a.steps==(ref->stop?(prefix?1:0):(prefix?2:1)));
 if(!ref->stop)CHECK(a.status==b.status);
 if(expect_fast&&!fast->stop)CHECK(b.generic_dispatches==0);
 if(fast->stop){CHECK(!memcmp(fast->page,ref->page,4096));}
 hot_cases++;
}
static uint32_t pair_word(unsigned width,int load,int sign,unsigned mode,int offset,unsigned rn,unsigned rt,unsigned rt2){uint32_t base=sign?0x68000000U:width==8?0xa8000000U:0x28000000U;return base|(mode<<23)|((unsigned)load<<22)|(((uint32_t)(offset/(int)width)&127)<<15)|(rt2<<10)|(rn<<5)|rt;}
static void pairs(void){Fixture ref,fast;init(&ref);init(&fast);const unsigned registers[][2]={{5,6},{31,6},{5,31},{31,31},{1,6},{5,1},{5,5}};
 for(unsigned kind=0;kind<5;kind++){unsigned width=kind<2?4:kind<4?8:4;int load=kind==1||kind==3||kind==4,sign=kind==4;
  for(unsigned mode=0;mode<4;mode++){if(sign&&mode==0)continue;
   for(int offset=-32;offset<=32;offset+=32)for(unsigned base_slot=0;base_slot<2;base_slot++)for(unsigned r=0;r<sizeof(registers)/sizeof(registers[0]);r++)for(unsigned warm=0;warm<2;warm++)for(unsigned tagged=0;tagged<2;tagged++){
    unsigned rn=base_slot?31:1,rt=registers[r][0],rt2=registers[r][1];State seed=initial(BASE);uint64_t base=DATA+512;
    if(tagged)base|=UINT64_C(0xab00000000000000);if(rn==31)seed.sp=base;else seed.x[rn]=base;
    differential(&ref,&fast,pair_word(width,load,sign,mode,offset,rn,rt,rt2),seed,warm,tagged,0,0,warm);
   }
  }
 }
 // Cold unaligned pairs and second-page failures must remain the old handler.
 for(unsigned width=4;width<=8;width+=4)for(unsigned load=0;load<2;load++)for(unsigned mode=1;mode<4;mode++)for(unsigned fault=0;fault<3;fault++){
  State seed=initial(BASE);int offset=16;uint64_t address=fault==1?DATA+4096-width:DATA+513;seed.x[1]=address-(mode==1?0:offset);
  differential(&ref,&fast,pair_word(width,load,0,mode,offset,1,5,6),seed,0,0,fault==2,0,0);
 }
 for(unsigned load=0;load<2;load++){State seed=initial(BASE);seed.x[0]=UINT64_MAX;seed.x[1]=DATA+512;differential(&ref,&fast,pair_word(8,load,0,2,0,1,5,6),seed,0,0,0,1,0);differential(&ref,&fast,pair_word(8,load,0,2,0,1,5,6),seed,0,0,1,1,0);}
 destroy(&ref);destroy(&fast);
}
static uint32_t indexed_word(unsigned width,unsigned load,unsigned option,unsigned scale,unsigned rn,unsigned rm,unsigned rt){return(width==8?0xf8200800U:0xb8200800U)|(load<<22)|(rm<<16)|(option<<13)|(scale<<12)|(rn<<5)|rt;}
static void indexed(void){Fixture ref,fast;init(&ref);init(&fast);const unsigned options[]={2,3,6,7},rts[]={5,31,1,2};
 for(unsigned width=4;width<=8;width+=4)for(unsigned load=0;load<2;load++)for(unsigned opt=0;opt<4;opt++)for(unsigned scale=0;scale<2;scale++)for(unsigned rnslot=0;rnslot<2;rnslot++)for(unsigned rmslot=0;rmslot<2;rmslot++)for(unsigned rt=0;rt<4;rt++)for(unsigned warm=0;warm<2;warm++)for(unsigned tagged=0;tagged<2;tagged++){
  unsigned rn=rnslot?31:1,rm=rmslot?31:2,option=options[opt];State seed=initial(BASE);seed.x[2]=option==2?UINT64_C(0xfeed000000000003):option==3?3:option==6?UINT64_C(0xfeed0000fffffffd):UINT64_MAX-2;
  uint64_t base=DATA+512;if(tagged)base|=UINT64_C(0xab00000000000000);if(rn==31)seed.sp=base;else seed.x[rn]=base;
  differential(&ref,&fast,indexed_word(width,load,option,scale,rn,rm,rts[rt]),seed,warm,tagged,0,0,warm);
 }
 for(unsigned width=4;width<=8;width+=4)for(unsigned load=0;load<2;load++)for(unsigned fault=0;fault<3;fault++){
  State seed=initial(BASE);seed.x[1]=fault==1?DATA+4095:DATA+513;seed.x[2]=0;
  differential(&ref,&fast,indexed_word(width,load,3,0,1,2,5),seed,0,0,fault==2,0,0);
 }
 for(unsigned load=0;load<2;load++){State seed=initial(BASE);seed.x[0]=UINT64_MAX;seed.x[1]=DATA+512;seed.x[2]=3;differential(&ref,&fast,indexed_word(8,load,3,1,1,2,5),seed,0,0,0,1,0);differential(&ref,&fast,indexed_word(8,load,3,1,1,2,5),seed,0,0,1,1,0);}
 destroy(&ref);destroy(&fast);
}
static uint32_t scalar_word(unsigned size, unsigned read, int offset,
                            unsigned rn, unsigned rt) {
    const unsigned width = 1u << size;
    const uint32_t registers = (size << 30) | (read << 22) | (rn << 5) | rt;
    if (offset < 0 || (unsigned)offset % width)
        return 0x38000000u | registers | (((uint32_t)offset & 511) << 12);
    return 0x39000000u | registers | (((unsigned)offset / width) << 10);
}

static void scalar_sequence(Fixture *ref, Fixture *fast, const State *seed,
                            uint32_t first, uint32_t second, int tagged,
                            unsigned budget, int warmed, int fault_at) {
    const int deny_second = fault_at == 2;
    if (deny_second) fault_at = 1;
    for (unsigned i = 0; i < 4096; i++)
        ref->page[i] = (uint8_t)(i * 37u + 0x88u);
    const uint64_t new_base = DATA + 256;
    memcpy(ref->page + 128, &new_base, sizeof(new_base));
    memcpy(fast->page, ref->page, 4096);

    Fixture *fixtures[] = {ref, fast};
    for (unsigned i = 0; i < 2; i++) {
        Fixture *f = fixtures[i];
        f->words[2] = 0x14000000;
        program(f, first, second);
        load(f, seed, 1);
        f->ram.tbi = tagged;
        f->deny = fault_at == 0 || deny_second;
        f->observe = fault_at == 0 || (warmed && fault_at == 1);
        f->expected_pc = BASE + (fault_at == 1 ? 4 : 0);
        f->expected_flags = seed->pstate;
        f->observed = 0;
        if (warmed) prime_ram(f);
        if (f->deny && warmed) {
            // A cached read grant cannot authorize a store, or vice versa.
            uint64_t page = DATA >> 12;
            AVZNativeSparseRAMPage *entry =
                &f->ram.pages[(page ^ (page >> 8)) & (AVZ_NATIVE_SPARSE_RAM_SLOTS - 1)];
            const uint32_t denied = deny_second ? second : first;
            if (denied & (1u << 22)) entry->read.tag = 0;
            else entry->write.tag = 0;
        }
    }
    AVZNativeChainResult a = hot_run(ref, budget), b = hot_run(fast, budget);
    State x = store(ref), y = store(fast);
    const unsigned completed = fault_at < 0 ? budget : (unsigned)fault_at;
    equal_state(&x, &y);
    CHECK(!memcmp(ref->page, fast->page, 4096));
    CHECK(a.steps == completed && b.steps == completed);
    CHECK(ref->stop == (fault_at >= 0) && fast->stop == ref->stop);
    CHECK(x.pc == BASE + completed * 4);
    if (!ref->stop) CHECK(a.status == b.status);
    if (fast->observe) CHECK(fast->observed);
    hot_cases++;
}

static void scalar_same_base(void) {
    Fixture ref, fast;
    init(&ref);
    init(&fast);
    CHECK(avz_native_block_cache_enable_exact_payloads(ref.cache));
    CHECK(avz_native_block_cache_enable_exact_payloads(fast.cache));
    avz_native_execution_context_set_hot_stream_disabled(ref.cpu, 1);
    avz_native_execution_context_set_hot_stream_disabled(fast.cpu, 0);
    for (unsigned size = 0; size < 4; size++) {
        const int width = 1 << size;
        for (unsigned read = 0; read < 2; read++) {
            const uint32_t first = scalar_word(size, read, 0, 1, 5);
            const uint32_t next = scalar_word(size, read, width, 1, 6);
            const uint32_t before = scalar_word(size, read, -width, 1, 6);
            for (unsigned tagged = 0; tagged < 2; tagged++) {
                State s = initial(BASE);
                const uint64_t tag = tagged ? UINT64_C(0xab00000000000000) : 0;
                s.x[1] = tag | (DATA + 128);
                scalar_sequence(&ref, &fast, &s, first, next, tagged, 2, 1, -1);
                scalar_sequence(&ref, &fast, &s, first, next, tagged, 1, 1, -1);
                scalar_sequence(&ref, &fast, &s, first, before, tagged, 2, 1, -1);
                scalar_sequence(&ref, &fast, &s, first, next, tagged, 2, 0, -1);
                scalar_sequence(&ref, &fast, &s, first, next, tagged, 2, 1, 0);
                scalar_sequence(&ref, &fast, &s, first,
                                scalar_word(size, read, 0, 1, 6), tagged, 2, 1, -1);
                s.sp = s.x[1];
                scalar_sequence(&ref, &fast, &s, scalar_word(size, read, 0, 31, 5),
                                scalar_word(size, read, width, 31, 6), tagged, 2, 1, -1);
                s.x[1] = tag | (DATA + 4096 - width);
                scalar_sequence(&ref, &fast, &s, first, next, tagged, 2, 1, 1);
                s.x[1] = tag | DATA;
                scalar_sequence(&ref, &fast, &s, first, before, tagged, 2, 1, 1);
            }
        }
    }
    State s = initial(BASE);
    s.x[1] = DATA + 128;
    for (unsigned read=0;read<2;read++) for (unsigned tagged=0;tagged<2;tagged++) {
        const uint32_t first=scalar_word(3,read,0,1,5);
        const uint32_t second=scalar_word(3,!read,8,1,5);
        const uint64_t tag=tagged?UINT64_C(0xab00000000000000):0;
        s.x[1]=tag|(DATA+128);
        scalar_sequence(&ref,&fast,&s,first,second,tagged,2,1,-1);
        scalar_sequence(&ref,&fast,&s,first,second,tagged,1,1,-1);
        scalar_sequence(&ref,&fast,&s,first,second,tagged,2,1,2);
        scalar_sequence(&ref,&fast,&s,first,scalar_word(3,!read,0,1,5),tagged,2,1,-1);
        s.x[1]=tag|(DATA+4088);
        scalar_sequence(&ref,&fast,&s,first,second,tagged,2,1,1);
    }
    s.x[1] = DATA + 128;
    scalar_sequence(&ref, &fast, &s, scalar_word(3, 1, 0, 1, 1),
                    scalar_word(3, 1, 8, 1, 6), 0, 2, 1, -1);
    CHECK(avz_native_execution_context_hot_stream_stats(fast.cpu).prepared > 0);
    destroy(&ref);
    destroy(&fast);
}

int main(void){pairs();indexed();scalar_same_base();printf("PASS compact hot memory differential cases=%u (pair32/64/LDPSW, indexed and adjacent scalars, SP/ZR/aliases, tags, cold/miss/fault, complete CPU and RAM)\n",hot_cases);return 0;}
