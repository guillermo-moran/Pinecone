/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Reuse the real-MMU fixture and helpers; this executable has its own main. */
#define main pinecone_basic_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
namespace {
std::atomic_bool entry_seen{};
bool entry_boundary(arm64::CpuState&,void*) noexcept {
    entry_seen.store(true,std::memory_order_release);return false;
}
template<class F> void writer_completes(uml::runtime::Context &context,F action,const char *label) {
    auto future=std::async(std::launch::async,[&] {
        uml::routing::ActiveRouteScope route{&context,nullptr};
        check(darwin_uml_static_vm_activate(1)==0,"writer activate");
        return action();
    });
    check(future.wait_for(std::chrono::seconds(1))==std::future_status::ready,label);
    check(future.get()==0,label);
}
void test(bool reference,uml::runtime::Context &context) {
    Fixture f(reference);arm64::CpuState cpu;cpu.registers[1]=data;
    auto protect=[&] {return darwin_uml_static_vm_protect((void*)data,page,PROT_READ|PROT_WRITE);};
    f.program({0xd4000001});cpu.pc=code;
    check(f.run(cpu).reason==ExitReason::system_call,"SVC exits");
    writer_completes(context,protect,"gate released after syscall");
    f.program({0xf9400020});cpu.pc=code;cpu.registers[1]=data+page;
    check(f.run(cpu).reason==ExitReason::memory_fault,"fault exits");
    writer_completes(context,protect,"gate released after memory fault");
    f.program({0});cpu.pc=code;
    check(f.run(cpu).reason==ExitReason::illegal_instruction,"illegal exits");
    writer_completes(context,protect,"gate released after illegal instruction");
    f.program({0x14000000});cpu.pc=code;
    check(f.run(cpu,1).reason==ExitReason::instruction_budget,"budget exits");
    writer_completes(context,protect,"gate released after budget");
    // Two distinct blocks force a checkpoint between transfers. A writer
    // closes this generation's execution gate while translated code runs.
    std::vector<std::uint32_t> words(66,0xd503201f);
    words[0]=0xf9400020;words[1]=0x1400003f;
    words[64]=0xf9000020;words[65]=0x17ffffbf;
    check(pwrite(fileno(f.file),words.data(),words.size()*4,0)==ssize_t(words.size()*4),"loop write");
    check(darwin_uml_static_vm_invalidate_code_generation(1,code,page)==0,"loop publication");
    cpu.pc=code;cpu.registers[1]=data;entry_seen.store(false);
    auto future=std::async(std::launch::async,[&] {
        uml::routing::ActiveRouteScope route{&context,nullptr};
        check(darwin_uml_static_vm_activate(1)==0,"concurrent writer activate");
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
        while(!entry_seen.load(std::memory_order_acquire)) {
            check(std::chrono::steady_clock::now()<deadline,"C entry observed");std::this_thread::yield();
        }
        return darwin_uml_static_vm_protect((void*)data,page,PROT_READ);
    });
    const auto result=f.run(cpu,100000000,entry_boundary);
    check(result.reason==ExitReason::interrupt,"writer interruption reaches C checkpoint");
    check(future.wait_for(std::chrono::seconds(1))==std::future_status::ready,"concurrent quiescence ends");
    check(future.get()==0,"concurrent protect succeeds");
    writer_completes(context,protect,"mapping works after concurrent interrupt");
    // Mremap/UFFD replacement analogue: revoke and replace the cached backing
    // while the CPU is active; the next entry must read the new page.
    auto *other=std::tmpfile();check(other&&ftruncate(fileno(other),page)==0,"new backing");
    const std::uint64_t token=0x1122334455667788;
    check(pwrite(fileno(other),&token,8,0)==8,"new value");
    cpu.pc=code;entry_seen.store(false);
    future=std::async(std::launch::async,[&] {
        uml::routing::ActiveRouteScope route{&context,nullptr};
        check(darwin_uml_static_vm_activate(1)==0,"replace activate");
        while(!entry_seen.load(std::memory_order_acquire))std::this_thread::yield();
        return darwin_uml_static_vm_map_generation(1,(void*)data,fileno(other),0,page,PROT_READ|PROT_WRITE,0,1);
    });
    check(f.run(cpu,100000000,entry_boundary).reason==ExitReason::interrupt,"replacement interrupts running C");
    check(future.wait_for(std::chrono::seconds(1))==std::future_status::ready,"replacement gate ends");check(future.get()==0,"replacement succeeds");
    f.program({0xf9400020,0xd4000001});cpu.pc=code;
    check(f.run(cpu).reason==ExitReason::system_call&&cpu.registers[0]==token,"replacement invalidates stale C data translation");
    std::fclose(other);
    std::fprintf(stderr,"%s native-MMU quiescence/exit contracts passed\n",reference?"Factory":"C");
}
}
int main() {
    alarm(12);
    uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};
    test(false,context);test(true,context);
}
