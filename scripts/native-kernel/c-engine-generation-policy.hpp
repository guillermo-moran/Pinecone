/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
/* Private native-C residency policy; not a public CPU or snapshot ABI. */
#include <array>
#include <cstddef>
#include <cstdint>
namespace pinecone::detail {
// Experimental working-set trial. Reassess using shadow misses and RSS.
#define PINECONE_NATIVE_GENERATION_CAPACITY 32
#define PINECONE_GENERATION_STRINGIFY_IMPL(value) #value
#define PINECONE_GENERATION_STRINGIFY(value) PINECONE_GENERATION_STRINGIFY_IMPL(value)
#define PINECONE_NATIVE_GENERATION_MARKER "Pinecone native generation policy v1 capacity=" PINECONE_GENERATION_STRINGIFY(PINECONE_NATIVE_GENERATION_CAPACITY)
inline constexpr std::size_t native_generation_capacity = PINECONE_NATIVE_GENERATION_CAPACITY;
// Diagnostic shadow only. Full generation ids, never a translation key or
// ownership proof. A missing128-entry id is also a miss at every smaller cap.
struct GenerationReuseProfile {
    std::array<unsigned long,128> mru{};
    std::size_t count{};
    std::uint64_t events{},lifetime_resets{};
    std::array<std::uint64_t,4> misses{};
    void access(unsigned long generation,bool replace=false) noexcept {
        constexpr std::array<std::size_t,4> caps{16,24,32,64};
        ++events;
        std::size_t position=0;
        while(position<count&&mru[position]!=generation)++position;
        if(replace){
            ++lifetime_resets;
            if(position<count){for(auto i=position;i+1<count;++i)mru[i]=mru[i+1];--count;}
            position=count;
        }
        for(std::size_t i=0;i<caps.size();++i)if(position>=caps[i]||position==count)++misses[i];
        if(position==0&&count)return;
        if(position==count){if(count<mru.size())++count;position=count-1;}
        for(auto i=position;i>0;--i)mru[i]=mru[i-1];
        mru[0]=generation;
    }
};
}
