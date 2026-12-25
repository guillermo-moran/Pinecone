/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Publishing another page must retain current code; entering it checks stamps. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
int main() {
 uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};
 Fixture f(false);constexpr std::uint64_t published_page=0xa00000,target=published_page+256;
 f.program({0x91000400,0xd50b7b21,0xd50b7521,0xf1000442,0x54ffff81,0xd4000001});
 f.program({0xd50b7b21,0xd4000001},128);f.program({0xd61f0060},256);
 const std::uint32_t original[]={0x91000400,0xd4000001};check(pwrite(fileno(f.file),original,sizeof(original),page+256)==ssize_t(sizeof(original)),"target initial bytes");
 check(darwin_uml_static_vm_map_generation(1,(void*)published_page,fileno(f.file),page,page,PROT_READ|PROT_EXEC,1,0)==0,"unrelated executable page");
 auto *execution=darwin_uml_static_vm_execution_context_create(1);check(execution,"sequence context");
 auto sequences=[&]{return darwin_uml_static_vm_execution_context_sequences(execution);};
 arm64::CpuState target_warm;target_warm.pc=target;check(f.run(target_warm).reason==ExitReason::system_call&&target_warm.registers[0]==1,"warm old target code");
 const std::uint32_t replacement=0x91001c00;check(pwrite(fileno(f.file),&replacement,4,page+256)==4,"write ADD7 without IC publication");
 const auto before_dc=sequences();arm64::CpuState dc;dc.pc=code+128;dc.registers[1]=target;
 check(f.run(dc).reason==ExitReason::system_call&&dc.pc==code+136,"DC CVAU completes");check(sequences().code_changes==before_dc.code_changes,"DC CVAU is coherent NOP and does not publish code");
 // Both branch directions and every block are warmed before measuring reuse.
 arm64::CpuState warm;warm.pc=code;warm.registers[1]=target;warm.registers[2]=4;
 check(f.run(warm,4096).reason==ExitReason::system_call&&warm.registers[0]==4,"warm publication loop");
 const auto cache=pinecone::c_engine_cache_snapshot(*f.engine);const auto before=sequences();
 arm64::CpuState cpu;cpu.pc=code;cpu.registers[1]=target;cpu.registers[2]=100;
 const auto result=f.run(cpu,4096);const auto after=pinecone::c_engine_cache_snapshot(*f.engine);
 check(result.reason==ExitReason::system_call&&result.retired_instructions==501&&cpu.registers[0]==100&&cpu.registers[2]==0,"100 unrelated DC/IC publications retire exact loop");
 check(after.reset_epoch==cache.reset_epoch&&after.decodes==cache.decodes,"unrelated publication preserves actual reset/decode counters");
 check(sequences().mapping_changes==before.mapping_changes&&sequences().code_changes-before.code_changes==100,"only100 IC publications advance code sequence");
 cpu={};cpu.pc=code+256;cpu.registers[3]=target;std::uint64_t retired=0;bool done=false;
 for(unsigned attempt=0;attempt<8&&!done;attempt++){const auto r=f.run(cpu);retired+=r.retired_instructions;check(r.reason==ExitReason::instruction_budget||r.reason==ExitReason::system_call,"affected target invalidation exits resumably");done=r.reason==ExitReason::system_call;}
 check(done&&retired==3&&cpu.pc==target+8&&cpu.registers[0]==7,"branch to published page rejects stale target and executes ADD7");
 check(pinecone::c_engine_cache_snapshot(*f.engine).reset_epoch==cache.reset_epoch,"actual source publication retires page without clearing unrelated cache");
 darwin_uml_static_vm_execution_context_destroy(execution);
 std::puts("C lazy publication contracts passed: DC NOP,100 IC publications retain warm code, changed target reloads");return 0;
}
