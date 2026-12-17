// SPDX-License-Identifier: MIT
#pragma once
// Always-on renderer work counters (Release too). Plain relaxed atomics,
// cumulative for the process; GcnllrNativeGxStatus carries them to the
// machine, which publishes per-field deltas in its frame-cost ring.
// Observation only: nothing here is consulted by rendering decisions.
#include <atomic>
#include <chrono>
#include <cstdint>
namespace gcnllr::gx_counters {
// Why a retail texture-cache lookup missed (texture object cache keyed by
// texObjId, validated by texDataVersion and, for palette textures, by the
// bound TLUT object and its data version).
enum TextureMiss : unsigned {
    MissNoIdentity,   // the object carries no cache identity (texObjId 0)
    MissNewObject,    // identity never cached (or evicted)
    MissNoHandle,     // entry without a texture
    MissTextureData,  // texture bytes changed (texDataVersion)
    MissTlutObject,   // a different TLUT object is bound (static: entry has a TLUT)
    MissTlutData,     // the bound TLUT's bytes changed (tlutDataVersion)
    MissKinds
};
struct Counters {
    std::atomic<uint64_t> palette_hits{}, palette_misses[MissKinds]{}, palette_uncached{};
    std::atomic<uint64_t> palette_conversions{}, palette_convert_ns{}, palette_create_ns{};
    std::atomic<uint64_t> static_hits{}, static_misses[MissKinds]{}, static_uncached{};
    std::atomic<uint64_t> static_creates{}, static_create_ns{};
    std::atomic<uint64_t> dynamic_palette_conversions{};
    std::atomic<uint64_t> upload_bytes{}, reinterpret_count{}, reinterpret_ns{};
    // Eager EFB texture copy (read_efb_copy): segment submit, GPU readback
    // wait and CPU encode into the guest tile layout.
    std::atomic<uint64_t> copy_segment_ns{}, copy_wait_ns{}, copy_encode_ns{};
};
inline Counters counters{};
inline uint64_t now_ns() noexcept {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline void add(std::atomic<uint64_t>& counter, uint64_t amount=1) noexcept {
    counter.fetch_add(amount,std::memory_order_relaxed);
}
inline uint64_t get(const std::atomic<uint64_t>& counter) noexcept {
    return counter.load(std::memory_order_relaxed);
}
}
