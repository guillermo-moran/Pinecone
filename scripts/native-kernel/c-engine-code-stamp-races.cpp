/* SPDX-License-Identifier: GPL-2.0-or-later */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include <future>
#include <thread>
#include <chrono>
namespace {
struct Publication {
 std::FILE *file{};std::uint64_t target{},offset{};bool done{};
 void publish() {const std::uint32_t word=0x91001c00;check(pwrite(fileno(file),&word,4,offset)==4,"publish ADD7 bytes");check(darwin_uml_static_vm_invalidate_code_generation(1,target,4)==0,"publish shared native code stamp");done=true;}
};
bool publish_boundary(arm64::CpuState &cpu,void *opaque) noexcept {
 auto &p=*static_cast<Publication*>(opaque);if(cpu.pc==p.target&&!p.done)p.publish();return false;
}
class RacingMemory final:public uml::memory::GuestAddressSpace {
 uml::memory::StaticGuestMemory &memory_;Publication &publication_;
public:
 RacingMemory(uml::memory::StaticGuestMemory &m,Publication &p):memory_(m),publication_(p){}
 bool read(std::uint64_t address,std::span<std::byte> bytes) override{return memory_.read(address,bytes);}
 bool write(std::uint64_t address,std::span<const std::byte> bytes) override{return memory_.write(address,bytes);}
 bool fetch(std::uint64_t address,std::span<std::byte> bytes) override {
  const bool ok=memory_.fetch(address,bytes);
  if(ok&&address==publication_.target&&!publication_.done)publication_.publish();
  return ok;
 }
};
void during_fetch() {
 Fixture f(false);f.program({0x91000400,0xd4000001});Publication publication{f.file,code,0};RacingMemory memory(f.memory,publication);
 arm64::CpuState cpu;cpu.pc=code;ExecutionRequest q{.cpu=cpu,.memory=memory,.translated_memory=&f.memory,.generation=1,.instruction_budget=64};
 const auto result=f.engine->run(q);check(publication.done,"publication happened during fetch");
 check(result.reason==ExitReason::system_call&&result.retired_instructions==2&&cpu.pc==code+8&&cpu.registers[0]==7,"fetch race retries coherently without retiring stale ADD or fabricating fault");
}
void between_blocks() {
 Fixture f(false);f.program({0x14000040});f.program({0x91000400,0xd4000001},256);
 check(darwin_uml_static_vm_map_generation(2,(void*)code,fileno(f.file),0,page,PROT_READ|PROT_EXEC,1,0)==0,"observer executable mapping");
 uml::memory::StaticGuestMemory memory;auto engine=pinecone::make_c_engine();
 auto run=[&](arm64::CpuState &cpu,Publication *publication){ExecutionRequest q{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=64,.boundary=publication?publish_boundary:nullptr,.boundary_context=publication};return engine->run(q);};
 arm64::CpuState warm;warm.pc=code+256;check(run(warm,nullptr).reason==ExitReason::system_call&&warm.registers[0]==1,"warm observer target");
 Publication publication{f.file,code+256,256};arm64::CpuState cpu;cpu.pc=code;std::uint64_t retired=0;bool done=false;
 for(unsigned attempt=0;attempt<8&&!done;attempt++){const auto result=run(cpu,&publication);retired+=result.retired_instructions;check(result.reason==ExitReason::instruction_budget||result.reason==ExitReason::system_call,"shared publication checkpoint exits resumably");done=result.reason==ExitReason::system_call;}
 check(publication.done&&done&&retired==3&&cpu.pc==code+264&&cpu.registers[0]==7,"post-boundary guard rejects stale target before dispatch");
 engine.reset();check(darwin_uml_static_vm_destroy(2)==0,"destroy observer generation");
}
struct MappingHook {
 uml::runtime::Context *context;std::FILE *replacement;void *sequences;std::future<int> writer;bool started{};
};
bool replace_boundary(arm64::CpuState &cpu,void *opaque) noexcept {
 auto &h=*static_cast<MappingHook*>(opaque);
 if(cpu.pc==code+256&&!h.started){
  h.started=true;h.writer=std::async(std::launch::async,[&]{uml::routing::ActiveRouteScope route{h.context,nullptr};check(darwin_uml_static_vm_activate(2)==0,"replacement route");return darwin_uml_static_vm_map_generation(2,(void*)code,fileno(h.replacement),0,page,PROT_READ|PROT_EXEC,1,0);});
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
  while(!darwin_uml_static_vm_execution_context_sequences(h.sequences).execution_interrupt){check(std::chrono::steady_clock::now()<deadline,"replacement requested gate interruption");std::this_thread::yield();}
 }
 return false;
}
void boundary_mapping(uml::runtime::Context &context) {
 Fixture f(false);f.program({0x14000040});f.program({0x91000400,0xd4000001},256);
 check(darwin_uml_static_vm_map_generation(2,(void*)code,fileno(f.file),0,page,PROT_READ|PROT_EXEC,1,0)==0,"replacement observer mapping");
 auto *replacement=std::tmpfile();check(replacement&&ftruncate(fileno(replacement),page)==0,"replacement file");const std::uint32_t words[]={0x91002400,0xd4000001};check(pwrite(fileno(replacement),words,sizeof(words),256)==ssize_t(sizeof(words)),"replacement ADD9");
 auto *sequences=darwin_uml_static_vm_execution_context_create(2);check(sequences,"replacement sequence observer");check(darwin_uml_static_vm_execution_context_begin(sequences,code)==0,"sequence observer begin");check(darwin_uml_static_vm_execution_context_end(sequences)==0,"sequence observer end");
 uml::memory::StaticGuestMemory memory;auto engine=pinecone::make_c_engine();
 auto run=[&](arm64::CpuState &cpu,MappingHook *hook){ExecutionRequest q{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=64,.boundary=hook?replace_boundary:nullptr,.boundary_context=hook};return engine->run(q);};
 arm64::CpuState warm;warm.pc=code+256;check(run(warm,nullptr).reason==ExitReason::system_call&&warm.registers[0]==1,"warm replaced target");
 MappingHook hook{&context,replacement,sequences,{},false};arm64::CpuState cpu;cpu.pc=code;
 auto first=run(cpu,&hook);check(first.reason==ExitReason::interrupt&&first.retired_instructions==1&&cpu.pc==code+256,"continuing hook interruption stops before target or borrowed handle reuse");
 check(hook.writer.wait_for(std::chrono::seconds(2))==std::future_status::ready&&hook.writer.get()==0,"replacement completes after gate release");
 auto next=run(cpu,nullptr);check(next.reason==ExitReason::system_call&&next.retired_instructions==2&&cpu.registers[0]==9,"replacement handle reacquired and ADD9 executed");
 engine.reset();darwin_uml_static_vm_execution_context_destroy(sequences);check(darwin_uml_static_vm_destroy(2)==0,"destroy replacement observer");std::fclose(replacement);
}
bool misalign_boundary(arm64::CpuState &cpu,void*) noexcept {cpu.pc|=1;return false;}
void boundary_alignment(){Fixture f(false);f.program({0x14000040});arm64::CpuState cpu;cpu.pc=code;const auto result=f.run(cpu,64,misalign_boundary);check(result.reason==ExitReason::pc_alignment&&result.retired_instructions==1&&cpu.pc==code+257&&result.fault.address==code+257,"continuing hook odd PC is precise alignment exit");}

}
int main(){uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};during_fetch();between_blocks();boundary_mapping(context);boundary_alignment();std::puts("C native code-stamp fetch-race and post-boundary publication contracts passed");}
