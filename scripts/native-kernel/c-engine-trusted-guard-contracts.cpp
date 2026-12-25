/* SPDX-License-Identifier: GPL-2.0-or-later */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include "uml_darwin_abi.h"
#include <thread>
#include <chrono>
namespace {
bool signal_probe(std::uint64_t pc,void*) noexcept{return pc==DARWIN_UML_SIGRETURN_TRAMPOLINE;}
bool signal_boundary(arm64::CpuState &cpu,void*) noexcept{if(!signal_probe(cpu.pc,nullptr))return false;cpu.registers[8]=DARWIN_UML_NR_RT_SIGRETURN;cpu.pc+=4;return true;}
bool match_probe(std::uint64_t pc,void*) noexcept{return pc==code+4;}
unsigned hook_calls{};bool leave_hook{};
bool matched_hook(arm64::CpuState &cpu,void*) noexcept{if(!match_probe(cpu.pc,nullptr))return false;hook_calls++;cpu.pc=code+8;cpu.registers[8]=139;cpu.sp-=16;cpu.nzcv=0xa0000000;cpu.vectors[31].bytes[7]=std::byte{0x5a};return leave_hook;}
void predicate_case(bool leave){Fixture f(false);f.program({0x14000001,0x91000400,0xd4000001});arm64::CpuState warm;warm.pc=code;check(f.run(warm,1).retired_instructions==1,"warm guard source");arm64::CpuState cpu;cpu.pc=code;cpu.sp=data+page;cpu.registers[0]=17;hook_calls=0;leave_hook=leave;
 ExecutionRequest r{.cpu=cpu,.memory=f.memory,.translated_memory=&f.memory,.generation=1,.instruction_budget=100,.boundary=matched_hook,.boundary_probe=match_probe,.boundary_pc_predicate={.known=true,.target=code+4}};
 const auto result=f.engine->run(r);check(result.reason==ExitReason::system_call&&result.retired_instructions==(leave?1:2)&&cpu.pc==(leave?code+8:code+12)&&cpu.registers[0]==17&&cpu.registers[8]==139&&cpu.sp==data+page-16&&cpu.nzcv==0xa0000000&&cpu.vectors[31].bytes[7]==std::byte{0x5a}&&hook_calls==1,"pure PC match preserves true/false hook mutation and precise retirement");}

bool redirect_same_destination(arm64::CpuState &cpu,void*) noexcept {
    if (!match_probe(cpu.pc,nullptr)) return false;
    cpu.pc=code+12;
    return false;
}

void direct_same_destination_case() {
    Fixture f(false);
    // Both B.EQ outcomes reach the ADD. A host boundary can redirect that PC
    // to a different block. The redirected destination must not replace a slot.
    f.program({0x54000020,0x91000400,0x17fffffe,0x91004000,0xd4000001});
    for (const auto flags : {0x40000000u,0u}) {
        arm64::CpuState cpu;
        cpu.pc=code; cpu.nzcv=flags;
        const auto warm=f.run(cpu,99);
        check(warm.reason==ExitReason::instruction_budget&&warm.retired_instructions==99&&
              cpu.pc==code&&cpu.registers[0]==33&&cpu.nzcv==flags,"same-PC branch outcomes retire the same loop");

        cpu.pc=code; cpu.registers[0]=0;
        ExecutionRequest request{.cpu=cpu,.memory=f.memory,.translated_memory=&f.memory,.generation=1,
            .instruction_budget=99,.boundary=redirect_same_destination,.boundary_probe=match_probe,
            .boundary_pc_predicate={.known=true,.target=code+4}};
        const auto redirected=f.engine->run(request);
        check(redirected.reason==ExitReason::system_call&&redirected.retired_instructions==3&&
              cpu.pc==code+20&&cpu.registers[0]==16&&cpu.nzcv==flags,"trusted boundary redirects exact static target PC");

        cpu.pc=code; cpu.registers[0]=0;
        const auto resumed=f.run(cpu,99);
        check(resumed.reason==ExitReason::instruction_budget&&resumed.retired_instructions==99&&
              cpu.pc==code&&cpu.registers[0]==33&&cpu.nzcv==flags,"redirect leaves the prepared static successors intact");
    }
}
void event_case(uml::runtime::Context &context,unsigned mode){Fixture f(false);f.program({0x91000400,0x17ffffff});check(darwin_uml_static_vm_map_generation(2,(void*)code,fileno(f.file),0,page,PROT_READ|PROT_EXEC,1,0)==0,"observer map");auto engine=pinecone::make_c_engine();uml::memory::StaticGuestMemory memory;arm64::CpuState warm;warm.pc=code;ExecutionRequest wr{.cpu=warm,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=2};check(engine->run(wr).retired_instructions==2,"warm observer");
 std::atomic_bool stop{false};unsigned sequence=7;arm64::CpuState cpu;cpu.pc=code;
 std::thread worker([&]{uml::routing::ActiveRouteScope route{&context,nullptr};std::this_thread::sleep_for(std::chrono::milliseconds(2));if(mode==0)stop.store(true,std::memory_order_release);else if(mode==1)__atomic_store_n(&sequence,8,__ATOMIC_RELEASE);else{const std::uint32_t add9=0x91002400;check(pwrite(fileno(f.file),&add9,4,0)==4,"publish changed source");check(darwin_uml_static_vm_invalidate_code_generation(1,code,4)==0,"shared publication");}});
 ExecutionRequest request{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=100000000,.interrupt={.sequence=&sequence,.snapshot=7,.stop=&stop},.boundary=signal_boundary,.boundary_probe=signal_probe,.boundary_pc_predicate={.known=true,.target=DARWIN_UML_SIGRETURN_TRAMPOLINE}};
 const auto result=engine->run(request);worker.join();check(result.retired_instructions>0&&result.retired_instructions<50000000,"trusted guard observes asynchronous event promptly");check(result.reason==(mode<2?ExitReason::interrupt:ExitReason::instruction_budget),"trusted guard precise event category");
 if(mode==2){cpu={};cpu.pc=code;ExecutionRequest next{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=2};check(engine->run(next).retired_instructions==2&&cpu.registers[0]==9,"shared source version change invalidates stale block");}
 engine.reset();check(darwin_uml_static_vm_destroy(2)==0,"destroy observer");}
}
int main(){uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};predicate_case(false);predicate_case(true);direct_same_destination_case();for(unsigned mode=0;mode<3;mode++)event_case(context,mode);std::puts("Trusted native runtime guard contracts passed: exact signal predicate, same-PC outcomes and redirect, true/false hook state, stop/request interrupt and shared publication");}
