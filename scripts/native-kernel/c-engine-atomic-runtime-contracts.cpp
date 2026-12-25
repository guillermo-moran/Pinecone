/* SPDX-License-Identifier: GPL-2.0-or-later */
/* LL/SC progress with the actual runtime's interrupt and signal-probe shape. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include "uml_darwin_abi.h"
namespace {
bool signal_probe(std::uint64_t pc,void*) noexcept{return pc==DARWIN_UML_SIGRETURN_TRAMPOLINE;}
bool signal_boundary(arm64::CpuState &cpu,void*) noexcept{if(!signal_probe(cpu.pc,nullptr))return false;cpu.registers[8]=DARWIN_UML_NR_RT_SIGRETURN;cpu.pc+=4;return true;}

std::uint32_t branch_immediate(std::uint64_t pc, std::uint64_t target,
                               std::uint32_t mask) {
    return static_cast<std::uint32_t>(
        (static_cast<std::int64_t>(target) - static_cast<std::int64_t>(pc)) / 4) & mask;
}

// Place LDXR and STXR in separate blocks and vary their cache slots. A cache
// that allocates on every transfer can repeatedly lose the host reservation.
void linked_exclusive_progress(Fixture &fixture) {
    const unsigned sequence = 7;
    const std::atomic_bool stop{false};
    constexpr unsigned iterations = 100;
    for (bool acquire_release : {false, true}) {
        for (unsigned offset = 64; offset <= 3072; offset += 16) {
            const auto target = code + offset;
            const auto load = acquire_release ? 0xc85ffc20u : 0xc85f7c20u;
            const auto store = acquire_release ? 0xc802fc20u : 0xc8027c20u;
            fixture.program({load, 0x14000000u | branch_immediate(code + 4, target, 0x3ffffff)});
            fixture.program({
                0x91000400u, store,
                0x35000002u | (branch_immediate(target + 8, code, 0x7ffff) << 5),
                0xf1000463u,
                0xb5000003u | (branch_immediate(target + 16, code, 0x7ffff) << 5),
                0xd4000001u
            }, offset);
            fixture.value(0);
            arm64::CpuState cpu;
            cpu.pc = code;
            cpu.sp = data + page;
            cpu.registers[1] = data;
            cpu.registers[3] = iterations;
            ExecutionRequest request{
                .cpu = cpu, .memory = fixture.memory,
                .translated_memory = &fixture.memory, .generation = 1,
                .instruction_budget = 32768,
                .interrupt = {.sequence = &sequence, .snapshot = sequence, .stop = &stop},
                .boundary = signal_boundary, .boundary_probe = signal_probe,
                .boundary_pc_predicate = {.known = true, .target = DARWIN_UML_SIGRETURN_TRAMPOLINE}
            };
            const auto result = fixture.engine->run(request);
            if (result.reason != ExitReason::system_call || fixture.value() != iterations) {
                std::fprintf(stderr,
                    "Linked LL/SC stalled at target offset %u, retired=%zu, counter=%llu\n",
                    offset, result.retired_instructions,
                    static_cast<unsigned long long>(fixture.value()));
                check(false, "linked LL/SC loop must make bounded progress");
            }
            check(cpu.pc == target + 24 && cpu.registers[0] == iterations &&
                  cpu.registers[2] == 0 && cpu.registers[3] == 0,
                  "linked LL/SC exit preserves architectural state");
        }
    }
    std::puts("Native linked LL/SC placement contracts passed");
}
}
int main(){uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};Fixture f(false);
 f.program({0xc85f7c20,0x91000400,0xc8027c20,0x35ffffa2,0xf1000463,0xb5ffff63,0xd4000001});
 const unsigned sequence=7;const std::atomic_bool stop{false};
 for(bool acquire_release:{false,true}){
  if(acquire_release)f.program({0xc85ffc20,0x91000400,0xc802fc20,0x35ffffa2,0xf1000463,0xb5ffff63,0xd4000001});
  f.value(0);arm64::CpuState cpu;cpu.pc=code;cpu.sp=data+page;cpu.registers[1]=data;cpu.registers[3]=1000;
  ExecutionRequest request{.cpu=cpu,.memory=f.memory,.translated_memory=&f.memory,.generation=1,.instruction_budget=1000000,
   .interrupt={.sequence=&sequence,.snapshot=7,.stop=&stop},.boundary=signal_boundary,.boundary_probe=signal_probe,.boundary_pc_predicate={.known=true,.target=DARWIN_UML_SIGRETURN_TRAMPOLINE}};
  const auto result=f.engine->run(request);
  check(result.reason==ExitReason::system_call&&result.retired_instructions>=6001&&result.retired_instructions<1000000,"runtime-shaped exclusive loop makes bounded progress");
  check(f.value()==1000&&cpu.registers[0]==1000&&cpu.registers[2]==0&&cpu.registers[3]==0&&cpu.pc==code+28,"runtime-shaped exclusive counter and precise final state");
 }
 std::puts("Native runtime LL/SC contracts passed: 1000 relaxed and acquire/release increments with real interrupt/probe shape");
 linked_exclusive_progress(f);}
