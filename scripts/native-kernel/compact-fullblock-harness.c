/* SPDX-License-Identifier: GPL-2.0-or-later */
#define main retained_core_main
#include "compact-core-harness.c"
#undef main
static void same(const State*a,const State*b){CHECK(!memcmp(a->x,b->x,sizeof a->x));CHECK(!memcmp(a->low,b->low,sizeof a->low)&&!memcmp(a->high,b->high,sizeof a->high));CHECK(a->sp==b->sp&&a->pc==b->pc&&a->pstate==b->pstate&&a->fpcr==b->fpcr&&a->fpsr==b->fpsr&&a->halted==b->halted);}
int main(void){unsigned count=0;for(unsigned store_op=0;store_op<2;store_op++)for(unsigned pos=0;pos<16;pos++){
 Fixture ref,fast;init(&ref);init(&fast);for(unsigned i=0;i<16;i++)ref.words[i]=fast.words[i]=0xb1000400;ref.words[pos]=fast.words[pos]=store_op?0xf9000023:0xf9400023;ref.deny=fast.deny=1;
 State seed=initial(BASE);seed.x[0]=UINT64_MAX;seed.x[1]=DATA;seed.x[3]=0xdedededededededeULL;
 load(&ref,&seed,0);AVZNativeChainResult r=run(&ref,64);State expected=store(&ref);CHECK(r.steps==pos&&expected.pc==BASE+pos*4&&expected.x[3]==seed.x[3]);
 fast.observe=1;fast.expected_pc=expected.pc;fast.expected_flags=expected.pstate;load(&fast,&seed,1);r=run(&fast,64);State actual=store(&fast);CHECK(r.steps==pos&&fast.observed);same(&actual,&expected);destroy(&ref);destroy(&fast);count++;
 }
 for(unsigned budget=1;budget<=65;budget++){
 Fixture ref,fast;init(&ref);init(&fast);for(unsigned i=0;i<15;i++)ref.words[i]=fast.words[i]=0xb1000400;ref.words[15]=fast.words[15]=0x17fffff1;State seed=initial(BASE);seed.x[0]=UINT64_MAX;
 load(&ref,&seed,0);AVZNativeChainResult expected_r=run(&ref,budget);State expected=store(&ref);load(&fast,&seed,1);AVZNativeChainResult actual_r=run(&fast,budget);State actual=store(&fast);CHECK(expected_r.steps==budget&&actual_r.steps==budget);same(&actual,&expected);destroy(&ref);destroy(&fast);count++;
 }
 printf("PASS full-block admission golden cases=%u (all fault prefixes, callbacks, exact partial/full budgets)\n",count);
}
