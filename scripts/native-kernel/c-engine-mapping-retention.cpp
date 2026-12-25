/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Data mapping churn must retain decoded code; executable changes must not. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
int main() {
 uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};
 Fixture f(false);f.program({0x91000400,0xd4000001});
 auto *execution=darwin_uml_static_vm_execution_context_create(1);check(execution,"sequence observer");
 auto sequence=[&]{return darwin_uml_static_vm_execution_context_sequences(execution);};
 auto snapshot=[&]{return pinecone::c_engine_cache_snapshot(*f.engine);};
 auto run=[&](std::uint64_t expected){arm64::CpuState cpu;cpu.pc=code;check(f.run(cpu).reason==ExitReason::system_call&&cpu.registers[0]==expected,"correct code after mapping change");};
 run(1);auto cache=snapshot();auto before=sequence();
 constexpr std::uint64_t extra=0xa00000;
 auto retained=[&](const char *label){const auto after=sequence();check(after.mapping_changes>before.mapping_changes&&after.code_changes==before.code_changes,label);run(1);const auto now=snapshot();check(now.reset_epoch==cache.reset_epoch&&now.decodes==cache.decodes,"data-only changes preserve actual C cache reset/decode counters");cache=now;before=after;};
 check(darwin_uml_static_vm_map_generation(1,(void*)extra,fileno(f.file),page,page,PROT_READ|PROT_WRITE,0,1)==0,"data map");retained("data map advances mapping only");
 check(darwin_uml_static_vm_protect((void*)extra,page,PROT_READ)==0,"data protect");retained("data protect advances mapping only");
 check(darwin_uml_static_vm_unmap((void*)extra,page)==0,"data unmap");retained("data unmap advances mapping only");
 check(darwin_uml_static_vm_protect((void*)code,page,PROT_READ)==0,"revoke execute");
 check(sequence().code_changes>before.code_changes,"execute revoke publishes code");
 check(darwin_uml_static_vm_protect((void*)code,page,PROT_READ|PROT_EXEC)==0,"restore execute");run(1);check(snapshot().decodes>cache.decodes,"execute revoke/restore invalidates C cache");cache=snapshot();before=sequence();
 auto *replacement=std::tmpfile();check(replacement&&ftruncate(fileno(replacement),page)==0,"replacement backing");const std::uint32_t words[]={0x91001c00,0xd4000001};check(pwrite(fileno(replacement),words,sizeof(words),0)==ssize_t(sizeof(words)),"replacement code");
 check(darwin_uml_static_vm_map_generation(1,(void*)code,fileno(replacement),0,page,PROT_READ|PROT_EXEC,1,0)==0,"replace executable backing");check(sequence().code_changes>before.code_changes,"executable backing replacement publishes code");run(7);check(snapshot().decodes>cache.decodes,"executable remap invalidates C cache");cache=snapshot();before=sequence();
 check(darwin_uml_static_vm_unmap((void*)code,page)==0,"unmap executable");check(sequence().code_changes>before.code_changes,"executable unmap publishes code");
 check(darwin_uml_static_vm_map_generation(1,(void*)code,fileno(f.file),0,page,PROT_READ|PROT_EXEC,1,0)==0,"restore original executable");run(1);check(snapshot().decodes>cache.decodes,"executable unmap/remap invalidates C cache");
 std::fclose(replacement);darwin_uml_static_vm_execution_context_destroy(execution);
 std::puts("C native-MMU data retention/executable invalidation sequence and cache-counter contracts passed");return 0;
}
