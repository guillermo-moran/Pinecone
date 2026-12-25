/* Validate the retained C engine's authoritative native-kernel atomic hook.
 * The mock proves dispatch/state/fault contracts, not host atomic semantics. */
#include "ARM64VizNative.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
enum { BASE=0x1000 };
typedef struct { uint32_t word; unsigned calls; int outcome; uint32_t more[7]; unsigned count, budget, system_calls; } Fixture;
static int fetch(void *p,uint64_t pc,uint64_t *physical,uint32_t *word) {
    Fixture *f=p; if(pc<BASE || (pc&3) || (pc-BASE)/4 >= (f->count?f->count:1))return 0;*physical=pc;*word=pc==BASE?f->word:f->more[(pc-BASE)/4-1];return 1;
}
static int atomic_op(void *p,const AVZNativeInstruction *op,AVZNativeCPU *cpu) {
    Fixture *f=p;assert(op->raw==f->word);f->calls++;
    if(f->outcome!=1)return f->outcome;
    cpu->x[7]=op->kind;cpu->pc+=4;return 1;
}
static uint64_t checkpoint(void *p,uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t remaining) {
    (void)p;(void)a;(void)b;(void)c;(void)d;(void)e;return remaining;
}
static int read_system(void *p,uint32_t word,uint64_t pc,uint64_t flags,uint64_t sp,uint64_t *value) {
    (void)word;(void)pc;(void)flags;(void)sp;(void)value;((Fixture*)p)->system_calls++;return 0;
}
static int write_system(void *p,uint32_t word,uint64_t pc,uint64_t value,uint64_t *flags,uint64_t *sp) {
    (void)word;(void)pc;(void)flags;(void)sp;(void)value;((Fixture*)p)->system_calls++;return 0;
}
static AVZNativeChainResult run(AVZNativeExecutionContext *c, AVZNativeBlockCache *cache,Fixture *f) {
    AVZNativeBlockKey key={0};
    uint64_t budget=f->budget?f->budget:1;
    return avz_native_execution_context_run_cached_chain_checkpointed(c,cache,&key,
        budget,budget,budget,1,checkpoint,NULL,fetch,f,NULL,NULL,NULL,NULL,
        read_system,write_system,NULL,NULL,NULL,NULL,f);
}
static void load(AVZNativeExecutionContext *c) {
    uint64_t x[31]={0};
    avz_native_execution_context_load(c,x,NULL,NULL,0,BASE,0,0,0,0,0,0,0);
}
static void state(AVZNativeExecutionContext *c,uint64_t *pc,uint64_t *marker) {
    uint64_t x[31],sp,pstate,fpcr,fpsr,exclusive;uint8_t size,valid,halted;
    avz_native_execution_context_store(c,x,NULL,NULL,&sp,pc,&pstate,&fpcr,&fpsr,
        &exclusive,&size,&valid,&halted);*marker=x[7];
}
int main(void) {
    const uint32_t words[]={0xc85f7c20,0xc8027c23,0xc87f0262,0xc8211664,0xc8a07c41,0xd5033f5f};
    unsigned cases=0;
    for(unsigned i=0;i<sizeof(words)/sizeof(words[0]);i++)for(int outcome=-1;outcome<=1;outcome++) {
        AVZNativeExecutionContext *c=avz_native_execution_context_create();
        AVZNativeBlockCache *cache=avz_native_block_cache_create();assert(c&&cache);
        Fixture f={.word=words[i],.outcome=outcome};AVZNativeInstruction op;
        assert(avz_native_decode_instruction(f.word,&op));
        load(c);avz_native_execution_context_set_atomic_callback(c,atomic_op,&f);
        AVZNativeChainResult result=run(c,cache,&f);uint64_t pc,marker;state(c,&pc,&marker);
        if(f.calls!=1) fprintf(stderr,"word=%08x outcome=%d calls=%u status=%u steps=%llu\n",f.word,outcome,f.calls,result.status,(unsigned long long)result.steps);
        assert(f.calls==1);assert(result.steps==(outcome==1?1:0));
        assert(pc==(outcome==1?BASE+4:BASE));assert(marker==(outcome==1?op.kind:0));
        /* A reload must clear the opaque callback binding. */
        load(c);f.calls=0;(void)run(c,cache,&f);assert(f.calls==0);
        avz_native_execution_context_destroy(c);avz_native_block_cache_destroy(cache);cases++;
    }
    {
        AVZNativeExecutionContext *c=avz_native_execution_context_create();
        AVZNativeBlockCache *cache=avz_native_block_cache_create();assert(c&&cache);
        Fixture f={.word=0xd51b4400,.more={0xd53b4403,0xd51b4421,0xd53b4424,0xd51b4202,0xd53b4205},.count=6,.budget=6};
        uint64_t x[31]={0x00400000,0x08000001,0xa0000000};
        avz_native_execution_context_load(c,x,NULL,NULL,0,BASE,0,0,0,0,0,0,0);
        avz_native_execution_context_set_local_el0_registers(c,1);
        f.budget=1;uint64_t steps=0;
        for(unsigned n=0;n<6;n++)steps+=run(c,cache,&f).steps;
        uint64_t pc,sp,pstate,fpcr,fpsr,exclusive;uint8_t size,valid,halted;
        avz_native_execution_context_store(c,x,NULL,NULL,&sp,&pc,&pstate,&fpcr,&fpsr,&exclusive,&size,&valid,&halted);
        assert(steps==6 && pc==BASE+24 && f.system_calls==0);
        assert(x[3]==0x00400000 && x[4]==0x08000001 && x[5]==0xa0000000);
        assert(fpcr==x[3] && fpsr==x[4] && pstate==x[5]);
        load(c);f.budget=1;(void)run(c,cache,&f);assert(f.system_calls==1);
        avz_native_execution_context_destroy(c);avz_native_block_cache_destroy(cache);cases++;
    }
    printf("Atomic callback contracts: %u cases passed\n",cases);
}
