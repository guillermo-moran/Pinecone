/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Include private cache ownership so failure/capacity checks need no public API. */
#include <stddef.h>
#include <stdlib.h>
static void *storage_malloc(size_t);
static void *storage_calloc(size_t,size_t);
#define malloc storage_malloc
#define calloc storage_calloc
#include "../../Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizBlockCache.c"
#undef malloc
#undef calloc
#include <assert.h>
#include <stdio.h>

static int fail_payload,fail_arena;
static void *storage_malloc(size_t bytes) {
    if(fail_payload&&bytes<=sizeof(AVZDecodeScratch)&&bytes>=42) {
        fail_payload=0;
        return NULL;
    }
    return malloc(bytes);
}
static void *storage_calloc(size_t count,size_t size) {
    if(fail_arena&&count==AVZ_BLOCK_CACHE_ENTRY_COUNT&&size==sizeof(AVZDecodeScratch)) {
        fail_arena=0;
        return NULL;
    }
    return calloc(count,size);
}
static uint32_t first_word=0x91000400;
static int fetch(void *opaque,uint64_t pc,uint64_t *physical,uint32_t *word) {
    (void)opaque;
    *physical=pc;
    *word=(pc&4)?0x14000000:first_word;
    return 1;
}
static int denied(void *opaque,uint64_t pc,uint64_t *physical,uint32_t *word) {
    (void)opaque;(void)pc;(void)physical;(void)word;
    return 0;
}
static void check_mode(int exact) {
    AVZNativeBlockCache *cache=avz_native_block_cache_create();
    assert(cache&&avz_native_block_cache_set_sparse_clear(cache,1));
    if(exact)assert(avz_native_block_cache_enable_exact_payloads(cache));
    assert(!cache->default_payloads&&cache->decoded_payload_count==0);
    AVZNativeBlockKey key={.pc=0x1000};
    uint32_t status=0,unsupported=0;
    for(unsigned n=0;n<32;n++) {
        assert(!avz_native_block_cache_get_or_decode(cache,&key,denied,NULL,&status,&unsupported));
        assert(cache->decoded_payload_count==0&&!cache->default_payloads);
    }
    if(exact)fail_payload=1;else fail_arena=1;
    assert(!avz_native_block_cache_get_or_decode(cache,&key,fetch,NULL,&status,&unsupported));
    assert(status==AVZ_NATIVE_BLOCK_DECODE_RESOURCE_FAILURE&&cache->decoded_payload_count==0);
    assert(avz_native_block_cache_take_storage_failure(cache));
    assert(!avz_native_block_cache_take_storage_failure(cache));
    assert(!fail_payload&&!fail_arena);
    if(exact) {
        cache->batch_prefetch_active=1;fail_payload=1;
        assert(!avz_native_block_cache_get_or_decode(cache,&key,fetch,NULL,&status,&unsupported));
        assert(status==AVZ_NATIVE_BLOCK_DECODE_RESOURCE_FAILURE&&
            !avz_native_block_cache_take_storage_failure(cache)&&
            cache->decoded_payload_count==0);
        cache->batch_prefetch_active=0;
    }
    const AVZNativeDecodedBlock *block=avz_native_block_cache_get_or_decode(cache,&key,fetch,NULL,&status,&unsupported);
    assert(block&&status==AVZ_NATIVE_BLOCK_DECODE_OK&&cache->decoded_payload_count);
    assert(exact?!cache->default_payloads:!!cache->default_payloads);
    assert(!avz_native_block_cache_enable_exact_payloads(cache));
    const AVZNativeInstruction *saved=avz_native_decoded_block_instructions(block);
    assert(saved[0].raw==first_word);
    assert(avz_native_decoded_block_compact_ops(cache,block));
    avz_native_block_cache_clear(cache);
    assert(cache->decoded_payload_count==0&&cache->compact_stream_count==0);
    // Generic callbacks may still hold the current raw instruction pointer.
    // Its stable arena must survive clear and later slot recycling.
    if(!exact)assert(saved[0].raw==first_word);
    first_word=0x91001c00;
    block=avz_native_block_cache_get_or_decode(cache,&key,fetch,NULL,&status,&unsupported);
    assert(block&&block->instructions[0].raw==first_word);
    if(!exact)assert(saved[0].raw==first_word);
    avz_native_block_cache_invalidate_physical_range(cache,0x1000,8);
    assert(cache->decoded_payload_count==0&&cache->compact_stream_count==0);
    // Force repeated replacement within one set, using a bounded key search.
    size_t wanted=avz_block_set_index(avz_block_key_hash(cache,&key));
    unsigned installed=0;
    for(uint64_t pc=0x2000;pc<0x1000000&&installed<12;pc+=8) {
        key.pc=pc;
        if(avz_block_set_index(avz_block_key_hash(cache,&key))!=wanted)continue;
        block=avz_native_block_cache_get_or_decode(cache,&key,fetch,NULL,&status,&unsupported);
        assert(block&&avz_native_decoded_block_compact_ops(cache,block));
        installed++;
    }
    assert(installed==12);
    avz_native_block_cache_clear(cache);
    assert(cache->decoded_payload_count==0&&cache->compact_stream_count==0);
    avz_native_block_cache_destroy(cache);
}
static uint64_t continue_checkpoint(void *opaque,uint64_t a,uint64_t b,
    uint64_t c,uint64_t pc,uint64_t flags,uint64_t remaining) {
    (void)opaque;(void)a;(void)b;(void)c;(void)pc;(void)flags;
    return remaining;
}
static void resource_cpu_state(int exact) {
    AVZNativeBlockCache *cache=avz_native_block_cache_create();
    AVZNativeExecutionContext *cpu=avz_native_execution_context_create();
    assert(cache&&cpu&&avz_native_block_cache_set_sparse_clear(cache,1));
    if(exact)assert(avz_native_block_cache_enable_exact_payloads(cache));
    uint64_t before[31],low[32],high[32];
    for(unsigned n=0;n<31;n++)before[n]=UINT64_C(0x1234000000000000)+n;
    for(unsigned n=0;n<32;n++){low[n]=100+n;high[n]=200+n;}
    avz_native_execution_context_load(cpu,before,low,high,0x8000,0x1000,
        0xa0000000,0x00400000,0x10,0,0,0,0);
    first_word=0x91000400;
    if(exact)fail_payload=1;else fail_arena=1;
    AVZNativeBlockKey key={.pc=0x1000};
    AVZNativeChainResult result=avz_native_execution_context_run_cached_chain_checkpointed(
        cpu,cache,&key,1,1,1,1,continue_checkpoint,NULL,fetch,NULL,
        NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL);
    assert(result.status==AVZ_NATIVE_STATUS_RESOURCE_FAILURE&&
        result.decode_status==AVZ_NATIVE_BLOCK_DECODE_RESOURCE_FAILURE&&
        result.steps==0&&result.blocks==0);
    uint64_t after[31],after_low[32],after_high[32],sp,pc,flags,fpcr,fpsr;
    uint8_t halted;
    avz_native_execution_context_store(cpu,after,after_low,after_high,&sp,&pc,
        &flags,&fpcr,&fpsr,NULL,NULL,NULL,&halted);
    assert(!memcmp(before,after,sizeof(before))&&!memcmp(low,after_low,sizeof(low))&&
        !memcmp(high,after_high,sizeof(high))&&sp==0x8000&&pc==0x1000&&
        flags==0xa0000000&&fpcr==0x00400000&&fpsr==0x10&&!halted);
    assert(cache->decoded_payload_count==0&&cache->compact_stream_count==0&&
        !cache->default_payloads&&avz_native_block_cache_take_storage_failure(cache));
    result=avz_native_execution_context_run_cached_chain_checkpointed(
        cpu,cache,&key,1,1,1,1,continue_checkpoint,NULL,fetch,NULL,
        NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL);
    assert(result.steps==1&&avz_native_execution_context_pc(cpu)==0x1004);
    avz_native_execution_context_destroy(cpu);
    avz_native_block_cache_destroy(cache);
}
typedef struct {
    AVZNativeBlockCache *cache;
    uint32_t words[3];
    uint64_t value;
    unsigned writes;
} MutableFixture;
static int mutable_fetch(void *opaque,uint64_t pc,uint64_t *physical,uint32_t *word) {
    MutableFixture *fixture=opaque;
    if(pc<0x1000||pc>=0x100c||(pc&3))return 0;
    *physical=pc;*word=fixture->words[(pc-0x1000)/4];return 1;
}
static int clear_and_recycle(void *opaque,uint64_t address,uint8_t width,uint64_t value) {
    MutableFixture *fixture=opaque;
    assert(address==0x8000&&width==8);
    fixture->value=value;fixture->writes++;
    fixture->words[1]=0x91001c00;
    avz_native_block_cache_clear(fixture->cache);
    AVZNativeBlockKey key={.pc=0x1000};uint32_t status,unsupported;
    assert(avz_native_block_cache_get_or_decode(fixture->cache,&key,
        mutable_fetch,fixture,&status,&unsupported));
    return 1;
}
static void generic_callback_clear_and_recycle(void) {
    AVZNativeExecutionContext *cpu=avz_native_execution_context_create();
    MutableFixture fixture={.cache=avz_native_block_cache_create(),
        .words={0xf9000020,0x91000400,0x14000000}};
    assert(cpu&&fixture.cache);
    uint64_t x[31]={3,0x8000};
    avz_native_execution_context_load(cpu,x,NULL,NULL,0x9000,0x1000,
        0xa0000000,0,0,0,0,0,0);
    AVZNativeBlockKey key={.pc=0x1000};
    AVZNativeChainResult result=avz_native_execution_context_run_cached_chain_checkpointed(
        cpu,fixture.cache,&key,2,2,2,1,continue_checkpoint,NULL,
        mutable_fetch,&fixture,NULL,clear_and_recycle,
        NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,&fixture);
    uint64_t sp,pc,flags;uint8_t halted;
    avz_native_execution_context_store(cpu,x,NULL,NULL,&sp,&pc,&flags,
        NULL,NULL,NULL,NULL,NULL,&halted);
    assert(result.steps==2&&x[0]==10&&fixture.value==3&&fixture.writes==1&&
        sp==0x9000&&pc==0x1008&&flags==0xa0000000);
    avz_native_execution_context_destroy(cpu);
    avz_native_block_cache_destroy(fixture.cache);
}
int main(void) {
    check_mode(0);
    check_mode(1);
    resource_cpu_state(0);
    resource_cpu_state(1);
    generic_callback_clear_and_recycle();
    puts("Cache stable/exact payload allocation-failure/retry/replacement ownership passed");
    return 0;
}
