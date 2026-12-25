/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Verify the full SHA256 instruction family at the real native CPU boundary. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include <arm_neon.h>
namespace {
std::uint64_t random_state=UINT64_C(0x7f4a7c159e3779b9);
std::uint64_t random_word(){random_state^=random_state<<13;random_state^=random_state>>7;random_state^=random_state<<17;return random_state;}
std::array<std::byte,16> hardware(const arm64::CpuState &cpu,unsigned mode,unsigned d,unsigned n,unsigned m){
 std::uint32_t dst[4],lhs[4],rhs[4],out[4];
 std::memcpy(dst,cpu.vectors[d].bytes.data(),16);std::memcpy(lhs,cpu.vectors[n].bytes.data(),16);std::memcpy(rhs,cpu.vectors[m].bytes.data(),16);
 const auto a=vld1q_u32(dst),b=vld1q_u32(lhs),c=vld1q_u32(rhs);uint32x4_t result;
 switch(mode){case 0:result=vsha256hq_u32(a,b,c);break;case 1:result=vsha256h2q_u32(a,b,c);break;case 2:result=vsha256su0q_u32(a,b);break;default:result=vsha256su1q_u32(a,b,c);break;}
 vst1q_u32(out,result);std::array<std::byte,16> bytes{};std::memcpy(bytes.data(),out,16);return bytes;
}
}
int main(){
 uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};Fixture f(false);
 const unsigned aliases[][3]={{0,1,2},{0,0,2},{0,1,0},{0,0,0},{0,1,1},{31,30,29},{31,31,31},{2,31,31}};
 unsigned cases=0;std::uint64_t host_fpcr{},host_fpsr{};asm volatile("mrs %0,fpcr":"=r"(host_fpcr));asm volatile("mrs %0,fpsr":"=r"(host_fpsr));
 for(unsigned mode=0;mode<4;mode++)for(const auto &a:aliases){
  const unsigned d=a[0],n=a[1],m=a[2];const std::uint32_t base=mode==0?0x5e004000:mode==1?0x5e005000:mode==2?0x5e282800:0x5e006000;
  f.program({base|(n<<5)|d|(mode==2?0:m<<16),0xd4000001});
  for(unsigned trial=0;trial<256;trial++){
   arm64::CpuState cpu;cpu.pc=code;cpu.sp=data+page;cpu.tls=random_word();cpu.nzcv=0xa0000000;cpu.fpcr=0x01400000;cpu.fpsr=0x0800009f;
   for(auto &x:cpu.registers)x=random_word();
   for(auto &v:cpu.vectors)for(unsigned i=0;i<16;i+=8){auto word=random_word();std::memcpy(v.bytes.data()+i,&word,8);}
   const auto original=cpu;const auto expected=hardware(original,mode,d,n,m);
   const auto result=f.run(cpu,2);
   check(result.reason==ExitReason::system_call&&result.retired_instructions==2&&cpu.pc==code+8,"SHA2 decoded family completes precisely");
   check(cpu.registers==original.registers&&cpu.sp==original.sp&&cpu.tls==original.tls&&cpu.nzcv==original.nzcv&&cpu.fpcr==original.fpcr&&cpu.fpsr==original.fpsr,"SHA2 preserves scalar, NZCV and FP state");
   for(unsigned v=0;v<32;v++)check(cpu.vectors[v].bytes==(v==d?expected:original.vectors[v].bytes),"SHA2 alias/V31 hardware differential and untouched vectors");
   cases++;
  }
 }
 std::uint64_t after_fpcr{},after_fpsr{};asm volatile("mrs %0,fpcr":"=r"(after_fpcr));asm volatile("mrs %0,fpsr":"=r"(after_fpsr));
 check(host_fpcr==after_fpcr&&host_fpsr==after_fpsr,"SHA2 native boundary restores host FP environment");
 std::printf("Native SHA2 family contracts passed: %u hardware differential cases, all four operations, aliases/V31 and full CPU/FP state\n",cases);
}
