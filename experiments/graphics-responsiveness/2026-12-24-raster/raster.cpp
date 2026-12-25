// SPDX-License-Identifier: GPL-2.0-or-later
// Isolate tile throughput. The desktop capture includes the interpreter,
// memory translation and presentation work that this fixture omits.
#include "c-engine-raster.hpp"
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

namespace {
constexpr std::uint64_t width = 720, height = 1280, pitch = width * 4;
constexpr std::uint64_t plane = pitch * height;
constexpr unsigned repeats = 24;
static_assert(height % PC_RASTER_ROWS == 0);

struct Memory {
    std::vector<std::uint32_t> words = std::vector<std::uint32_t>(3 * width * height);

    [[gnu::noinline]] std::byte *atomic_pointer(std::uint64_t address, std::size_t bytes, bool) {
        if (address % 4096 + bytes > 4096 || address > 3 * plane - bytes) return nullptr;
        return reinterpret_cast<std::byte *>(words.data()) + address;
    }
};
}

int main() {
    std::mt19937 random(2391);
    Memory memory;
    for (auto &word : memory.words) word = random();
    static pinecone::detail::RasterTile tile;
    std::puts("flags,opacity,ms,checksum");
    for (unsigned flags : {0u, 1u, 4u, 5u, 6u, 7u, 8u, 12u}) {
        for (unsigned opacity : {128u, 255u}) {
            auto start = std::chrono::steady_clock::now();
            for (unsigned iteration = 0; iteration < repeats; ++iteration) {
                for (std::uint64_t y = 0; y < height; y += PC_RASTER_ROWS) {
                    std::uint64_t x[] = {
                        y * pitch,
                        flags & PC_RASTER_SOLID ? 0xd0907331u : plane + y * pitch,
                        flags & PC_RASTER_MASK ? 2 * plane + y * width : opacity,
                        width, flags | (std::uint64_t(PC_RASTER_ROWS - 1) << 32),
                        pitch, pitch, width
                    };
                    if (!tile.execute(memory, x, UINT32_MAX, false, true) || x[0] != PC_RASTER_ABI)
                        return 1;
                }
            }
            auto elapsed = std::chrono::steady_clock::now() - start;
            double ms = std::chrono::duration<double, std::milli>(elapsed).count() / repeats;
            std::uint32_t checksum = 0;
            for (unsigned i = 0; i < width * height; ++i)
                checksum = checksum * 97 + memory.words[i];
            std::printf("%u,%u,%.4f,%08x\n", flags, opacity, ms, checksum);
        }
    }
}
