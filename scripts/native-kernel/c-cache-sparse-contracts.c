/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ARM64VizNative.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
static uint32_t instruction=0x91000400;
static int fetch(void *context,uint64_t pc,uint64_t *physical,uint32_t *word) {
    (void)context;*physical=pc;
    if(pc==0x1000) {*word=instruction;return 1;}
    if(pc==0x1004) {*word=0x14000000;return 1;}
    return 0;
}
static int denied(void *context,uint64_t pc,uint64_t *physical,uint32_t *word) {
    (void)context;(void)pc;(void)physical;(void)word;return 0;
}
static void verify(AVZNativeBlockCache *cache) {
    AVZNativeBlockKey key={.pc=0x1000};uint32_t status=0,unsupported=0;
    const AVZNativeDecodedBlock *block=avz_native_block_cache_get_or_decode(cache,&key,fetch,0,&status,&unsupported);
    assert(block && status==AVZ_NATIVE_BLOCK_DECODE_OK);
    assert(avz_native_decoded_block_instructions(block)[0].raw==instruction);
}
int main(int argc,char **argv) {
    const int sparse=argc>1&&!strcmp(argv[1],"sparse");
    AVZNativeBlockCache *caches[4];
    for(unsigned i=0;i<4;++i) {
        caches[i]=avz_native_block_cache_create();assert(caches[i]);
        if(sparse)assert(avz_native_block_cache_set_sparse_clear(caches[i],1));
        else avz_native_block_cache_clear(caches[i]);
    }
#ifdef __APPLE__
    mach_task_basic_info_data_t info={0};mach_msg_type_number_t count=MACH_TASK_BASIC_INFO_COUNT;
    assert(task_info(mach_task_self(),MACH_TASK_BASIC_INFO,(task_info_t)&info,&count)==KERN_SUCCESS);
    printf("%s four-cache RSS: %llu bytes\n",sparse?"sparse":"dense",(unsigned long long)info.resident_size);
#endif
    for(unsigned i=0;i<4;++i) {
        AVZNativeBlockCache *cache=caches[i];
        AVZNativeBlockKey key={.pc=0x1000};uint32_t status=0,unsupported=0;
        if(!sparse)assert(!avz_native_block_cache_get_or_decode(cache,&key,denied,0,&status,&unsupported));
        assert(avz_native_block_cache_set_sparse_clear(cache,1));
        for(unsigned round=0;round<16;++round) {
            instruction=0x91000400+(round<<10);avz_native_block_cache_clear(cache);verify(cache);
            assert(avz_native_block_cache_set_sparse_clear(cache,0));
            instruction+=1u<<10;avz_native_block_cache_clear(cache);verify(cache);
            assert(avz_native_block_cache_set_sparse_clear(cache,1));
            instruction+=1u<<10;verify(cache);
            instruction+=1u<<10;avz_native_block_cache_invalidate_physical_range(cache,0x1000,8);verify(cache);
        }
        avz_native_block_cache_destroy(cache);
    }
    puts("Sparse cache fresh/used/toggle/invalidation contracts passed");
}
