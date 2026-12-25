/* Explicit native-FP binding qualification for native-kernel embeddings.
 * Default/full-system callers retain their previous unbound FP behavior. */
#include "ARM64VizNative.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"line %d: %s\n",__LINE__,#x);exit(1);}}while(0)
#if defined(__aarch64__)
enum {BASE=0x1000};
typedef struct {uint32_t words[8];} Program;
static uint64_t native_fpcr(void){uint64_t v;__asm__ volatile("mrs %0,fpcr":"=r"(v)::"memory");return v;}
static uint64_t native_fpsr(void){uint64_t v;__asm__ volatile("mrs %0,fpsr":"=r"(v)::"memory");return v;}
static void environment(uint64_t c,uint64_t s){__asm__ volatile("msr fpcr,%0\n\tisb\n\tmsr fpsr,%1"::"r"(c),"r"(s):"memory");}
static int fetch(void *p,uint64_t va,uint64_t *pa,uint32_t *word){if(va<BASE||va>=BASE+32||(va&3))return 0;*pa=va;*word=((Program*)p)->words[(va-BASE)/4];return 1;}
static uint64_t checkpoint(void*p,uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t remaining){(void)p;(void)a;(void)b;(void)c;(void)d;(void)e;return remaining;}
static uint32_t reference(int divide,uint32_t a,uint32_t b,uint64_t control,uint64_t *status){uint32_t out;environment(control,0);if(divide)__asm__ volatile("fmov s1,%w1\n\tfmov s2,%w2\n\tfdiv s0,s1,s2\n\tfmov %w0,s0":"=r"(out):"r"(a),"r"(b):"s0","s1","s2","memory");else __asm__ volatile("fmov s1,%w1\n\tfmov s2,%w2\n\tfadd s0,s1,s2\n\tfmov %w0,s0":"=r"(out):"r"(a),"r"(b):"s0","s1","s2","memory");*status=native_fpsr()&AVZ_NATIVE_FPSR_ENVIRONMENT_MASK;return out;}
static uint64_t execute(AVZNativeExecutionContext *cpu,AVZNativeBlockCache *cache,Program *program,uint64_t budget){
 uint64_t retired=0;
 while(retired<budget){AVZNativeBlockKey key={.pc=avz_native_execution_context_pc(cpu),.current_el=0};uint64_t remaining=budget-retired;
 AVZNativeChainResult r=avz_native_execution_context_run_cached_chain_checkpointed(cpu,cache,&key,remaining,remaining,remaining,1,checkpoint,NULL,fetch,program,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL);CHECK(r.steps);retired+=r.steps;}
 return retired;
}
static unsigned cases;
static void arithmetic(int divide,uint32_t a,uint32_t b,uint64_t control,int clear_status){
 uint64_t saved_c=native_fpcr(),saved_s=native_fpsr(),expected_status;
 uint32_t expected=reference(divide,a,b,control,&expected_status);
 Program program={{clear_status?0xd51b4420:0xd51b4400,divide?0x1e221820:0x1e222820,0xd53b4424,0xd53b4403,0x14000000}};
 AVZNativeExecutionContext *cpu=avz_native_execution_context_create();AVZNativeBlockCache *cache=avz_native_block_cache_create();CHECK(cpu&&cache);
 uint64_t x[31]={0},low[32]={0},high[32]={0},sp=0,pc=BASE,flags=0,fpcr=0,fpsr=0;uint8_t halted=0;
 x[0]=clear_status?0:control;low[1]=a;low[2]=b;
 avz_native_execution_context_load(cpu,x,low,high,0,BASE,0,0,1u<<27,0,0,0,0);
 avz_native_execution_context_set_native_fp_environment(cpu,1);
 environment(0,0);
 uint64_t retired=execute(cpu,cache,&program,4);
 avz_native_execution_context_store(cpu,x,low,high,&sp,&pc,&flags,&fpcr,&fpsr,NULL,NULL,NULL,&halted);
 CHECK(retired==4&&pc==BASE+16);CHECK((uint32_t)low[0]==expected);
 uint64_t cumulative=expected_status|(clear_status?0:1u<<27);
 CHECK(fpsr==cumulative&&x[4]==cumulative);CHECK(fpcr==(clear_status?0:control));CHECK(x[3]==fpcr);
 avz_native_execution_context_destroy(cpu);avz_native_block_cache_destroy(cache);
 environment(saved_c,saved_s);CHECK(native_fpcr()==saved_c&&native_fpsr()==saved_s);cases++;
}
static void reload_disables_binding(void){
 uint64_t saved_c=native_fpcr(),saved_s=native_fpsr();
 AVZNativeExecutionContext *cpu=avz_native_execution_context_create();AVZNativeBlockCache *cache=avz_native_block_cache_create();CHECK(cpu&&cache);
 uint64_t x[31]={0},sp=0,pc=BASE,flags=0,fpcr=0,fpsr=0;uint8_t halted=0;Program program={{0xd51b4400,0xd53b4401,0x14000000}};x[0]=1u<<22;
 avz_native_execution_context_load(cpu,x,NULL,NULL,0,BASE,0,0,0,0,0,0,0);avz_native_execution_context_set_native_fp_environment(cpu,1);
 avz_native_execution_context_load(cpu,x,NULL,NULL,0,BASE,0,0,0,0,0,0,0);environment(0,0);
 uint64_t retired=execute(cpu,cache,&program,2);
 CHECK(retired==2);CHECK(native_fpcr()==0);avz_native_execution_context_store(cpu,x,NULL,NULL,&sp,&pc,&flags,&fpcr,&fpsr,NULL,NULL,NULL,&halted);CHECK(x[1]==(1u<<22)&&fpcr==x[1]);
 avz_native_execution_context_destroy(cpu);avz_native_block_cache_destroy(cache);environment(saved_c,saved_s);cases++;
}
int main(void){
 for(unsigned mode=0;mode<4;mode++)arithmetic(0,0x3f800000,0x33800000,(uint64_t)mode<<22,0);
 arithmetic(1,0x00800000,0x40000000,0,0);arithmetic(1,0x00800000,0x40000000,1u<<24,0);
 arithmetic(1,0x3f800000,0,0,0);arithmetic(1,0,0,0,1);
 reload_disables_binding();printf("PASS native FP environment cases=%u (rounding/FZ/exceptions/QC/clear/reload/host restoration)\n",cases);return 0;
}
#else
int main(void){puts("SKIP native FP environment requires ARM64 host");return 0;}
#endif
