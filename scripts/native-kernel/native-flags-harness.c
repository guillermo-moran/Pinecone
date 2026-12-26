/* Focused qualification of the production C flag primitive. This translation
 * unit includes that source to reach its private helper; do not also link a
 * separate ARM64VizNative.o. No alternate CPU implementation is installed. */
#include "../../Dependencies/Pinecone64/Sources/ARM64VizNative/ARM64VizNative.c"
#include <inttypes.h>
#include <stdio.h>

static uint64_t portable_flags(uint64_t a,uint64_t b,int carry,unsigned bits,uint64_t *out) {
    const uint64_t mask=bits==64?UINT64_MAX:UINT32_MAX;
    const uint64_t sign=UINT64_C(1)<<(bits-1);
    const unsigned __int128 sum=(unsigned __int128)a+b+(carry?1u:0u);
    *out=(uint64_t)sum&mask;
    return ((*out&sign)?UINT64_C(0x80000000):0) |
        (*out==0?UINT64_C(0x40000000):0) |
        ((sum>>bits)!=0?UINT64_C(0x20000000):0) |
        (((a^*out)&(b^*out)&sign)?UINT64_C(0x10000000):0);
}
static unsigned cases;

static void compare_conditions(void) {
    for (unsigned nzcv = 0; nzcv < 16; nzcv++) {
        const int n = !!(nzcv & 8), z = !!(nzcv & 4);
        const int c = !!(nzcv & 2), v = !!(nzcv & 1);
        const int positive[] = {z, c, n, v, c && !z, n == v, !z && n == v, 1};
        for (unsigned condition = 0; condition <= UINT8_MAX; condition++) {
            int expected = condition < 16 ? positive[condition / 2] : 0;
            if ((condition & 1) && condition != 15) expected = !expected;
            const uint64_t flags = (uint64_t)nzcv << 28 | UINT64_C(0x18003c5);
            if (condition_holds((uint8_t)condition, flags) != expected) {
                fprintf(stderr, "condition mismatch cond=%u NZCV=%u\n", condition, nzcv);
                exit(1);
            }
        }
    }
    puts("PASS native condition and NZCV combinations=4096");
}
static void compare_flags(uint64_t a,uint64_t b,int carry,unsigned bits) {
    uint64_t expected,actual;
    uint64_t f=portable_flags(a,b,carry,bits,&expected);
    uint64_t g=add_with_carry_nzcv(a,b,carry,bits,&actual);
    if(expected!=actual||f!=g) {
        fprintf(stderr,"flags mismatch bits=%u a=%016"PRIx64" b=%016"PRIx64" carry=%d expected=%016"PRIx64"/%08"PRIx64" actual=%016"PRIx64"/%08"PRIx64"\n",bits,a,b,carry,expected,f,actual,g);
        exit(1);
    }
    cases++;
}
int main(void) {
    compare_conditions();
    uint64_t rng=UINT64_C(0x123456789abcdef);
    const uint64_t edges[]={0,1,2,UINT64_C(0x7fffffff),UINT64_C(0x80000000),UINT32_MAX,UINT64_C(0x100000000),UINT64_C(0x7fffffffffffffff),UINT64_C(0x8000000000000000),UINT64_MAX-1,UINT64_MAX};
    for(unsigned bits=32;bits<=64;bits+=32) {
        for(unsigned i=0;i<100000;i++) {
            rng^=rng<<13;rng^=rng>>7;rng^=rng<<17;uint64_t a=rng;
            rng^=rng<<13;rng^=rng>>7;rng^=rng<<17;uint64_t b=rng;
            if(bits==32){a=(uint32_t)a;b=(uint32_t)b;}
            compare_flags(a,b,0,bits);compare_flags(a,b,1,bits);
        }
        for(unsigned i=0;i<sizeof(edges)/sizeof(edges[0]);i++)
            for(unsigned j=0;j<sizeof(edges)/sizeof(edges[0]);j++)
                for(unsigned carry=0;carry<2;carry++)
                    compare_flags(edges[i],edges[j],carry,bits);
    }
    printf("PASS production native flags cases=%u (32/64-bit random, carry, overflow, zero and noncanonical fallback)\n",cases);
    return 0;
}
