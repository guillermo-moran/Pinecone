/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "cpu/engine.hpp"
#include <cstdint>
namespace pinecone {
/* The retained Pinecone C engine at Kernarium's userspace boundary. This
 * factory does not select or fall back to Kernarium's instruction engine. */
std::unique_ptr<uml::cpu::CpuEngine> make_c_engine();
/* Diagnostic snapshot; engine must come from make_c_engine(). No guest state
 * is changed and no hot execution path calls this accessor. */
struct CEngineCacheSnapshot { std::uint64_t reset_epoch, decodes, hits; std::uint64_t generation{}, resident_states{}, evictions{}; };
CEngineCacheSnapshot c_engine_cache_snapshot(const uml::cpu::CpuEngine &) noexcept;
}
