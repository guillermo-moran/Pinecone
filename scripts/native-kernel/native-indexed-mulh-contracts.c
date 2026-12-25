/* Indexed SQDMULH/SQRDMULH hardware differential and precise budget proof. */
#include "ARM64VizNative.h"
#include <arm_neon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void check(int ok,const char *why){if(!ok){fprintf(stderr,"FAIL %s\n",why);abort();}}
static uint64_t random_state=0xdeadbeef01234567;
static uint64_t random64(void){random_state^=random_state<<13;random_state^=random_state>>7;random_state^=random_state<<17;return random_state;}
static void expected(unsigned bits,int round,unsigned lanes,const uint64_t in[2],uint64_t selected,uint64_t out[2],uint64_t *fpsr){
 uint64_t saved;__asm__ volatile("mrs %0,fpsr":"=r"(saved));__asm__ volatile("msr fpsr,%0"::"r"(*fpsr):"memory");
 if(bits==16){int16x8_t a=vld1q_s16((const int16_t*)in),b=vdupq_n_s16((int16_t)selected);int16x8_t v=round?vqrdmulhq_s16(a,b):vqdmulhq_s16(a,b);vst1q_s16((int16_t*)out,v);}
 else{int32x4_t a=vld1q_s32((const int32_t*)in),b=vdupq_n_s32((int32_t)selected);int32x4_t v=round?vqrdmulhq_s32(a,b):vqdmulhq_s32(a,b);vst1q_s32((int32_t*)out,v);}
 __asm__ volatile("mrs %0,fpsr":"=r"(*fpsr));__asm__ volatile("msr fpsr,%0"::"r"(saved):"memory");
 // Hardware vector reference uses inactive lanes too; tests zero those inputs
 // so scalar/64-bit shapes cannot acquire QC from an inactive product.
 memset((unsigned char*)out+lanes*bits/8,0,16-lanes*bits/8);
}
int main(void){unsigned cases=0;
 for(unsigned bits=16;bits<=32;bits*=2)for(unsigned round=0;round<2;round++)for(unsigned shape=0;shape<3;shape++)for(unsigned lane=0;lane<128/bits;lane++)for(unsigned alias=0;alias<3;alias++)for(unsigned sample=0;sample<32;sample++){
  unsigned rm=bits==16?7:31,rn=23,rd=alias==0?20:alias==1?rn:rm,lanes=shape==2?1:(shape?128:64)/bits;
  unsigned h=lane>>(bits==16?2:1),l=(lane>>(bits==16?1:0))&1,m=bits==16?lane&1:rm>>4;
  uint32_t word=0x0f00c000|((bits==16?1u:2u)<<22)|(shape?0x40000000u:0)|(shape==2?0x10000000u:0)|(round<<12)|(h<<11)|(l<<21)|(m<<20)|((rm&15)<<16)|(rn<<5)|rd;
  AVZNativeInstruction instructions[2];check(avz_native_decode_instruction(0x91000400,instructions),"decode prefix");check(avz_native_decode_instruction(word,instructions+1),"decode indexed family");
  check(instructions[1].kind==AVZ_NATIVE_OP_SIMD_SATURATING_MULTIPLY_HIGH&&instructions[1].condition==lane&&instructions[1].rm==rm,"indexed register/lane decode");
  uint64_t original_low[32],original_high[32];for(unsigned i=0;i<32;i++){original_low[i]=random64();original_high[i]=random64();}
  uint64_t input[2]={original_low[rn],original_high[rn]},source[2]={original_low[rm],original_high[rm]};
  // Include exact saturation and rounding boundaries, including INT_MIN^2.
  uint64_t selected=0;memcpy(&selected,(unsigned char*)source+lane*bits/8,bits/8);selected&=bits==16?0xffff:0xffffffff;
  if(sample<4){selected=sample==0?(UINT64_C(1)<<(bits-1)):sample==1?1:sample==2?((UINT64_C(1)<<(bits-1))-1):UINT64_MAX;for(unsigned n=0;n<lanes;n++)memcpy((unsigned char*)input+n*bits/8,&selected,bits/8);memcpy((unsigned char*)source+lane*bits/8,&selected,bits/8);}
  memset((unsigned char*)input+lanes*bits/8,0,16-lanes*bits/8);original_low[rn]=input[0];original_high[rn]=input[1];original_low[rm]=source[0];original_high[rm]=source[1];
  uint64_t wanted[2],wanted_fpsr=(sample&1)?(UINT64_C(1)<<27)|1:1;expected(bits,round,lanes,input,selected,wanted,&wanted_fpsr);
  for(unsigned budget=0;budget<=2;budget++){
   uint64_t x[31],lo[32],hi[32],sp=0x123400,pc=0x400000,nzcv=0xb0000000,fpcr=0,fpsr=(sample&1)?(UINT64_C(1)<<27)|1:1;uint8_t halted=0;for(unsigned i=0;i<31;i++)x[i]=0x12340000+i;memcpy(lo,original_low,sizeof lo);memcpy(hi,original_high,sizeof hi);
   AVZNativeBlockResult r=avz_native_run_threaded_decoded_block_full_registers(instructions,2,pc,budget,x,lo,hi,&sp,&pc,&nzcv,&fpcr,&fpsr,&halted,NULL,NULL,NULL,NULL,NULL);
   check(r.steps==budget&&pc==0x400000+4*budget&&sp==0x123400&&nzcv==0xb0000000&&!halted,"precise budget/prefix/PC/SP/NZCV");for(unsigned i=0;i<31;i++)check(x[i]==0x12340000+i+(i==0&&budget>0),"GPR unchanged except prefix");
   for(unsigned i=0;i<32;i++)check(lo[i]==(budget==2&&i==rd?wanted[0]:original_low[i])&&hi[i]==(budget==2&&i==rd?wanted[1]:original_high[i]),"hardware differential full vectors/aliases");check(fpsr==(budget==2?wanted_fpsr:((sample&1)?(UINT64_C(1)<<27)|1:1)),"sticky QC and inactive lanes");cases++;
  }
 }
 AVZNativeInstruction d;check(avz_native_decode_instruction(0x4f67d2f4,&d)&&d.rd==20&&d.rn==23&&d.rm==7&&d.condition==2,"indexed SIMD regression instruction decodes");
 check(!avz_native_decode_instruction(0x0f00c000,&d)&&!avz_native_decode_instruction(0x0fc0c000,&d),"reserved element sizes rejected");printf("PASS indexed SQDMULH/SQRDMULH %u hardware/budget/alias cases\n",cases);return 0;
}
