/* Native C callback ownership contract: the default path still protects cache
 * mutation; an explicit opt-in skips only guards made redundant by the owner. */
#include "ARM64VizNative.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"line %d: %s\n",__LINE__,#x);exit(1);}}while(0)
enum {BASE=0x1000,DATA=0x8000};
typedef struct {uint32_t words[16];uint64_t data,callbacks;int mutate;AVZNativeBlockCache *cache;} Fixture;
static int fetch(void*p,uint64_t address,uint64_t*physical,uint32_t*word){if(address<BASE||address>=BASE+64||(address&3))return 0;*physical=address;*word=((Fixture*)p)->words[(address-BASE)/4];return 1;}
static int read_data(void*p,uint64_t address,uint8_t width,uint64_t*value){Fixture*f=p;if(address!=DATA||width!=8)return 0;f->callbacks++;*value=f->data;return 1;}
static int write_data(void*p,uint64_t address,uint8_t width,uint64_t value){Fixture*f=p;if(address!=DATA||width!=8)return 0;f->callbacks++;f->data=value;if(f->mutate){f->mutate=0;f->words[1]=0x91001c00;avz_native_block_cache_invalidate_physical_range(f->cache,BASE,64);}return 1;}
static uint64_t checkpoint(void*p,uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t remaining){(void)p;(void)a;(void)b;(void)c;(void)d;(void)e;return remaining;}
static AVZNativeChainResult run(AVZNativeExecutionContext*cpu,Fixture*f,uint64_t budget){AVZNativeBlockKey key={.pc=avz_native_execution_context_pc(cpu),.current_el=0};return avz_native_execution_context_run_cached_chain_checkpointed(cpu,f->cache,&key,budget,budget,budget,1024,checkpoint,NULL,fetch,f,read_data,write_data,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,f);}
static void load(AVZNativeExecutionContext*cpu,uint64_t value){uint64_t x[31]={0};x[0]=value;x[1]=DATA;avz_native_execution_context_load(cpu,x,NULL,NULL,0,BASE,0,0,0,0,0,0,0);}
static uint64_t x0(AVZNativeExecutionContext*cpu){uint64_t x[31],sp,pc,flags;uint8_t halted;avz_native_execution_context_store(cpu,x,NULL,NULL,&sp,&pc,&flags,NULL,NULL,NULL,NULL,NULL,&halted);return x[0];}
static unsigned cases;
static void mutable_default(int reload){
 AVZNativeExecutionContext*cpu=avz_native_execution_context_create();Fixture f={.words={0xf9000020,0x91000400,0x14000000},.mutate=1,.cache=avz_native_block_cache_create()};CHECK(cpu&&f.cache);load(cpu,3);
 if(reload){avz_native_execution_context_set_cache_preserving_callbacks(cpu,1);load(cpu,3);}
 AVZNativeChainResult r=run(cpu,&f,2);CHECK(r.steps==2&&avz_native_execution_context_pc(cpu)==BASE+8&&x0(cpu)==10&&f.data==3&&f.callbacks==1);
 r=run(cpu,&f,1);CHECK(r.steps==1&&x0(cpu)==10&&avz_native_execution_context_pc(cpu)==BASE+8);
 avz_native_execution_context_destroy(cpu);avz_native_block_cache_destroy(f.cache);cases++;
}
static void immutable_memory(int enabled){
 AVZNativeExecutionContext*cpu=avz_native_execution_context_create();Fixture f={.cache=avz_native_block_cache_create()};CHECK(cpu&&f.cache);
 // 1ADD/1STR/1LDR per iteration, followed by an unconditional back-edge.
 f.words[0]=0x91000400;f.words[1]=0xf9000020;f.words[2]=0xf9400022;f.words[3]=0x17fffffd;
 for(unsigned budget=1;budget<=131;budget++){f.callbacks=0;f.data=0;load(cpu,0);avz_native_execution_context_set_cache_preserving_callbacks(cpu,enabled);AVZNativeChainResult r=run(cpu,&f,budget);CHECK(r.steps==budget);uint64_t full=budget/4,tail=budget%4;CHECK(x0(cpu)==full+(tail>=1));CHECK(f.data==full+(tail>=2));CHECK(f.callbacks==full*2+(tail>=2)+(tail>=3));CHECK(avz_native_execution_context_pc(cpu)==BASE+tail*4);cases++;}
 // The contract applies only inside callbacks. External invalidation still
 // forces a new decoded block on the next entry, including enabled contexts.
 load(cpu,0);avz_native_execution_context_set_cache_preserving_callbacks(cpu,enabled);CHECK(run(cpu,&f,4).steps==4);
 f.words[0]=0x91001c00;avz_native_block_cache_invalidate_physical_range(f.cache,BASE,64);CHECK(run(cpu,&f,1).steps==1);CHECK(x0(cpu)==8);cases++;
 avz_native_execution_context_destroy(cpu);avz_native_block_cache_destroy(f.cache);
}
int main(void){mutable_default(0);mutable_default(1);immutable_memory(0);immutable_memory(1);printf("PASS cache-preserving callback cases=%u (default mutation/reload/immutable budgets/external invalidation)\n",cases);return 0;}
