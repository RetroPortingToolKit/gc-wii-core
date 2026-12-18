// SPDX-License-Identifier: MIT
#pragma once
// Host render target width for widescreen presentation.
//
// The guest keeps its logical EFB (640x480 on GameCube): viewports, scissors,
// copy rectangles, copy destination sizes and every RAM-visible byte stay in
// those coordinates. Only the host raster grid widens. With widescreen Off,
// or a presented aspect not wider than the logical frame, the target is the
// whole-number scaled frame the renderer has always used.
//
// Wide: width = round(base_w * scale * expansion), height = base_h * scale,
// where expansion = presented aspect / logical aspect. Pure integer
// arithmetic, so every platform produces the same target.
#include <cmath>
#include <cstdint>

namespace gcnllr::wide_target {

struct Size {
    uint32_t width{}, height{};
    friend constexpr bool operator==(Size, Size) = default;
};

// round(base_w*scale*(aspect_w/aspect_h)/(base_w/base_h)) = round(base_h*scale*aspect_w/aspect_h),
// rounding halves up. A zero, invalid or not-wider aspect selects the base target.
constexpr Size target(uint32_t base_w, uint32_t base_h, uint32_t scale,
                      uint32_t aspect_w, uint32_t aspect_h, uint32_t max_dimension) noexcept {
    const Size base{base_w * scale, base_h * scale};
    if (!base_w || !base_h || !scale || !aspect_w || !aspect_h) return base;
    // Not wider than the logical frame: Off-identical target.
    if (uint64_t(aspect_w) * base_h <= uint64_t(aspect_h) * base_w) return base;
    const uint64_t height = uint64_t(base_h) * scale;
    uint64_t width = (2 * height * aspect_w + aspect_h) / (2 * uint64_t(aspect_h));
    if (max_dimension && width > max_dimension) width = max_dimension;
    if (width <= base.width) return base;
    return {uint32_t(width), uint32_t(height)};
}

constexpr bool wide(Size target, uint32_t base_w, uint32_t base_h, uint32_t scale) noexcept {
    return !(target == Size{base_w * scale, base_h * scale});
}

// Host columns [first,last) covered by logical columns [a,b). The renderer's
// existing integer mapping; exact multiples of the logical size reproduce
// the whole-number scaled rectangles unchanged.
struct Span {
    uint32_t first{}, last{};
    friend constexpr bool operator==(Span, Span) = default;
};
constexpr Span span(uint32_t a, uint32_t b, uint32_t logical, uint32_t host) noexcept {
    if (!logical) return {};
    return {uint32_t(uint64_t(a) * host / logical), uint32_t(uint64_t(b) * host / logical)};
}

// A logical EFB rectangle on the host target. Edges map independently, so
// adjacent rectangles tile without gaps; integer scales are unchanged.
struct Rect {
    int32_t x{}, y{}, width{}, height{};
    friend constexpr bool operator==(Rect, Rect) = default;
};
constexpr Rect host_rect(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                         uint32_t logical_w, uint32_t logical_h, uint32_t host_w, uint32_t host_h) noexcept {
    const auto columns = span(x, x + width, logical_w, host_w);
    const auto rows = span(y, y + height, logical_h, host_h);
    return {int32_t(columns.first), int32_t(rows.first), int32_t(columns.last - columns.first),
            int32_t(rows.last - rows.first)};
}

// The display copy keeps the guest's whole-number vertical scale and accepts
// any host width at least that scale times the logical width. Returns the
// vertical scale, or 0 for a target the display path cannot sample.
constexpr uint32_t display_scale(uint32_t host_w, uint32_t host_h, uint32_t logical_w, uint32_t logical_h) noexcept {
    if (!logical_w || !logical_h || !host_h || host_h % logical_h) return 0;
    const uint32_t scale = host_h / logical_h;
    return host_w >= logical_w * scale ? scale : 0;
}

// CPU reference of the display encoder's source footprint for one logical
// column: the host columns it averages (relative to `origin`). With
// host_w == logical_w*scale this is the original scale x scale box.
constexpr Span display_columns(uint32_t column, uint32_t logical_w, uint32_t host_w, uint32_t origin) noexcept {
    const auto s = span(column, column + 1, logical_w, host_w);
    return {s.first - origin, s.last - origin};
}

// The retained display (scanout, interpolation and capture source) for a
// VI image of width x height logical pixels: the band's host columns on a
// widescreen target, else the whole-number scaled size.
constexpr Size scanout_size(uint32_t width, uint32_t height, uint32_t scale, uint32_t host_width) noexcept {
    return {host_width ? host_width : width * scale, height * scale};
}

// Host texel an owned-texture view samples for logical texel `point` when
// the copy is not a whole-number multiple (texture_copy_view.inc
// source_texel): the same center the CPU copy encoder reads.
constexpr uint32_t copy_center(uint32_t point, uint32_t host, uint32_t logical) noexcept {
    return logical ? uint32_t((2 * uint64_t(point) + 1) * host / (2 * uint64_t(logical))) : 0;
}

// Aurora receives the target as a float aspect and computes
// lround(float(height) * aspect). Return the float that reproduces width
// exactly (the nearest float, nudged by an ulp when rounding requires it).
inline float aurora_aspect(Size size) noexcept {
    if (!size.width || !size.height) return 0.f;
    float aspect = float(size.width) / float(size.height);
    for (int i = 0; i < 4; i++) {
        const long produced = std::lround(float(size.height) * aspect);
        if (produced == long(size.width)) return aspect;
        aspect = std::nextafter(aspect, produced < long(size.width) ? 2.f * aspect : 0.f);
    }
    return aspect;
}

// Window drags change the presented aspect every pixel. A new EFB size is
// adopted only after the requested target has stayed the same for
// `settle` time units; the first sample is adopted at once. Presentation
// stays correct meanwhile: the previous target is stretched to the window.
// `now` is any monotonic clock (milliseconds in the renderer).
struct Settler {
    Size applied{}, candidate{};
    uint64_t since{};
    bool started{};
    // Returns true when `applied` changed.
    constexpr bool sample(Size requested, uint64_t now, uint64_t settle) noexcept {
        if (!started) {
            started = true;
            applied = candidate = requested;
            since = now;
            return true;
        }
        if (requested == applied) {
            candidate = requested;
            since = now;
            return false;
        }
        if (!(requested == candidate)) {
            candidate = requested;
            since = now;
        }
        if (now - since < settle) return false;
        applied = candidate;
        since = now;
        return true;
    }
};

} // namespace gcnllr::wide_target
