/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Actual native-MMU fixed-loop and retained-C fallback regression. The runner
 * compares direct and factory fingerprints and asserts positive private fixed stats.
 * Covers retained opaque/fault exits, inline RAM hits and a warm RAM miss. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include <chrono>
namespace {
constexpr uint64_t textbase=0x900000; constexpr unsigned pages=4;
uint32_t br(uint64_t pc,uint64_t to){return 0x14000000|((uint32_t)((int64_t(to)-int64_t(pc))/4)&0x3ffffff);}
uint64_t fingerprint(const arm64::CpuState &cpu){uint64_t h=cpu.pc^cpu.sp^cpu.nzcv^cpu.tls;for(auto x:cpu.registers)h=(h^x)*1099511628211ULL;for(auto &v:cpu.vectors)for(auto b:v.bytes)h=(h^std::to_integer<unsigned char>(b))*1099511628211ULL;return h;}
void workload(bool reference,unsigned kind,unsigned loops,size_t budget){
 Fixture fixture(reference);FILE *text=std::tmpfile();check(text&&ftruncate(fileno(text),pages*page)==0,"backing");unsigned work=0,last=0;
 const bool mixed=kind>=6&&kind<14;
 const bool indexed=mixed&&kind>=10;
 const bool warm_fault=kind==14;
 const unsigned size=mixed?(kind-6)%4:0, width=1u<<size;
 if(mixed){
  fixture.value(0);
  const uint64_t seed=41;
  check(pwrite(fileno(fixture.file),&seed,8,page+8)==8,"seed RAM source");
 }
 if(warm_fault){
  const uint64_t seed=41;
  check(pwrite(fileno(fixture.file),&seed,8,2*page-8)==8,"seed last readable word");
 }
 for(unsigned n=0;n<pages;n++){uint64_t pc=textbase+n*page;std::vector<uint32_t>w{kind==4?0x11000400u:0x91000400u};
  if(n==1&&kind==1)w.push_back(0xd53bd045); // MRS X5,TPIDR_EL0, opaque runtime fallback
  if(n==1&&kind==2)w.push_back(0xf9400026); // LDR X6,[X1], precise denied load
  if(n==1&&warm_fault){
   w.push_back(0xf9000040); // STR X0,[X2], observable prefix in the faulting block
   w.push_back(0xf9400025); // LDR X5,[X1]
   w.push_back(0x91002021); // ADD X1,X1,#8, cross the mapped page after 20 laps
  }
  if(n==1&&mixed){
   if(indexed){
    // Load [X1,W7,SXTW #size], store [X1,W2,SXTW #size].
    w.push_back((size<<30)|0x3867d825u);
    w.push_back((size<<30)|0x3822d820u);
   } else {
    w.push_back((size<<30)|0x39400025u); // unsigned immediate load
    w.push_back((size<<30)|0x381f8020u); // signed unscaled store, -8
   }
  }
  if(n+1==pages){w.push_back(kind==4?0x71000463u:0xf1000463u);uint64_t at=pc+w.size()*4;w.push_back((kind==4?0x35000003u:kind==5?0xb5000003u:0x54000001u)|(((uint32_t)((int64_t(textbase)-int64_t(at))/4)&0x7ffff)<<5));w.push_back(0xd4000001);last=w.size();work+=w.size()-1;}
  else {w.push_back(br(pc+w.size()*4,pc+page));work+=w.size();}
  check(pwrite(fileno(text),w.data(),w.size()*4,n*page)==ssize_t(w.size()*4),"program");check(!darwin_uml_static_vm_map_generation(1,(void*)pc,fileno(text),n*page,page,PROT_READ|PROT_EXEC,1,0),"map");
 }
 arm64::CpuState cpu;cpu.pc=textbase;cpu.sp=data+page;cpu.tls=0x123456789abcdef0ULL;cpu.registers[1]=0xb00000;cpu.registers[3]=loops;cpu.registers[6]=0xfeedface;
 if(mixed){
  cpu.tbi_enabled=indexed;
  cpu.registers[1]=indexed?(UINT64_C(0xab00000000000000)|(data+2*width)):data+8;
  cpu.registers[2]=UINT64_C(0xfeed0000fffffffe);
  cpu.registers[7]=UINT64_C(0xbeef000000000000)|uint32_t(8/width-2u);
 }
 if(warm_fault){cpu.registers[1]=data+page-20*8;cpu.registers[2]=data;}
 for(unsigned i=0;i<32;i++)for(unsigned j=0;j<16;j++)cpu.vectors[i].bytes[j]=std::byte(i*16+j);
 uint64_t total=0,entries=0;const auto start=std::chrono::steady_clock::now();
 for(;;){auto result=fixture.run(cpu,kind==3&&entries==0?3:budget);total+=result.retired_instructions;entries++;
  if(kind==3&&entries==1){check(result.reason==ExitReason::instruction_budget&&total==3&&cpu.registers[0]==2,"publication prefix");uint32_t changed=0x91001c00;check(pwrite(fileno(text),&changed,4,page)==4,"publish changed ADD");check(!darwin_uml_static_vm_invalidate_code_generation(1,textbase+page,page),"publish");}
  if(kind==2&&result.reason==ExitReason::memory_fault){check(total==3&&cpu.pc==textbase+page+4&&result.fault.address==0xb00000&&result.fault.access==MemoryAccess::read,"precise denied prefix");check(cpu.registers[0]==2&&cpu.registers[6]==0xfeedface,"no poisoned destination");break;}
  if(warm_fault&&result.reason==ExitReason::memory_fault){
   check(total==uint64_t(20)*work+4&&cpu.pc==textbase+page+8&&result.fault.address==data+page&&result.fault.access==MemoryAccess::read,"warm RAM miss precise PC, fault and retirement");
   check(cpu.registers[5]==41&&cpu.registers[0]==82&&fixture.value()==82,"warm RAM miss preserves committed store and prior load");
   break;
  }
  if(result.reason==ExitReason::system_call){check(kind!=2&&!warm_fault&&total==uint64_t(loops)*work+1&&cpu.pc==textbase+3*page+4*last&&cpu.registers[0]==uint64_t(loops)*4+(kind==3?6ULL*(loops-1):0)&&cpu.registers[3]==0&&cpu.nzcv==0x60000000,"exact final state/count");
   check(cpu.registers[5]==(kind==1?cpu.tls:mixed?41:0),"TLS or RAM load state");
   if(mixed)check(fixture.value()==uint64_t(loops)*4-2,"mixed RAM store state");break;}
  check(result.reason==ExitReason::instruction_budget&&result.retired_instructions>0,"progress");
 }
 check(cpu.sp==data+page&&cpu.tls==0x123456789abcdef0ULL,"SP/TLS");for(unsigned i=0;i<32;i++)for(unsigned j=0;j<16;j++)check(cpu.vectors[i].bytes[j]==std::byte(i*16+j),"SIMD unchanged");
 const auto seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();std::printf("{\"engine\":\"%s\",\"kind\":%u,\"budget\":%zu,\"retired\":%llu,\"entries\":%llu,\"fingerprint\":\"%llx\",\"seconds\":%.9f}\n",reference?"factory":"direct",kind,budget,(unsigned long long)total,(unsigned long long)entries,(unsigned long long)fingerprint(cpu),seconds);fclose(text);
}
}
int main(int argc,char**argv){uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};unsigned loops=argc>1?unsigned(strtoul(argv[1],nullptr,10)):25;for(bool ref:{false,true})for(unsigned kind=0;kind<14;kind++)for(size_t budget:{1U,2U,3U,4U,5U,6U,7U,8U,9U,10U,11U,128U,129U,65536U})workload(ref,kind,loops,budget);workload(false,14,25,65536);}
