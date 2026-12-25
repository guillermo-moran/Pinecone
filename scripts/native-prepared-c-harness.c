/* Differential regression and opt-in timing for the established cached C CPU.
 * No generated host code or alternate CPU engine is used. */
#define _POSIX_C_SOURCE 200809L
#include "ARM64VizNative.h"
#ifdef PINECONE_PREPARED_BENCHMARK
#include "ARM64VizPrepared.h"
#endif
static int prepared_enabled = 1;
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CHECK(v) do { if (!(v)) { fprintf(stderr,"line %d: %s\n",__LINE__,#v); exit(1); } } while(0)
enum { BASE = 0x1000 };
typedef struct { uint32_t words[16]; uint64_t data; } Fixture;
typedef struct { uint64_t x[31],sp,pc,flags; uint8_t halted; } State;
static int fetch(void *opaque,uint64_t va,uint64_t *pa,uint32_t *word) {
    Fixture *f=opaque; if(va<BASE || va>=BASE+64 || (va&3)) return 0;
    *pa=va; *word=f->words[(va-BASE)/4]; return 1;
}
static int read_data(void *opaque,uint64_t va,uint8_t width,uint64_t *value) {
    Fixture *f=opaque; if(va!=0x8000 || width!=8) return 0; *value=f->data; return 1;
}
static int write_data(void *opaque,uint64_t va,uint8_t width,uint64_t value) {
    Fixture *f=opaque; if(va!=0x8000 || width!=8) return 0; f->data=value; return 1;
}
static uint64_t checkpoint(void *p,uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t remaining) {
    (void)p;(void)a;(void)b;(void)c;(void)d;(void)e; return remaining;
}
static AVZNativeChainResult run(AVZNativeExecutionContext *cpu,AVZNativeBlockCache *cache,Fixture *f,uint64_t steps) {
    AVZNativeBlockKey key={.pc=BASE,.current_el=1};
    return avz_native_execution_context_run_cached_chain_checkpointed(cpu,cache,&key,steps,steps,steps,4096,
        checkpoint,NULL,fetch,f,read_data,write_data,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,f);
}
static void load_state(AVZNativeExecutionContext *cpu,const State *s) {
    avz_native_execution_context_load(cpu,s->x,NULL,NULL,s->sp,s->pc,s->flags,0,0,0,0,0,s->halted);
}
static State store_state(AVZNativeExecutionContext *cpu) {
    State s={0}; avz_native_execution_context_store(cpu,s.x,NULL,NULL,&s.sp,&s.pc,&s.flags,NULL,NULL,NULL,NULL,NULL,&s.halted); return s;
}
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000000+t.tv_nsec; }
static void correctness(void) {
    unsigned cases=0;
    for(unsigned bits=0;bits<2;bits++) for(unsigned flags=0;flags<4;flags++)
    for(unsigned immcase=0;immcase<4;immcase++)
    for(unsigned rnslot=0;rnslot<3;rnslot++) for(unsigned rdslot=0;rdslot<3;rdslot++)
    for(unsigned budget=1;budget<=19;budget++) {
        Fixture f={0}; unsigned rn=rnslot==2?31:rnslot, rd=rdslot==2?31:rdslot;
        uint32_t word=0x11000000u|(bits<<31)|((flags&1)<<30)|((flags>>1)<<29)|((immcase==3?1u:0u)<<22)|((immcase==0?0u:immcase==1?1u:0xfffu)<<10)|(rn<<5)|rd;
        for(unsigned i=0;i<15;i++) f.words[i]=word;
        f.words[15]=0x17fffff1; // b base
        State expected={.sp=UINT64_MAX-3,.pc=BASE,.flags=0x900003c5};
        for(unsigned i=0;i<31;i++) expected.x[i]=UINT64_MAX-i;
        State initial=expected;
        AVZNativeInstruction decoded[16];
        for(unsigned i=0;i<16;i++) CHECK(avz_native_decode_instruction(f.words[i],&decoded[i]));
        AVZNativeBlockResult reference=avz_native_run_decoded_block_registers(decoded,16,BASE,budget,
            expected.x,&expected.sp,&expected.pc,&expected.flags,&expected.halted,NULL,NULL,NULL,NULL,NULL);
        /* Unused metadata in a caller-owned decoded ADD must not opt raw
         * execution into private cached preparation. */
        for(unsigned i=0;i<15;i++) { decoded[i].width=0x80; decoded[i].immediate2=123; }
        State raw=initial;
        AVZNativeBlockResult raw_result=avz_native_run_threaded_decoded_block_registers(decoded,16,BASE,budget,
            raw.x,&raw.sp,&raw.pc,&raw.flags,&raw.halted,NULL,NULL,NULL,NULL,NULL);
        CHECK(raw_result.steps==reference.steps); CHECK(!memcmp(&raw,&expected,sizeof raw));
        AVZNativeExecutionContext *cpu=avz_native_execution_context_create();
        AVZNativeBlockCache *cache=avz_native_block_cache_create(); CHECK(cpu&&cache);
#ifdef PINECONE_PREPARED_BENCHMARK
        avz_native_block_cache_set_prepared_handlers(cache, prepared_enabled);
#endif
        load_state(cpu,&initial); AVZNativeChainResult result=run(cpu,cache,&f,budget); State actual=store_state(cpu);
        if(result.steps!=reference.steps || memcmp(&actual,&expected,sizeof actual)) { fprintf(stderr,"bits=%u flags=%u rn=%u rd=%u budget=%u actualsteps=%llu refsteps=%llu pc=%llx refpc=%llx status=%u\n",bits,flags,rn,rd,budget,(unsigned long long)result.steps,(unsigned long long)reference.steps,(unsigned long long)actual.pc,(unsigned long long)expected.pc,result.status); exit(1); }
        avz_native_execution_context_destroy(cpu); avz_native_block_cache_destroy(cache); cases++;
    }
    printf("prepared-c differential cases=%u passed\n",cases);
}
/* Reuse an execution context across preparation switches, partial resumes,
 * and executable-page invalidations. These transitions previously only had
 * cold-cache arithmetic coverage. */
static void cache_transitions(void) {
    AVZNativeExecutionContext *cpu=avz_native_execution_context_create();
    AVZNativeBlockCache *cache=avz_native_block_cache_create(); CHECK(cpu&&cache);
    unsigned cases=0;
    for(unsigned mode=0;mode<4;mode++) {
#ifdef PINECONE_PREPARED_BENCHMARK
        avz_native_block_cache_set_prepared_handlers(cache,mode&1);
        CHECK(avz_native_block_cache_prepared_handlers_enabled(cache)==(int)(mode&1));
#endif
        for(unsigned variant=0;variant<2;variant++) {
            Fixture template={.data=0x123456789abcdef0};
            for(unsigned i=0;i<15;i++) template.words[i]=variant?0xd1000c00:0x91000400;
            template.words[3]=0xf9400022; // ldr x2,[x1]
            template.words[7]=0xf9000020; // str x0,[x1]
            template.words[11]=0x9ac40803; // udiv x3,x0,x4
            template.words[15]=0x17fffff1;
            avz_native_block_cache_invalidate_physical_range(cache,BASE,64);
            for(unsigned budget=1;budget<=19;budget++) {
                Fixture expected_memory=template, actual_memory=template;
                State initial={.sp=0xffffffe0,.pc=BASE,.flags=0x900003c5};
                initial.x[0]=UINT64_MAX-4;initial.x[1]=0x8000;initial.x[4]=3;
                State expected=initial;
                AVZNativeInstruction decoded[16];
                for(unsigned i=0;i<16;i++) CHECK(avz_native_decode_instruction(template.words[i],&decoded[i]));
                AVZNativeBlockResult reference=avz_native_run_decoded_block_registers(decoded,16,BASE,budget,
                    expected.x,&expected.sp,&expected.pc,&expected.flags,&expected.halted,
                    read_data,write_data,NULL,NULL,&expected_memory);
                load_state(cpu,&initial);
                AVZNativeChainResult result=run(cpu,cache,&actual_memory,budget);
                State actual=store_state(cpu);
                CHECK(result.steps==reference.steps);CHECK(!memcmp(&actual,&expected,sizeof actual));
                CHECK(actual_memory.data==expected_memory.data);
                cases++;
            }
        }
    }
    avz_native_execution_context_destroy(cpu);avz_native_block_cache_destroy(cache);
    printf("prepared-c cache/mixed transition cases=%u passed\n",cases);
}
static void benchmark(int mixed) {
    Fixture f={0}; for(unsigned i=0;i<15;i++) f.words[i]=0x91000400; // add x0,x0,#1
    if(mixed) { f.words[3]=0xf9400022; f.words[7]=0xf9000020; f.words[11]=0xd1000400; }
    f.words[15]=0x17fffff1;
    AVZNativeExecutionContext *cpu=avz_native_execution_context_create(); AVZNativeBlockCache *cache=avz_native_block_cache_create();
    State s={.pc=BASE,.flags=0x3c5}; s.x[1]=0x8000; load_state(cpu,&s);
#ifdef PINECONE_PREPARED_BENCHMARK
    avz_native_block_cache_set_prepared_handlers(cache, prepared_enabled);
#endif
    CHECK(run(cpu,cache,&f,65536).steps==65536);
    const uint64_t steps=16000000;
    uint64_t start=now(); AVZNativeChainResult result=run(cpu,cache,&f,steps); uint64_t elapsed=now()-start;
    s=store_state(cpu); CHECK(result.steps==steps); CHECK(s.pc==BASE);
    CHECK(s.x[0]==(steps+65536)/16*(mixed?11:15));
    printf("%s ns=%"PRIu64" steps=%"PRIu64" x0=%"PRIu64" pc=%"PRIu64" superblocks=%"PRIu64"\n",mixed?"mixed":"alu",elapsed,result.steps,s.x[0],s.pc,result.superblock_dispatches);
    avz_native_execution_context_destroy(cpu); avz_native_block_cache_destroy(cache);
}
int main(int argc,char **argv) {
    if(argc>=2 && !strcmp(argv[1],"--benchmark")) {
        if(argc==3 && !strcmp(argv[2],"--unprepared")) prepared_enabled=0;
        benchmark(0); benchmark(1);
    }
    else {
#ifdef PINECONE_PREPARED_BENCHMARK
        prepared_enabled=0; correctness(); prepared_enabled=1;
#endif
        correctness();
        cache_transitions();
    }
    return 0;
}
