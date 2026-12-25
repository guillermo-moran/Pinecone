/* SPDX-License-Identifier: GPL-2.0-or-later */
/* One engine, many Linux address spaces: bounded warm-state retention. */
#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include "c-engine-generation-policy.hpp"
namespace {
constexpr unsigned capacity=pinecone::detail::native_generation_capacity;
constexpr unsigned generation_count=capacity+4;
struct Generations {
    std::array<std::FILE*,generation_count+1> files{};
    uml::memory::StaticGuestMemory memory;
    std::unique_ptr<uml::cpu::CpuEngine> engine=pinecone::make_c_engine();
    std::array<arm64::CpuState,generation_count+1> cpus{};
    Generations() {
        check(darwin_uml_static_vm_activate(1)==0,"activate generation fixture");
        for(unsigned g=1;g<=generation_count;g++) {
            files[g]=std::tmpfile();check(files[g]&&ftruncate(fileno(files[g]),2*page)==0,"generation backing");
            const std::uint32_t words[]={0x91000000U|(g<<10),0xf9000020,0xf9400023,0xd53bd044,0xd4000001};
            check(pwrite(fileno(files[g]),words,sizeof(words),0)==ssize_t(sizeof(words)),"generation program");
            check(darwin_uml_static_vm_map_generation(g,(void*)code,fileno(files[g]),0,page,PROT_READ|PROT_EXEC,1,0)==0,"generation code mapping");
            check(darwin_uml_static_vm_map_generation(g,(void*)data,fileno(files[g]),page,page,PROT_READ|PROT_WRITE,0,1)==0,"generation data mapping");
        }
    }
    ~Generations(){engine.reset();for(unsigned g=1;g<=generation_count;g++){check(darwin_uml_static_vm_destroy(g)==0,"destroy generation");std::fclose(files[g]);}}
    void seed(unsigned g,unsigned round) {
        auto &cpu=cpus[g];cpu={};cpu.pc=code;cpu.sp=data+page-16*g;cpu.tls=0x123400000000ULL+g;
        for(unsigned i=0;i<31;i++)cpu.registers[i]=0xabcdef0000ULL+round*97+g*101+i;
        cpu.registers[1]=data;cpu.nzcv=(std::uint64_t(g&15)<<28);
        for(unsigned i=0;i<32;i++)for(unsigned j=0;j<16;j++)cpu.vectors[i].bytes[j]=std::byte((g*17+i*16+j+round)&255);
    }
    uml::cpu::ExecutionResult step(unsigned g,std::size_t budget) {
        auto &cpu=cpus[g];ExecutionRequest request{.cpu=cpu,.memory=memory,.translated_memory=&memory,.generation=g,.instruction_budget=budget};return engine->run(request);
    }
    pinecone::CEngineCacheSnapshot snapshot() {return pinecone::c_engine_cache_snapshot(*engine);}
    void execute(unsigned g,unsigned immediate,unsigned round,bool split=false) {
        seed(g,round);const auto before=cpus[g];auto first=step(g,split?3:64);std::uint64_t retired=first.retired_instructions;
        if(split){check(first.reason==ExitReason::instruction_budget&&retired==3&&cpus[g].pc==code+12,"generation exact partial budget");check(cpus[g].registers[4]==before.registers[4],"cold register not run early");auto last=step(g,64);retired+=last.retired_instructions;check(last.reason==ExitReason::system_call,"generation resumed SVC");}
        else check(first.reason==ExitReason::system_call,"generation SVC");
        const auto &cpu=cpus[g];check(retired==5&&cpu.pc==code+20,"generation precise retirement/PC");
        check(cpu.registers[0]==before.registers[0]+immediate&&cpu.registers[3]==cpu.registers[0]&&cpu.registers[4]==before.tls,"generation code/RAM/TLS isolation");
        for(unsigned i=0;i<31;i++)if(i!=0&&i!=3&&i!=4)check(cpu.registers[i]==before.registers[i],"generation untouched GPR");
        check(cpu.sp==before.sp&&cpu.nzcv==before.nzcv&&cpu.tls==before.tls&&cpu.fpcr==before.fpcr&&cpu.fpsr==before.fpsr,"generation SP/flags/TLS/FP isolation");
        check(!std::memcmp(cpu.vectors.data(),before.vectors.data(),sizeof(cpu.vectors)),"generation SIMD isolation");
        memory.set_generation(g);std::uint64_t stored{};check(memory.read(data,std::as_writable_bytes(std::span(&stored,1)))&&stored==cpu.registers[0],"generation private data backing");
    }
    void publish(unsigned g,unsigned immediate) {
        const std::uint32_t word=0x91000000U|(immediate<<10);check(pwrite(fileno(files[g]),&word,4,0)==4,"generation code bytes");
        check(darwin_uml_static_vm_invalidate_code_generation(g,code,4)==0,"generation code publication");
    }
};
void alternating(Generations &f) {
    std::array<pinecone::CEngineCacheSnapshot,3> warm{};
    for(unsigned round=0;round<1000;round++)for(unsigned g=1;g<=2;g++){
        f.execute(g,g,round,true);const auto after=f.snapshot();
        check(after.generation==g&&after.resident_states==(round==0?g:2)&&after.evictions==0,"two generation slots remain resident without eviction");
        if(round)check(after.reset_epoch==warm[g].reset_epoch&&after.decodes==warm[g].decodes&&after.hits>warm[g].hits,"warm generation cache survives return without reset/redecode");
        warm[g]=after;
    }
    f.publish(1,7);f.execute(1,7,1001);
    f.execute(2,2,1001,true);auto after=f.snapshot();check(after.reset_epoch==warm[2].reset_epoch&&after.decodes==warm[2].decodes,"unrelated generation publication preserves warm code");
    check(darwin_uml_static_vm_map_generation(2,(void*)code,fileno(f.files[1]),0,page,PROT_READ|PROT_EXEC,1,0)==0,"shared generation alias");
    f.execute(2,7,1002);f.execute(1,7,1002);f.execute(2,7,1003);
    // Publish only in generation1. Generation2 must notice shared page stamp,
    // despite retaining its own unchanged mapping/code sequence counters.
    f.publish(1,9);f.execute(2,9,1004);f.execute(1,9,1004);
}
void bounded_lru(Generations &f) {
    constexpr unsigned last=capacity+2;
    // Touch generation2 last, then capacity distinct others: both old states
    // must fall outside the configured resident set.
    f.execute(2,9,2000);const auto victim_warm=f.snapshot();check(victim_warm.hits>0,"victim was warm before bounded pressure");
    for(unsigned g=3;g<=last;g++)for(unsigned repeat=0;repeat<3;repeat++)f.execute(g,g,2000+repeat);
    const auto retained=f.snapshot();check(retained.hits>0,"most recent generation warm");
    check(retained.generation==last&&retained.resident_states==capacity&&retained.evictions==2,"generation residency bounded at its policy capacity and evicts exactly two old states");
    // capacity+1 distinct live generations exceed the policy capacity, evicting generation2.
    f.execute(2,9,3000);const auto reloaded=f.snapshot();check(reloaded.decodes>0&&reloaded.hits==0,"inactive LRU eviction creates fresh precise cache");
    check(reloaded.generation==2&&reloaded.resident_states==capacity&&reloaded.evictions==3,"returning evicted generation replaces exactly one inactive LRU");
    f.execute(last,last,3001);const auto returned=f.snapshot();check(returned.decodes==retained.decodes&&returned.reset_epoch==retained.reset_epoch&&returned.hits>retained.hits,"LRU retains recently used generation");
    // Linux can retire an address space and reuse its numeric identifier.
    // Retained execution handles and stamps must not bless the replacement.
    f.execute(4,4,3002);const auto old_value=f.cpus[4].registers[0];
    check(darwin_uml_static_vm_destroy(4)==0,"retire cached generation");
    auto *old_file=f.files[4];auto *replacement=std::tmpfile();check(replacement&&ftruncate(fileno(replacement),2*page)==0,"distinct replacement backing");
    const std::uint32_t replacement_words[]={0x91005c00,0xf9000020,0xf9400023,0xd53bd044,0xd4000001};
    check(pwrite(fileno(replacement),replacement_words,sizeof(replacement_words),0)==ssize_t(sizeof(replacement_words)),"replacement generation program");
    check(darwin_uml_static_vm_map_generation(4,(void*)code,fileno(replacement),0,page,PROT_READ|PROT_EXEC,1,0)==0,"replacement generation code");
    check(darwin_uml_static_vm_map_generation(4,(void*)data,fileno(replacement),page,page,PROT_READ|PROT_WRITE,0,1)==0,"replacement generation data");
    f.files[4]=replacement;f.execute(4,23,3003);
    std::uint64_t old_data{};check(pread(fileno(old_file),&old_data,8,page)==8&&old_data==old_value,"reused numeric generation cannot access old translated backing");std::fclose(old_file);

}
struct RecursiveHook {Generations *fixture;bool called{};};
bool recursive_boundary(arm64::CpuState &,void *opaque) noexcept {
    auto &hook=*static_cast<RecursiveHook*>(opaque);if(hook.called)return false;hook.called=true;
    arm64::CpuState nested;nested.pc=code;nested.registers[0]=0xfeedface;
    ExecutionRequest request{.cpu=nested,.memory=hook.fixture->memory,.translated_memory=&hook.fixture->memory,.generation=2,.instruction_budget=64};
    const auto result=hook.fixture->engine->run(request);
    check(result.reason==ExitReason::fatal&&result.retired_instructions==0&&nested.pc==code&&nested.registers[0]==0xfeedface,"recursive run rejected without request or CPU mutation");return false;
}
void recursion(Generations &f) {
    const std::uint32_t words[]={0x14000002,0xd503201f,0x91004c00,0xd4000001};
    check(pwrite(fileno(f.files[19]),words,sizeof(words),0)==ssize_t(sizeof(words)),"recursive fixture code");
    check(darwin_uml_static_vm_invalidate_code_generation(19,code,sizeof(words))==0,"recursive fixture publication");
    f.seed(19,4000);const auto before=f.cpus[19];RecursiveHook hook{&f};
    ExecutionRequest request{.cpu=f.cpus[19],.memory=f.memory,.translated_memory=&f.memory,.generation=19,.instruction_budget=64,.boundary=recursive_boundary,.boundary_context=&hook};
    const auto result=f.engine->run(request);check(hook.called&&result.reason==ExitReason::system_call&&result.retired_instructions==3&&f.cpus[19].pc==code+16&&f.cpus[19].registers[0]==before.registers[0]+19,"recursive hook preserves outer generation request and state");
}
}
int main(){uml::runtime::Context context;uml::routing::ActiveRouteScope route{&context,nullptr};Generations fixture;alternating(fixture);bounded_lru(fixture);recursion(fixture);std::puts("C native generation retention contracts passed: 1000 alternations, precise resume, private/shared publication, policy-sized LRU");}
