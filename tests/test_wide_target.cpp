// SPDX-License-Identifier: MIT
#undef NDEBUG
#include "../native/gx/wide_target.hpp"
#include "../native/gx/texture_encode.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>
using namespace gcnllr::wide_target;

// Off and not-wider aspects keep the whole-number 4:3 target exactly.
static_assert(target(640, 480, 2, 0, 0, 16384) == Size{1280, 960});
static_assert(target(640, 480, 3, 4, 3, 16384) == Size{1920, 1440});
static_assert(target(640, 480, 2, 1, 1, 16384) == Size{1280, 960});
static_assert(!wide(target(640, 480, 2, 4, 3, 16384), 640, 480, 2));
// Wide: round(640*scale*expansion) x 480*scale.
static_assert(target(640, 480, 2, 16, 9, 16384) == Size{1707, 960});   // 1706.67
static_assert(target(640, 480, 2, 21, 9, 16384) == Size{2240, 960});   // 2240
static_assert(target(640, 480, 1, 16, 9, 16384) == Size{853, 480});    // 853.33
static_assert(target(640, 480, 3, 32, 9, 16384) == Size{5120, 1440});
static_assert(target(640, 480, 4, 21, 9, 4096) == Size{4096, 1920});   // device limit
static_assert(wide(target(640, 480, 2, 16, 9, 16384), 640, 480, 2));

static void check_targets() {
    // Independent check of the rounding against the rational expansion.
    const uint32_t windows[][2]{{1920, 1080}, {1919, 1080}, {2560, 1080}, {3440, 1440}, {5120, 1440},
                                {1366, 768}, {801, 600}, {3840, 1600}, {16, 9}, {21, 9}, {32, 9}};
    for (uint32_t scale = 1; scale <= 8; scale++) {
        for (const auto& w : windows) {
            const auto t = target(640, 480, scale, w[0], w[1], 0);
            assert(t.height == 480 * scale);
            const double exact = 640.0 * scale * (double(w[0]) / w[1]) / (640.0 / 480.0);
            assert(std::fabs(double(t.width) - exact) <= 0.5 + 1e-9);
            assert(t.width >= 640 * scale);
        }
    }
}

static void check_aurora_roundtrip() {
    // Aurora computes lround(float(height) * aspect); every target width at
    // every scale must come back exactly.
    for (uint32_t scale = 1; scale <= 16; scale++) {
        const uint32_t height = 480 * scale;
        for (uint32_t width = 640 * scale; width <= 16384 && width <= height * 4; width++) {
            const float aspect = aurora_aspect({width, height});
            assert(std::lround(float(height) * aspect) == long(width));
        }
    }
}

static void check_rectangles() {
    // Whole-number scales reproduce the former origin/size products.
    for (uint32_t scale = 1; scale <= 4; scale++) {
        for (uint32_t x = 0; x < 640; x += 37) for (uint32_t w = 1; x + w <= 640; w += 53) {
            const auto r = host_rect(x, 16, w, 400, 640, 480, 640 * scale, 480 * scale);
            assert(r == (Rect{int32_t(x * scale), int32_t(16 * scale), int32_t(w * scale), int32_t(400 * scale)}));
        }
    }
    // A wide target tiles: adjacent copies share an edge, the whole EFB maps
    // to the whole target, and every logical column owns host columns.
    const uint32_t host = 1707;
    const auto left = host_rect(0, 0, 320, 480, 640, 480, host, 960);
    const auto right = host_rect(320, 0, 320, 480, 640, 480, host, 960);
    assert(left.x == 0 && left.x + left.width == right.x && right.x + right.width == int32_t(host));
    assert(left.height == 960 && right.height == 960);
    uint32_t next = 0;
    for (uint32_t c = 0; c < 640; c++) {
        const auto s = display_columns(c, 640, host, 0);
        assert(s.first == next && s.last > s.first);
        next = s.last;
    }
    assert(next == host);
    // Off footprint: the original scale x scale box, relative to its band.
    for (uint32_t c = 100; c < 640; c++) {
        const auto s = display_columns(c, 640, 1280, 200);
        assert(s.first == 2 * c - 200 && s.last == 2 * c + 2 - 200);
    }
}

static void check_display_scale() {
    assert(display_scale(1280, 960, 640, 480) == 2);   // Off
    assert(display_scale(1707, 960, 640, 480) == 2);   // 16:9 at 2x
    assert(display_scale(853, 480, 640, 480) == 1);    // 16:9 at 1x
    assert(display_scale(1279, 960, 640, 480) == 0);   // narrower than the scale
    assert(display_scale(1280, 961, 640, 480) == 0);   // fractional vertical scale
    // The retained display (scanout, interpolation, capture source) follows
    // the band's host columns; Off keeps width*scale.
    assert(scanout_size(640, 480, 2, 0) == (Size{1280, 960}));
    assert(scanout_size(640, 480, 2, 1280) == (Size{1280, 960}));
    assert(scanout_size(640, 480, 2, 1707) == (Size{1707, 960}));
    assert(scanout_size(608, 448, 2, 1622) == (Size{1622, 896}));
}

// CPU reference of the YUY2 encoder's source footprint (gpu_bridge.cpp
// wide_rgb): logical output, any host width.
static std::vector<uint32_t> downsample(const std::vector<uint32_t>& host, uint32_t host_w, uint32_t scale,
                                       uint32_t logical_w, uint32_t rows) {
    std::vector<uint32_t> out(size_t(logical_w) * rows);
    for (uint32_t y = 0; y < rows; y++) for (uint32_t x = 0; x < logical_w; x++) {
        const auto s = display_columns(x, logical_w, host_w, 0);
        uint64_t sum = 0, count = 0;
        for (uint32_t dy = 0; dy < scale; dy++) for (uint32_t dx = s.first; dx < s.last; dx++) {
            sum += host[size_t(y * scale + dy) * host_w + dx];count++;
        }
        out[size_t(y) * logical_w + x] = uint32_t((sum + count / 2) / count);
    }
    return out;
}

static void check_guest_visible() {
    // A logical image rendered on a wide target (each logical column covers
    // its host span) reads back at the logical size with the same values.
    const uint32_t logical_w = 640, rows = 4, scale = 2;
    std::vector<uint32_t> logical(size_t(logical_w) * rows);
    for (size_t i = 0; i < logical.size(); i++) logical[i] = uint32_t((i * 2654435761u) >> 24);
    for (const uint32_t host_w : {1280u, 1707u, 2240u, 3413u}) {
        std::vector<uint32_t> host(size_t(host_w) * rows * scale);
        for (uint32_t y = 0; y < rows * scale; y++) for (uint32_t x = 0; x < logical_w; x++) {
            const auto s = display_columns(x, logical_w, host_w, 0);
            for (uint32_t h = s.first; h < s.last; h++) host[size_t(y) * host_w + h] = logical[size_t(y / scale) * logical_w + x];
        }
        const auto out = downsample(host, host_w, scale, logical_w, rows);
        assert(out.size() == logical.size() && out == logical);
    }
    // RAM-visible texture copies: the CPU encoder writes the logical tile
    // payload whatever the render width, and the GPU view samples the same
    // centers (copy_center) the encoder does.
    const uint32_t copy_w = 64, copy_h = 8;
    std::vector<uint8_t> narrow(size_t(copy_w) * copy_h * 4);
    for (uint32_t y = 0; y < copy_h; y++) for (uint32_t x = 0; x < copy_w; x++)
        for (int c = 0; c < 4; c++) narrow[(size_t(y) * copy_w + x) * 4 + c] = uint8_t(x * 4 + y + c);
    const auto reference = gcnllr::encode_native_copy(6, copy_w, copy_h, narrow, copy_w, copy_h);
    for (const uint32_t render_w : {128u, 171u, 224u}) {
        const uint32_t render_h = copy_h * 2;
        std::vector<uint8_t> wide_rgba(size_t(render_w) * render_h * 4);
        for (uint32_t y = 0; y < render_h; y++) for (uint32_t x = 0; x < render_w; x++) {
            // Each host texel carries the logical texel it was rasterized for.
            const uint32_t lx = uint32_t(uint64_t(x) * copy_w / render_w), ly = y / 2;
            for (int c = 0; c < 4; c++) wide_rgba[(size_t(y) * render_w + x) * 4 + c] = narrow[(size_t(ly) * copy_w + lx) * 4 + c];
        }
        const auto bytes = gcnllr::encode_native_copy(6, copy_w, copy_h, wide_rgba, render_w, render_h);
        assert(bytes.size() == reference.size() && bytes == reference);
        for (uint32_t x = 0; x < copy_w; x++) {
            const uint32_t center = copy_center(x, render_w, copy_w);
            assert(center < render_w && uint32_t(uint64_t(center) * copy_w / render_w) == x);
        }
    }
}

static void check_settler() {
    Settler s;
    assert(s.sample({1707, 960}, 1000, 250) && s.applied == (Size{1707, 960}));   // first: at once
    assert(!s.sample({1707, 960}, 1010, 250));
    // A drag: each new size restarts the wait; nothing is reallocated.
    assert(!s.sample({1800, 960}, 1100, 250));
    assert(!s.sample({1900, 960}, 1200, 250));
    assert(!s.sample({2000, 960}, 1300, 250));
    assert(s.applied == (Size{1707, 960}));
    // Released: adopted once stable for the settle time.
    assert(!s.sample({2000, 960}, 1549, 250));
    assert(s.sample({2000, 960}, 1550, 250) && s.applied == (Size{2000, 960}));
    // Returning to the applied size cancels a pending change.
    assert(!s.sample({2100, 960}, 1600, 250));
    assert(!s.sample({2000, 960}, 1700, 250));
    assert(!s.sample({2000, 960}, 2000, 250) && s.applied == (Size{2000, 960}));
    // Back to 4:3 (or Off-equivalent) is an ordinary change.
    assert(!s.sample({1280, 960}, 2100, 250));
    assert(s.sample({1280, 960}, 2350, 250) && s.applied == (Size{1280, 960}));
}

int main() {
    check_targets();
    check_aurora_roundtrip();
    check_rectangles();
    check_display_scale();
    check_guest_visible();
    check_settler();
    std::puts("wide target: ok");
    return 0;
}
