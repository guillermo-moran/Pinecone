/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ARM64VizNative.h"
#include "c-engine-privilege-policy.hpp"
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
static unsigned long long count{},denied{};
static void verify(std::uint32_t word) {
 AVZNativeInstruction decoded{};
 const bool old=avz_native_decode_instruction(word,&decoded) &&
  (decoded.kind==AVZ_NATIVE_OP_HALT || decoded.kind==AVZ_NATIVE_OP_EXCEPTION_RETURN ||
   decoded.kind==AVZ_NATIVE_OP_PSTATE_IMMEDIATE || word==0xd503207fU);
 const bool proposed=pinecone::detail::reject_el0_instruction(word);
 if(old!=proposed) {std::fprintf(stderr,"mismatch %08x old%d new%d kind%u\n",word,old,proposed,decoded.kind);std::exit(1);}
 ++count;denied+=old;
}
int main(int argc,char **argv) {
 const bool full=argc==2&&!std::strcmp(argv[1],"--full");
 if(argc>2||(argc==2&&!full)) {std::fprintf(stderr,"usage: privilege-contracts [--full]\n");return 2;}
 if(!full) {
  for(unsigned imm:{0U,1U,127U,32768U,65535U}) {
   const auto word=0xd4400000U|(imm<<5);verify(word);
   for(unsigned bit=0;bit<32;++bit)verify(word^(1u<<bit));
  }
  for(unsigned op=0;op<8;++op)for(unsigned imm=0;imm<16;++imm) {
   const auto word=0xd503401fU|(op<<5)|(imm<<8);verify(word);
   for(unsigned bit=0;bit<32;++bit)verify(word^(1u<<bit));
  }
  for(auto word:{0xd69f03e0U,0xd503207fU,0xd503205fU,0xd503201fU,0xd4000001U,0xd4000002U,0xd4000003U,0xd4200000U}) {
   verify(word);for(unsigned bit=0;bit<32;++bit)verify(word^(1u<<bit));
  }
  std::uint64_t state=0x123456789abcdef0ULL;
  for(unsigned n=0;n<16384;++n) {state^=state<<13;state^=state>>7;state^=state<<17;verify(std::uint32_t(state));}
  std::printf("Equivalent policy decisions: %llu; denied samples: %llu\n",count,denied);return 0;
 }

 for(unsigned imm=0;imm<65536;++imm) {
  const auto word=0xd4400000U|(imm<<5);verify(word);
  for(unsigned bit=0;bit<32;++bit)verify(word^(1u<<bit));
 }
 for(unsigned op=0;op<8;++op)for(unsigned imm=0;imm<16;++imm) {
  const auto word=0xd503401fU|(op<<5)|(imm<<8);verify(word);
  for(unsigned bit=0;bit<32;++bit)verify(word^(1u<<bit));
 }
 for(unsigned low=0;low<1048576;++low)verify(0xd5000000U|low);
 for(auto fixed:{0xd4000000U,0xd4200000U,0xd4400000U,0xd69f0000U})for(unsigned low=0;low<65536;++low)verify(fixed|low);
 std::uint64_t state=0x123456789abcdef0ULL;
 for(unsigned n=0;n<20000000;++n) {state^=state<<13;state^=state>>7;state^=state<<17;verify(std::uint32_t(state));}
 std::printf("Equivalent policy decisions: %llu; denied samples: %llu\n",count,denied);
}
