/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Native source guards must be observed inside long same-block guest loops. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include <atomic>
#include <chrono>
#include <thread>
namespace {
constexpr std::uint64_t loop_pc=code+256,loop_budget=100000000;
struct BackedgeEvent {
    uml::runtime::Context *context;std::FILE *file;bool publication;
    std::atomic_bool stop{false};std::thread worker;bool started{};
    BackedgeEvent(uml::runtime::Context *c,std::FILE *f,bool p):context(c),file(f),publication(p){}
    ~BackedgeEvent(){if(worker.joinable())worker.join();}
};
bool arm_backedge_event(arm64::CpuState &cpu,void *opaque) noexcept {
    auto &e=*static_cast<BackedgeEvent*>(opaque);if(e.started||cpu.pc!=loop_pc)return false;e.started=true;
    e.worker=std::thread([&]{
        uml::routing::ActiveRouteScope route{e.context,nullptr};
        // Let the CPU enter the already decoded same-block loop first.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if(e.publication){const std::uint32_t add9=0x91002400;check(pwrite(fileno(e.file),&add9,4,256)==4,"backedge shared publication bytes");check(darwin_uml_static_vm_invalidate_code_generation(1,loop_pc,4)==0,"backedge shared publication stamp");}
        e.stop.store(true,std::memory_order_release);
    });return false;
}
void backedge_case(uml::runtime::Context &context,bool publication,bool expect_gap){
    Fixture f(false);f.program({0x14000040});f.program({0x91000400,0x17ffffff},256);
    check(darwin_uml_static_vm_map_generation(2,(void*)code,fileno(f.file),0,page,PROT_READ|PROT_EXEC,1,0)==0,"backedge observer mapping");
    auto engine=pinecone::make_c_engine();uml::memory::StaticGuestMemory memory;
    arm64::CpuState warm;warm.pc=loop_pc;ExecutionRequest warm_request{.cpu=warm,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=2};
    check(engine->run(warm_request).retired_instructions==2,"warm same-block source");
    BackedgeEvent event{&context,f.file,publication};arm64::CpuState cpu;cpu.pc=code;
    ExecutionRequest request{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=loop_budget,.interrupt={.stop=&event.stop},.boundary=arm_backedge_event,.boundary_context=&event};
    const auto result=engine->run(request);if(event.worker.joinable())event.worker.join();
    check(event.started&&event.stop.load(),"event launched after entering loop");
    check(result.reason==ExitReason::interrupt||result.reason==ExitReason::instruction_budget,"event exits without guest fault");
    if(expect_gap)check(result.retired_instructions==loop_budget,"baseline same-block checkpoint gap reproduced");
    else check(result.retired_instructions>1&&result.retired_instructions<loop_budget/2,"same-block backedge observes event before exhausting long budget");
    if(publication){cpu={};cpu.pc=loop_pc;ExecutionRequest next{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=2,.instruction_budget=2};const auto updated=engine->run(next);check(updated.retired_instructions==2&&cpu.registers[0]==9&&cpu.pc==loop_pc,"shared observer executes new source after publication");}
    std::printf("Native same-block %s: retired=%zu/%llu checkpointGap=%s\n",publication?"publication":"interrupt",result.retired_instructions,(unsigned long long)loop_budget,expect_gap?"expected":"closed");
    engine.reset();check(darwin_uml_static_vm_destroy(2)==0,"destroy backedge observer");
}
}
int main(int argc,char **argv){const bool gap=argc==2&&!std::strcmp(argv[1],"--expect-gap");check(argc==1||gap,"backedge fixture arguments");uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};backedge_case(context,false,gap);backedge_case(context,true,gap);}
