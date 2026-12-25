/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Benchmark-only bridge for the established C API, not a runtime backend.
 * Both executors use the same native UML address space and ARM64 guest bytes. */
#include "ARM64VizNative.h"
#include "c-engine-adapter.hpp"
extern "C" {
#include "ARM64VizPrepared.h"
}
#include "cpu/engine_factory.hpp"
#include "memory/static_guest_memory.hpp"
#include "platform/run_routing.hpp"
#include "runtime/context.hpp"
#include "uml_darwin_static_mmu.h"
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
namespace {
using uml::cpu::arm64::CpuState;
using uml::cpu::ExitReason;
using uml::memory::MemoryAccess;
bool prepared_handlers=true;
bool integrated_engine(const char *name){return !std::strcmp(name,"c-integrated");}

constexpr std::uint64_t code=0x400000, data=0x600000, page=4096;
void check(bool ok,const char *what) {if(!ok){std::fprintf(stderr,"comparison failure: %s\n",what);std::exit(1);}}
struct Mapped {
 std::FILE *file=std::tmpfile();
 Mapped(){check(file&&ftruncate(fileno(file),8192)==0,"backing");check(darwin_uml_static_vm_activate(1)==0,"activate");
  check(darwin_uml_static_vm_map_generation(1,(void*)code,fileno(file),0,page,PROT_READ|PROT_EXEC,1,0)==0,"map code");
  check(darwin_uml_static_vm_map_generation(1,(void*)data,fileno(file),page,page,PROT_READ|PROT_WRITE,0,1)==0,"map data");}
 ~Mapped(){check(darwin_uml_static_vm_destroy(1)==0,"destroy");std::fclose(file);}
 void program(const std::vector<std::uint32_t>& words){check(pwrite(fileno(file),words.data(),words.size()*4,0)==ssize_t(words.size()*4),"program");check(darwin_uml_static_vm_invalidate_code_generation(1,code,page)==0,"publish");}
 void zero(){const std::array<std::byte,page> bytes{};check(pwrite(fileno(file),bytes.data(),page,page)==page,"reset RAM");}
 std::array<std::uint64_t,page/8> read(){std::array<std::uint64_t,page/8> bytes{};check(pread(fileno(file),bytes.data(),page,page)==page,"readback");return bytes;}
};
struct CProbe {
 AVZNativeExecutionContext *context=avz_native_execution_context_create();
 AVZNativeBlockCache *cache=avz_native_block_cache_create();
 void *native_context=darwin_uml_static_vm_execution_context_create(1);
 uml::cpu::ExecutionRequest *request{};
 bool svc{},fault{},stopped{}; std::uint64_t fault_address{}; MemoryAccess fault_access{};
 CProbe(){check(context&&cache&&native_context,"C persistent executor");avz_native_block_cache_set_prepared_handlers(cache,prepared_handlers);}
 ~CProbe(){darwin_uml_static_vm_execution_context_destroy(native_context);avz_native_execution_context_destroy(context);avz_native_block_cache_destroy(cache);}
 bool fail(std::uint64_t address,MemoryAccess access){if(!fault){fault=true;fault_address=address;fault_access=access;}return false;}
 static int fetch(void *opaque,std::uint64_t address,std::uint64_t *physical,std::uint32_t *word){auto &s=*(CProbe*)opaque;
  if(!s.request->memory.fetch(address,std::as_writable_bytes(std::span(word,1))))return s.fail(address,MemoryAccess::execute);
  *physical=address;return 1;}
 static int read(void *opaque,std::uint64_t address,std::uint8_t width,std::uint64_t *value){auto &s=*(CProbe*)opaque;
  *value=0;if(s.fault||!s.request->memory.read(address,{(std::byte*)value,width}))return s.fail(address,MemoryAccess::read);return 1;}
 static int write(void *opaque,std::uint64_t address,std::uint8_t width,std::uint64_t value){auto &s=*(CProbe*)opaque;
  if(s.fault||!s.request->memory.write(address,{(const std::byte*)&value,width}))return s.fail(address,MemoryAccess::write);return 1;}
 static int validate(void *opaque,std::uint64_t address,std::uint8_t width,std::uint8_t writing){auto &s=*(CProbe*)opaque;
  auto access=writing?MemoryAccess::write:MemoryAccess::read;
  return !s.fault&&s.request->memory.validate_access(address,width,access)?1:s.fail(address,access);}
 static int exception(void *opaque,std::uint32_t instruction,std::uint64_t*,std::uint64_t*,std::uint64_t*,std::uint64_t *pc){auto &s=*(CProbe*)opaque;
  if((instruction&0xffe0001fU)!=0xd4000001U)return 0;s.svc=true;*pc+=4;return 1;}
 static std::uint64_t checkpoint(void *opaque,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t remaining){auto &s=*(CProbe*)opaque;
  if(s.request->interrupt.pending()){s.stopped=true;return 0;}return s.svc||s.fault?0:remaining;}
 uml::cpu::ExecutionResult run(uml::cpu::ExecutionRequest &r){
  request=&r;svc=fault=stopped=false;fault_address=0;fault_access=MemoryAccess::read;
  if(r.interrupt.pending()) return {.reason=ExitReason::interrupt};
  r.translated_memory->set_generation(r.generation);
  check(darwin_uml_static_vm_execution_context_begin(native_context,r.cpu.pc)==0,"C native-MMU execution guard");
  // This fixture never changes mappings/code while an entry is executing.
  // Production requires generation/code stamps; tests clear explicitly on mutation.
  std::array<std::uint64_t,32> low{},high{};for(unsigned i=0;i<32;++i){std::memcpy(&low[i],r.cpu.vectors[i].bytes.data(),8);std::memcpy(&high[i],r.cpu.vectors[i].bytes.data()+8,8);}
  avz_native_execution_context_load(context,r.cpu.registers.data(),low.data(),high.data(),r.cpu.sp,r.cpu.pc,r.cpu.nzcv,r.cpu.fpcr,r.cpu.fpsr,0,0,0,0);
  AVZNativeBlockKey key{};key.current_el=0;
  auto result=avz_native_execution_context_run_cached_chain_checkpointed(context,cache,&key,r.instruction_budget,r.instruction_budget,r.instruction_budget,1,checkpoint,this,fetch,this,read,write,validate,nullptr,nullptr,nullptr,nullptr,nullptr,exception,nullptr,this);
  std::uint64_t pstate=0,fpcr=0,fpsr=0,exclusive=0;std::uint8_t size=0,valid=0,halted=0;
  avz_native_execution_context_store(context,r.cpu.registers.data(),low.data(),high.data(),&r.cpu.sp,&r.cpu.pc,&pstate,&fpcr,&fpsr,&exclusive,&size,&valid,&halted);
  r.cpu.nzcv=std::uint32_t(pstate);r.cpu.fpcr=std::uint32_t(fpcr);r.cpu.fpsr=std::uint32_t(fpsr);
  for(unsigned i=0;i<32;++i){std::memcpy(r.cpu.vectors[i].bytes.data(),&low[i],8);std::memcpy(r.cpu.vectors[i].bytes.data()+8,&high[i],8);}
  auto reason=fault?ExitReason::memory_fault:svc?ExitReason::system_call:stopped?ExitReason::interrupt:
   (result.status==AVZ_NATIVE_STATUS_UNSUPPORTED||result.decode_status==AVZ_NATIVE_BLOCK_DECODE_UNSUPPORTED)?ExitReason::illegal_instruction:ExitReason::instruction_budget;
  check(darwin_uml_static_vm_execution_context_end(native_context)==0,"C execution guard release");
  return {.reason=reason,.retired_instructions=std::size_t(result.steps),.fault={.address=fault_address,.access=fault_access}};
 }
};
void contracts(const char *engine_name) {
 Mapped mapping;CProbe c;auto reference=integrated_engine(engine_name)?pinecone::make_c_engine():uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
 uml::memory::StaticGuestMemory memory;const bool own=std::strcmp(engine_name,"kernarium")!=0&&!integrated_engine(engine_name);
 auto execute=[&](CpuState &cpu,std::size_t budget=64,const std::atomic_bool *stop=nullptr){
  uml::cpu::ExecutionRequest request{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=1,
   .instruction_budget=budget,.interrupt={.stop=stop}};return own?c.run(request):reference->run(request);};
 auto program=[&](std::vector<std::uint32_t> words){mapping.program(words);avz_native_block_cache_clear(c.cache);};
 program({0});CpuState illegal;illegal.pc=code;auto illegal_result=execute(illegal);check(illegal_result.reason==ExitReason::illegal_instruction&&illegal_result.retired_instructions==0&&illegal.pc==code,"undefined instruction is visible, not a budget exit");
 program({0xf9400020,0xd4000001});CpuState fault;fault.pc=code;fault.registers[1]=data+page;
 auto result=execute(fault);check(result.reason==ExitReason::memory_fault&&result.retired_instructions==0&&fault.pc==code&&result.fault.address==data+page&&result.fault.access==MemoryAccess::read,"restartable read fault metadata");
 program({0xf9000020,0xd4000001});check(darwin_uml_static_vm_protect((void*)data,page,PROT_READ)==0,"read-only test page");
 CpuState denied;denied.pc=code;denied.registers[1]=data;denied.registers[0]=99;result=execute(denied);
 check(result.reason==ExitReason::memory_fault&&result.retired_instructions==0&&denied.pc==code&&mapping.read()[0]==0&&result.fault.access==MemoryAccess::write,"protected store without partial write");
 check(darwin_uml_static_vm_protect((void*)data,page,PROT_READ|PROT_WRITE)==0,"restore write permission");
 program({0x91000400,0x91000400,0x91000400,0xd4000001});CpuState stopped;stopped.pc=code;std::atomic_bool stop{true};
 result=execute(stopped,64,&stop);check(result.reason==ExitReason::interrupt&&result.retired_instructions==0&&stopped.pc==code,"pending interrupt before retirement");
 if(own){CpuState precise;precise.pc=code;result=execute(precise,2);check(result.reason==ExitReason::instruction_budget&&result.retired_instructions==2&&precise.pc==code+8&&precise.registers[0]==2,"C exact mid-block budget");result=execute(precise);check(result.reason==ExitReason::system_call&&result.retired_instructions==2&&precise.registers[0]==3,"C mid-block resume");}
 for(auto value:{7U,9U}){program({0xd2800000U|(value<<5),0xd4000001});CpuState changed;changed.pc=code;result=execute(changed);check(result.reason==ExitReason::system_call&&result.retired_instructions==2&&changed.pc==code+8&&changed.registers[0]==value,"changed code and syscall next PC");}
 std::fprintf(stderr,"%s matched MMU/fault/permission/interrupt/syscall/state contracts passed\n",engine_name);
}
std::uint64_t fingerprint(const CpuState &cpu,const std::array<std::uint64_t,page/8>& ram){std::uint64_t h=1469598103934665603ULL;auto add=[&](std::uint64_t n){h=(h^n)*1099511628211ULL;};
 for(auto x:cpu.registers)add(x);add(cpu.pc);add(cpu.sp);add(cpu.nzcv);add(cpu.fpcr);add(cpu.fpsr);add(cpu.tls);for(auto v:cpu.vectors)for(auto b:v.bytes)add(std::to_integer<unsigned>(b));for(auto n:ram)add(n);return h;}
void workload(const char *engine,const char *name,unsigned samples,std::uint64_t loops){
 const bool memory=!std::strcmp(name,"memory"),mixed=!std::strcmp(name,"mixed");
 Mapped mapping;std::vector<std::uint32_t> words;for(unsigned i=0;i<7;++i){words.push_back(0x91000400);words.push_back(memory?0xf9000020:mixed?0x9ac40803:0x91000400);}words.insert(words.end(),{0xf1000442,0x54fffe21,0xd4000001});mapping.program(words);
 CProbe c;auto reference=integrated_engine(engine)?pinecone::make_c_engine():uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);check(!!reference,"reference factory");uml::memory::StaticGuestMemory memory_view;
 for(unsigned sample=0;sample<=samples;++sample){mapping.zero();CpuState cpu;cpu.pc=code;cpu.sp=data+page;cpu.tls=0x1234;cpu.registers[1]=data;cpu.registers[2]=loops;cpu.registers[4]=mixed?17:0;
  for(unsigned i=0;i<32;++i)for(unsigned j=0;j<16;++j)cpu.vectors[i].bytes[j]=std::byte((i*16+j)&255);
  uml::cpu::ExecutionRequest request{.cpu=cpu,.memory=memory_view,.translated_memory=&memory_view,.generation=1,.instruction_budget=std::size_t(loops*32+2)};
  const auto begin=std::chrono::steady_clock::now();auto result=(std::strcmp(engine,"kernarium")!=0&&!integrated_engine(engine))?c.run(request):reference->run(request);const double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();auto ram=mapping.read();
  check(result.reason==ExitReason::system_call,"SVC exit");check(cpu.pc==code+words.size()*4&&cpu.registers[2]==0,"PC/loop count");check(cpu.registers[0]==loops*((memory||mixed)?7:14)&&cpu.nzcv==0x60000000,"arithmetic/flags");
  check(cpu.registers[3]==(mixed?loops*7/17:0)&&cpu.registers[4]==(mixed?17:0),"division/untouched divisor");check(cpu.sp==data+page&&cpu.tls==0x1234,"SP/TLS preserved");for(unsigned i=5;i<31;++i)check(cpu.registers[i]==0,"untouched register");
  for(unsigned i=0;i<32;++i)for(unsigned j=0;j<16;++j)check(cpu.vectors[i].bytes[j]==std::byte((i*16+j)&255),"SIMD preserved");check(cpu.fpcr==0&&cpu.fpsr==0,"FP flags");check(ram[0]==(memory?loops*7:0),"RAM result");for(unsigned i=1;i<ram.size();++i)check(ram[i]==0,"untouched RAM");
  const auto known=loops*16+1;if(std::strcmp(engine,"kernarium")!=0||loops<=255)check(result.retired_instructions==known,"exact retirement");
  std::printf("{\"engine\":\"%s\",\"workload\":\"%s\",\"sample\":%u,\"knownInstructions\":%llu,\"reportedInstructions\":%zu,\"fingerprint\":\"%016llx\",\"seconds\":%.9f,\"knownMIPS\":%.6f}\n",engine,name,sample,(unsigned long long)known,result.retired_instructions,(unsigned long long)fingerprint(cpu,ram),seconds,known/seconds/1e6);std::fflush(stdout);
 }
}
}
int main(int argc,char **argv){check(argc==4,"usage: compare-c-kernarium c-baseline|c-prepared|c-integrated|kernarium SAMPLES LOOPS");check(!std::strcmp(argv[1],"c-baseline")||!std::strcmp(argv[1],"c-prepared")||!std::strcmp(argv[1],"kernarium")||!std::strcmp(argv[1],"c-integrated"),"unknown comparison mode");prepared_handlers=std::strcmp(argv[1],"c-baseline")!=0;auto samples=unsigned(std::strtoul(argv[2],nullptr,10));auto loops=std::strtoull(argv[3],nullptr,10);check(samples>0&&samples<=10&&loops>0&&loops<=10000000,"bounded arguments");uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};contracts(argv[1]);for(auto name:{"alu","memory","mixed"})workload(argv[1],name,samples,loops);}
