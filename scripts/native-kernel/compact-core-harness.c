/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Explicitly bound compact C execution: architectural state, observer/fault
 * boundaries, cold C fallback, raw callers, and lazy-sidecar ownership. */
#include "ARM64VizCompact.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"compact line %d: %s\n",__LINE__,#x);exit(1);}}while(0)
enum { BASE=0x1000, DATA=0x8000 };
typedef struct {
    uint64_t x[31],low[32],high[32],sp,pc,pstate,fpcr,fpsr;
    uint8_t halted;
} State;
typedef struct {
    AVZNativeExecutionContext *cpu;
    AVZNativeBlockCache *cache;
    AVZNativeSparseRAM ram;
    uint8_t *page;
    uint32_t words[16];
    uint64_t base,expected_pc,expected_flags;
    unsigned observed, checkpoints, mutation_at, mutation_mode;
    uint64_t checkpoint_steps, checkpoint_blocks;
    int observe,deny,stop,cold_failure;
} Fixture;
static unsigned cases;
static Fixture *owner(void *opaque){return ((AVZNativeSparseRAM*)opaque)->owner;}
static void observe(Fixture *f){if(f->observe){CHECK(avz_native_execution_context_pc(f->cpu)==f->expected_pc);CHECK(avz_native_execution_context_pstate(f->cpu)==f->expected_flags);f->observed++;}}
static int range_ok(uint64_t a,uint8_t w){return (w==1||w==2||w==4||w==8)&&a>=DATA&&a-DATA<=4096-w;}
static uint8_t *fill(void *opaque,uint64_t a,uint8_t w,uint8_t writing){Fixture*f=opaque;(void)writing;observe(f);if(f->deny||!range_ok(a,w)){f->stop=1;return NULL;}return f->page+(a-DATA);}
static int slow_read(void *opaque,uint64_t a,uint8_t w,uint64_t *v){Fixture*f=owner(opaque);observe(f);*v=0;if(f->deny||!range_ok(a,w)){f->stop=1;return 0;}memcpy(v,f->page+(a-DATA),w);return 1;}
static int slow_write(void *opaque,uint64_t a,uint8_t w,uint64_t v){Fixture*f=owner(opaque);observe(f);if(f->deny||!range_ok(a,w)){f->stop=1;return 0;}memcpy(f->page+(a-DATA),&v,w);return 1;}
static int can_access(void *opaque,uint64_t a,uint8_t w,uint8_t writing){Fixture*f=owner(opaque);(void)writing;if(f->deny||!range_ok(a,w)){f->stop=1;return 0;}return 1;}
static int fetch(void *opaque,uint64_t a,uint64_t *pa,uint32_t *word){Fixture*f=opaque;if(a<f->base||a-f->base>=64||(a&3))return 0;*pa=a;*word=f->words[(a-f->base)/4];return 1;}
static uint64_t checkpoint(void *opaque,uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t remaining){
 Fixture*f=opaque;(void)d;(void)e;f->checkpoints++;f->checkpoint_steps+=a;f->checkpoint_blocks+=b;CHECK(c==f->checkpoint_steps);
 if(f->mutation_at==f->checkpoints){
  if(f->mutation_mode==1)avz_native_block_cache_clear(f->cache);
  if(f->mutation_mode==2){f->words[4]=0x91001c00;avz_native_block_cache_invalidate_physical_range(f->cache,BASE+16,8);}
  if(f->mutation_mode==3){
   avz_native_block_cache_clear(f->cache);uint64_t saved=f->base;
   for(unsigned i=0;i<32784;i++){f->base=BASE+0x100000+(uint64_t)i*4096;AVZNativeBlockKey k={.pc=f->base};uint32_t status=0,word=0;CHECK(avz_native_block_cache_get_or_decode(f->cache,&k,fetch,f,&status,&word));}
   f->base=saved;
  }
 }
 return f->stop?0:remaining;
}
static int read_system(void *opaque,uint32_t raw,uint64_t pc,uint64_t flags,uint64_t sp,uint64_t *value){Fixture*f=owner(opaque);(void)sp;if((raw&0xffffffe0U)!=0xd53bd040U)return 0;CHECK(pc==f->expected_pc&&flags==f->expected_flags);observe(f);*value=0x123456789abcdef0ULL;return 1;}
static int synchronous(void *opaque,uint32_t raw,uint64_t *x,uint64_t *flags,uint64_t *sp,uint64_t *pc){Fixture*f=owner(opaque);CHECK((raw&0xffe0001fU)==0xd4000001U);if(f->cold_failure){*pc+=12;*flags=0xa0000000;*sp=0xbadf0000;x[0]=0x11223344;return 0;}*pc+=4;f->stop=1;return 1;}
static State initial(uint64_t base){State s={.sp=UINT64_MAX-3,.pc=base,.pstate=0x90000000,.fpsr=1u<<27};for(unsigned i=0;i<31;i++)s.x[i]=UINT64_MAX-i;for(unsigned i=0;i<32;i++){s.low[i]=0x12340000+i;s.high[i]=0xabcdef00+i;}return s;}
static void init(Fixture *f){memset(f,0,sizeof(*f));f->base=BASE;f->cpu=avz_native_execution_context_create();f->cache=avz_native_block_cache_create();f->page=aligned_alloc(4096,4096);CHECK(f->cpu&&f->cache&&f->page);CHECK(avz_native_block_cache_set_sparse_clear(f->cache,1));f->ram=(AVZNativeSparseRAM){.owner=f,.fill=fill,.slow_read=slow_read,.slow_write=slow_write,.enabled=1};for(unsigned i=0;i<16;i++)f->words[i]=0xd503201f;}
static void destroy(Fixture *f){avz_native_execution_context_destroy(f->cpu);avz_native_block_cache_destroy(f->cache);free(f->page);}
static void load(Fixture *f,const State *s,int bind){f->stop=0;f->checkpoints=0;f->checkpoint_steps=0;f->checkpoint_blocks=0;avz_native_execution_context_load(f->cpu,s->x,s->low,s->high,s->sp,s->pc,s->pstate,s->fpcr,s->fpsr,0,0,0,s->halted);avz_native_execution_context_set_cache_preserving_callbacks(f->cpu,1);avz_native_execution_context_set_local_el0_registers(f->cpu,1);avz_native_sparse_ram_begin(&f->ram,0);if(bind)avz_native_execution_context_bind_sparse_ram(f->cpu,&f->ram);}
static State store(Fixture *f){State s={0};avz_native_execution_context_store(f->cpu,s.x,s.low,s.high,&s.sp,&s.pc,&s.pstate,&s.fpcr,&s.fpsr,NULL,NULL,NULL,&s.halted);return s;}
static AVZNativeChainResult run_limit(Fixture *f,uint64_t budget,uint64_t blocks){AVZNativeBlockKey key={.pc=avz_native_execution_context_pc(f->cpu),.current_el=0};return avz_native_execution_context_run_cached_chain_checkpointed(f->cpu,f->cache,&key,budget,budget,blocks,1,checkpoint,f,fetch,f,avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,NULL,read_system,NULL,NULL,NULL,synchronous,NULL,&f->ram);}
static AVZNativeChainResult run(Fixture *f,uint64_t budget){return run_limit(f,budget,budget);}
static void program(Fixture *f,uint32_t first,uint32_t second){f->words[0]=first;f->words[1]=second;avz_native_block_cache_invalidate_physical_range(f->cache,f->base,64);}
static void arithmetic(void){Fixture f;init(&f);for(unsigned bits=0;bits<2;bits++)for(unsigned flags=0;flags<4;flags++)for(unsigned imm=0;imm<4;imm++)for(unsigned rnslot=0;rnslot<3;rnslot++)for(unsigned rdslot=0;rdslot<3;rdslot++){
 unsigned rn=rnslot==2?31:rnslot,rd=rdslot==2?31:rdslot;uint32_t word=0x11000000U|(bits<<31)|((flags&1)<<30)|((flags>>1)<<29)|((imm==3?1U:0U)<<22)|((imm==0?0U:imm==1?1U:0xfffU)<<10)|(rn<<5)|rd;program(&f,word,0x17ffffffU);
 for(unsigned budget=1;budget<=7;budget++){State expected=initial(f.base),seed=expected;AVZNativeInstruction ops[2];CHECK(avz_native_decode_instruction(word,&ops[0]));CHECK(avz_native_decode_instruction(f.words[1],&ops[1]));AVZNativeBlockResult reference=avz_native_run_decoded_block_registers(ops,2,f.base,budget,expected.x,&expected.sp,&expected.pc,&expected.pstate,&expected.halted,NULL,NULL,NULL,NULL,NULL);load(&f,&seed,1);AVZNativeChainResult r=run(&f,budget);State actual=store(&f);CHECK(r.steps==reference.steps&&r.steps==budget);CHECK(!memcmp(actual.x,expected.x,sizeof actual.x));CHECK(actual.pc==expected.pc&&actual.sp==expected.sp&&actual.pstate==expected.pstate);CHECK(!memcmp(actual.low,seed.low,sizeof actual.low)&&!memcmp(actual.high,seed.high,sizeof actual.high));cases++;}}
 destroy(&f);}
static void observers(void){for(unsigned test=0;test<3;test++){Fixture f;init(&f);program(&f,0xb1000400,test==2?0xf9000020:0xf9400023);f.words[2]=0x14000000;f.deny=test==1;f.observe=1;f.expected_pc=BASE+4;f.expected_flags=0x60000000;memset(f.page,0x88,4096);State s=initial(BASE);s.x[0]=UINT64_MAX;s.x[1]=DATA;s.x[3]=0xdedededededededeULL;s.sp=0x12345000;State seed=s;load(&f,&s,1);AVZNativeChainResult r=run(&f,2);s=store(&f);CHECK(f.observed&&r.steps==(test==1?1:2)&&s.pc==BASE+(test==1?4:8));CHECK(s.x[0]==0&&s.x[3]==(test==0?0x8888888888888888ULL:seed.x[3])&&s.sp==seed.sp&&s.pstate==0x60000000&&s.fpsr==seed.fpsr);for(unsigned i=2;i<31;i++)if(i!=3)CHECK(s.x[i]==seed.x[i]);CHECK(!memcmp(s.low,seed.low,sizeof s.low)&&!memcmp(s.high,seed.high,sizeof s.high));destroy(&f);cases++;}}
static void cold_boundaries(void){Fixture f;init(&f);program(&f,0xb1000400,0xd53bd043);f.words[2]=0x91001c84;f.words[3]=0x14000000;f.observe=1;f.expected_pc=BASE+4;f.expected_flags=0x60000000;State s=initial(BASE);s.x[0]=UINT64_MAX;s.x[4]=11;load(&f,&s,1);AVZNativeChainResult r=run(&f,3);s=store(&f);CHECK(r.steps==3&&r.generic_dispatches>=1&&s.pc==BASE+12&&s.x[3]==0x123456789abcdef0ULL&&s.x[4]==18&&s.pstate==0x60000000&&f.observed);cases++;
 f.observe=0;f.cold_failure=1;program(&f,0xd4000001,0x14000000);s=initial(BASE);load(&f,&s,1);r=run(&f,1);s=store(&f);CHECK(r.status==AVZ_NATIVE_STATUS_UNSUPPORTED&&r.steps==0&&s.pc==BASE+12&&s.pstate==0xa0000000&&s.sp==0xbadf0000&&s.x[0]==0x11223344);cases++;
 // Loading clears the private binding. With local register callbacks enabled
 // but no rebind, the ordinary C system-register handler remains in charge.
 f.cold_failure=0;program(&f,0xd53bd043,0x14000000);f.expected_pc=BASE;f.expected_flags=0x90000000;s=initial(BASE);load(&f,&s,0);r=run(&f,1);CHECK(r.steps==1&&r.generic_dispatches==0);cases++;destroy(&f);}
static void raw_invalid(void){const unsigned kinds[]={AVZ_NATIVE_OP_COUNT,AVZ_NATIVE_OP_COUNT+1,UINT16_MAX};for(unsigned i=0;i<3;i++){AVZNativeInstruction op={.raw=0x91000400,.kind=kinds[i],.rd=255,.rn=255,.rm=255,.bits=64,.width=0x80};uint64_t x[31]={0},sp=0,pc=BASE,flags=0;uint8_t halted=0;AVZNativeBlockResult r=avz_native_run_threaded_decoded_block_registers(&op,1,BASE,1,x,&sp,&pc,&flags,&halted,NULL,NULL,NULL,NULL,NULL);CHECK(r.status==AVZ_NATIVE_STATUS_UNSUPPORTED&&r.steps==0&&pc==BASE);cases++;}}
static void sidecar_lifetime(void){Fixture f;init(&f);program(&f,0x91000400,0x17ffffff);State s=initial(BASE);s.x[0]=3;load(&f,&s,1);CHECK(run(&f,1).steps==1&&store(&f).x[0]==4);program(&f,0xd1001c00,0x17ffffff);load(&f,&s,1);CHECK(run(&f,1).steps==1&&store(&f).x[0]==UINT64_MAX-3);cases++;
 program(&f,0,0x17ffffff);load(&f,&s,1);CHECK(run(&f,1).steps==0);program(&f,0x91000400,0x17ffffff);load(&f,&s,1);CHECK(run(&f,1).steps==1);avz_native_block_cache_clear(f.cache);load(&f,&s,1);CHECK(run(&f,1).steps==1);cases++;
 // More unique decoded blocks than cache capacity guarantee owned-slot
 // replacement and exercise lazy-stream frees, including failed prior decodes.
 for(unsigned i=0;i<32784;i++){f.base=BASE+(uint64_t)i*4096;s.pc=f.base;s.x[0]=3;load(&f,&s,1);CHECK(run(&f,1).steps==1&&store(&f).x[0]==4);}CHECK(avz_native_block_cache_statistics(f.cache).evictions>0);avz_native_block_cache_clear(f.cache);cases++;destroy(&f);}
static void semantic_legacy(void){Fixture f;init(&f);f.words[0]=0xf0000030;f.words[1]=0xf9400611;f.words[2]=0x91002210;f.words[3]=0xd61f0220;uint64_t target=BASE+16;memcpy(f.page+8,&target,8);State s=initial(BASE);load(&f,&s,1);AVZNativeChainResult r=run(&f,4);s=store(&f);CHECK(r.steps==4&&r.fast_path_hits>=1&&s.pc==target&&s.x[16]==DATA+8&&s.x[17]==target);cases++;destroy(&f);}
static void resident_successors(void){
 for(unsigned sparse=0;sparse<2;sparse++)for(unsigned mode=0;mode<5;mode++){
  Fixture f;init(&f);CHECK(avz_native_block_cache_set_sparse_clear(f.cache,sparse));
  f.words[0]=0x91000400;f.words[1]=0x14000003;f.words[4]=0x91000800;f.words[5]=0x17fffffb;
  State seed=initial(BASE);seed.x[0]=0;seed.x[1]=DATA;load(&f,&seed,1);CHECK(run(&f,32).steps==32);
  f.mutation_mode=mode;f.mutation_at=mode?1:0;
  if(mode==4){f.words[4]=0xf9400023;avz_native_block_cache_invalidate_physical_range(f.cache,BASE+16,8);f.deny=1;}
  load(&f,&seed,1);AVZNativeChainResult r=run(&f,8);State out=store(&f);
  CHECK(r.steps==(mode==4?2:8));CHECK(f.checkpoint_steps==r.steps&&f.checkpoint_blocks==r.blocks);
  CHECK(out.pc==(mode==4?BASE+16:BASE));CHECK(out.x[0]==(mode==4?1:mode==2?16:6));
  if(mode==4)CHECK(out.x[3]==seed.x[3]);
  CHECK(out.pstate==seed.pstate&&out.sp==seed.sp&&!memcmp(out.low,seed.low,sizeof seed.low));
  if(mode==0)CHECK(r.direct_link_hits+r.superblock_hits>=3);
  cases++;destroy(&f);
 }
 for(unsigned budget=1;budget<=17;budget++)for(unsigned blocks=1;blocks<=5;blocks++){
  Fixture f;init(&f);f.words[0]=0x91000400;f.words[1]=0x14000003;f.words[4]=0x91000800;f.words[5]=0x17fffffb;
  State seed=initial(BASE);seed.x[0]=0;load(&f,&seed,1);CHECK(run(&f,32).steps==32);load(&f,&seed,1);
  AVZNativeChainResult r=run_limit(&f,budget,blocks);State out=store(&f);uint64_t steps=budget<blocks*2?budget:blocks*2;
  CHECK(r.steps==steps&&r.blocks==(steps+1)/2&&f.checkpoint_steps==steps&&f.checkpoint_blocks==r.blocks);
  CHECK(out.x[0]==((steps+3)/4)+2*((steps+1)/4));CHECK(out.pc==BASE+(steps%4==0?0:steps%4==1?4:steps%4==2?16:20));
  cases++;destroy(&f);
 }
}
static int host_wait(void *opaque,uint32_t raw,uint64_t *pc){Fixture *f=owner(opaque);(void)raw;*pc+=4;return f->cold_failure==2?AVZ_NATIVE_WAIT_YIELD:1;}
static AVZNativeChainResult run_host(Fixture *f){AVZNativeBlockKey key={.pc=BASE};return avz_native_execution_context_run_cached_chain_checkpointed(f->cpu,f->cache,&key,20,20,20,1,checkpoint,f,fetch,f,avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,NULL,read_system,NULL,NULL,NULL,synchronous,host_wait,&f->ram);}
static void host_boundary(void){
 Fixture f;init(&f);f.words[0]=0x91000400;f.words[1]=0x14000003;f.words[4]=0xd503205f;f.words[5]=0x91000800;f.words[6]=0x17fffffa;
 State seed=initial(BASE);seed.x[0]=0;
 for(unsigned repeat=0;repeat<3;repeat++){
  load(&f,&seed,1);AVZNativeChainResult r=run_host(&f);State out=store(&f);
  CHECK(r.steps==3&&r.blocks==2&&out.pc==BASE+20&&out.x[0]==1&&f.checkpoints==2);
  CHECK(out.pstate==seed.pstate&&out.sp==seed.sp&&!memcmp(out.low,seed.low,sizeof seed.low));cases++;
 }
 f.cold_failure=2;load(&f,&seed,1);AVZNativeChainResult yielded=run_host(&f);State out=store(&f);
 CHECK(yielded.status==AVZ_NATIVE_STATUS_YIELDED&&yielded.steps==3&&out.pc==BASE+20&&out.x[0]==1&&f.checkpoints==2);cases++;
 destroy(&f);
}
int main(void){arithmetic();observers();cold_boundaries();raw_invalid();sidecar_lifetime();semantic_legacy();resident_successors();host_boundary();printf("PASS bound compact core cases=%u (SP/XZR/flags/budgets, observer/fault state, cold exits, raw invalid kinds, lazy ownership and semantic legacy)\n",cases);return 0;}
