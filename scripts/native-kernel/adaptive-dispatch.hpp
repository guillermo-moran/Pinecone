/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace pinecone {
// One per native Linux vCPU. Keep the kernel's interrupt token and all
// interpreter checkpoints intact. Only batch complete compute-bound entries.
struct DispatchBudget {
    static constexpr std::size_t base = 65536;
    static constexpr std::size_t limit = 4 * base;
    static bool enabled() noexcept {
        static const bool use = [] {
            const char *setting = std::getenv("PINECONE_ADAPTIVE_SMP");
            return !setting || !(setting[0] == '0' && setting[1] == '\0');
        }();
        return use;
    }

    std::size_t next(unsigned long generation, bool stepping, std::uint64_t now) noexcept {
        if (stepping || generation != generation_ || now - last_ > 50000000) streak_ = 0;
        generation_ = generation;
        if (stepping) return 1;
        return streak_ >= 4 ? limit : streak_ >= 2 ? base * 2 : base;
    }

    void record(bool exhausted, std::uint64_t begin, std::uint64_t end) noexcept {
        last_ = end;
        // Drop the boost immediately for syscalls, faults, IRQs or long slices.
        if (!exhausted || end - begin >= 4000000) streak_ = 0;
        else if (streak_ < 4) ++streak_;
    }

private:
    unsigned long generation_{};
    std::uint64_t last_{};
    unsigned streak_{};
};
}
