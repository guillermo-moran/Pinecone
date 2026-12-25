/* SPDX-License-Identifier: GPL-2.0-or-later */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
extern "C" void pinecone_test_fail_next_payload(void);
extern "C" int pinecone_test_payload_failure_pending(void);
int main() {
 uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};
 Fixture f(false);f.program({0x91000400,0xd4000001});arm64::CpuState warm;warm.pc=code;
 check(f.run(warm).reason==ExitReason::system_call&&warm.registers[0]==1,"warm cache before host allocation failure");
 f.program({0x91001c00,0xd4000001});arm64::CpuState cpu;cpu.pc=code;cpu.sp=data+page;cpu.tls=0x12345678;cpu.registers[4]=0xabcdef;
 pinecone_test_fail_next_payload();const auto failed=f.run(cpu);
 check(!pinecone_test_payload_failure_pending(),"requested payload allocation failure injected");
 check(failed.reason==ExitReason::fatal&&failed.retired_instructions==0&&failed.fault.address==0,"host OOM is fatal, not fabricated guest fetch/illegal fault");
 check(cpu.pc==code&&cpu.sp==data+page&&cpu.tls==0x12345678&&cpu.registers[0]==0&&cpu.registers[4]==0xabcdef,"host OOM preserves unretired guest state");
 const auto retry=f.run(cpu);check(retry.reason==ExitReason::system_call&&retry.retired_instructions==2&&cpu.registers[0]==7,"failed payload leaves cache/state retryable");
 std::puts("C adapter host storage failure contract passed: fatal category, precise state, clean retry");return 0;
}
