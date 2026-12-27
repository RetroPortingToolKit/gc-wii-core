// SPDX-License-Identifier: MIT
#pragma once
#include <gcnllr/hitch_ring.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <stdexcept>
namespace gcnllr::hitch {
inline GcnHitchEmit sink{};
inline GcnHitchCount counter{};
inline thread_local uint32_t refusal=GCN_FALLBACK_READY;
inline thread_local bool refusal_counted{};
inline uint64_t now() noexcept {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline void emit(uint32_t cause,uint32_t detail,uint64_t key,uint64_t begin,
                 uint64_t end,uint64_t present=0) noexcept {
    if(sink)sink(cause,detail,key,begin,end,present);
}
inline void count(uint32_t cause,uint32_t detail=0,uint64_t amount=1) noexcept {
    if(counter)counter(cause,detail,amount);
}
template<class F> auto compile(uint32_t type,uint32_t priority,uint64_t key,F&& create) {
    const auto begin=now();auto result=create();
    emit(GCN_HITCH_COMPILE,type|(priority<<8),key,begin,now());
    if(!result)throw std::runtime_error("Driver returned an empty graphics pipeline");
    return result;
}
inline bool refuse(uint32_t reason) noexcept {
    refusal=reason;refusal_counted=true;count(GCN_HITCH_REFUSAL,reason);return false;
}
// The refusal belongs to the draw that set it: a later pipeline wait on this
// thread (another draw, a GXCore material) must not inherit its reason.
struct RefusalScope {
    RefusalScope() noexcept {refusal=GCN_FALLBACK_READY;refusal_counted=false;}
    ~RefusalScope() {refusal=GCN_FALLBACK_READY;refusal_counted=false;}
    RefusalScope(const RefusalScope&)=delete;
    RefusalScope& operator=(const RefusalScope&)=delete;
};
// Disjoint producer acquisition intervals. Nested GPU progress in a
// staging acquisition is already included in that acquisition.
inline std::atomic<uint64_t> frameSlotNs{}, stagingSlotNs{}, generatedLayers{};
struct Span {
    uint32_t cause,detail;uint64_t key,begin,present;
    explicit Span(uint32_t c,uint32_t d=0,uint64_t k=0,uint64_t p=0)
        :cause(c),detail(d),key(k),begin(now()),present(p){}
    // Every span reaches the sink: the ring keeps always-on per-cause totals
    // and applies its own event threshold (gcn_hitch_record).
    std::atomic<uint64_t>* elapsed=nullptr;
    ~Span(){
        const auto end=now();
        if(elapsed)elapsed->fetch_add(end-begin,std::memory_order_relaxed);
        emit(cause,detail,key,begin,end,present);
    }
};
}
