/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "c-engine-adapter.hpp"
#include "c-engine-raster.hpp"
#include "cpu/engine_factory.hpp"
#include "memory/static_guest_memory.hpp"
#include "platform/run_routing.hpp"
#include "runtime/context.hpp"
#include "uml_darwin_static_mmu.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>
namespace {
using namespace uml::cpu;
using uml::memory::MemoryAccess;
constexpr std::uint64_t code=0x400000,data=0x600000,page=4096;
void check(bool ok,const char *text) {if(!ok){std::fprintf(stderr,"FAILED: %s\n",text);std::exit(1);}}
struct Fixture {
 std::FILE *file=std::tmpfile();uml::memory::StaticGuestMemory memory;
 std::unique_ptr<CpuEngine> engine;
 explicit Fixture(bool reference):engine(reference?make_cpu_engine(EngineKind::gadgets):pinecone::make_c_engine()) {
 check(file&&engine&&ftruncate(fileno(file),8192)==0,"fixture file");check(darwin_uml_static_vm_activate(1)==0,"activate");
 check(darwin_uml_static_vm_map_generation(1,(void*)code,fileno(file),0,page,PROT_READ|PROT_EXEC,1,0)==0,"code map");
 check(darwin_uml_static_vm_map_generation(1,(void*)data,fileno(file),page,page,PROT_READ|PROT_WRITE,0,1)==0,"data map");}
 ~Fixture(){engine.reset();check(darwin_uml_static_vm_destroy(1)==0,"destroy");std::fclose(file);}
 void program(std::initializer_list<std::uint32_t> words,std::size_t offset=0) {check(pwrite(fileno(file),words.begin(),words.size()*4,offset)==ssize_t(words.size()*4),"write code");check(darwin_uml_static_vm_invalidate_code_generation(1,code,page)==0,"publish code");}
 ExecutionResult run(arm64::CpuState &cpu,std::size_t budget=512,BoundaryHook hook=nullptr,BoundaryProbe probe=nullptr) {ExecutionRequest request{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=1,.instruction_budget=budget,.boundary=hook,.boundary_probe=probe};return engine->run(request);}
 std::uint64_t value() {std::uint64_t x;check(pread(fileno(file),&x,8,page)==8,"read data");return x;}
 void value(std::uint64_t x){check(pwrite(fileno(file),&x,8,page)==8,"write data");}
};
bool boundary_return(arm64::CpuState &cpu,void*) noexcept {
 if(cpu.pc==code+4) {cpu.pc+=4;cpu.registers[8]=139;cpu.vectors[7].bytes[0]=std::byte{0x5a};return true;}return false;
}
bool boundary_continue(arm64::CpuState &cpu,void*) noexcept {
 if(cpu.pc==code+4)cpu.registers[0]+=10;return false;
}
unsigned boundary_calls{},probe_calls{};
std::uint64_t probe_target{};
bool probe_pc(std::uint64_t pc,void*) noexcept {++probe_calls;return pc==probe_target;}
bool counted_return(arm64::CpuState &cpu,void *context) noexcept {++boundary_calls;return boundary_return(cpu,context);}
bool counted_continue(arm64::CpuState &cpu,void *context) noexcept {++boundary_calls;return boundary_continue(cpu,context);}
Fixture *aba_fixture{};bool aba_written{},aba_failed{};
bool boundary_aba(arm64::CpuState &cpu,void*) noexcept {
 if(cpu.pc==code+8&&!aba_written) {
  std::uint64_t changed=31,original=0;
  check(aba_fixture->memory.write(data,std::as_bytes(std::span(&changed,1))),"ABA first store");
  check(aba_fixture->memory.write(data,std::as_bytes(std::span(&original,1))),"ABA restoring store");
  aba_written=true;
 }
 if(cpu.pc==code&&aba_written)aba_failed=true;
 return false;
}
void run(bool reference) {
 Fixture f(reference);arm64::CpuState cpu;cpu.pc=code;cpu.sp=data+page;cpu.tls=0x12345678;
 f.program({0xd53bd040,0x91000400,0xd51bd040,0xd53bd041,0xd4000001});auto result=f.run(cpu);
 
 check(result.reason==ExitReason::system_call&&cpu.registers[0]==0x12345679&&cpu.registers[1]==cpu.registers[0]&&cpu.tls==cpu.registers[0]&&cpu.pc==code+20,"TLS MRS/MSR + SVC");
 f.program({0xd5380000,0xd53800a1,0xd53800c2,0xd53804a3,0xd4000001});cpu.pc=code;result=f.run(cpu);
 check(result.reason==ExitReason::system_call&&cpu.registers[0]==0xf0000&&cpu.registers[1]==0x80000000&&cpu.registers[2]==0&&cpu.registers[3]==0,"CPUID identification baseline is complete and consistent");
 {
 f.program({0xd5380600,0xd4000001});cpu.pc=code;result=f.run(cpu);
 check(result.reason==ExitReason::system_call&&cpu.registers[0]==0x11000,"CRC/SHA2 identification matches HWCAP and verified complete C families");
 }
 {
 for(unsigned castagnoli=0;castagnoli<2;++castagnoli)for(unsigned size=0;size<4;++size) {
  const unsigned flag=0x10+size+(castagnoli?4:0);
  const std::uint32_t word=0x1ac00020|(2u<<16)|(flag<<10)|(size==3?0x80000000u:0);
  f.program({word,0xd4000001});
  for(std::uint64_t input:{UINT64_C(0),UINT64_MAX,UINT64_C(0x0123456789abcdef)}) {
   cpu.pc=code;cpu.registers[1]=0x12345678;cpu.registers[2]=input;
   std::uint32_t expected=0x12345678,polynomial=castagnoli?0x82f63b78:0xedb88320;
   for(unsigned byte=0;byte<(1u<<size);++byte) {
    expected^=std::uint32_t(input>>(byte*8))&255;
    for(unsigned bit=0;bit<8;++bit)expected=(expected>>1)^((expected&1)?polynomial:0);
   }
   result=f.run(cpu);
   check(result.reason==ExitReason::system_call&&result.retired_instructions==2&&cpu.registers[0]==expected,"CRC32/CRC32C all widths execute through native C adapter");
  }
 }
 }
 f.program({0xd4200000});cpu.pc=code;result=f.run(cpu);check(result.reason==ExitReason::breakpoint&&cpu.pc==code&&result.retired_instructions==1,"BRK PC/retirement");
 f.program({0x91000400},page-4);cpu.pc=code+page-4;cpu.registers[0]=0;result=f.run(cpu,1);
 check(result.reason==ExitReason::instruction_budget&&result.retired_instructions==1&&cpu.registers[0]==1&&cpu.pc==code+page,"speculative fetch fault does not poison page-end instruction");
 result=f.run(cpu,1);check(result.reason==ExitReason::memory_fault&&result.retired_instructions==0&&cpu.pc==code+page&&result.fault.address==code+page&&result.fault.access==MemoryAccess::execute,"actual instruction fetch fault");
 f.program({0xf8200022,0xd4000001});cpu.pc=code;cpu.registers[0]=3;cpu.registers[1]=data;f.value(5);result=f.run(cpu);
 check(result.reason==ExitReason::system_call&&cpu.registers[2]==5&&f.value()==8,"LSE LDADD authoritative memory");
 f.program({0xc8a07c22,0xd4000001});cpu.pc=code;cpu.registers[0]=8;cpu.registers[2]=19;result=f.run(cpu);
 check(result.reason==ExitReason::system_call&&cpu.registers[0]==8&&f.value()==19,"CAS success");
 cpu.pc=code;cpu.registers[0]=8;cpu.registers[2]=77;result=f.run(cpu);check(result.reason==ExitReason::system_call&&cpu.registers[0]==19&&f.value()==19,"CAS failure result");
 // Finite LL/SC loop, including retry. A callback model that clears the host
 // monitor on every instruction will exhaust the budget without the SVC.
 f.program({0xc85ffc20,0x91000400,0xc802fc20,0x35ffffa2,0xf1000463,0x54ffff61,0xd4000001});
 cpu.pc=code;cpu.registers[1]=data;cpu.registers[3]=1000;f.value(0);result=f.run(cpu,1000000);
 check(result.reason==ExitReason::system_call&&cpu.registers[3]==0&&f.value()==1000,"LL/SC forward progress");
 f.program({0xd51b4400,0xd53b4401,0xd51b4422,0xd53b4423,0xd51b4204,0xd53b4205,0xd4000001});
 cpu.pc=code;cpu.registers[0]=1u<<22;cpu.registers[2]=1u<<4;cpu.registers[4]=0xa0000000;result=f.run(cpu);
 check(result.reason==ExitReason::system_call&&cpu.registers[1]==(1u<<22)&&cpu.registers[3]==(1u<<4)&&cpu.registers[5]==0xa0000000,"FPCR/FPSR/NZCV MRS+MSR");
 f.program({0x1e212802,0xd4000001});cpu.pc=code;cpu.fpcr=1u<<22;cpu.fpsr=0;
 const unsigned one=0x3f800000,small=0x33000000;std::memcpy(cpu.vectors[0].bytes.data(),&one,4);std::memcpy(cpu.vectors[1].bytes.data(),&small,4);
 std::uint64_t host_fpcr,host_fpsr,after_fpcr,after_fpsr;asm volatile("mrs %0,fpcr\n\tmrs %1,fpsr":"=r"(host_fpcr),"=r"(host_fpsr));
 result=f.run(cpu);asm volatile("mrs %0,fpcr\n\tmrs %1,fpsr":"=r"(after_fpcr),"=r"(after_fpsr));
 unsigned rounded=0;std::memcpy(&rounded,cpu.vectors[2].bytes.data(),4);
 check(result.reason==ExitReason::system_call&&rounded==0x3f800001&&(cpu.fpsr&0x10),"native rounding and cumulative flags");
 check(after_fpcr==host_fpcr&&after_fpsr==host_fpsr,"host FP environment restored");
 f.program({0x14000001,0xd503201f,0xd4000001});cpu.pc=code;result=f.run(cpu,64,boundary_return);
 check(result.reason==ExitReason::system_call&&result.retired_instructions==1&&cpu.pc==code+8&&cpu.registers[8]==139&&cpu.vectors[7].bytes[0]==std::byte{0x5a},"signal-return boundary mutations survive true exit");
 f.program({0x14000001,0x91000400,0xd4000001});cpu.pc=code;cpu.registers[0]=0;result=f.run(cpu,64,boundary_continue);
 check(result.reason==ExitReason::system_call&&cpu.registers[0]==11,"continuing boundary mutations survive reload");
 {
 f.program({0x14000001,0x91000400,0xd4000001});cpu.pc=code;cpu.registers[0]=0;boundary_calls=probe_calls=0;probe_target=code+128;
 result=f.run(cpu,64,counted_continue,probe_pc);
 check(result.reason==ExitReason::system_call&&cpu.registers[0]==1&&boundary_calls==0&&probe_calls>0,"unmatched PC probe skips architectural materialization and hook");
 cpu.pc=code;cpu.registers[0]=0;boundary_calls=probe_calls=0;probe_target=code+4;result=f.run(cpu,64,counted_continue,probe_pc);
 check(result.reason==ExitReason::system_call&&cpu.registers[0]==11&&boundary_calls==1&&probe_calls>0,"matched probe materializes continuing boundary mutations");
 cpu.pc=code;boundary_calls=probe_calls=0;result=f.run(cpu,64,counted_return,probe_pc);
 check(result.reason==ExitReason::system_call&&cpu.pc==code+8&&cpu.registers[8]==139&&boundary_calls==1,"matched probe preserves true signal-return mutations");
 }
 f.program({0xd61f0000});cpu.pc=code;cpu.registers[0]=code+1;result=f.run(cpu);
 check(result.reason==ExitReason::pc_alignment&&result.retired_instructions==1&&cpu.pc==code+1,"indirect misaligned branch preserves prefix");
 f.program({0xd4400000,0xd4000001});cpu.pc=code;result=f.run(cpu);
 check(result.reason==ExitReason::illegal_instruction&&result.retired_instructions==0&&cpu.pc==code,"EL0 HLT is illegal, never a skipped halt");
 f.program({0xc87f8820,0x91000400,0xc8238820,0x35ffffa3,0xd4000001});
 cpu.pc=code;cpu.registers[1]=data;f.value(0);const std::uint64_t second=77;check(pwrite(fileno(f.file),&second,8,page+8)==8,"seed pair");result=f.run(cpu);
 std::uint64_t pair_second{};check(pread(fileno(f.file),&pair_second,8,page+8)==8,"pair readback");
 check(result.reason==ExitReason::system_call&&f.value()==1&&pair_second==77&&cpu.registers[3]==0,"paired exclusive monitor and write");
 f.program({0xc85ffc20,0x14000001,0x91000400,0xc802fc20,0x35ffff82,0xd4000001});
 cpu.pc=code;cpu.registers[1]=data;f.value(0);aba_fixture=&f;aba_written=aba_failed=false;result=f.run(cpu,1000000,boundary_aba);
 check(result.reason==ExitReason::system_call&&f.value()==1&&aba_written,"ABA fixture finishes");
 check(aba_failed,"ABA store invalidates exclusive monitor");
 // A branch forces a checkpoint and a new decoded block between LDXR/STXR.
 f.program({0xc85ffc20,0x14000001,0x91000400,0xc802fc20,0x35ffff82,0xf1000463,0x54ffff41,0xd4000001});
 cpu.pc=code;cpu.registers[1]=data;cpu.registers[3]=1000;f.value(0);result=f.run(cpu,1000000);
 check(result.reason==ExitReason::system_call&&cpu.registers[3]==0&&f.value()==1000,"split-block LL/SC forward progress");
 f.program({0xc85ffc20,0xf94000a4,0xf90000a4,0x91000400,0xc802fc20,0x35ffff62,0xf1000463,0x54ffff21,0xd4000001});
 cpu.pc=code;cpu.registers[1]=data;cpu.registers[5]=data+128;cpu.registers[3]=1000;f.value(0);result=f.run(cpu,1000000);
 check(result.reason==ExitReason::system_call&&cpu.registers[3]==0&&f.value()==1000,"LL/SC with ordinary memory helpers progresses");
 f.program({0xf9400020,0xd4000001});cpu.pc=code;cpu.registers[1]=data+page-4;result=f.run(cpu);
 check(result.reason==ExitReason::memory_fault&&result.retired_instructions==0&&result.fault.address==data+page&&result.fault.access==MemoryAccess::read,"cross-page authoritative FAR");
 {
  f.program({pinecone::detail::raster_instruction,0xd4000001});
  cpu = {}; cpu.pc=code;
  auto raster=f.run(cpu);
  check(raster.reason==ExitReason::system_call && cpu.pc==code+4,"unrelated SVC passes through");
  cpu.pc=code; cpu.registers[8]=PC_RASTER_ABI;
  raster=f.run(cpu);
  check(raster.reason==ExitReason::system_call && cpu.pc==code+8 &&
        cpu.registers[0]==PC_RASTER_ABI,"raster probe returns before ordinary SVC");
  cpu.pc=code; cpu.registers[0]=0; cpu.registers[4]=PC_RASTER_NEAREST;
  raster=f.run(cpu);
  check(raster.reason==ExitReason::system_call && cpu.registers[0]==PC_RASTER_ABI,
        "nearest capability is independently discoverable");
  cpu.pc=code; cpu.registers[0]=data; cpu.registers[1]=data+page-4;
  cpu.registers[2]=255; cpu.registers[3]=2;
  cpu.registers[7]=(1ull<<48)|(2ull<<16);
  f.value(0x4433221188776655ull);
  raster=f.run(cpu);
  check(raster.reason==ExitReason::memory_fault && raster.fault.address==data+page &&
        raster.fault.access==MemoryAccess::read && cpu.pc==code && cpu.registers[0]==data &&
        f.value()==0x4433221188776655ull,"nearest source fault preserves the whole destination");
  cpu.registers[1]=data; cpu.registers[7]=(1ull<<48)|(1ull<<15);
  raster=f.run(cpu);
  check(raster.reason==ExitReason::system_call && cpu.registers[0]==PC_RASTER_ABI &&
        f.value()==0x8877665588776655ull,"nearest retry replicates first pixel across an alias");
  cpu.pc=code; cpu.registers[0]=data; cpu.registers[1]=0x80104070;
  cpu.registers[2]=255; cpu.registers[3]=PC_RASTER_MAX; cpu.registers[4]=PC_RASTER_SOLID;
  raster=f.run(cpu);
  check(raster.reason==ExitReason::system_call && cpu.pc==code+8 &&
        f.value()==0x8010407080104070ull,"raster full page fill");
  cpu.pc=code; cpu.registers[0]=data; cpu.registers[3]=PC_RASTER_MAX+1;
  cpu.registers[1]=0;
  raster=f.run(cpu);
  check(cpu.registers[0]==0 && f.value()==0x8010407080104070ull,"oversized span rejected");
  cpu.pc=code; cpu.registers[0]=data+4; cpu.registers[3]=PC_RASTER_MAX;
  raster=f.run(cpu);
  check(raster.reason==ExitReason::memory_fault && raster.fault.address==data+page &&
        raster.fault.access==MemoryAccess::write && raster.retired_instructions==0 &&
        cpu.pc==code && cpu.registers[0]==data+4 && f.value()==0x8010407080104070ull,
        "page crossing raster store is restartable without a partial fill");
  cpu.registers[0]=data; cpu.registers[1]=0xffaabbcc; cpu.registers[3]=1;
  cpu.registers[4]=(1ull<<32)|PC_RASTER_SOLID; cpu.registers[5]=page;
  raster=f.run(cpu);
  check(raster.reason==ExitReason::memory_fault && raster.fault.address==data+page &&
        cpu.pc==code && f.value()==0x8010407080104070ull,"later row fault keeps first row untouched");
  cpu.registers[5]=8;
  raster=f.run(cpu);
  std::uint64_t next=0;
  check(pread(fileno(f.file),&next,8,page+8)==8 && next==0x80104070ffaabbccull &&
        f.value()==next && cpu.pc==code+8,"padded raster rows commit once on retry");
  cpu.pc=code;
  f.value(0x8010407080104070ull);
  cpu.registers[0]=data; cpu.registers[1]=data+page; cpu.registers[4]=PC_RASTER_OVER;
  raster=f.run(cpu);
  check(raster.reason==ExitReason::memory_fault && raster.fault.address==data+page &&
        raster.fault.access==MemoryAccess::read && cpu.pc==code && cpu.registers[0]==data &&
        f.value()==0x8010407080104070ull,"read fault preserves raster destination");
  // A caller can supply non-premultiplied channels. Saturate the result
  // without changing the guest's cumulative saturation or exception flags.
  for (unsigned status : {0x10u, 0x08000001u}) {
   f.value(UINT64_MAX);
   cpu.pc=code; cpu.fpsr=status;
   cpu.registers[0]=data; cpu.registers[1]=0x00ffffff;
   cpu.registers[3]=4; cpu.registers[4]=PC_RASTER_SOLID|PC_RASTER_OVER;
   raster=f.run(cpu);
   check(raster.reason==ExitReason::system_call && cpu.pc==code+8 &&
         f.value()==UINT64_MAX && cpu.fpsr==status,"raster saturation preserves guest FPSR");
  }
 }
 std::fprintf(stderr,"%s runtime CPU contracts passed\n",reference?"Factory engine":"C adapter");
}
}
int main(){uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};run(false);run(true);return 0;}
