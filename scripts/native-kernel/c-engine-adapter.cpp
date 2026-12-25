/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "c-engine-adapter.hpp"
#include "c-engine-generation-policy.hpp"
#include "c-engine-privilege-policy.hpp"
#include "c-engine-code-stamps.hpp"
#include "c-engine-raster.hpp"
#include "ARM64VizSparseRAM.h"
#include "ARM64VizCompact.h"
#include "ARM64VizNativeGuard.h"
#include "ARM64VizBlockStorage.h"
#include "ARM64VizHotStreamAPI.h"
#include "ARM64VizNative.h"
#include "cpu/arm64/fp_environment.hpp"
#include "cpu/arm64/id_registers.hpp"
#include "memory/static_guest_memory.hpp"
#include "uml_darwin_static_mmu.h"
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <array>
#include <cstring>
#include <cstdio>
#include <limits>
#include <span>

extern "C" __attribute__((used,visibility("default"))) const char pinecone_c_engine_identity[] =
    "Pinecone Alpine C userspace interpreter v2; " PINECONE_NATIVE_GENERATION_MARKER;
namespace pinecone { namespace {
using namespace uml::cpu;
using uml::memory::MemoryAccess;
class NativeFPGuard {
    std::uint64_t fpcr_{},fpsr_{};
public:
    explicit NativeFPGuard(const arm64::CpuState &cpu) noexcept {
        asm volatile("mrs %0,fpcr\n\tmrs %1,fpsr":"=r"(fpcr_),"=r"(fpsr_));seed(cpu);
    }
    void seed(const arm64::CpuState &cpu) noexcept {
        const std::uint64_t control=cpu.fpcr&UINT64_C(0x07c80000),status=cpu.fpsr&UINT64_C(0x0800009f);
        asm volatile("msr fpcr,%0\n\tmsr fpsr,%1"::"r"(control),"r"(status):"memory");
    }
    void restore() noexcept {asm volatile("msr fpcr,%0\n\tmsr fpsr,%1"::"r"(fpcr_),"r"(fpsr_):"memory");}
    ~NativeFPGuard() {restore();}
};
class CEngine final : public CpuEngine {
    struct GenerationSlot {
        unsigned long generation;
        AVZNativeExecutionContext *context=avz_native_execution_context_create();
        AVZNativeBlockCache *cache=avz_native_block_cache_create();
        void *execution;
        detail::NativeCodeStamps code_stamps;
        AVZNativeSparseRAM ram{};
        std::uint64_t ram_mapping{};
        std::uint64_t source_proof_lease{1};
        std::array<AVZNativeSourceProof, AVZ_NATIVE_GUARD_PROOF_COUNT> source_proofs{};
        darwin_uml_static_sequences seen{};
        std::uint64_t last_used{},decode_baseline{},hit_baseline{};
        bool entered{},storage_ready{};
        explicit GenerationSlot(unsigned long value):generation(value),execution(darwin_uml_static_vm_execution_context_create(value)) {
            if(cache){(void)avz_native_block_cache_set_sparse_clear(cache,1);storage_ready=avz_native_block_cache_enable_exact_payloads(cache)!=0;}
            code_stamps.generation(value);
        }
        ~GenerationSlot() {
            darwin_uml_static_vm_execution_context_destroy(execution);
            avz_native_execution_context_destroy(context);
            avz_native_block_cache_destroy(cache);
        }
        bool valid() const noexcept {return context&&cache&&execution&&storage_ready;}
        void invalidate_source_proofs() noexcept {
            if(++source_proof_lease==0){
                source_proofs={};
                source_proof_lease=1;
            }
        }
        bool recycle(unsigned long value) noexcept {
            if(entered)return false;
            auto *next_context=avz_native_execution_context_create();
            auto *next_execution=darwin_uml_static_vm_execution_context_create(value);
            if(!next_context||!next_execution){avz_native_execution_context_destroy(next_context);darwin_uml_static_vm_execution_context_destroy(next_execution);return false;}
            // Reusing sparse storage avoids calloc eagerly zeroing a recycled
            // 32MiB cache slab on every address-space eviction. Allocate both
            // small replacement contexts before changing the inactive victim.
            code_stamps.clear();
            invalidate_source_proofs();
            avz_native_sparse_ram_reset(&ram);
            ram.owner=nullptr;
            darwin_uml_static_vm_execution_context_destroy(execution);
            avz_native_execution_context_destroy(context);
            execution=next_execution;context=next_context;
            avz_native_block_cache_clear(cache);
            const auto counters=avz_native_block_cache_statistics(cache);
            decode_baseline=counters.decodes;hit_baseline=counters.hits;
            generation=value;seen={};
            code_stamps.generation(value);
            return true;
        }
    };
    static constexpr std::size_t generation_capacity=detail::native_generation_capacity;
    std::array<std::unique_ptr<GenerationSlot>,generation_capacity> generations_;
    GenerationSlot *state_{};
    std::uint64_t generation_clock_{},generation_evictions_{};
    bool stamp_retry_{};
    // Borrowed aliases of the selected slot, never independent owners.
    AVZNativeExecutionContext *context_{};
    AVZNativeBlockCache *cache_{};
    void *execution_{};
    unsigned long generation_{};
    uml::memory::StaticGuestMemory priming_memory_;
    ExecutionRequest *request_{};
    NativeFPGuard *active_fp_{};
    std::uint64_t total_retired_{},exclusive_loads_{},exclusive_stores_{},exclusive_failures_{};
    bool fetch_failed_{}; std::uint64_t fetch_address_{};
    bool illegal_{},pc_alignment_{},source_changed_{},host_oom_{};
    // Cold diagnostics only: no changes to publication or cache policy.
    enum ClearReason { source_mismatch, fetch_stamp_race, stamp_capacity, generation_recycle };
    std::array<std::uint64_t,4> clear_reasons_{};
    bool stamp_capacity_{};
    std::uint64_t profile_calls_{}, profile_decodes_{}, profile_discarded_streams_{}, profile_checkpoint_calls_{}, profile_semantic_slices_{};
    std::uint64_t profile_revocable_slices_{};
    AVZNativeChainResult profile_chain_{};
    detail::GenerationReuseProfile generation_reuse_;
    std::uint64_t profile_capacity_evictions_{},profile_generation_replacements_{},profile_begin_failures_{};
    int profile_last_begin_errno_{};
    static std::size_t prepared_streams(AVZNativeBlockCache *cache) noexcept {
        return avz_native_block_cache_compact_stream_count(cache);
    }
    std::chrono::steady_clock::time_point profile_last_{};
    void profile_summary(bool force=false) noexcept {
        if(force && !profile_calls_)return;
        if(!force && (++profile_calls_&1023))return;
        const auto now=std::chrono::steady_clock::now();
        if(!force && now-profile_last_<std::chrono::seconds(10))return;
        profile_last_=now;
        std::uint64_t active_streams=0;
        for(const auto &slot:generations_)if(slot)active_streams+=prepared_streams(slot->cache);
        std::fprintf(stderr,
            "Pinecone C clear profile: calls=%llu source_mismatch=%llu "
            "fetch_stamp_race=%llu stamp_capacity=%llu generation_recycle=%llu "
            "decodes=%llu prepared_active=%llu prepared_discarded=%llu retired=%llu LL=%llu SC=%llu SC_fail=%llu "
            "blocks=%llu super_hits=%llu super_front_hits=%llu super_blocks=%llu super_dispatches=%llu "
            "generic_dispatches=%llu direct_hits=%llu direct_misses=%llu fast_steps=%llu fast_hits=%llu full_checkpoints=%llu semantic_slices=%llu "
            "shadow_events=%llu shadow16=%llu shadow24=%llu shadow32=%llu shadow64=%llu shadow_lifetime_resets=%llu "
            "capacity_evictions=%llu generation_replacements=%llu begin_failures=%llu last_begin_errno=%d source_page_events=%llu source_pages=%llu source_pub=%llu source_identity=%llu source_mapping=%llu source_missing=%llu source_unknown=%llu source_eligible=%llu hot_entries=%llu hot_prepared=%llu hot_linked_blocks=%llu hot_instruction_handlers=%llu fixed_calls=%llu fixed_blocks=%llu fixed_instructions=%llu hot_revocable_slices=%llu\n",
            (unsigned long long)profile_calls_,
            (unsigned long long)clear_reasons_[source_mismatch],
            (unsigned long long)clear_reasons_[fetch_stamp_race],
            (unsigned long long)clear_reasons_[stamp_capacity],
            (unsigned long long)clear_reasons_[generation_recycle],
            (unsigned long long)profile_decodes_, (unsigned long long)active_streams,
            (unsigned long long)profile_discarded_streams_, (unsigned long long)total_retired_,
            (unsigned long long)exclusive_loads_, (unsigned long long)exclusive_stores_,
            (unsigned long long)exclusive_failures_,
            (unsigned long long)profile_chain_.blocks, (unsigned long long)profile_chain_.superblock_hits,
            (unsigned long long)profile_chain_.superblock_front_hits, (unsigned long long)profile_chain_.superblock_blocks,
            (unsigned long long)profile_chain_.superblock_dispatches, (unsigned long long)profile_chain_.generic_dispatches,
            (unsigned long long)profile_chain_.direct_link_hits, (unsigned long long)profile_chain_.direct_link_misses,
            (unsigned long long)profile_chain_.fast_path_steps, (unsigned long long)profile_chain_.fast_path_hits,
            (unsigned long long)profile_checkpoint_calls_, (unsigned long long)profile_semantic_slices_,
            (unsigned long long)generation_reuse_.events,
            (unsigned long long)generation_reuse_.misses[0],
            (unsigned long long)generation_reuse_.misses[1],
            (unsigned long long)generation_reuse_.misses[2],
            (unsigned long long)generation_reuse_.misses[3],
            (unsigned long long)generation_reuse_.lifetime_resets,
            (unsigned long long)profile_capacity_evictions_,
            (unsigned long long)profile_generation_replacements_,
            (unsigned long long)profile_begin_failures_,profile_last_begin_errno_,
            (unsigned long long)profile_source_page_events_,(unsigned long long)profile_source_pages_,
            (unsigned long long)profile_source_pub_,(unsigned long long)profile_source_identity_,
            (unsigned long long)profile_source_mapping_,(unsigned long long)profile_source_missing_,
            (unsigned long long)profile_source_unknown_,(unsigned long long)profile_source_eligible_,
            (unsigned long long)profile_hot_.entries,(unsigned long long)profile_hot_.prepared,
            (unsigned long long)profile_hot_.linked_blocks,(unsigned long long)profile_hot_.instruction_handlers,
            (unsigned long long)profile_fixed_.calls,(unsigned long long)profile_fixed_.blocks,
            (unsigned long long)profile_fixed_.instructions,(unsigned long long)profile_revocable_slices_);
    }
    AVZNativeGuardWindow guard_window_{};
    bool guard_eligible_{};
    darwin_uml_static_execution_guard_view guard_lease_{};
    void disable_guard() noexcept {avz_native_guard_window_disable(&guard_window_);}
    bool refresh_guard(std::uint64_t pc) noexcept {
        disable_guard();
        if(!guard_eligible_)return true;
        detail::NativeCodeStamps::Snapshot source{};
        if(!state_->code_stamps.guard_snapshot(pc,source))return true;
        if(source.mapping!=guard_lease_.mapping_snapshot)return true;
        darwin_uml_static_code_guard_view view{};
        if(darwin_uml_static_vm_execution_context_code_guard_view(execution_,source.mapping,source.handle,&view)||!view.version)return true;
        const auto observed_version=__atomic_load_n(view.version,__ATOMIC_ACQUIRE);
        if(view.identity!=source.stamp.identity || observed_version!=source.stamp.version) {
            state_->code_stamps.record_guard_mismatch(source.page,{view.identity,observed_version});
            changed_=source_changed_=true;return false;
        }
        guard_window_.source_version_token=view.version;
        guard_window_.source_version_snapshot=source.stamp.version;
        guard_window_.pc_low=source.page;
        guard_window_.pc_high=source.page+4096-4*AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS;
        state_->source_proofs[avz_native_guard_proof_index(source.page)] = {
            source.page >> 12, state_->source_proof_lease, view.version, source.stamp.version
        };
        __atomic_store_n(&guard_window_.enabled,1,__ATOMIC_RELEASE);
        return true;
    }
    void configure_guard(const AVZNativeBlockKey &key) noexcept {
        disable_guard();guard_eligible_=false;guard_window_={};guard_lease_={};
        const auto &r=*request_;
        if(!state_->ram.enabled||r.single_step||r.interrupt.poll||
           (r.boundary&&(!r.boundary_probe||!r.boundary_pc_predicate.known)))return;
        static_assert(sizeof(std::atomic_bool)==sizeof(std::uint8_t) &&
            alignof(std::atomic_bool)>=alignof(std::uint8_t) && std::atomic_bool::is_always_lock_free,
            "native stop token requires the Darwin/Clang lock-free atomic byte ABI");
        if(darwin_uml_static_vm_execution_context_guard_view(execution_,&guard_lease_) ||
           guard_lease_.mapping_snapshot!=state_->seen.mapping_changes)return;
        guard_window_.mapping_token=guard_lease_.mapping_sequence;
        guard_window_.mapping_snapshot=guard_lease_.mapping_snapshot;
        guard_window_.execution_interrupt_token=guard_lease_.interrupt_sequence;
        guard_window_.execution_interrupt_snapshot=guard_lease_.interrupt_snapshot;
        guard_window_.request_token=r.interrupt.sequence;
        guard_window_.request_snapshot=r.interrupt.snapshot;
        guard_window_.stop_token=reinterpret_cast<const std::uint8_t*>(r.interrupt.stop);
        static_assert(DARWIN_UML_STATIC_EXECUTION_REVOCATION_ACTIVE_MASK==AVZ_NATIVE_REVOCATION_ACTIVE_MASK &&
                      DARWIN_UML_STATIC_EXECUTION_REVOCATION_UNBOUND==AVZ_NATIVE_REVOCATION_UNBOUND);
        guard_window_.revocation_token=darwin_uml_static_vm_execution_revocation_token();
        guard_window_.has_signal_pc=r.boundary!=nullptr;
        guard_window_.signal_pc=r.boundary_pc_predicate.target;
        guard_window_.key_template=key;
        guard_window_.page_proofs = state_->source_proofs.data();
        guard_window_.proof_lease = state_->source_proof_lease;
        guard_eligible_=true;
        avz_native_execution_context_enable_resident_dispatch(context_,cache_,&key);
        if(!refresh_guard(r.cpu.pc)) {
            // No guest work has run yet; discard a raced cached source now.
            clear_code_cache();changed_=source_changed_=false;
        }
        avz_native_execution_context_bind_guard_window(context_,guard_eligible_?&guard_window_:nullptr);
    }
    bool fault_{}, syscall_{}, interrupted_{}, changed_{}, breakpoint_{}, alignment_{};
    std::uint64_t fault_address_{};
    std::uint64_t breakpoint_pc_{};
    MemoryAccess fault_access_{};
    /* A real host exclusive monitor, not value-based CAS: ABA must invalidate
     * a guest reservation too. The backing pointer is checked again at STXR. */
    std::byte *exclusive_pointer_{};
    std::uint8_t exclusive_size_{};
    std::uint64_t exclusive_address_{};
    bool exclusive_writable_{};
    std::array<std::uint64_t,32> low_{}, high_{};
    // New cold policy/diagnostics follow all established hot members.
    std::uint64_t profile_source_page_events_{},profile_source_pages_{};
    std::uint64_t profile_source_pub_{},profile_source_identity_{},profile_source_mapping_{},profile_source_missing_{},profile_source_unknown_{},profile_source_eligible_{};
    AVZNativeHotStreamStats profile_hot_{};
    AVZNativeFixedLoopStats profile_fixed_{};
    bool select_generation(unsigned long generation,bool replace=false) {
        if(state_&&state_->entered)return false;
        // Reusing the selected owner needs no linear scan. A retired numeric
        // id still fails lease admission and uses the replace=true path below.
        if(!replace&&state_&&state_->generation==generation){
            if(++generation_clock_==0){for(auto &slot:generations_)if(slot)slot->last_used=0;generation_clock_=1;}
            state_->last_used=generation_clock_;
            generation_reuse_.access(generation);
            return true;
        }
        std::size_t selected=generation_capacity;
        for(std::size_t i=0;i<generation_capacity;i++)if(generations_[i]&&generations_[i]->generation==generation){selected=i;break;}
        if(selected==generation_capacity||replace) {
            if(selected==generation_capacity) {
                for(std::size_t i=0;i<generation_capacity;i++)if(!generations_[i]){selected=i;break;}
                if(selected==generation_capacity){selected=0;for(std::size_t i=1;i<generation_capacity;i++)if(generations_[i]->last_used<generations_[selected]->last_used)selected=i;}
            }
            if(generations_[selected]) {
                const auto discarded=prepared_streams(generations_[selected]->cache);
                if(!generations_[selected]->recycle(generation))return false;
                ++generation_evictions_;
                ++clear_reasons_[generation_recycle];profile_discarded_streams_+=discarded;
                if(replace)++profile_generation_replacements_;else ++profile_capacity_evictions_;
            } else {
                auto fresh=std::make_unique<GenerationSlot>(generation);
                if(!fresh->valid())return false;
                generations_[selected]=std::move(fresh);
            }
        }
        state_=generations_[selected].get();
        context_=state_->context;cache_=state_->cache;execution_=state_->execution;generation_=generation;
        if(++generation_clock_==0){for(auto &slot:generations_)if(slot)slot->last_used=0;generation_clock_=1;}
        state_->last_used=generation_clock_;
        generation_reuse_.access(generation,replace);
        return true;
    }
    void end_execution() noexcept {
        disable_guard();guard_eligible_=false;
        if(context_)avz_native_execution_context_bind_guard_window(context_,nullptr);
        if(state_&&state_->entered){(void)darwin_uml_static_vm_execution_context_end(execution_);state_->entered=false;}
    }
    void clear_code_cache(ClearReason reason=source_mismatch) noexcept {
        disable_guard();
        if(reason==source_mismatch){
            const auto flags=state_->code_stamps.failure_flags();
            using Stamp=detail::NativeCodeStamps;
            profile_source_pub_+=bool(flags&Stamp::Publication);
            profile_source_identity_+=bool(flags&Stamp::Identity);
            profile_source_mapping_+=bool(flags&Stamp::Mapping);
            profile_source_missing_+=bool(flags&Stamp::Missing);
            profile_source_unknown_+=!flags||bool(flags&Stamp::Unknown);
            profile_source_eligible_+=bool(state_->code_stamps.eligible_source_pages());
            const auto before=prepared_streams(cache_);
            const auto pages=state_->code_stamps.retire_failed_pages(cache_);
            if(pages){
                ++profile_source_page_events_;
                profile_source_pages_+=pages;
                const auto after=prepared_streams(cache_);
                if(before>=after)profile_discarded_streams_+=before-after;
                return;
            }
        }
        ++clear_reasons_[reason];
        profile_discarded_streams_+=prepared_streams(cache_);
        avz_native_block_cache_clear(cache_);state_->code_stamps.clear();
    }
    std::uint64_t data_address(std::uint64_t address) const noexcept {
        return request_->cpu.tbi_enabled ? address & UINT64_C(0x00ffffffffffffff) : address;
    }
    int fail(std::uint64_t address, MemoryAccess access, bool alignment=false) noexcept {
        if (!fault_) { disable_guard();fault_=true; fault_address_=address; fault_access_=access; alignment_=alignment; }
        return 0;
    }
    int fail_memory(std::uint64_t address, MemoryAccess access) noexcept {
        if (&request_->memory==request_->translated_memory) {
            const auto fault=request_->translated_memory->last_fault();
            return fail(fault.address,fault.access);
        }
        return fail(address,access);
    }
    void clear_exclusive() noexcept {
        exclusive_pointer_=nullptr; exclusive_size_=0;
        asm volatile("clrex" ::: "memory");
    }
    static CEngine &self(void *opaque) noexcept { return *static_cast<CEngine*>(static_cast<AVZNativeSparseRAM*>(opaque)->owner); }
    static std::uint8_t *ram_fill(void *opaque,std::uint64_t address,std::uint8_t width,std::uint8_t writing) {
        auto &s=*static_cast<CEngine*>(opaque);
        if(s.fault_ || &s.request_->memory!=s.request_->translated_memory)return nullptr;
        return reinterpret_cast<std::uint8_t*>(s.request_->translated_memory->atomic_pointer(address,width,writing?MemoryAccess::write:MemoryAccess::read));
    }
    static int fetch(void *opaque, std::uint64_t address, std::uint64_t *physical, std::uint32_t *word) {
        auto &s=self(opaque);
        const auto stamp=s.state_->code_stamps.capture(*s.request_->translated_memory,address);
        if (!s.request_->memory.fetch(address,std::as_writable_bytes(std::span(word,1))))
            { s.fetch_failed_=true;s.fetch_address_=address;return 0; }
        if(!s.state_->code_stamps.record(stamp)) {s.disable_guard();s.stamp_retry_=true; s.stamp_capacity_ |= s.state_->code_stamps.record_failure()==detail::NativeCodeStamps::RecordFailure::capacity;return 0;}
        // The retained C decoder also serves an EL1 full-machine emulator.
        // Reject its privileged control operations at this EL0-only boundary.
        if(detail::reject_el0_instruction(*word))
            *word=0; // UDF: precise non-retiring illegal exit at the same PC.
        *physical=address; return 1;
    }
    static int read(void *opaque,std::uint64_t address,std::uint8_t width,std::uint64_t *value) {
        auto &s=self(opaque); address=s.data_address(address); *value=0;
        if(s.fault_)return 0;
        if(&s.request_->memory==s.request_->translated_memory &&
           (width==1||width==2||width==4||width==8) && !(address&(width-1))) {
            auto *p=s.request_->translated_memory->atomic_pointer(address,width,MemoryAccess::read);
            if(!p)return s.fail_memory(address,MemoryAccess::read);
            switch(width) {
            case 1:*value=__atomic_load_n(reinterpret_cast<std::uint8_t*>(p),__ATOMIC_RELAXED);break;
            case 2:*value=__atomic_load_n(reinterpret_cast<std::uint16_t*>(p),__ATOMIC_RELAXED);break;
            case 4:*value=__atomic_load_n(reinterpret_cast<std::uint32_t*>(p),__ATOMIC_RELAXED);break;
            case 8:*value=__atomic_load_n(reinterpret_cast<std::uint64_t*>(p),__ATOMIC_RELAXED);break;
            }
            return 1;
        }
        return !s.fault_ && s.request_->memory.read(address,{reinterpret_cast<std::byte*>(value),width}) ? 1 : s.fail_memory(address,MemoryAccess::read);
    }
    static int write(void *opaque,std::uint64_t address,std::uint8_t width,std::uint64_t value) {
        auto &s=self(opaque); address=s.data_address(address);
        if(s.fault_)return 0;
        if(&s.request_->memory==s.request_->translated_memory &&
           (width==1||width==2||width==4||width==8) && !(address&(width-1))) {
            auto *p=s.request_->translated_memory->atomic_pointer(address,width,MemoryAccess::write);
            if(!p)return s.fail_memory(address,MemoryAccess::write);
            switch(width) {
            case 1:__atomic_store_n(reinterpret_cast<std::uint8_t*>(p),std::uint8_t(value),__ATOMIC_RELAXED);break;
            case 2:__atomic_store_n(reinterpret_cast<std::uint16_t*>(p),std::uint16_t(value),__ATOMIC_RELAXED);break;
            case 4:__atomic_store_n(reinterpret_cast<std::uint32_t*>(p),std::uint32_t(value),__ATOMIC_RELAXED);break;
            case 8:__atomic_store_n(reinterpret_cast<std::uint64_t*>(p),value,__ATOMIC_RELAXED);break;
            }
            return 1;
        }
        if (s.fault_ || !s.request_->memory.write(address,{reinterpret_cast<const std::byte*>(&value),width}))
            return s.fail_memory(address,MemoryAccess::write);
        return 1;
    }
    static int validate(void *opaque,std::uint64_t address,std::uint8_t width,std::uint8_t writing) {
        auto &s=self(opaque); address=s.data_address(address); auto access=writing?MemoryAccess::write:MemoryAccess::read;
        return !s.fault_ && s.request_->memory.validate_access(address,width,access) ? 1 : s.fail_memory(address,access);
    }
    detail::RasterTile raster_;
    static int synchronous(void *opaque,std::uint32_t instruction,std::uint64_t *x,std::uint64_t*,std::uint64_t*,std::uint64_t *pc) {
        auto &s=self(opaque);
        if (instruction == detail::raster_instruction && x[8] == PC_RASTER_ABI &&
            s.request_->translated_memory == &s.request_->memory) {
            s.clear_exclusive();
            // The interpreter accumulates guest FP flags in hardware. Keep
            // NEON's saturating pixel adds from leaking QC into guest FPSR.
            std::uint64_t fpsr;
            asm volatile("mrs %0, fpsr" : "=r"(fpsr) :: "memory");
            const bool done = s.raster_.execute(*s.request_->translated_memory, x, s.data_address(UINT64_MAX),
                                                MemoryAccess::read, MemoryAccess::write);
            asm volatile("msr fpsr, %0" :: "r"(fpsr) : "memory");
            if (!done) return s.fail_memory(x[0], MemoryAccess::write);
            *pc += 4;
            return 1;
        }
        if ((instruction&0xffe0001fU)==0xd4000001U) { s.disable_guard();s.syscall_=true; *pc+=4; return 1; }
        if ((instruction&0xffe0001fU)==0xd4200000U) { s.disable_guard();s.breakpoint_=true;s.breakpoint_pc_=*pc;*pc+=4;return 1; }
        return 0;
    }
    static int read_system(void *opaque,std::uint32_t instruction,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t *value) {
        auto &s=self(opaque);
        if(uml::cpu::arm64::detail::emulated_id_register(instruction)) {
            const auto base=instruction&0xffffffe0U;
            constexpr std::uint64_t isar0=0x11000; // Qualified CRC and SHA256.
            *value=base==0xd5380000U?0x000f0000:base==0xd53800a0U?0x80000000:base==0xd5380600U?isar0:0;
            return 1;
        }
        switch (instruction&0xffffffe0U) {
        case 0xd53b0020U: *value=0x0004c004;return 1; // CTR_EL0: 64-byte lines, explicit cache publication required.
        case 0xd53b00e0U: *value=0x10;return 1; // DCZID_EL0.DZP: use ordinary memset stores.
        case 0xd5380400U: *value=0;return 1; // ID_AA64PFR0_EL1: baseline FP/SIMD; Linux hides EL fields.
        case 0xd5380420U: // PFR1
        case 0xd5380600U: // ISAR0
        case 0xd5380620U: // ISAR1
        case 0xd5380640U: // ISAR2
        case 0xd5380700U: // MMFR0
        case 0xd5380720U: // MMFR1
        case 0xd5380740U: *value=0;return 1; // MMFR2; no optional extensions.
        case 0xd53bd040U: *value=s.request_->cpu.tls; return 1;
        case 0xd53bd060U: *value=0; return 1; // TPIDRRO_EL0 is zero in this Linux host.
        case 0xd53be000U: asm volatile("mrs %0, cntfrq_el0":"=r"(*value)); return 1;
        case 0xd53be020U: // CNTPCT_EL0
        case 0xd53be040U: // CNTVCT_EL0
        case 0xd53be0c0U: asm volatile("isb\n\tmrs %0, cntvct_el0":"=r"(*value)::"memory"); return 1;
        default: s.disable_guard();s.illegal_=true;return 0; // Never advertise unimplemented ISA features.
        }
    }
    static int write_system(void *opaque,std::uint32_t instruction,std::uint64_t,std::uint64_t value,std::uint64_t*,std::uint64_t*) {
        auto &s=self(opaque);
        if ((instruction&0xffffffe0U)==0xd51bd040U) { s.request_->cpu.tls=value; return 1; }
        s.disable_guard();s.illegal_=true;return 0;
    }
    static int system(void *opaque,std::uint32_t instruction,std::uint64_t operand) {
        auto &s=self(opaque);
        // Data cache maintenance is coherent in the host backing. Only IC
        // IVAU publishes instruction visibility, matching the native engine.
        if((instruction&0xffffffe0U)==0xd50b7a20U || (instruction&0xffffffe0U)==0xd50b7b20U || (instruction&0xffffffe0U)==0xd50b7e20U) return 1;
        // EL0 cache publication. Kernarium owns backing/alias invalidation.
        if ((instruction&0xffffffe0U)==0xd50b7520U) {
            s.request_->memory.invalidate_code(s.data_address(operand),s.execution_); return 1;
        }
        s.disable_guard();s.illegal_=true;return 0;
    }
    static int wait(void*,std::uint32_t,std::uint64_t *pc) { *pc+=4; return 1; }
    void load() noexcept {
        auto &cpu=request_->cpu; cpu.access_fp_state();
        for(unsigned i=0;i<32;++i) { std::memcpy(&low_[i],cpu.vectors[i].bytes.data(),8); std::memcpy(&high_[i],cpu.vectors[i].bytes.data()+8,8); }
        avz_native_execution_context_load(context_,cpu.registers.data(),low_.data(),high_.data(),cpu.sp,cpu.pc,cpu.nzcv,cpu.fpcr,cpu.fpsr,0,0,0,0);
        avz_native_execution_context_bind_sparse_ram(context_,&state_->ram);
        avz_native_execution_context_set_atomic_callback(context_,atomic,&state_->ram);
        avz_native_execution_context_set_local_el0_registers(context_,1);
        avz_native_execution_context_set_native_fp_environment(context_,1);
        avz_native_execution_context_set_cache_preserving_callbacks(context_,&request_->memory==request_->translated_memory);
        avz_native_execution_context_bind_guard_window(context_,guard_eligible_?&guard_window_:nullptr);
    }
    void store() noexcept {
        auto &cpu=request_->cpu; std::uint64_t pstate{},fpcr{},fpsr{},exclusive{};std::uint8_t size{},valid{},halted{};
        avz_native_execution_context_store(context_,cpu.registers.data(),low_.data(),high_.data(),&cpu.sp,&cpu.pc,&pstate,&fpcr,&fpsr,&exclusive,&size,&valid,&halted);
        cpu.nzcv=std::uint32_t(pstate);cpu.fpcr=std::uint32_t(fpcr);cpu.fpsr=std::uint32_t(fpsr);
        for(unsigned i=0;i<32;++i) { std::memcpy(cpu.vectors[i].bytes.data(),&low_[i],8);std::memcpy(cpu.vectors[i].bytes.data()+8,&high_[i],8); }
    }
    static std::uint64_t checkpoint(void *opaque,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t pc,std::uint64_t,std::uint64_t remaining) {
        auto &s=self(opaque);s.disable_guard();auto guard_pc=pc;
        ++s.profile_checkpoint_calls_;
        if (s.fault_||s.syscall_||s.breakpoint_||s.stamp_retry_) return 0;
        if(pc&3) {s.pc_alignment_=true;s.fault_address_=pc;s.fault_access_=MemoryAccess::execute;return 0;}
        auto current=darwin_uml_static_vm_execution_context_sequences(s.execution_);
        if (current.execution_interrupt || s.request_->interrupt.pending()) { s.interrupted_=true;return 0; }
        if (current.mapping_changes!=s.state_->seen.mapping_changes) {s.changed_=true;return 0;}
        s.state_->seen.code_changes=current.code_changes;
        if(!s.state_->code_stamps.validate(*s.request_->translated_memory,pc)) {s.changed_=s.source_changed_=true;return 0;}
        if (s.request_->boundary && (!s.request_->boundary_probe || s.request_->boundary_probe(pc,s.request_->boundary_context))) { s.store(); if(s.active_fp_)s.active_fp_->restore();const bool leave=s.request_->boundary(s.request_->cpu,s.request_->boundary_context);if(s.active_fp_)s.active_fp_->seed(s.request_->cpu);s.load();if(leave) { s.disable_guard();s.syscall_=true;return 0; }
            if(s.request_->cpu.pc&3){s.pc_alignment_=true;s.fault_address_=s.request_->cpu.pc;s.fault_access_=MemoryAccess::execute;return 0;}
            // A continuing host hook may request mapping changes or publish
            // code. Recheck the gate before touching any borrowed page handle.
            guard_pc=s.request_->cpu.pc;
            current=darwin_uml_static_vm_execution_context_sequences(s.execution_);
            if(current.execution_interrupt||s.request_->interrupt.pending()){s.interrupted_=true;return 0;}
            if(current.mapping_changes!=s.state_->seen.mapping_changes){s.changed_=true;return 0;}
            s.state_->seen.code_changes=current.code_changes;
            if(!s.state_->code_stamps.validate(*s.request_->translated_memory,s.request_->cpu.pc)) {s.changed_=s.source_changed_=true;return 0;} }
        if(!s.refresh_guard(guard_pc))return 0;
        return remaining;
    }
    template<class T> static T exclusive_load(T *pointer,bool acquire) noexcept {
        T value;
        if constexpr(sizeof(T)==1) { unsigned v;if(acquire)asm volatile("ldaxrb %w0,[%1]":"=r"(v):"r"(pointer):"memory");else asm volatile("ldxrb %w0,[%1]":"=r"(v):"r"(pointer):"memory");value=T(v); }
        else if constexpr(sizeof(T)==2) {unsigned v;if(acquire)asm volatile("ldaxrh %w0,[%1]":"=r"(v):"r"(pointer):"memory");else asm volatile("ldxrh %w0,[%1]":"=r"(v):"r"(pointer):"memory");value=T(v);}
        else if constexpr(sizeof(T)==4) {if(acquire)asm volatile("ldaxr %w0,[%1]":"=r"(value):"r"(pointer):"memory");else asm volatile("ldxr %w0,[%1]":"=r"(value):"r"(pointer):"memory");}
        else {if(acquire)asm volatile("ldaxr %0,[%1]":"=r"(value):"r"(pointer):"memory");else asm volatile("ldxr %0,[%1]":"=r"(value):"r"(pointer):"memory");}return value;
    }
    template<class T> static bool exclusive_store(T *pointer,T value,bool release) noexcept {
        unsigned status;
        if constexpr(sizeof(T)==1) {if(release)asm volatile("stlxrb %w0,%w1,[%2]":"=&r"(status):"r"(unsigned(value)),"r"(pointer):"memory");else asm volatile("stxrb %w0,%w1,[%2]":"=&r"(status):"r"(unsigned(value)),"r"(pointer):"memory");}
        else if constexpr(sizeof(T)==2) {if(release)asm volatile("stlxrh %w0,%w1,[%2]":"=&r"(status):"r"(unsigned(value)),"r"(pointer):"memory");else asm volatile("stxrh %w0,%w1,[%2]":"=&r"(status):"r"(unsigned(value)),"r"(pointer):"memory");}
        else if constexpr(sizeof(T)==4) {if(release)asm volatile("stlxr %w0,%w1,[%2]":"=&r"(status):"r"(value),"r"(pointer):"memory");else asm volatile("stxr %w0,%w1,[%2]":"=&r"(status):"r"(value),"r"(pointer):"memory");}
        else {if(release)asm volatile("stlxr %w0,%1,[%2]":"=&r"(status):"r"(value),"r"(pointer):"memory");else asm volatile("stxr %w0,%1,[%2]":"=&r"(status):"r"(value),"r"(pointer):"memory");}return status==0;
    }
    static std::uint64_t reg(const AVZNativeCPU &cpu,unsigned n) noexcept { return n==31?0:cpu.x[n]; }
    static void setreg(AVZNativeCPU &cpu,unsigned n,std::uint64_t v) noexcept {if(n!=31)cpu.x[n]=v;}
    template<class T> int scalar_atomic(const AVZNativeInstruction &op,AVZNativeCPU &cpu,std::byte *pointer,std::uint64_t address) {
        T *p=reinterpret_cast<T*>(pointer);
        if(op.kind==AVZ_NATIVE_OP_LOAD_STORE_EXCLUSIVE) {
            if(op.flags&1) {
                ++exclusive_loads_;const T value=exclusive_load(p,op.flags&2);setreg(cpu,op.rt,value);
                exclusive_pointer_=pointer;exclusive_size_=sizeof(T);exclusive_address_=address;
            } else {
                bool success=false;
                if(exclusive_pointer_==pointer&&exclusive_size_==sizeof(T)&&exclusive_address_==address)
                    success=exclusive_store(p,T(reg(cpu,op.rt)),op.flags&2);
                 {++exclusive_stores_;if(!success)++exclusive_failures_;}setreg(cpu,op.rd,success?0:1);clear_exclusive();
            }
        } else {
            const auto operation=op.condition;
            const T operand=T(reg(cpu,operation==AVZ_NATIVE_LSE_COMPARE_EXCHANGE?op.rd:op.rm));
            T old=__atomic_load_n(p,__ATOMIC_RELAXED);
            for(;;) {
                T next=old;
                switch(operation) {
                case AVZ_NATIVE_LSE_COMPARE_EXCHANGE: if(old!=operand)goto done; next=T(reg(cpu,op.rt));break;
                case AVZ_NATIVE_LSE_ADD:next=T(old+operand);break;
                case AVZ_NATIVE_LSE_CLEAR:next=T(old&~operand);break;
                case AVZ_NATIVE_LSE_XOR:next=T(old^operand);break;
                case AVZ_NATIVE_LSE_SET:next=T(old|operand);break;
                case AVZ_NATIVE_LSE_SIGNED_MAX:next=std::make_signed_t<T>(old)>std::make_signed_t<T>(operand)?old:operand;break;
                case AVZ_NATIVE_LSE_SIGNED_MIN:next=std::make_signed_t<T>(old)<std::make_signed_t<T>(operand)?old:operand;break;
                case AVZ_NATIVE_LSE_UNSIGNED_MAX:next=std::max(old,operand);break;
                case AVZ_NATIVE_LSE_UNSIGNED_MIN:next=std::min(old,operand);break;
                case AVZ_NATIVE_LSE_SWAP:next=operand;break;
                default:return -1;
                }
                if(__atomic_compare_exchange_n(p,&old,next,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST))break;
            }
            done: setreg(cpu,operation==AVZ_NATIVE_LSE_COMPARE_EXCHANGE?op.rd:op.rt,old);
            if(op.flags&1)std::atomic_thread_fence(std::memory_order_acquire);
            clear_exclusive();
        }
        cpu.pc+=4;return 1;
    }
    static int atomic(void *opaque,const AVZNativeInstruction *op,AVZNativeCPU *cpu) {
        auto &s=self(opaque);
        if(op->kind==AVZ_NATIVE_OP_CLEAR_EXCLUSIVE) { s.clear_exclusive();cpu->pc+=4;return 1; }
        const auto address=s.data_address(op->rn==31?cpu->sp:cpu->x[op->rn]);
        const bool pair=op->kind==AVZ_NATIVE_OP_LOAD_STORE_EXCLUSIVE_PAIR;
        const bool load=op->kind!=AVZ_NATIVE_OP_LSE_ATOMIC&&(op->flags&1);
        const auto access=load?MemoryAccess::read:MemoryAccess::write;
        const unsigned size=op->width*(pair?2:1);
        if((address&(size-1))!=0)return s.fail(address,access,true);
        std::byte *pointer=nullptr;
        if(!load && op->kind!=AVZ_NATIVE_OP_LSE_ATOMIC && s.exclusive_pointer_ &&
           s.exclusive_address_==address && s.exclusive_size_==size && s.exclusive_writable_) {
            // The execution gate keeps the backing valid throughout this entry.
            pointer=s.exclusive_pointer_;
        } else {
            pointer=s.request_->memory.atomic_pointer(address,size,access);
            if(!pointer)return s.fail_memory(address,access);
        }
        if(load) {
            // Prime write authority before taking the host reservation. A
            // separate view avoids poisoning a legal read-only LDXR's FAR.
            auto *write=s.priming_memory_.atomic_pointer(address,size,MemoryAccess::write);
            s.exclusive_writable_=write==pointer;
        }
        if(pair) {
            if(op->width!=4&&op->width!=8)return -1;
            if(load) {
                ++s.exclusive_loads_;std::uint64_t a{},b{};
                if(op->width==8) {
                    if(op->flags&2)asm volatile("ldaxp %0,%1,[%2]":"=&r"(a),"=&r"(b):"r"(pointer):"memory");
                    else asm volatile("ldxp %0,%1,[%2]":"=&r"(a),"=&r"(b):"r"(pointer):"memory");
                } else {
                    unsigned x,y;
                    if(op->flags&2)asm volatile("ldaxp %w0,%w1,[%2]":"=&r"(x),"=&r"(y):"r"(pointer):"memory");
                    else asm volatile("ldxp %w0,%w1,[%2]":"=&r"(x),"=&r"(y):"r"(pointer):"memory");a=x;b=y;
                }
                setreg(*cpu,op->rt,a);setreg(*cpu,op->rd,b);
                s.exclusive_pointer_=pointer;s.exclusive_size_=size;s.exclusive_address_=address;
            } else {
                unsigned status=1;
                if(s.exclusive_pointer_==pointer&&s.exclusive_size_==size&&s.exclusive_address_==address) {
                    const auto a=reg(*cpu,op->rt),b=reg(*cpu,op->rd);
                    if(op->width==8) {
                        if(op->flags&2)asm volatile("stlxp %w0,%1,%2,[%3]":"=&r"(status):"r"(a),"r"(b),"r"(pointer):"memory");
                        else asm volatile("stxp %w0,%1,%2,[%3]":"=&r"(status):"r"(a),"r"(b),"r"(pointer):"memory");
                    } else {
                        if(op->flags&2)asm volatile("stlxp %w0,%w1,%w2,[%3]":"=&r"(status):"r"(unsigned(a)),"r"(unsigned(b)),"r"(pointer):"memory");
                        else asm volatile("stxp %w0,%w1,%w2,[%3]":"=&r"(status):"r"(unsigned(a)),"r"(unsigned(b)),"r"(pointer):"memory");
                    }
                }
                 {++s.exclusive_stores_;if(status)++s.exclusive_failures_;}setreg(*cpu,op->rm,status);s.clear_exclusive();
            }
            cpu->pc+=4;return 1;
        }
        switch(op->width) {case 1:return s.scalar_atomic<std::uint8_t>(*op,*cpu,pointer,address);case 2:return s.scalar_atomic<std::uint16_t>(*op,*cpu,pointer,address);case 4:return s.scalar_atomic<std::uint32_t>(*op,*cpu,pointer,address);case 8:return s.scalar_atomic<std::uint64_t>(*op,*cpu,pointer,address);default:return -1;}
    }
public:
    CEngineCacheSnapshot cache_snapshot() const noexcept {
        const auto stats=avz_native_block_cache_statistics(cache_);
        std::uint64_t resident=0;for(const auto &slot:generations_)resident+=bool(slot);
        return {avz_native_block_cache_reset_epoch(cache_),
            stats.decodes-(state_?state_->decode_baseline:0),
            stats.hits-(state_?state_->hit_baseline:0)+
                avz_native_execution_context_resident_entry_hits(context_),
            generation_,resident,generation_evictions_};
    }
    ~CEngine() override {profile_summary(true);}
    EngineKind kind() const noexcept override {return EngineKind::gadgets;}
    ExecutionResult run(ExecutionRequest &request) noexcept override {
        if(state_&&state_->entered)return {.reason=ExitReason::fatal};
        try {auto result=run_inner(request);profile_summary();return result;} catch(...) {active_fp_=nullptr;end_execution();clear_exclusive();return {.reason=ExitReason::fatal};}
    }
    ExecutionResult run_inner(ExecutionRequest &request) {
        disable_guard();guard_eligible_=false;guard_window_={};
        request_=&request;stamp_capacity_=false;fetch_failed_=false;source_changed_=false;host_oom_=false;stamp_retry_=false;illegal_=pc_alignment_=false;fault_=syscall_=interrupted_=changed_=breakpoint_=alignment_=false;fault_address_=0;fault_access_=MemoryAccess::read;
        if(!request.translated_memory)return {.reason=ExitReason::fatal};
        if(request.interrupt.pending())return {.reason=ExitReason::interrupt};
        if(request.cpu.pc&3)return {.reason=ExitReason::pc_alignment,.fault={.address=request.cpu.pc,.access=MemoryAccess::execute}};
        if(!select_generation(request.generation))return {.reason=ExitReason::fatal};
        if(darwin_uml_static_vm_execution_context_begin(execution_,request.cpu.pc)!=0) {
            const int begin_error=errno; // Capture before replacement can change errno.
            ++profile_begin_failures_;profile_last_begin_errno_=begin_error;
            // A retired/reused numeric generation needs fresh native handles.
            if(!select_generation(request.generation,true))return {.reason=ExitReason::fatal};
            // Reused numeric ids can also reuse mapping sequence values. Drop
            // the caller's old native TLB tags before they could name retired
            // backing. Heap allocation avoids a large temporary on the stack.
            auto fresh_memory=std::make_unique<uml::memory::StaticGuestMemory>();
            *request.translated_memory=*fresh_memory;priming_memory_=*fresh_memory;
            if(darwin_uml_static_vm_execution_context_begin(execution_,request.cpu.pc)!=0){
                const int begin_error=errno;
                ++profile_begin_failures_;profile_last_begin_errno_=begin_error;
                return {.reason=ExitReason::fatal};
            }
        }
        state_->entered=true;
        request.translated_memory->set_generation(request.generation);
        priming_memory_.set_generation(request.generation);
        const auto sequences=darwin_uml_static_vm_execution_context_sequences(execution_);
        // Mapping changes expire borrowed handles; source-page validation
        // below reacquires them before use. A publication elsewhere need not
        // discard this generation's unrelated decoded/compact blocks.
        state_->seen=sequences;
        state_->code_stamps.generation(request.generation);
        state_->code_stamps.mapping_sequence(sequences.mapping_changes);
        if(!state_->code_stamps.validate(*request.translated_memory,request.cpu.pc))clear_code_cache();
        auto &ram=state_->ram;
        if(!ram.owner){
            ram.owner=this;ram.fill=ram_fill;ram.slow_read=read;ram.slow_write=write;
            // ram_fill uses StaticGuestMemory under the entered mapping gate.
            ram.fill_preserves_execution=1;
            avz_native_sparse_ram_reset(&ram);
            state_->ram_mapping=sequences.mapping_changes;
        }
        // A new lease can reuse the permission tags only for the same
        // execution owner and mapping sequence. Mapping changes revoke every
        // tag before another host address can be borrowed.
        if(state_->ram_mapping!=sequences.mapping_changes){
            avz_native_sparse_ram_begin(&ram,request.cpu.tbi_enabled);
            // The same mapping sequence pins both RAM backing and the
            // executable page tokens. Each link still compares the live
            // code version before borrowing a previously seen proof.
            state_->invalidate_source_proofs();
            state_->ram_mapping=sequences.mapping_changes;
        }
        ram.enabled=&request.memory==request.translated_memory;
        ram.tbi=request.cpu.tbi_enabled;
        clear_exclusive();request.cpu.exclusive_size=0;request.cpu.exclusive_key=0;
        load();
        AVZNativeBlockKey key{};key.current_el=0;key.ttbr0_el1=request.generation;
        configure_guard(key);
        const auto budget=request.single_step?std::min<std::size_t>(request.instruction_budget,1):request.instruction_budget;
        NativeFPGuard native_fp(request.cpu);active_fp_=&native_fp;
        AVZNativeChainResult result{};
        const auto profile_before=avz_native_block_cache_statistics(cache_).decodes;
        const auto profile_context_before=context_;
        const auto profile_hot_before=avz_native_execution_context_hot_stream_stats(context_);
        const auto profile_fixed_before=avz_native_execution_context_fixed_loop_stats(context_);
        const auto profile_semantic_before=avz_native_execution_context_semantic_slice_bypasses(context_);
        const auto profile_revocable_before=avz_native_execution_context_hot_revocable_slices(context_);
        std::uint64_t retired=0;unsigned stamp_retries=0;
        while(retired<budget) {
            fetch_failed_=false;
            const auto remaining=budget-retired;
            result=avz_native_execution_context_run_cached_chain_checkpointed(context_,cache_,&key,remaining,remaining,remaining,1,checkpoint,&ram,fetch,&ram,avz_native_sparse_ram_read,avz_native_sparse_ram_write,validate,nullptr,read_system,write_system,system,nullptr,synchronous,wait,&ram);
            retired+=result.steps;
#define PROFILE_ADD(field) profile_chain_.field+=result.field
            PROFILE_ADD(blocks);PROFILE_ADD(superblock_hits);PROFILE_ADD(superblock_front_hits);
            PROFILE_ADD(superblock_blocks);PROFILE_ADD(superblock_dispatches);PROFILE_ADD(generic_dispatches);
            PROFILE_ADD(direct_link_hits);PROFILE_ADD(direct_link_misses);PROFILE_ADD(fast_path_steps);PROFILE_ADD(fast_path_hits);
#undef PROFILE_ADD
            store();
            if(avz_native_block_cache_take_storage_failure(cache_)||result.status==AVZ_NATIVE_STATUS_RESOURCE_FAILURE||result.decode_status==AVZ_NATIVE_BLOCK_DECODE_RESOURCE_FAILURE){host_oom_=true;break;}
            if(stamp_retry_) {
                // The bytes raced publication (or the bounded stamp table is
                // full). No synthetic guest fetch fault: retire any validated
                // prefix, clear only at this safe boundary and retry that PC.
                clear_code_cache(stamp_capacity_?stamp_capacity:fetch_stamp_race);stamp_capacity_=false;stamp_retry_=false;
                if(fault_||syscall_||breakpoint_||interrupted_||illegal_||pc_alignment_)break;
                if(++stamp_retries==8){interrupted_=true;break;}
                continue;
            }
            if(fetch_failed_ && request.cpu.pc==fetch_address_ && retired<budget)
                fail(fetch_address_,MemoryAccess::execute);
            if(fault_||syscall_||breakpoint_||interrupted_||illegal_||pc_alignment_||changed_ ||
               result.status==AVZ_NATIVE_STATUS_UNSUPPORTED || result.decode_status==AVZ_NATIVE_BLOCK_DECODE_UNSUPPORTED)
                break;
            if(result.steps==0) { illegal_=true;break; }
        }
        native_fp.restore();active_fp_=nullptr;
        if(breakpoint_)request.cpu.pc=breakpoint_pc_;
        clear_exclusive();
        end_execution();
        auto reason=host_oom_?ExitReason::fatal:pc_alignment_?ExitReason::pc_alignment:fault_?ExitReason::memory_fault:syscall_?ExitReason::system_call:breakpoint_?ExitReason::breakpoint:interrupted_?ExitReason::interrupt:
            (illegal_||result.status==AVZ_NATIVE_STATUS_UNSUPPORTED||result.decode_status==AVZ_NATIVE_BLOCK_DECODE_UNSUPPORTED)?ExitReason::illegal_instruction:
            request.single_step&&retired?ExitReason::single_step:ExitReason::instruction_budget;
        if(source_changed_)clear_code_cache();
        profile_decodes_+=avz_native_block_cache_statistics(cache_).decodes-profile_before;
        const auto after=avz_native_execution_context_semantic_slice_bypasses(context_);
        // A retired-generation retry may replace the C context. Count the
        // new context's total rather than subtracting an obsolete counter.
        profile_semantic_slices_+=context_==profile_context_before&&after>=profile_semantic_before?
            after-profile_semantic_before:after;
        const auto revocable_after=avz_native_execution_context_hot_revocable_slices(context_);
        profile_revocable_slices_+=context_==profile_context_before&&revocable_after>=profile_revocable_before?
            revocable_after-profile_revocable_before:revocable_after;
        const auto hot=avz_native_execution_context_hot_stream_stats(context_);
#define HOT_DELTA(field) profile_hot_.field+=context_==profile_context_before&&hot.field>=profile_hot_before.field?hot.field-profile_hot_before.field:hot.field
        HOT_DELTA(entries);HOT_DELTA(prepared);HOT_DELTA(linked_blocks);HOT_DELTA(instruction_handlers);
#undef HOT_DELTA
        const auto fixed=avz_native_execution_context_fixed_loop_stats(context_);
#define FIXED_DELTA(field) profile_fixed_.field+=context_==profile_context_before&&fixed.field>=profile_fixed_before.field?fixed.field-profile_fixed_before.field:fixed.field
        FIXED_DELTA(calls);FIXED_DELTA(blocks);FIXED_DELTA(instructions);
#undef FIXED_DELTA
        total_retired_+=retired;
        return {.reason=reason,.retired_instructions=std::size_t(retired),.fault={.address=fault_address_,.access=fault_access_,.alignment=alignment_}};
    }
};
} // namespace
std::unique_ptr<uml::cpu::CpuEngine> make_c_engine() {return std::make_unique<CEngine>();}
CEngineCacheSnapshot c_engine_cache_snapshot(const uml::cpu::CpuEngine &engine) noexcept {
    return static_cast<const CEngine&>(engine).cache_snapshot();
}
} // namespace pinecone
