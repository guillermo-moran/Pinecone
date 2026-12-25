// SPDX-License-Identifier: GPL-2.0-or-later
// Replay disjoint, overlapping and clipped CPU updates into a mock texture.
#include "scanout_upload.hpp"

#include <cassert>
#include <cstdio>
#include <mutex>
#include <random>

using namespace uml::gpu;

int main()
{
    constexpr unsigned width = 79, height = 53;
    ScanoutFramebuffer fb(width, height);
    ScanoutUpload upload;
    std::vector<std::uint8_t> pixels(width * height * 4);
    auto texture = pixels;
    std::mt19937 rng(1234);
    unsigned partial = 0;
    for (unsigned draw = 0; draw < 1000; ++draw) {
        ScanoutRectangle damage {};
        if (draw % 43 == 0) {
            fb.clear();
            accumulateDamage(damage, {}, width, height);
        }
        for (unsigned frame = 0; frame <= draw % 5; ++frame) {
            const unsigned x = rng() % width, y = rng() % height;
            const unsigned w = 1 + rng() % 22, h = 1 + rng() % 26;
            std::fill(pixels.begin(), pixels.end(), static_cast<std::uint8_t>(rng()));
            auto rect = fb.update(pixels, width, height, width * 4,
                                  protocol::GpuFormat::b8g8r8a8Unorm,
                                  0, 0, x, y, w, h);
            assert(rect.width && rect.height);
            accumulateDamage(damage, rect, width, height);
        }
        {
            std::lock_guard lock(fb);
            upload.captureLocked(fb, damage);
        }
        const auto& r = upload.region;
        const auto row = r.width * 4;
        partial += r.width < width || r.height < height;
        for (unsigned y = 0; y < r.height; ++y)
            std::memcpy(texture.data() + ((r.y + y) * width + r.x) * 4,
                        upload.bytes.data() + y * row, row);
        std::lock_guard lock(fb);
        assert(std::ranges::equal(texture, fb.pixels()));
    }
    assert(partial > 900);
    ScanoutRectangle invalid {};
    accumulateDamage(invalid, {UINT32_MAX, 0, 2, 2}, width, height);
    assert(invalid.width == width && invalid.height == height);
    fb.resize(5, 7);
    fb.fillSelfTestPattern();
    std::lock_guard lock(fb);
    upload.captureLocked(fb, {0, 0, 5, 7});
    assert(std::ranges::equal(std::span(upload.bytes).first(5 * 7 * 4), fb.pixels()));
    std::printf("PASS 1000 CPU draws (%u partial), clear, clip, overflow and resize\n", partial);
}
