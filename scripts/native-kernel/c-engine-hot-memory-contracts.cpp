/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Real native-MMU prologue/array workloads derived from the profiled pair and
 * indexed-memory families. Optional timing is a workload probe, not UI timing. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include <chrono>
#include <cinttypes>
#include "uml_darwin_abi.h"
namespace {
bool signal_probe(std::uint64_t pc,void*) noexcept {return pc==DARWIN_UML_SIGRETURN_TRAMPOLINE;}
bool signal_boundary(arm64::CpuState &cpu,void*) noexcept {if(!signal_probe(cpu.pc,nullptr))return false;cpu.registers[8]=DARWIN_UML_NR_RT_SIGRETURN;cpu.pc+=4;return true;}
void vector_pairs() {
 for(bool quad:{false,true})for(bool cross_page:{false,true}){
  Fixture f(false);
  const auto pair=quad?0xad000000u:0x6d000000u;
  f.program({0xf9400024,0xf9000024,pair|0x420u,pair|0x400c22u,0xd4000001});
  const unsigned width=quad?16:8;
  FILE *second=cross_page?tmpfile():nullptr;
  if(cross_page)check(second&&!ftruncate(fileno(second),page)&&
        !darwin_uml_static_vm_map_generation(1,(void*)(data+page),
        fileno(second),0,page,PROT_READ|PROT_WRITE,0,1),"vector pair second data page");
  arm64::CpuState cpu;cpu.pc=code;cpu.registers[1]=cross_page?data+page-width:data;
  for(unsigned i=0;i<2;i++)for(unsigned n=0;n<16;n++)cpu.vectors[i].bytes[n]=std::byte(1+16*i+n);
  auto result=f.run(cpu);
  check(result.reason==ExitReason::system_call&&result.retired_instructions==5,"vector pair exact retirement");
  for(unsigned i=0;i<2;i++)for(unsigned n=0;n<16;n++)
      check(cpu.vectors[i+2].bytes[n]==(n<width?cpu.vectors[i].bytes[n]:std::byte{0}),
            "ordered vector pair values and D high-half clear");
  if(second)fclose(second);
 }
}
void translation_lease() {
 Fixture f(false);
 f.program({0xf9400020,0xf9000022,0xd4000001}); // LDR X0,[X1]; STR X2,[X1]; SVC
 auto run=[&](std::uint64_t value){
  arm64::CpuState cpu;cpu.pc=code;cpu.registers[1]=data;cpu.registers[2]=value;
  auto result=f.run(cpu);
  return std::pair{result,cpu.registers[0]};
 };
 f.value(31);
 for(std::uint64_t value:{32,33,34}){
  auto [result,loaded]=run(value);
  check(result.reason==ExitReason::system_call&&loaded==value-1&&f.value()==value,
        "data page remains accessible across execution leases");
 }
 check(!darwin_uml_static_vm_protect((void*)data,page,PROT_READ),"revoke cached write permission");
 auto [fault,loaded]=run(35);
 check(fault.reason==ExitReason::memory_fault&&fault.fault.address==data&&
       fault.retired_instructions==1&&loaded==34&&f.value()==34,"write revocation takes precise fault");
 FILE *replacement=tmpfile();
 const std::uint64_t new_value=55;
 check(replacement&&!ftruncate(fileno(replacement),page)&&
       pwrite(fileno(replacement),&new_value,sizeof(new_value),0)==sizeof(new_value),"replacement RAM");
 check(!darwin_uml_static_vm_map_generation(1,(void*)data,fileno(replacement),0,page,
       PROT_READ|PROT_WRITE,0,1),"remap cached data address");
 auto [result,reloaded]=run(56);
 check(result.reason==ExitReason::system_call&&reloaded==new_value&&f.value()==34,
       "remap revokes the old read and write backing");
 fclose(replacement);
}
void workload(bool reference,unsigned variant,std::uint64_t loops,std::size_t budget,bool tagged,bool timing) {
 Fixture f(reference);
 const std::uint32_t load[]={0xf8627820,0xb8625820,0xf862d820,0xf862f820};
 const std::uint32_t store[]={0xf8227820,0xb8225820,0xf822d820,0xf822f820};
 const bool word=variant==1;f.program({word?0x29be7bfdu:0xa9bf7bfdu,0x910003fd,load[variant],word?0x11000400u:0x91000400u,store[variant],word?0x28c27bfdu:0xa8c17bfdu,0xf1000463,0x54ffff21,0xd4000001});
 arm64::CpuState cpu;cpu.pc=code;cpu.tbi_enabled=tagged;const std::uint64_t tag=tagged?UINT64_C(0xab00000000000000):0;
 cpu.sp=tag|(data+page);cpu.registers[1]=tag|(data+256);cpu.registers[2]=variant==0?3:variant==1?UINT64_C(0xfeed000000000003):UINT64_MAX;cpu.registers[3]=loops;
 cpu.registers[29]=word?0x12345678:UINT64_C(0x123456789abcdef0);cpu.registers[30]=word?0x76543210:UINT64_C(0x76543210fedcba98);
 for(unsigned i=4;i<29;i++)cpu.registers[i]=UINT64_C(0xcafebabe00000000)+i;
 for(unsigned i=0;i<32;i++)for(unsigned b=0;b<16;b++)cpu.vectors[i].bytes[b]=std::byte(i+b);
 const auto initial=cpu;const std::uint64_t offset=variant==0?280:variant==1?268:248;
 const std::uint64_t seed=word?UINT32_MAX-3:41;check(pwrite(fileno(f.file),&seed,word?4:8,page+offset)==(word?4:8),"array seed");
 auto begin=std::chrono::steady_clock::now();std::uint64_t retired=0,entries=0;bool done=false;
 while(!done){const auto result=f.run(cpu,budget,signal_boundary,signal_probe);entries++;retired+=result.retired_instructions;check(result.reason==ExitReason::instruction_budget||result.reason==ExitReason::system_call,"prologue workload exit");check(result.retired_instructions>0,"prologue workload progresses");done=result.reason==ExitReason::system_call;}
 const auto elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();const auto expected=(seed+loops)&(word?UINT32_MAX:UINT64_MAX);
 check(retired==loops*8+1&&cpu.pc==code+36&&cpu.registers[0]==expected&&cpu.registers[3]==0&&cpu.nzcv==0x60000000,"exact prologue workload result/flags/retirement");
 check(cpu.sp==initial.sp&&cpu.registers[1]==initial.registers[1]&&cpu.registers[2]==initial.registers[2]&&cpu.registers[29]==initial.registers[29]&&cpu.registers[30]==initial.registers[30],"stack/base/offset/callee-saved state");
 for(unsigned i=4;i<29;i++)check(cpu.registers[i]==initial.registers[i],"untouched general registers");
 for(unsigned i=0;i<32;i++)check(cpu.vectors[i].bytes==initial.vectors[i].bytes,"untouched SIMD registers");
 std::uint64_t observed=0;check(pread(fileno(f.file),&observed,word?4:8,page+offset)==(word?4:8)&&observed==expected,"array RAM result");
 std::uint64_t first=0,second=0;check(pread(fileno(f.file),&first,word?4:8,page+page-16)==(word?4:8)&&pread(fileno(f.file),&second,word?4:8,page+page-16+(word?4:8))==(word?4:8),"stack RAM readback");check(first==initial.registers[29]&&second==initial.registers[30],"paired stack transfer values");
 if(timing)std::printf("{\"engine\":\"%s\",\"variant\":%u,\"budget\":%zu,\"knownInstructions\":%llu,\"entries\":%llu,\"seconds\":%.9f,\"x0\":%llu}\n",reference?"factory":"c",variant,budget,(unsigned long long)(loops*8+1),(unsigned long long)entries,elapsed,(unsigned long long)cpu.registers[0]);
}
}
int main(int argc,char **argv){
 uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};
 const bool timing=argc==2&&!std::strcmp(argv[1],"--benchmark");
 if(!timing){translation_lease();vector_pairs();}
 for(bool reference:{false,true})for(unsigned variant=0;variant<4;variant++) {
  if(timing)workload(reference,variant,500000,65536,false,true);
  else for(auto budget:{1U,3U,17U,256U})for(bool tagged:{false,true})workload(reference,variant,32,budget,tagged,false);
 }
 if(!timing)std::puts("C/factory native prologue/indexed-memory workloads passed: pairs32/64, UXTW/UXTX/SXTW/SXTX, tags, precise slices, CPU/SIMD/RAM invariants");return 0;
}
