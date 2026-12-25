/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Public API regression: adjacent source pages can share an index bucket.
 * Invalidating a cross-page entry must not strand older bucket members. */
#include "ARM64VizNative.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define PAGE_A UINT64_C(0x8998000)
#define PAGE_B UINT64_C(0x8999000)
/* All three currently collide in bucket907; C is outside the changed range. */
#define PAGE_C UINT64_C(0x88f7000)
#define CROSS_VA UINT64_C(0x400ffc)
#define TARGET_VA UINT64_C(0x500000)
#define TARGET2_VA UINT64_C(0x500020)
#define FIRST_VA UINT64_C(0x600000)
#define OTHER_VA UINT64_C(0x700000)
static void check(int ok,const char *why){if(!ok){fprintf(stderr,"FAIL %s\n",why);exit(1);}}
struct Memory { uint32_t target_word; unsigned fetches; };
static int fetch(void *opaque,uint64_t pc,uint64_t *physical,uint32_t *word){
    struct Memory *memory=opaque;memory->fetches++;
    if(pc==CROSS_VA){*physical=PAGE_A+4092;*word=0x91000400;return 1;}
    if(pc==CROSS_VA+4){*physical=PAGE_B;*word=0x14000000;return 1;}
    if(pc==TARGET_VA){*physical=PAGE_B+256;*word=memory->target_word;return 1;}
    if(pc==TARGET2_VA){*physical=PAGE_B+512;*word=0x14000000;return 1;}
    if(pc==FIRST_VA){*physical=PAGE_A+256;*word=0x14000000;return 1;}
    if(pc==OTHER_VA){*physical=PAGE_C+256;*word=0x14000000;return 1;}
    return 0;
}
static const AVZNativeDecodedBlock *decode(AVZNativeBlockCache *cache,
    struct Memory *memory,uint64_t pc){
    AVZNativeBlockKey key={.pc=pc};uint32_t status=99,unsupported=0;
    const AVZNativeDecodedBlock *block=avz_native_block_cache_get_or_decode(
        cache,&key,fetch,memory,&status,&unsupported);
    check(block&&status==AVZ_NATIVE_BLOCK_DECODE_OK,"public decode");
    check(avz_native_decoded_block_pc(block)==pc,"virtual PC remains distinct from physical source");
    return block;
}
static void run(unsigned mode,int sparse){
    AVZNativeBlockCache *cache=avz_native_block_cache_create();check(cache!=NULL,"cache");
    check(avz_native_block_cache_set_sparse_clear(cache,sparse),"clear mode");
    struct Memory memory={.target_word=0x14000000};
    const AVZNativeDecodedBlock *target=decode(cache,&memory,TARGET_VA);
    const AVZNativeDecodedBlock *target2=decode(cache,&memory,TARGET2_VA);
    const AVZNativeDecodedBlock *first=decode(cache,&memory,FIRST_VA);
    const AVZNativeDecodedBlock *cross=decode(cache,&memory,CROSS_VA);
    const AVZNativeDecodedBlock *other=decode(cache,&memory,OTHER_VA);
    uint64_t ts=avz_native_decoded_block_serial(cache,target),t2s=avz_native_decoded_block_serial(cache,target2),fs=avz_native_decoded_block_serial(cache,first),cs=avz_native_decoded_block_serial(cache,cross),os=avz_native_decoded_block_serial(cache,other);
    check(ts&&t2s&&fs&&cs&&os,"all initial serials resident");
    check(avz_native_decoded_block_instruction_count(cross)==2&&avz_native_decoded_block_code_page_count(cross)==2,"cross-page body");
    check(avz_native_decoded_block_physical_code_page(cross,0)==PAGE_A&&avz_native_decoded_block_physical_code_page(cross,1)==PAGE_B,"physical source enrollment");
    const uint64_t *old_token=avz_native_decoded_block_serial_token(cache,target);
    check(old_token&&*old_token==ts,"stable serial token");
    /* Source invalidation takes physical addresses, not virtual code PCs. */
    avz_native_block_cache_invalidate_physical_range(cache,CROSS_VA,8192);
    avz_native_block_cache_invalidate_physical_range(cache,PAGE_B,0);
    check(avz_native_decoded_block_serial(cache,target)==ts&&avz_native_decoded_block_serial(cache,cross)==cs,"unrelated virtual/empty ranges preserve source");
    uint64_t start=mode==0?PAGE_B:mode==1?PAGE_A:mode==2?PAGE_B+256:PAGE_A+4095;
    uint64_t length=mode==0?4096:mode==1?8192:mode==2?1:2;
    avz_native_block_cache_invalidate_physical_range(cache,start,length);
    check(avz_native_decoded_block_serial(cache,other)==os,"unrelated colliding bucket node survives");
    check(avz_native_decoded_block_serial(cache,target)==(mode==3?ts:0),"older target entry invalidated despite sibling unlink");
    check(avz_native_decoded_block_serial(cache,target2)==(mode==2||mode==3?t2s:0),"other target exact overlap");
    check(avz_native_decoded_block_serial(cache,first)==(mode==1?0:fs),"first-page-only neighbor precise overlap");
    check(avz_native_decoded_block_serial(cache,cross)==(mode==2?cs:0),"cross-page entry invalidates once");
    check(avz_native_block_cache_statistics(cache).invalidations==(mode==0?3u:mode==1?4u:1u),"exact unique invalidation count");
    if(mode!=3){
        check(*old_token!=ts,"old borrowed serial cannot validate stale target");
        memory.target_word=0x14000001;unsigned before=memory.fetches;
        const AVZNativeDecodedBlock *fresh=decode(cache,&memory,TARGET_VA);
        check(memory.fetches>before&&avz_native_decoded_block_serial(cache,fresh)!=ts,"invalidation forces fresh serial and fetch");
        check(avz_native_decoded_block_instructions(fresh)[0].raw==memory.target_word,"replacement source bytes decoded");
        check(avz_native_decoded_block_physical_code_page(fresh,0)==PAGE_B,"refill physical source mapping");
    }
    avz_native_block_cache_destroy(cache);
}
int main(void){for(int sparse=0;sparse<=1;sparse++)for(unsigned mode=0;mode<4;mode++)run(mode,sparse);puts("PASS public cache range invalidation: sibling collision, unrelated nodes, byte/two-page overlap, serial/refetch and virtual/physical addressing");return 0;}
