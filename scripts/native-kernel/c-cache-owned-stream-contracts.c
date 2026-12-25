/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Public/private API ownership proof: no cache implementation inclusion. */
#include "ARM64VizNative.h"
#include "ARM64VizBlockStorage.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"owned-stream:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
static unsigned created, destroyed, live, peak;
struct Payload { uint64_t magic, serial; };
static void release(void *opaque) {
    struct Payload *p = opaque;
    CHECK(p && p->magic == UINT64_C(0x73747265616d6f77));
    p->magic = 0; free(p); destroyed++; CHECK(live); live--;
}
static struct Payload *allocate(uint64_t serial) {
    struct Payload *p = malloc(sizeof(*p)); CHECK(p);
    *p = (struct Payload){UINT64_C(0x73747265616d6f77),serial};
    created++; live++; if (live > peak) peak = live; return p;
}
static int fetch(void *opaque,uint64_t pc,uint64_t *physical,uint32_t *word) {
    if (opaque) return 0;
    *physical = pc; *word = 0x14000000; return 1; /* B . */
}
static const AVZNativeDecodedBlock *decode(AVZNativeBlockCache *cache,uint64_t pc) {
    AVZNativeBlockKey key={.pc=pc}; uint32_t status=99,raw=0;
    const AVZNativeDecodedBlock *b=avz_native_block_cache_get_or_decode(
        cache,&key,fetch,NULL,&status,&raw);
    CHECK(b && status==AVZ_NATIVE_BLOCK_DECODE_OK); return b;
}
static struct Payload *attach(AVZNativeBlockCache *cache,const AVZNativeDecodedBlock *b) {
    uint64_t serial=avz_native_decoded_block_serial(cache,b); CHECK(serial);
    struct Payload *p=allocate(serial);
    CHECK(avz_native_decoded_block_install_owned_stream(cache,b,p,release));
    CHECK(avz_native_decoded_block_owned_stream(cache,b)==p); return p;
}
int main(void) {
    AVZNativeBlockCache *cache=avz_native_block_cache_create(); CHECK(cache);
    const AVZNativeDecodedBlock *b=decode(cache,0x1000);
    struct Payload *rejected=allocate(1);
    CHECK(!avz_native_decoded_block_install_owned_stream(cache,b,rejected,release));
    CHECK(!avz_native_decoded_block_owned_stream(cache,b)); release(rejected);
    avz_native_block_cache_destroy(cache);

    cache=avz_native_block_cache_create(); CHECK(cache);
    CHECK(avz_native_block_cache_set_sparse_clear(cache,1));
    CHECK(avz_native_block_cache_enable_exact_payloads(cache));
    CHECK(!avz_native_decoded_block_install_owned_stream(cache,NULL,NULL,release));
    b=decode(cache,0x1000);
    struct Payload *p=attach(cache,b);
    const uint64_t *token=avz_native_decoded_block_serial_token(cache,b);
    uint64_t serial=*token,reset=avz_native_block_cache_reset_epoch(cache);
    CHECK(decode(cache,0x1000)==b && *token==serial);
    CHECK(avz_native_decoded_block_owned_stream(cache,b)==p);
    rejected=allocate(serial);
    CHECK(!avz_native_decoded_block_install_owned_stream(cache,b,rejected,release));
    release(rejected); /* A rejected install never consumes caller ownership. */
    const AVZNativeDecodedBlock *other=decode(cache,0x5000);
    struct Payload *other_payload=attach(cache,other);
    unsigned before=destroyed;
    avz_native_block_cache_invalidate_physical_range(cache,0x1000,4096);
    CHECK(destroyed==before+1 && !*token);
    CHECK(!avz_native_decoded_block_owned_stream(cache,b));
    CHECK(avz_native_decoded_block_owned_stream(cache,other)==other_payload);
    CHECK(avz_native_block_cache_reset_epoch(cache)==reset);
    rejected=allocate(serial);
    CHECK(!avz_native_decoded_block_install_owned_stream(cache,b,rejected,release));
    release(rejected);
    AVZNativeBlockCache *foreign=avz_native_block_cache_create(); CHECK(foreign);
    CHECK(avz_native_block_cache_enable_exact_payloads(foreign));
    CHECK(!avz_native_decoded_block_owned_stream(foreign,other));
    rejected=allocate(serial);
    CHECK(!avz_native_decoded_block_install_owned_stream(foreign,other,rejected,release));
    release(rejected); avz_native_block_cache_destroy(foreign);

    b=decode(cache,0x1000); CHECK(avz_native_decoded_block_serial(cache,b)!=serial);
    attach(cache,b);
    before=destroyed;
    avz_native_block_cache_clear(cache); CHECK(destroyed==before+2 && !live);
    avz_native_block_cache_clear(cache); CHECK(destroyed==before+2);
    /* Failed speculative/architectural decode never acquires a sidecar. */
    AVZNativeBlockKey bad={.pc=0x9000}; uint32_t status=0,raw=0;
    CHECK(!avz_native_block_cache_get_or_decode(cache,&bad,fetch,(void*)1,&status,&raw));
    CHECK(status==AVZ_NATIVE_BLOCK_DECODE_FETCH_FAULT && !live);
    /* More source slots than capacity: eviction frees exactly its source,
     * while sidecars for resident sources remain stable and bounded. */
    for (unsigned i=0;i<32784;i++) attach(cache,decode(cache,UINT64_C(0x100000)+(uint64_t)i*4096));
    CHECK(avz_native_block_cache_statistics(cache).evictions>0);
    CHECK(live<=32768 && peak<=32769);
    avz_native_block_cache_destroy(cache);
    CHECK(!live && destroyed==created);
    printf("PASS source-owned stream lifetime: created=%u destroyed=%u peak=%u; reject/default/fault/invalidate/refill/clear/eviction/destroy\n",created,destroyed,peak);
    return 0;
}
