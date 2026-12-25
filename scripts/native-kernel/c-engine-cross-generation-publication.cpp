/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Shared RX/RW backing publication must invalidate independent engine caches. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
int main(){
 uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};
 for(bool boundary:{false,true}) for(bool reference:{false,true}) {
  Fixture f(reference); constexpr std::uint64_t alias=0x800000;const std::uint64_t target=boundary?code+page-4:code+256;
  check(darwin_uml_static_vm_map_generation(1,(void*)alias,fileno(f.file),0,page,PROT_READ|PROT_WRITE,0,1)==0,"shared RW alias");
  check(darwin_uml_static_vm_map_generation(2,(void*)code,fileno(f.file),0,2*page,PROT_READ|PROT_EXEC,1,0)==0,"observer generation2 RX map");
  uml::memory::StaticGuestMemory observer_memory;
  if(boundary)check(darwin_uml_static_vm_map_generation(1,(void*)(code+page),fileno(f.file),page,page,PROT_READ|PROT_EXEC,1,0)==0,"writer second RX page");
  auto observer=pinecone::make_c_engine();
  if(boundary)f.program({0x91000400,0x91000400,0xd4000001},page-4);else f.program({0x91000400,0xd4000001},256);
  arm64::CpuState warm;warm.pc=target;auto w=f.run(warm);check(w.reason==ExitReason::system_call&&warm.registers[0]==(boundary?2U:1U),"warm writer target");
  auto observe=[&](arm64::CpuState &c){ExecutionRequest q{.cpu=c,.memory=observer_memory,.translated_memory=&observer_memory,.generation=2,.instruction_budget=64};return observer->run(q);};
  arm64::CpuState seen;seen.pc=target;check(observe(seen).reason==ExitReason::system_call&&seen.registers[0]==(boundary?2U:1U),"warm independent observer");
  f.program({0xb9000022,0xd50b7b21,0xd5033b9f,0xd50b7524,0xd5033b9f,0xd5033fdf,0xd61f0060});
  // Rewarm after fixture code publication so target decoding is cached immediately before store.
  warm={};warm.pc=target;check(f.run(warm).reason==ExitReason::system_call&&warm.registers[0]==(boundary?2U:1U),"rewarm writer");
  seen={};seen.pc=target;check(observe(seen).reason==ExitReason::system_call&&seen.registers[0]==(boundary?2U:1U),"rewarm observer");
  void *stamp_handle=nullptr;darwin_uml_static_code_page_stamp before_stamp{},after_stamp{};
  check(darwin_uml_static_vm_code_page(2,boundary?target+4:target,&stamp_handle,&before_stamp)==DARWIN_UML_STATIC_TRANSLATED&&stamp_handle,"observer code stamp");
  void *observer_execution=darwin_uml_static_vm_execution_context_create(2);check(observer_execution,"observer sequence context");
  auto before_sequence=darwin_uml_static_vm_execution_context_sequences(observer_execution);
  arm64::CpuState c;c.pc=code;c.registers[1]=boundary?data:alias+256;c.registers[2]=0x91001c00;c.registers[3]=target;c.registers[4]=boundary?target+4:target;
  std::size_t total=0;bool done=false;
  for(unsigned n=0;n<16&&!done;n++) {auto r=f.run(c,64);total+=r.retired_instructions;
   check(total<=(boundary?10U:9U),"no duplicate prefix retirement");
   const auto expected_pc=total<7?code+total*4:target+(total-7)*4;check(c.pc==expected_pc,"publication exit exact architectural PC");
   check(r.reason==ExitReason::system_call||r.reason==ExitReason::instruction_budget,"alias publish exit is resumable");done=r.reason==ExitReason::system_call;}
  check(done&&c.pc==target+(boundary?12U:8U)&&c.registers[0]==(boundary?8U:7U)&&total==(boundary?10U:9U),"published alias executes ADD7 exact prefix");
  check(darwin_uml_static_vm_code_page_stamp(stamp_handle,&after_stamp)==0,"shared code stamp after publication");
  auto after_sequence=darwin_uml_static_vm_execution_context_sequences(observer_execution);
  std::fprintf(stderr,"shared stamp identity=%llu version %llu->%llu; observer code_changes %llu->%llu\n",(unsigned long long)before_stamp.identity,(unsigned long long)before_stamp.version,(unsigned long long)after_stamp.version,(unsigned long long)before_sequence.code_changes,(unsigned long long)after_sequence.code_changes);
  darwin_uml_static_vm_execution_context_destroy(observer_execution);
  seen={};seen.pc=target;auto r=observe(seen);
  std::fprintf(stderr,"cross-generation observed x0=%llu pc=%llx expected=%u boundary=%d\n",(unsigned long long)seen.registers[0],(unsigned long long)seen.pc,boundary?8:7,int(boundary));
  check(r.reason==ExitReason::system_call&&seen.registers[0]==(boundary?8U:7U)&&seen.pc==target+(boundary?12U:8U),"independent observer invalidated");
  observer.reset();check(darwin_uml_static_vm_destroy(2)==0,"destroy observer generation");
  std::fprintf(stderr,"%s RX/RW shared-backing publication proof passed: retired=%zu\n",reference?"reference":"C adapter",total);
 }
}
