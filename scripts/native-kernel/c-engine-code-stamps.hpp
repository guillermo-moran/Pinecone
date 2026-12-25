/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "ARM64VizNative.h"
#include "memory/static_guest_memory.hpp"
#include "uml_darwin_static_mmu.h"
#include <cstdint>
#include <array>
#include <limits>
#include <unordered_map>

namespace pinecone::detail {

/* Private native C adapter guard, not a second decoder or code cache.
 *
 * The adapter MUST execute at most one decoded block between validations:
 * checkpoint_block_interval == 1 currently also caps fused execution to one
 * block. Each block has at most AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS contiguous
 * words. Validate on entry and at the checkpoint BEFORE the next block.
 *
 * Retain every recorded source page until the owning C cache is cleared or
 * all C code sourced from that VA page is invalidated before metadata removal.
 * Forgetting metadata while valid decoded blocks survive would make an
 * untracked page appear fresh. Cache clearing is deferred to an adapter safe boundary;
 * this helper never clears or recycles a decoder's active cache slot.
 *
 * Opaque native handles are borrowed under the execution gate and mapping
 * sequence. On mapping changes, reacquire by VA before touching a handle.
 * Expected stamps are values and remain comparable after a handle expires. */
class NativeCodeStamps {
public:
    enum class RecordFailure { none, publication_race, capacity };
    enum SourceFailure : std::uint32_t { Publication=1,Identity=2,Mapping=4,Missing=8,Unknown=16,Guard=32 };
private:
    static constexpr std::uint64_t page_mask = ~UINT64_C(4095);
    // Bound long-lived metadata without evicting proof for surviving C code.
    // Reaching capacity requests the same deferred whole-cache restart.
    static constexpr std::size_t capacity = 65536;
    static constexpr std::size_t remap_page_budget = 8;
    struct Entry {
        void *handle{};
        uml::memory::CodePageStamp expected{};
        std::uint64_t handle_mapping{};
    };
    std::unordered_map<std::uint64_t, Entry> pages_;
    Entry *recent_entry_{};
    std::uint64_t recent_page_{};
    std::uint64_t mapping_{};
    std::size_t remap_pages_{};
    unsigned long generation_{};
    RecordFailure record_failure_{};
    std::array<std::uint64_t,2> failed_pages_{};
    std::size_t failed_count_{};
    bool unknown_failure_{};
    std::uint32_t source_failure_flags_{};
    Entry *find_page(std::uint64_t page) noexcept {
        if(recent_entry_ && recent_page_==page)return recent_entry_;
        auto found=pages_.find(page);
        if(found==pages_.end())return nullptr;
        recent_page_=page;
        recent_entry_=&found->second;
        return recent_entry_;
    }
    void reset_source_failures() noexcept { failed_count_=0;unknown_failure_=false;source_failure_flags_=0; }
    void changed_source(std::uint64_t page,uml::memory::CodePageStamp expected,
                        uml::memory::CodePageStamp observed) noexcept {
        if(expected.identity!=observed.identity){source_failure_flags_|=Identity;failed_page(page);}
        else if(expected.version!=observed.version){source_failure_flags_|=Publication;failed_page(page);}
        else {source_failure_flags_|=Unknown;unknown_failure_=true;}
    }
    void failed_page(std::uint64_t page) noexcept {
        for(std::size_t i=0;i<failed_count_;++i)if(failed_pages_[i]==page)return;
        if(failed_count_==failed_pages_.size()){unknown_failure_=true;return;}
        failed_pages_[failed_count_++]=page;
    }

    static bool same(uml::memory::CodePageStamp a,
                     uml::memory::CodePageStamp b) noexcept {
        return a.identity == b.identity && a.version == b.version;
    }
    static bool load(void *handle, uml::memory::CodePageStamp &stamp) noexcept {
        darwin_uml_static_code_page_stamp observed{};
        if (!handle || darwin_uml_static_vm_code_page_stamp(handle, &observed))
            return false;
        stamp = {observed.identity, observed.version};
        return true;
    }
    void *acquire(std::uint64_t address, uml::memory::CodePageStamp &stamp) const {
        void *handle = nullptr;
        darwin_uml_static_code_page_stamp observed{};
        if (darwin_uml_static_vm_code_page(generation_, address, &handle,
                                          &observed) != DARWIN_UML_STATIC_TRANSLATED)
            return nullptr;
        stamp = {observed.identity, observed.version};
        return handle;
    }
    bool validate_page(uml::memory::StaticGuestMemory &, 
                       std::uint64_t page) {
        auto *found = find_page(page);
        if (!found)
            return true; // No surviving cached code has ever sourced this page.
        auto &entry = *found;
        uml::memory::CodePageStamp observed{};
        if (entry.handle_mapping != mapping_) {
            // Never dereference the previous mapping's opaque handle.
            void *handle = acquire(page, observed);
            if(!handle){source_failure_flags_|=Mapping|Missing;unknown_failure_=true;return false;}
            if(!same(entry.expected,observed)){
                // The new executable mapping has a definite stamp for this
                // VA. Retire that page and let other pages reacquire their
                // own handles under the new mapping sequence.
                source_failure_flags_|=Mapping;
                changed_source(page,entry.expected,observed);return false;
            }
            entry.handle = handle;
            entry.handle_mapping = mapping_;
            return true;
        }
        if(!load(entry.handle,observed)){source_failure_flags_|=Missing;unknown_failure_=true;return false;}
        if(!same(entry.expected,observed)){changed_source(page,entry.expected,observed);return false;}
        return true;
    }
public:
    NativeCodeStamps() = default;
    NativeCodeStamps(const NativeCodeStamps &) = delete;
    NativeCodeStamps &operator=(const NativeCodeStamps &) = delete;

    struct Snapshot {
        void *handle{};
        uml::memory::CodePageStamp stamp{};
        std::uint64_t page{}, mapping{};
    };

    void clear() noexcept { recent_entry_=nullptr;pages_.clear();remap_pages_=0;record_failure_=RecordFailure::none;reset_source_failures(); }
    // A refresh-guard version mismatch follows successful validation of this
    // exact source. Other failures remain conservative whole-cache restarts.
    void record_guard_mismatch(std::uint64_t page,uml::memory::CodePageStamp observed) noexcept {
        reset_source_failures();source_failure_flags_=Guard;
        page&=page_mask;auto found=pages_.find(page);
        if(found==pages_.end()){source_failure_flags_|=Unknown;unknown_failure_=true;}
        else changed_source(page,found->second.expected,observed);
    }
    std::uint32_t failure_flags() const noexcept {
        return source_failure_flags_|(record_failure_==RecordFailure::none?0u:std::uint32_t(Unknown));
    }
    std::size_t eligible_source_pages() const noexcept {
        return !unknown_failure_&&record_failure_==RecordFailure::none?failed_count_:0;
    }
    // Safe-boundary only: every cached block/copy that sourced a forgotten VA
    // must first be invalidated by the C cache's physical-page mechanism.
    // Native fetch assigns physical=VA. This method never reads native handles,
    // and may run after the native execution lease has ended.
    std::size_t retire_failed_pages(AVZNativeBlockCache *cache) noexcept {
        if(!cache||!eligible_source_pages())return 0;
        const auto count=failed_count_;
        // A process can publish an entire executable mapping at once. For
        // that burst, one generation-local clear costs less than repeatedly
        // walking the page index and rebuilding links between retirements.
        if(source_failure_flags_&Mapping){
            if(count>remap_page_budget-remap_pages_)return 0;
            remap_pages_+=count;
        }
        for(std::size_t i=0;i<count;++i)
            avz_native_block_cache_invalidate_physical_range(cache,failed_pages_[i],4096);
        recent_entry_=nullptr;
        for(std::size_t i=0;i<count;++i)pages_.erase(failed_pages_[i]);
        reset_source_failures();
        return count;
    }
    void generation(unsigned long generation) noexcept {
        if (generation_ != generation) {
            clear();
            generation_ = generation;
        }
    }
    void mapping_sequence(std::uint64_t sequence) noexcept {
        if(mapping_!=sequence)remap_pages_=0;
        mapping_=sequence;
    }

    /* Capture BEFORE reading instruction bytes. A stamp obtained only after
     * the read could incorrectly bless old bytes across concurrent publication.
     * Capturing a speculative second page does not fetch or record a CPU fault. */
    Snapshot capture(uml::memory::StaticGuestMemory &,
                     std::uint64_t address) {
        Snapshot snapshot;
        snapshot.page = address & page_mask;
        snapshot.mapping = mapping_;
        auto *found = find_page(snapshot.page);
        if (found && found->handle_mapping == mapping_) {
            snapshot.handle = found->handle;
            if (!load(snapshot.handle, snapshot.stamp))
                snapshot.handle = nullptr;
        } else {
            snapshot.handle = acquire(address, snapshot.stamp);
        }
        return snapshot;
    }

    /* Call only after successful fetch. False requests deferred cache clear and
     * decode restart; it must not become a fabricated guest memory fault. */
    RecordFailure record_failure() const noexcept {return record_failure_;}
    bool record(const Snapshot &snapshot) {
        uml::memory::CodePageStamp observed{};
        if (snapshot.mapping != mapping_ ||
            !load(snapshot.handle, observed) || !same(snapshot.stamp, observed)) {
            record_failure_=RecordFailure::publication_race; return false;
        }
        auto *found = find_page(snapshot.page);
        if (found) {
            if (!same(found->expected, observed)) {
                record_failure_=RecordFailure::publication_race; return false;
            }
            found->handle = snapshot.handle;
            found->handle_mapping = mapping_;
        } else {
            if (pages_.size() >= capacity) {
                record_failure_=RecordFailure::capacity; return false;
            }
            auto inserted=pages_.emplace(snapshot.page,Entry{snapshot.handle, observed, mapping_});
            recent_page_=snapshot.page;
            recent_entry_=&inserted.first->second;
        }
        return true;
    }

    // Only after validate succeeds under the same native mapping lease.
    bool guard_snapshot(std::uint64_t pc, Snapshot &out) noexcept {
        constexpr auto bytes=4*AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS;
        static_assert(bytes<=4096);
        if((pc&3)||(pc&4095)>4096-bytes)return false;
        const auto page=pc&page_mask;
        auto *found=find_page(page);
        if(!found||found->handle_mapping!=mapping_)return false;
        out={found->handle,found->expected,page,mapping_};return true;
    }

    bool validate(uml::memory::StaticGuestMemory &memory, std::uint64_t pc) {
        constexpr std::uint64_t span =
            4 * (AVZ_NATIVE_BLOCK_MAX_INSTRUCTIONS - 1);
        static_assert(span < 4096, "native block guard spans at most two pages");
        const auto last = pc > std::numeric_limits<std::uint64_t>::max() - span
            ? std::numeric_limits<std::uint64_t>::max() : pc + span;
        if(failed_count_||unknown_failure_||source_failure_flags_)reset_source_failures();
        const bool first=validate_page(memory,pc&page_mask);
        // Inspect both possible source pages before retirement. A second
        // unknown failure deliberately falls back to the whole-cache path.
        const bool second=(pc&page_mask)==(last&page_mask)||validate_page(memory,last&page_mask);
        return first&&second;
    }
};

} // namespace pinecone::detail
