#include "runtime/context.hpp"
#include "platform/run_routing.hpp"
#include "uml_darwin_static_mmu.h"
#include "memory/mmu/execution_revocation.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <latch>
#include <thread>
#include <sys/mman.h>
#include <unistd.h>
extern "C" uint64_t fixture_guard_acquire(const uint64_t *);
extern "C" int fixture_guard_current(const darwin_uml_static_execution_guard_view *,
    const darwin_uml_static_code_guard_view *,uint64_t);
static void require(bool value,const char *message) {
    if(!value){std::fprintf(stderr,"FAIL %s\n",message);std::abort();}
}
static uint64_t quiet_revocation(const uint64_t *token) {
    const auto stamp=fixture_guard_acquire(token);
    require((stamp&DARWIN_UML_STATIC_EXECUTION_REVOCATION_ACTIVE_MASK)==0&&
        stamp!=DARWIN_UML_STATIC_EXECUTION_REVOCATION_UNBOUND,
        "aggregate stamp returns to idle after completed publication");
    return stamp;
}
static void check_overlapping_publications() {
    using uml::memory::ExecutionRevocationPublication;
    constexpr auto step=DARWIN_UML_STATIC_EXECUTION_REVOCATION_ACTIVE_MASK+1;
    const auto *token=darwin_uml_static_vm_execution_revocation_token();
    require(token,"aggregate revocation token");
    const auto initial=quiet_revocation(token);
    std::latch first_started{1},second_started{1},finish_first{1},finish_second{1};
    std::thread first([&] {
        ExecutionRevocationPublication publication;
        first_started.count_down();
        finish_first.wait();
    });
    first_started.wait();
    require(fixture_guard_acquire(token)==initial+step+1,"first writer advances epoch and becomes active");
    std::thread second([&] {
        ExecutionRevocationPublication publication;
        second_started.count_down();
        finish_second.wait();
    });
    second_started.wait();
    require(fixture_guard_acquire(token)==initial+2*step+2,"overlapping writer advances epoch and retains first writer");
    finish_first.count_down();
    first.join();
    require(fixture_guard_acquire(token)==initial+2*step+1,"first completion keeps younger publisher active");
    finish_second.count_down();
    second.join();
    require(quiet_revocation(token)==initial+2*step,"all writers leave a fresh idle stamp");
}

static void check_saturated_publication() {
    using uml::memory::ExecutionRevocationPublication;
    constexpr auto unbound=DARWIN_UML_STATIC_EXECUTION_REVOCATION_UNBOUND;
    constexpr auto step=DARWIN_UML_STATIC_EXECUTION_REVOCATION_ACTIVE_MASK+1;
    const auto *token=darwin_uml_static_vm_execution_revocation_token();
    /* The standalone contract process has finished all runtime activity.
     * Seed the actual provider word two epochs from its reserved marker. */
    uml::memory::execution_revocation.stamp.store(unbound-2*step,std::memory_order_release);
    {
        ExecutionRevocationPublication last;
        require(fixture_guard_acquire(token)==unbound-step+1,"last representable writer is admitted");
        {
            ExecutionRevocationPublication saturated;
            require(fixture_guard_acquire(token)==UINT64_MAX,"exhaustion poisons before publishing the reserved epoch");
        }
        require(fixture_guard_acquire(token)==UINT64_MAX,"saturating writer completion preserves poison");
    }
    require(fixture_guard_acquire(token)==UINT64_MAX,"older writer completion preserves poison");
    {
        ExecutionRevocationPublication after_saturation;
        require(fixture_guard_acquire(token)==UINT64_MAX,"later writer cannot reopen a saturated token");
    }
    require(fixture_guard_acquire(token)==UINT64_MAX,"saturation remains permanent");
}

static void check_native_views() {
    constexpr uint64_t code=0x400000,other=0x500000,alias=0x600000,fresh=0x700000,page=4096;
    uml::runtime::Context domain;uml::routing::ActiveRouteScope route{&domain,nullptr};
    std::FILE *first=std::tmpfile(),*second=std::tmpfile(),*third=std::tmpfile();
    require(first&&second&&third,"backing files");
    for(auto *file:{first,second,third})require(ftruncate(fileno(file),page)==0,"backing size");
    const auto *revocation=darwin_uml_static_vm_execution_revocation_token();
    require(revocation,"aggregate revocation token");
    const auto initial_revocation=quiet_revocation(revocation);
    require(darwin_uml_static_vm_map_generation(1,(void*)code,fileno(first),0,page,PROT_READ|PROT_EXEC,1,0)==0,"generation1 RX");
    require(darwin_uml_static_vm_map_generation(1,(void*)alias,fileno(first),0,page,PROT_READ|PROT_WRITE,0,1)==0,"generation1 RW alias");
    require(darwin_uml_static_vm_map_generation(2,(void*)other,fileno(first),0,page,PROT_READ|PROT_EXEC,1,0)==0,"generation2 shared RX");
    require(quiet_revocation(revocation)>initial_revocation,"mapping publishes aggregate revocation");
    void *context=darwin_uml_static_vm_execution_context_create(1);require(context,"context");
    darwin_uml_static_execution_guard_view lease{(const uint64_t*)1,(const uint64_t*)1,9,9};
    require(darwin_uml_static_vm_execution_context_guard_view(context,&lease)==-1&&
        !lease.mapping_sequence&&!lease.interrupt_sequence&&!lease.mapping_snapshot&&!lease.interrupt_snapshot,"unentered view rejected and zeroed");
    require(darwin_uml_static_vm_execution_context_begin(context,code)==0,"begin");
    require(darwin_uml_static_vm_execution_context_guard_view(context,&lease)==0,"entered lease view");
    require(fixture_guard_acquire(lease.mapping_sequence)==lease.mapping_snapshot&&
        fixture_guard_acquire(lease.interrupt_sequence)==lease.interrupt_snapshot,"C acquire matches native snapshots");
    void *handle=nullptr;darwin_uml_static_code_page_stamp stamp{};
    require(darwin_uml_static_vm_code_page(1,code,&handle,&stamp)==DARWIN_UML_STATIC_TRANSLATED,"source stamp");
    darwin_uml_static_code_guard_view code_view{};
    require(darwin_uml_static_vm_execution_context_code_guard_view(context,lease.mapping_snapshot,handle,&code_view)==0&&
        code_view.identity==stamp.identity&&fixture_guard_current(&lease,&code_view,stamp.version),"code view matches stamp");
    auto own_before=darwin_uml_static_vm_execution_context_sequences(context);
    const auto alias_before=quiet_revocation(revocation);
    uint32_t add7=0x91001c00;require(pwrite(fileno(first),&add7,4,0)==4,"shared source bytes");
    require(darwin_uml_static_vm_invalidate_code_generation(2,other,page)==0,"generation2 publication");
    auto own_after=darwin_uml_static_vm_execution_context_sequences(context);
    require(own_before.code_changes==own_after.code_changes,"observer local code epoch unchanged");
    require(quiet_revocation(revocation)>alias_before,"cross-generation publication revokes aggregate proof");
    require(!fixture_guard_current(&lease,&code_view,stamp.version),"cross-generation publication rejected by inline page token");
    darwin_uml_static_code_page_stamp updated{};
    require(darwin_uml_static_vm_code_page_stamp(handle,&updated)==0&&updated.identity==code_view.identity&&
        fixture_guard_acquire(code_view.version)==updated.version&&updated.version>stamp.version,"C token and C++ stamp agree");
    const auto batch_before=quiet_revocation(revocation);
    require(darwin_uml_static_vm_batch_begin(1)==0&&
        darwin_uml_static_vm_map_generation(1,(void*)fresh,fileno(second),0,page,PROT_READ,0,0)==0&&
        darwin_uml_static_vm_batch_end()==0,"publish previously absent mapping during lease");
    const auto after_batch=darwin_uml_static_vm_execution_context_sequences(context);
    require(after_batch.mapping_changes!=lease.mapping_snapshot&&
        after_batch.execution_interrupt==0&&quiet_revocation(revocation)>batch_before,
        "non-quiescing first-touch mapping revokes aggregate proof");
    uint64_t old_mapping=lease.mapping_snapshot;
    require(darwin_uml_static_vm_execution_context_end(context)==0,"end lease");
    code_view={99,(const uint64_t*)1};
    require(darwin_uml_static_vm_execution_context_code_guard_view(context,old_mapping,(void*)1,&code_view)==-1&&
        !code_view.identity&&!code_view.version,"end forbids new handle borrowing without deref");
    require(darwin_uml_static_vm_map_generation(1,(void*)code,fileno(second),0,page,PROT_READ|PROT_EXEC,1,0)==0,"replace source backing");
    require(darwin_uml_static_vm_execution_context_begin(context,code)==0&&
        darwin_uml_static_vm_execution_context_guard_view(context,&lease)==0&&lease.mapping_snapshot!=old_mapping,"new mapping lease");
    code_view={99,(const uint64_t*)1};
    require(darwin_uml_static_vm_execution_context_code_guard_view(context,old_mapping,(void*)1,&code_view)==-1&&
        !code_view.identity&&!code_view.version,"stale mapping rejects poison handle BEFORE deref");
    require(darwin_uml_static_vm_code_page(1,code,&handle,&stamp)==DARWIN_UML_STATIC_TRANSLATED&&
        darwin_uml_static_vm_execution_context_code_guard_view(context,lease.mapping_snapshot,handle,&code_view)==0&&
        code_view.identity!=updated.identity,"new backing has independent identity");
    auto poisoned=code_view;poisoned.version=(const uint64_t*)1;
    auto stale=lease;stale.mapping_snapshot=old_mapping;
    require(!fixture_guard_current(&stale,&poisoned,stamp.version),"C mapping guard precedes poisoned version");
    const auto writer_before=quiet_revocation(revocation);
    auto writer=std::async(std::launch::async,[&] {
        uml::routing::ActiveRouteScope writer_route{&domain,nullptr};
        return darwin_uml_static_vm_map_generation(1,(void*)code,fileno(third),0,page,PROT_READ|PROT_EXEC,1,0);
    });
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    while(fixture_guard_acquire(lease.interrupt_sequence)==lease.interrupt_snapshot&&std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    require(fixture_guard_acquire(lease.interrupt_sequence)!=lease.interrupt_snapshot,"writer signals interrupt before waiting");
    require(fixture_guard_acquire(revocation)>writer_before,"writer revokes aggregate before waiting for execution");
    require(fixture_guard_acquire(lease.mapping_sequence)==lease.mapping_snapshot&&
        writer.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready,"mapping/backing stable until lease end");
    require(!fixture_guard_current(&lease,&poisoned,stamp.version),"C interrupt guard precedes poisoned version");
    require(darwin_uml_static_vm_execution_context_end(context)==0,"release writer lease");
    require(writer.wait_for(std::chrono::seconds(1))==std::future_status::ready&&writer.get()==0,"writer completes after end");
    require(quiet_revocation(revocation)>writer_before,"replacing mapping completes aggregate publication");
    require(darwin_uml_static_vm_execution_context_begin(context,code)==0&&
        darwin_uml_static_vm_execution_context_guard_view(context,&lease)==0,"enter after replacement");
    code_view={99,(const uint64_t*)1};
    require(darwin_uml_static_vm_execution_context_code_guard_view(context,old_mapping,(void*)1,&code_view)==-1&&!code_view.version,"old handles remain rejected");
    require(darwin_uml_static_vm_execution_context_end(context)==0,"final end");
    darwin_uml_static_vm_execution_context_destroy(context);
    require(darwin_uml_static_vm_destroy(1)==0&&darwin_uml_static_vm_destroy(2)==0,"destroy generations");
    std::fclose(first);std::fclose(second);std::fclose(third);
}

int main() {
    check_overlapping_publications();
    check_native_views();
    check_saturated_publication();
    std::puts("PASS native guard lease, overlapping and saturated revocation, alias, first-touch mapping and writer quiescence contracts");
}
