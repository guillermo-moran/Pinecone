/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Shared RX/RW backing publication must invalidate independent engine caches. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
int main(){
 uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};
 for(bool reference:{false,true}) {
  Fixture f(reference); constexpr std::uint64_t alias=0x800000,target=code+256;
  check(darwin_uml_static_vm_map_generation(1,(void*)alias,fileno(f.file),0,page,PROT_READ|PROT_WRITE,0,1)==0,"shared RW alias");
  auto observer=pinecone::make_c_engine();
  f.program({0x91000400,0xd4000001},256);
  arm64::CpuState warm;warm.pc=target;auto w=f.run(warm);check(w.reason==ExitReason::system_call&&warm.registers[0]==1,"warm writer target");
  auto observe=[&](arm64::CpuState &c){ExecutionRequest q{.cpu=c,.memory=f.memory,.translated_memory=&f.memory,.generation=1,.instruction_budget=64};return observer->run(q);};
  arm64::CpuState seen;seen.pc=target;check(observe(seen).reason==ExitReason::system_call&&seen.registers[0]==1,"warm independent observer");
  f.program({0xb9000022,0xd50b7b21,0xd5033b9f,0xd50b7523,0xd5033b9f,0xd5033fdf,0xd61f0060});
  // Rewarm after fixture code publication so target decoding is cached immediately before store.
  warm={};warm.pc=target;check(f.run(warm).reason==ExitReason::system_call&&warm.registers[0]==1,"rewarm writer");
  seen={};seen.pc=target;check(observe(seen).reason==ExitReason::system_call&&seen.registers[0]==1,"rewarm observer");
  auto *sequence_context=darwin_uml_static_vm_execution_context_create(1);check(sequence_context,"sequence observer");
  const auto before_sequences=darwin_uml_static_vm_execution_context_sequences(sequence_context);
  const auto before_cache=pinecone::c_engine_cache_snapshot(*observer);
  arm64::CpuState c;c.pc=code;c.registers[1]=alias+256;c.registers[2]=0x91001c00;c.registers[3]=target;
  std::size_t total=0;bool done=false;
  for(unsigned n=0;n<16&&!done;n++) {auto r=f.run(c,64);total+=r.retired_instructions;
   check(total<=9,"no duplicate prefix retirement");
   const auto expected_pc=total<7?code+total*4:target+(total-7)*4;check(c.pc==expected_pc,"publication exit exact architectural PC");
   check(r.reason==ExitReason::system_call||r.reason==ExitReason::instruction_budget,"alias publish exit is resumable");done=r.reason==ExitReason::system_call;}
  check(done&&c.pc==target+8&&c.registers[0]==7&&total==9,"published alias executes ADD7 exact prefix");
  seen={};seen.pc=target;auto r=observe(seen);check(r.reason==ExitReason::system_call&&seen.registers[0]==7&&seen.pc==target+8,"independent observer invalidated");
  const auto after_sequences=darwin_uml_static_vm_execution_context_sequences(sequence_context);
  check(after_sequences.mapping_changes==before_sequences.mapping_changes&&after_sequences.code_changes>before_sequences.code_changes,"IC alias publication advances code sequence without mapping churn");
  check(pinecone::c_engine_cache_snapshot(*observer).reset_epoch==before_cache.reset_epoch,"IC publication retires affected observer page without whole-cache reset");
  darwin_uml_static_vm_execution_context_destroy(sequence_context);
  std::fprintf(stderr,"%s RX/RW shared-backing publication proof passed: retired=%zu\n",reference?"reference":"C adapter",total);
 }
}
