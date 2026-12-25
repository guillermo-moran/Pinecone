/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "raster-abi.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstddef>
#include <cstdint>
#if defined(__aarch64__) && !defined(__AARCH64EB__)
#include <arm_neon.h>
#endif

namespace pinecone::detail {

inline constexpr std::uint32_t raster_instruction = 0xd4000001u | (PC_RASTER_SVC << 5);

// Pixman's 8-bit UNORM multiply rounds after *each* multiplication.
inline unsigned raster_multiply(unsigned channel, unsigned alpha) noexcept {
    const unsigned t = channel * alpha + 128;
    return (t + (t >> 8)) >> 8;
}

// Each plane is at most one page wide, possibly split across two translations.
// Never assume adjacent guest pages have adjacent backing storage.
struct RasterSpan {
    std::byte *first, *second;
    std::size_t split;

    template<class Memory, class Access>
    bool map(Memory &memory, std::uint64_t addr, std::size_t bytes, Access access) {
        constexpr std::size_t page = 4096;
        static_assert(PC_RASTER_MAX * 4 == page);
        split = std::min<std::size_t>(bytes, page - (addr & (page - 1)));
        first = memory.atomic_pointer(addr, split, access);
        if (!first) return false;
        second = nullptr;
        if (split == bytes) return true;
        second = memory.atomic_pointer(addr + split, bytes - split, access);
        return second != nullptr;
    }

    std::byte *at(std::size_t offset) const {
        return offset < split ? first + offset : second + (offset - split);
    }

    void gather(std::byte *out, std::size_t bytes) const {
        std::memcpy(out, first, split);
        if (second) std::memcpy(out + split, second, bytes - split);
    }

    void scatter(const std::byte *in, std::size_t bytes) const {
        std::memcpy(first, in, split);
        if (second) std::memcpy(second, in + split, bytes - split);
    }
};

#if defined(__aarch64__) && !defined(__AARCH64EB__)
// Rounded division by 255 for all sixteen byte products. vrshrq and
// vraddhn supply the two +128 terms of raster_multiply without overflowing.
inline uint8x16_t raster_scale(uint8x16_t x, uint8x16_t a) {
    auto lo = vmull_u8(vget_low_u8(x), vget_low_u8(a));
    auto hi = vmull_high_u8(x, a);
    return vraddhn_high_u16(vraddhn_u16(lo, vrshrq_n_u16(lo, 8)), hi, vrshrq_n_u16(hi, 8));
}
#endif

struct RasterTile {
    using Row = std::array<std::byte, PC_RASTER_MAX * 4>;
    std::array<Row, PC_RASTER_ROWS> tile;
    Row source, background, sampled;

    // Dispatch once per span. Source-over uses the alpha of the already
    // rounded source. Premultiplying both factors together changes pixels.
    template<bool solid, bool masked, bool over>
    static void blend(std::byte *out, const std::byte *src, const std::byte *dst,
                      const std::byte *mask, std::size_t count, std::uint32_t color,
                      std::uint8_t opacity, std::uint32_t alpha_bits) {
        std::size_t i = 0;
#if defined(__aarch64__) && !defined(__AARCH64EB__)
        const uint8x16_t alpha_index = {3,3,3,3, 7,7,7,7, 11,11,11,11, 15,15,15,15};
        const uint8x16_t mask_index = {0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3};
        const auto bits = vreinterpretq_u8_u32(vdupq_n_u32(alpha_bits));
        const auto fill = vreinterpretq_u8_u32(vdupq_n_u32(color));
        for (; i + 4 <= count; i += 4) {
            auto pixels = fill;
            if constexpr (!solid)
                pixels = vorrq_u8(vld1q_u8(reinterpret_cast<const uint8_t *>(src + 4*i)), bits);
            if constexpr (masked) {
                uint32_t coverage;
                std::memcpy(&coverage, mask + i, 4);
                pixels = raster_scale(pixels, vqtbl1q_u8(vreinterpretq_u8_u32(vdupq_n_u32(coverage)), mask_index));
            } else if (opacity != 255) {
                pixels = raster_scale(pixels, vdupq_n_u8(opacity));
            }
            if constexpr (over) {
                auto inverse = vmvnq_u8(vqtbl1q_u8(pixels, alpha_index));
                auto under = vld1q_u8(reinterpret_cast<const uint8_t *>(dst + 4*i));
                pixels = vqaddq_u8(pixels, raster_scale(under, inverse));
            }
            vst1q_u8(reinterpret_cast<uint8_t *>(out + 4*i), pixels);
        }
#endif
        for (; i < count; ++i) {
            std::uint32_t pixel = 0, s = color, d = 0;
            if (!solid) std::memcpy(&s, src + 4*i, 4);
            if (over) std::memcpy(&d, dst + 4*i, 4);
            s |= alpha_bits;
            const unsigned a = masked ? static_cast<unsigned>(mask[i]) : opacity;
            const unsigned inverse = 255 - raster_multiply(s >> 24, a);
            for (unsigned shift = 0; shift < 32; shift += 8) {
                unsigned c = raster_multiply((s >> shift) & 255, a);
                if (over) c += raster_multiply((d >> shift) & 255, inverse);
                pixel |= std::min(255u, c) << shift;
            }
            std::memcpy(out + 4*i, &pixel, 4);
        }
    }

    struct Line {
        RasterSpan src, below, mask, dst, out;
    };

    // Only disjoint inputs may bypass the tile snapshot. Compare translated
    // addresses, since different virtual mappings can share physical pixels.
    struct Bounds {
        std::uintptr_t low = UINTPTR_MAX, high = 0;
        void include(std::byte *p, std::size_t n) {
            auto addr = reinterpret_cast<std::uintptr_t>(p);
            low = std::min(low, addr);
            high = std::max(high, addr + n);
        }
        void include(const RasterSpan &s, std::size_t bytes) {
            include(s.first, s.split);
            if (s.second) include(s.second, bytes - s.split);
        }
        bool intersects(const Bounds &other) const {
            return low < other.high && other.low < high;
        }
    };

    // A split through a pixel is legal for the private SVC. Gather just that
    // input row so even the scalar tail never accesses an unmapped byte.
    static void align_split(RasterSpan &span, Row &scratch, std::size_t bytes) {
        if (span.split % 4) {
            span.gather(scratch.data(), bytes);
            span = {scratch.data(), nullptr, bytes};
        }
    }

    void render(Line &line, RasterSpan output, std::size_t count, unsigned flags,
                std::uint32_t color, std::uint8_t opacity) {
        const bool solid = flags & PC_RASTER_SOLID;
        const bool masked = flags & PC_RASTER_MASK;
        const bool over = flags & PC_RASTER_OVER;
        const std::uint32_t alpha = flags & PC_RASTER_XRGB ? 0xff000000u : 0;
        if (!solid) align_split(line.src, source, count*4);
        if (over) align_split(line.dst, background, count*4);
        const bool replace = !masked && opacity == 255 &&
            (!over || alpha || (solid && color >> 24 == 255));
        for (std::size_t i = 0; i < count;) {
            auto end = count;
            auto limit = [&](std::size_t boundary) {
                if (boundary > i) end = std::min(end, boundary);
            };
            limit(output.split / 4);
            if (!solid) limit(line.src.split / 4);
            if (masked) limit(line.mask.split);
            if (over) limit(line.dst.split / 4);
            auto *out = output.at(4*i);
            const auto *src = solid ? nullptr : line.src.at(4*i);
            const auto *dst = over ? line.dst.at(4*i) : nullptr;
            const auto *coverage = masked ? line.mask.at(i) : nullptr;
            if (replace && !solid && !alpha) {
                std::memcpy(out, src, 4*(end - i));
            } else {
                using Blend = decltype(&blend<false,false,false>);
                static constexpr Blend variants[] = {
                    blend<false,false,false>, blend<true,false,false>,
                    blend<false,true,false>,  blend<true,true,false>,
                    blend<false,false,true>,  blend<true,false,true>,
                    blend<false,true,true>,   blend<true,true,true>
                };
                unsigned mode = flags & (PC_RASTER_SOLID | PC_RASTER_MASK | PC_RASTER_OVER);
                if (replace) mode &= ~PC_RASTER_OVER;
                variants[mode](out, src, dst, coverage, end-i, color, opacity, alpha);
            }
            i = end;
        }
    }

    // Pixman uses seven fractional bits on each axis and truncates
    // only after the two interpolations. Keep intermediates wide enough
    // for 255 * 128 * 128, including the premultiplied alpha channel.
    static void bilinear_pixel(std::byte *out, const std::byte *top, const std::byte *bottom,
                               unsigned wx, unsigned wy) {
        for (unsigned c = 0; c < 4; ++c) {
            unsigned a = unsigned(top[c]) * (128-wx) + unsigned(top[c+4]) * wx;
            unsigned b = unsigned(bottom[c]) * (128-wx) + unsigned(bottom[c+4]) * wx;
            out[c] = std::byte((a * (128-wy) + b * wy) >> 14);
        }
    }

    // The execution lease pins all mappings until the SVC returns. Translate
    // in guest fault order and finish checking permissions before any store.
    template<class Memory, class Access>
    bool execute(Memory &memory, std::uint64_t *x, std::uint64_t address_mask, Access read, Access write) {
        const auto flags = static_cast<std::uint32_t>(x[4]);
        const auto rows = (x[4] >> 32) + 1;
        const auto count = x[3];
        const auto valid = [&](unsigned reg, unsigned pitch, std::uint64_t length,
                               std::uint64_t last_row) {
            const auto stride = x[pitch];
            if (last_row && (stride < length || stride > UINT32_MAX)) return false;
            return last_row * stride + length - 1 <= address_mask - (x[reg] & address_mask);
        };
        const bool constant = flags & PC_RASTER_SOLID;
        const bool masked = flags & PC_RASTER_MASK;
        const bool bilinear = flags & PC_RASTER_BILINEAR;
        const bool scaling = flags & (PC_RASTER_NEAREST | PC_RASTER_BILINEAR);
        if (count > PC_RASTER_MAX || rows > PC_RASTER_ROWS || (flags & ~PC_RASTER_FLAGS) ||
            (constant && (flags & PC_RASTER_XRGB)) ||
            (bilinear && (flags & PC_RASTER_NEAREST)) ||
            (scaling && (constant || masked))) {
            x[0] = 0;
            return true;
        }
        if (!count) {
            x[0] = PC_RASTER_ABI;
            return true;
        }
        const std::uint64_t dx = static_cast<std::uint32_t>(x[7]), dy = x[7] >> 32;
        const std::uint64_t fx = (x[2] >> 16) & 0xffff, fy = (x[2] >> 32) & 0xffff;
        const auto source_row = [&](std::uint64_t y) { return scaling ? (fy + y*dy) >> 16 : y; };
        const auto bytes = count * 4;
        const auto src_bytes = scaling ? 4 * (1 + bilinear + ((fx + (count-1)*dx) >> 16)) : bytes;
        // Limit both the input and output to one page of data per row.
        // 16 rows and a 32-bit step bound last_row * stride to < 2^52.
        if ((scaling && (!dx || !dy || src_bytes > PC_RASTER_MAX * 4)) ||
            !valid(0, 5, bytes, rows-1) ||
            (!constant && !valid(1, 6, src_bytes, source_row(rows-1) + bilinear)) ||
            (masked && !valid(2, 7, count, rows-1))) {
            x[0] = 0;
            return true;
        }
        Line lines[PC_RASTER_ROWS];
        Bounds inputs, outputs;
        bool stage = false;
        for (std::size_t y = 0; y < rows; ++y) {
            auto &line = lines[y];
            const auto dst = (x[0] & address_mask) + y*x[5];
            if (!constant) {
                if (!line.src.map(memory, (x[1] & address_mask) + source_row(y)*x[6], src_bytes, read))
                    return false;
                inputs.include(line.src, src_bytes);
                if (bilinear) {
                    if (!line.below.map(memory, (x[1] & address_mask) + (source_row(y)+1)*x[6],
                                        src_bytes, read)) return false;
                    inputs.include(line.below, src_bytes);
                }
            }
            if (masked) {
                if (!line.mask.map(memory, (x[2] & address_mask) + y*x[7], count, read)) return false;
                inputs.include(line.mask, count);
            }
            if ((flags & PC_RASTER_OVER) && !line.dst.map(memory, dst, bytes, read)) return false;
            if (!line.out.map(memory, dst, bytes, write)) return false;
            if (flags & PC_RASTER_OVER) {
                // In-place blending requires identical read and write views,
                // and no earlier row may overwrite a later background.
                Bounds current;
                current.include(line.dst, bytes);
                stage |= outputs.intersects(current) || line.dst.first != line.out.first ||
                         line.dst.second != line.out.second;
            }
            stage |= (line.out.split % 4) != 0;
            outputs.include(line.out, bytes);
        }
        stage |= outputs.intersects(inputs);
        if (constant && !masked && !(flags & PC_RASTER_OVER)) {
            // An unmasked solid produces the same row even at partial opacity.
            // Build it once and reuse the page-split copy for every destination.
            render(lines[0], {tile[0].data(), nullptr, bytes}, count, flags,
                   static_cast<std::uint32_t>(x[1]), static_cast<std::uint8_t>(x[2]));
            for (std::size_t y = 0; y < rows; ++y)
                lines[y].out.scatter(tile[0].data(), bytes);
            x[0] = PC_RASTER_ABI;
            return true;
        }
        for (std::size_t y = 0; y < rows; ++y) {
            auto output = stage ? RasterSpan{tile[y].data(), nullptr, bytes} : lines[y].out;
            if (scaling) {
                // Sample into a contiguous row, then reuse the exact SRC/OVER
                // blend, including opacity rounding and XRGB alpha handling.
                auto &input = lines[y].src;
                if (bilinear) {
                    // Adjacent samples may straddle a non-contiguous page boundary.
                    input.gather(source.data(), src_bytes);
                    lines[y].below.gather(background.data(), src_bytes);
                    const unsigned wy = ((fy + y*dy) >> 9) & 127;
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto x_pos = fx + i*dx;
                        const auto offset = 4*(x_pos >> 16);
                        bilinear_pixel(sampled.data() + 4*i, source.data() + offset,
                                       background.data() + offset, (x_pos >> 9) & 127, wy);
                    }
                } else {
                    align_split(input, source, src_bytes);
                    for (std::size_t i = 0; i < count; ++i)
                        std::memcpy(sampled.data() + 4*i, input.at(4*((fx + i*dx) >> 16)), 4);
                }
                input = {sampled.data(), nullptr, bytes};
            }
            render(lines[y], output, count, flags, static_cast<std::uint32_t>(x[1]),
                   static_cast<std::uint8_t>(x[2]));
        }
        if (stage)
            for (std::size_t y = 0; y < rows; ++y)
                lines[y].out.scatter(tile[y].data(), bytes);
        x[0] = PC_RASTER_ABI;
        return true;
    }
};

} // namespace pinecone::detail
