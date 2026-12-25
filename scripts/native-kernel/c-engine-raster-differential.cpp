/* SPDX-License-Identifier: GPL-2.0-or-later */
// Build with C++20 and pkg-config --cflags --libs pixman-1.
#include "c-engine-raster.hpp"
#include <pixman.h>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

namespace {
// Unaligned page crossings and different padding for each plane. Only the
// destination can be written. Compare its padding and guard pixels as well.
constexpr unsigned page = 4096;
constexpr unsigned src = page + 28, mask = 24 * page + 4, dst = 32 * page - 16;
constexpr unsigned src_pitch = page + 44, mask_pitch = 1036, dst_pitch = page + 92;
struct Memory {
    std::vector<uint32_t> storage = std::vector<uint32_t>(50 * page / 4);
    uint32_t *at(size_t address) { return storage.data() + address / 4; }
    std::byte *atomic_pointer(uint64_t address, size_t length, bool write) {
        if ((write && address < dst) || address > storage.size()*4 - length ||
            address % page + length > page) return nullptr;
        return reinterpret_cast<std::byte *>(storage.data()) + address;
    }
};

// Independent guest mappings can alias even when their virtual ranges do
// not. Make row 0 overwrite the source of row 1 and split a pixel between
// non-adjacent physical pages. Exercise every possible translation failure.
struct MappedMemory {
    std::array<unsigned, 8> pages{0, 3, 2, 5, 2, 5, 1, 4};
    std::array<std::byte, 6 * page> data;
    unsigned calls = 0, fail_at = 0;

    std::byte &at(std::size_t address) {
        return data.at(pages.at(address / page) * page + address % page);
    }
    std::byte *atomic_pointer(uint64_t address, size_t length, bool write) {
        if (++calls == fail_at || address % page + length > page ||
            (write && address < 4 * page)) return nullptr;
        return &at(address);
    }
};

bool check_mappings(pinecone::detail::RasterTile &tile) {
    MappedMemory initial;
    std::mt19937 rng(51);
    for (auto &v : initial.data) v = std::byte(rng());
    constexpr unsigned pitch = 2 * page;
    // Both neighbors cross a page, and the first output aliases a later
    // input. Half-pixel phases should produce the mean of the four taps.
    {
        constexpr unsigned from = page - 1, to = 5 * page - 1;
        auto expected = initial;
        for (unsigned y = 0; y < 2; ++y) {
            for (unsigned c = 0; c < 4; ++c) {
                const unsigned a = from + y*pitch + c;
                unsigned sum = unsigned(initial.at(a)) + unsigned(initial.at(a+4)) +
                               unsigned(initial.at(a+pitch)) + unsigned(initial.at(a+pitch+4));
                expected.at(to + y*pitch + c) = std::byte(sum / 4);
            }
        }
        for (unsigned fault = 0; fault <= 12; ++fault) {
            auto memory = initial;
            memory.fail_at = fault;
            uint64_t x[] = {to, from, 255 | (1ull << 31) | (1ull << 47), 1,
                            (1ull << 32) | PC_RASTER_BILINEAR, pitch, pitch, (1ull << 48) | (1ull << 16)};
            if (fault && (tile.execute(memory, x, UINT64_MAX, false, true) ||
                          memory.calls != fault || memory.data != initial.data || x[0] != to))
                return false;
            if (!tile.execute(memory, x, UINT64_MAX, false, true) ||
                memory.data != expected.data || x[0] != PC_RASTER_ABI) return false;
        }
    }
    for (unsigned split : {1u, 2u, 3u, 16u}) {
        const unsigned from = page - split, to = 5 * page - split;
        // Test a source alias and a separate case where only the mask
        // aliases. Compute the blend from the original backing, even for
        // the second row. A partially committed retry would blend twice.
        for (unsigned mode : {0u, PC_RASTER_NEAREST, PC_RASTER_SOLID | PC_RASTER_MASK | PC_RASTER_OVER}) {
            const bool blend = mode & PC_RASTER_OVER;
            constexpr uint32_t color = 0x90503010;
            auto expected = initial;
            for (unsigned row = 0; row < 2; ++row) {
                for (unsigned i = 0; i < 68; ++i) {
                    auto &out = expected.at(to + row*pitch + i);
                    if (!blend) {
                        out = initial.at(from + row*pitch + i);
                        continue;
                    }
                    auto a = unsigned(initial.at(from + row*pitch + i/4));
                    unsigned src = (color >> (8 * (i%4))) & 255;
                    unsigned inv = 255 - ((color >> 24) * a + 127) / 255;
                    out = std::byte((src*a + 127)/255 + (unsigned(out)*inv + 127)/255);
                }
            }
            const uint64_t steps = mode == PC_RASTER_NEAREST ? (1ull << 48) | (1ull << 16) : pitch;
            // Two rows, two fragments per plane, including the destination read.
            for (unsigned fault = 0; fault <= (blend ? 12u : 8u); ++fault) {
                auto memory = initial;
                memory.fail_at = fault;
                uint64_t x[] = {to, blend ? color : from, blend ? from : 255, 17,
                                (1ull << 32) | mode, pitch, pitch, steps};
                if (fault && (tile.execute(memory, x, UINT64_MAX, false, true) ||
                              memory.calls != fault || memory.data != initial.data || x[0] != to))
                    return false;
                if (!tile.execute(memory, x, UINT64_MAX, false, true) ||
                    memory.data != expected.data || x[0] != PC_RASTER_ABI) return false;
            }
        }
    }
    return true;
}

// Use the actual guest rectangle planner and the real tile executor. Only
// the SVC is replaced, so clipping, tie-breaking, packing and restartable
// row selection are covered together against independent system Pixman.
static Memory scaled;
static pinecone::detail::RasterTile scaler;
static unsigned submissions;
static void pc_raster_tile(uintptr_t out, uintptr_t in, uintptr_t phase, unsigned width,
                           uintptr_t flags, size_t out_stride, size_t in_stride, size_t steps) {
    uint64_t regs[] = {out, in, phase, width, flags, out_stride, in_stride, steps};
    if (!scaler.execute(scaled, regs, UINT64_MAX, false, true) || regs[0] != PC_RASTER_ABI)
        std::abort();
    ++submissions;
}
#include "../rootfs/pinecone-scale.h"

bool check_scaling() {
    // A malformed tile must not translate memory or commit partial output.
    const uint64_t unit = (1ull << 48) | (1ull << 16);
    for (unsigned bad = 0; bad < 10; ++bad) {
        MappedMemory memory{};
        uint64_t regs[] = {dst, src, 255, 16, PC_RASTER_NEAREST | (1ull << 32), page, page, unit};
        switch (bad) {
        case 0: regs[4] |= PC_RASTER_SOLID; break;
        case 1: regs[4] |= PC_RASTER_MASK; break;
        case 2: regs[7] = 1ull << 48; break;
        case 3: regs[7] = 1ull << 16; break;
        case 4: regs[7] |= UINT32_MAX; break;
        case 5: regs[1] = UINT64_MAX - 64; break;
        case 6: regs[6] = 32; break;
        case 7: regs[4] |= PC_RASTER_BILINEAR; break;
        case 8: regs[4] = PC_RASTER_BILINEAR; regs[3] = PC_RASTER_MAX; break;
        case 9: regs[4] = PC_RASTER_BILINEAR; regs[1] = UINT64_MAX - 128; break;
        }
        if (!scaler.execute(memory, regs, UINT64_MAX, false, true) || regs[0] || memory.calls)
            return false;
    }
    struct Shape { int sw, sh, dw, dh; };
    std::mt19937 random(4501);
    unsigned cases = 0;
    for (Shape shape : {Shape{486,616,463,587}, Shape{464,616,442,587},
                        Shape{64,64,32,32}, Shape{464,616,209,276}, Shape{63,17,128,63}, Shape{1024,32,512,16},
                        Shape{1009,49,1024,33}}) {
        const auto [sw, sh, dw, dh] = shape;
        const unsigned sp = sw*4 + 12, dp = dw*4 + 20;
        const unsigned in = dst + dh*dp + page - 4;
        Memory initial;
        initial.storage.resize((in + sh*sp + page)/4);
        for (auto &pixel : initial.storage) {
            unsigned a = random() % 256;
            pixel = (a << 24) | (random() % (a+1) << 16) | (random() % (a+1) << 8) | random() % (a+1);
        }
        pixman_transform_t transform;
        pixman_transform_init_scale(&transform, pixman_double_to_fixed(double(sw)/dw),
                                    pixman_double_to_fixed(double(sh)/dh));
        for (bool bilinear : {false, true})
        for (bool xrgb : {false, true})
        for (bool over : {false, true})
        for (int clip : {0, 3})
        for (unsigned opacity : {0u, 117u, 255u}) {
            if (bilinear && (dw >= sw || dh >= sh)) continue;
            Memory reference = initial;
            scaled = initial;
            auto *source = pixman_image_create_bits(xrgb ? PIXMAN_x8r8g8b8 : PIXMAN_a8r8g8b8,
                                                    sw, sh, reference.at(in), sp);
            auto *target = pixman_image_create_bits(PIXMAN_a8r8g8b8, dw, dh, reference.at(dst), dp);
            pixman_color_t alpha{0, 0, 0, static_cast<uint16_t>(opacity*257)};
            auto *mask_image = opacity == 255 ? nullptr : pixman_image_create_solid_fill(&alpha);
            pixman_image_set_transform(source, &transform);
            pixman_image_set_filter(source, bilinear ? PIXMAN_FILTER_BILINEAR : PIXMAN_FILTER_NEAREST, nullptr, 0);
            pixman_image_composite32(over ? PIXMAN_OP_OVER : PIXMAN_OP_SRC, source, mask_image, target,
                                     clip, clip, 0, 0, clip, clip, dw-clip, dh-clip);
            pixman_image_unref(source);
            pixman_image_unref(target);
            if (mask_image) pixman_image_unref(mask_image);
            unsigned flags = (over ? PC_RASTER_OVER : 0) | (xrgb ? PC_RASTER_XRGB : 0) |
                             (bilinear ? PC_RASTER_BILINEAR : PC_RASTER_NEAREST);
            if (!pc_raster_scale(dst + clip*(dp+4), dp, in, sp, sw, sh, clip, clip, dw-clip,
                                   dh-clip, &transform, flags, opacity) ||
                reference.storage != scaled.storage) {
                std::fprintf(stderr, "scale mismatch %dx%d -> %dx%d flags=%u clip=%d opacity=%u\n",
                             sw, sh, dw, dh, flags, clip, opacity);
                return false;
            }
            ++cases;
        }
        const auto before = submissions;
        if (pc_raster_scale(in, dp, in, sp, sw, sh, 0, 0, dw, dh, &transform, PC_RASTER_NEAREST, 255) ||
            pc_raster_scale(dst, dp, in, sp, sw, sh, 0, dh, dw, dh, &transform, PC_RASTER_NEAREST, 255) ||
            before != submissions) return false;
    }
    std::printf("%u scaling cases match Pixman, including clipped tiles and padding\n", cases);
    return true;
}
}

int main() {
    if (!check_scaling()) return 1;
    std::mt19937 rng(0x5043);
    auto random_pixel = [&]() -> uint32_t {
        unsigned a = rng() % 256;
        return (a << 24) | (rng() % (a+1) << 16) | (rng() % (a+1) << 8) | (rng() % (a+1));
    };
    Memory initial, actual, reference;
    for (auto &v : initial.storage) v = random_pixel();
    for (auto *p = initial.at(mask); p < initial.at(mask + PC_RASTER_ROWS * mask_pitch); ++p)
        *p = rng();
    pinecone::detail::RasterTile tile;
    if (!check_mappings(tile)) {
        std::fprintf(stderr, "raster alias or fault-retry mismatch\n");
        return 1;
    }
    unsigned cases = 0;
    for (unsigned flags = 0; flags < PC_RASTER_NEAREST; ++flags) {
        if ((flags & PC_RASTER_SOLID) && (flags & PC_RASTER_XRGB)) continue;
        for (auto height : {1u, 3u, PC_RASTER_ROWS})
        for (auto width : {1, 15, 16, 63, 720, 1023, 1024})
        for (unsigned opacity : {0, 1, 17, 63, 127, 128, 190, 254, 255}) {
            actual = reference = initial;
            const auto color = random_pixel();
            auto component = [](unsigned v) { return static_cast<uint16_t>((v & 255) * 257); };
            pixman_color_t solid{component(color >> 16), component(color >> 8),
                                 component(color), component(color >> 24)};
            pixman_color_t alpha{0, 0, 0, component(opacity)};
            auto *target = pixman_image_create_bits(PIXMAN_a8r8g8b8, width, height,
                                                     reference.at(dst), dst_pitch);
            auto *source = (flags & PC_RASTER_SOLID) ? pixman_image_create_solid_fill(&solid) :
                pixman_image_create_bits((flags & PC_RASTER_XRGB) ? PIXMAN_x8r8g8b8 : PIXMAN_a8r8g8b8,
                                         width, height, reference.at(src), src_pitch);
            auto *coverage = (flags & PC_RASTER_MASK) ?
                pixman_image_create_bits(PIXMAN_a8, width, height, reference.at(mask), mask_pitch) :
                (opacity == 255 ? nullptr : pixman_image_create_solid_fill(&alpha));
            pixman_image_composite32(flags & PC_RASTER_OVER ? PIXMAN_OP_OVER : PIXMAN_OP_SRC,
                                     source, coverage, target, 0, 0, 0, 0, 0, 0, width, height);
            pixman_image_unref(target);
            pixman_image_unref(source);
            if (coverage) pixman_image_unref(coverage);

            constexpr uint64_t tag = UINT64_C(0xab00000000000000);
            uint64_t x[] = {tag | dst, flags & PC_RASTER_SOLID ? color : tag | src,
                            flags & PC_RASTER_MASK ? tag | mask : opacity,
                            static_cast<uint64_t>(width), flags | (uint64_t(height-1) << 32),
                            dst_pitch, src_pitch, mask_pitch};
            if (!tile.execute(actual, x, UINT64_C(0x00ffffffffffffff), false, true) ||
                x[0] != PC_RASTER_ABI || actual.storage != reference.storage) {
                std::fprintf(stderr, "mismatch flags=%u width=%d height=%u opacity=%u\n",
                             flags, width, height, opacity);
                return 1;
            }
            ++cases;
        }
    }
    std::printf("%u raster cases match Pixman %s, including untouched padding\n", cases, pixman_version_string());
}
