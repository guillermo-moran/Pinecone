/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Checkpoint callbacks can revoke native optimization eligibility or change
 * the MMU key; prepared edges must return to validated outer dispatch. */
#define main retained_core_main
#include "compact-core-harness.c"
#undef main
typedef struct {Fixture*f;AVZNativeSparseRAM alt;AVZNativeBlockKey *key;unsigned mode;} Eligibility;
static uint64_t changed_eligibility(void *opaque,uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t rem){Eligibility*q=opaque;uint64_t n=checkpoint(q->f,a,b,c,d,e,rem);if(q->f->checkpoints==1){if(q->mode==0)avz_native_execution_context_set_cache_preserving_callbacks(q->f->cpu,0);else if(q->mode==1)avz_native_execution_context_bind_sparse_ram(q->f->cpu,&q->alt);else q->key->sctlr_el1^=4;}return n;}
int main(void){for(unsigned m=0;m<3;m++){Fixture f;init(&f);f.words[0]=0x91000400;f.words[1]=0x14000003;f.words[4]=0x91000800;f.words[5]=0x17fffffb;State seed=initial(BASE);seed.x[0]=0;load(&f,&seed,1);CHECK(run(&f,32).steps==32);uint64_t decodes=avz_native_block_cache_statistics(f.cache).decodes;load(&f,&seed,1);AVZNativeBlockKey key={.pc=BASE};Eligibility q={.f=&f,.alt=f.ram,.key=&key,.mode=m};AVZNativeChainResult r=avz_native_execution_context_run_cached_chain_checkpointed(f.cpu,f.cache,&key,8,8,8,1,changed_eligibility,&q,fetch,&f,avz_native_sparse_ram_read,avz_native_sparse_ram_write,can_access,NULL,read_system,NULL,NULL,NULL,synchronous,NULL,&f.ram);State out=store(&f);CHECK(r.steps==8&&r.blocks==4&&f.checkpoints==4&&out.pc==BASE&&out.x[0]==6);if(m<2)CHECK(r.superblock_hits>=2);else CHECK(avz_native_block_cache_statistics(f.cache).decodes>decodes);destroy(&f);}puts("PASS callback eligibility revoke/rebind/MMU-key changes");}
