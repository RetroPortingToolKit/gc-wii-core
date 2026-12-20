// SPDX-License-Identifier: MIT
#include <gcnllr/hitch_ring.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
namespace {
std::array<GcnHitchEvent,GCN_HITCH_CAPACITY> events;
std::array<std::atomic<uint64_t>,GCN_HITCH_CAUSE_COUNT*GCN_HITCH_DETAIL_COUNT> counters{};
std::array<std::atomic<uint64_t>,GCN_HITCH_CAUSE_COUNT> span_ns{},span_count{};
std::atomic<uint64_t> field{},present{};
uint64_t written{};
std::mutex mutex;
constexpr const char* causes[]={"specialized_pipeline_wait","general_variant_wait",
    "compile_queue","compile","frame_slot_wait","staging_wait","copy_readback",
    "materialization","segment_submit","texture_decode","texture_upload","disc_io",
    // GCN_HITCH_HELD_FIELD records a dropped frame: a completed display copy
    // overwritten before any scanout showed it (the consumer defines it).
    "audio_throttle","cache_prune","dropped_frame","audio_underrun","fallback_draw",
    "async_queued","fallback_refusal","recording_lock","event_pump","surface_configure"};
constexpr const char* reasons[]={"ready","line","cull_all","logic","dst_alpha",
    "polygon_offset","texgen_normalize","post_matrix_index","normal_texgen",
    "bump_normal","high_uv","lighting_without_normal","no_fallback_scope",
    "z_texture","early_depth_alpha","array_endian","array_missing","draw_plan",
    "constants_unresolved","texgen_unsupported","index_payload","depth_form",
    "staging_capacity","overlay","specialized_unsupported",
    "plan_vcd_missing",
    "plan_projection",
    "plan_payload_missing",
    "plan_vcd_walk",
    "plan_stride",
    "plan_overrun",
    "plan_primitive",
    "plan_array_unresolved",
    "plan_array_bounds",
    "plan_genmode_cull",
    "plan_cull",
    "plan_empty_indices"};
static_assert(std::size(causes)==GCN_HITCH_CAUSE_COUNT);
static_assert(std::size(reasons)==GCN_FALLBACK_REASON_COUNT);
// Only these causes carry a GcnFallbackReason in their detail. Other details
// are cause-specific numbers and must not be labelled with a reason name.
constexpr bool refusal_detail(uint32_t cause) {
    return cause==GCN_HITCH_REFUSAL || cause==GCN_HITCH_PIPELINE_WAIT;
}
}
extern "C" uint64_t gcn_hitch_now_ns(void) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
extern "C" void gcn_hitch_reset(void) {
    std::lock_guard lock(mutex);written=0;field=0;present=0;
    for(auto& counter:counters)counter.store(0,std::memory_order_relaxed);
    for(auto& total:span_ns)total.store(0,std::memory_order_relaxed);
    for(auto& total:span_count)total.store(0,std::memory_order_relaxed);
}
extern "C" void gcn_hitch_context(uint64_t f,uint64_t p) {
    field.store(f,std::memory_order_relaxed);present.store(p,std::memory_order_relaxed);
}
extern "C" void gcn_hitch_record(uint32_t cause,uint32_t detail,uint64_t key,
                                  uint64_t begin,uint64_t end,uint64_t p) {
    if(cause>=GCN_HITCH_CAUSE_COUNT || end<begin)return;
    const uint64_t duration=end-begin;
    span_ns[cause].fetch_add(duration,std::memory_order_relaxed);
    span_count[cause].fetch_add(1,std::memory_order_relaxed);
    if(cause!=GCN_HITCH_PIPELINE_WAIT && cause!=GCN_HITCH_GENERAL_WAIT &&
       cause!=GCN_HITCH_COMPILE && cause!=GCN_HITCH_COMPILE_QUEUE &&
       cause!=GCN_HITCH_HELD_FIELD && cause!=GCN_HITCH_AUDIO_UNDERRUN && duration<1000000)return;
    const auto f=field.load(std::memory_order_relaxed);
    if(!p)p=present.load(std::memory_order_relaxed);
    std::lock_guard lock(mutex);
    const auto sequence=++written;
    events[(sequence-1)%events.size()]={sequence,f,p,begin,duration,key,cause,detail};
}
extern "C" void gcn_hitch_count(uint32_t cause,uint32_t detail,uint64_t amount) {
    if(cause<GCN_HITCH_CAUSE_COUNT && detail<GCN_HITCH_DETAIL_COUNT)
        counters[cause*GCN_HITCH_DETAIL_COUNT+detail].fetch_add(amount,std::memory_order_relaxed);
}
extern "C" uint64_t gcn_hitch_counter(uint32_t cause,uint32_t detail) {
    return cause<GCN_HITCH_CAUSE_COUNT && detail<GCN_HITCH_DETAIL_COUNT ?
        counters[cause*GCN_HITCH_DETAIL_COUNT+detail].load(std::memory_order_relaxed):0;
}
extern "C" uint32_t gcn_hitch_span_totals(uint64_t* duration_ns,uint64_t* spans,uint32_t capacity) {
    const uint32_t count=capacity<GCN_HITCH_CAUSE_COUNT ? capacity:GCN_HITCH_CAUSE_COUNT;
    for(uint32_t cause=0;cause<count;++cause) {
        if(duration_ns)duration_ns[cause]=span_ns[cause].load(std::memory_order_relaxed);
        if(spans)spans[cause]=span_count[cause].load(std::memory_order_relaxed);
    }
    return count;
}
extern "C" uint64_t gcn_hitch_written(void) {std::lock_guard lock(mutex);return written;}
extern "C" uint32_t gcn_hitch_read(uint64_t after,GcnHitchEvent* out,uint32_t capacity) {
    if(!out || !capacity)return 0;
    std::lock_guard lock(mutex);
    if(after>=written)return 0;
    const auto oldest=written>events.size()?written-events.size()+1:1;
    const auto first=after>=oldest?after+1:oldest;
    uint32_t count=0;
    for(auto i=first;i<=written && count<capacity;++i)out[count++]=events[(i-1)%events.size()];
    return count;
}
extern "C" const char* gcn_hitch_cause_name(uint32_t cause) {
    return cause<std::size(causes)?causes[cause]:"unknown";
}
extern "C" const char* gcn_fallback_reason_name(uint32_t detail) {
    return detail<std::size(reasons)?reasons[detail]:"unknown";
}
extern "C" int gcn_hitch_dump(FILE* file) {
    if(!file)return 0;
    std::lock_guard lock(mutex);
    const auto oldest=written>events.size()?written-events.size()+1:1;
    std::fprintf(file,"{\"version\":1,\"clock\":\"steady_ns\",\"capacity\":%u,\"written\":%llu,\"first_available\":%llu,\"events\":[",
        GCN_HITCH_CAPACITY,(unsigned long long)written,(unsigned long long)oldest);
    for(auto i=oldest;i<=written;++i) {
        const auto& e=events[(i-1)%events.size()];
        std::fprintf(file,"%s{\"sequence\":%llu,\"field\":%llu,\"present\":%llu,\"time_ns\":%llu,\"duration_ns\":%llu,\"cause\":\"%s\",\"key\":\"%016llx\",\"detail\":%u",
            i==oldest?"":",",(unsigned long long)e.sequence,(unsigned long long)e.field,
            (unsigned long long)e.present,(unsigned long long)e.time_ns,(unsigned long long)e.duration_ns,
            gcn_hitch_cause_name(e.cause),(unsigned long long)e.key,e.detail);
        if(refusal_detail(e.cause) && e.detail)
            std::fprintf(file,",\"reason\":\"%s\"",gcn_fallback_reason_name(e.detail));
        std::fputc('}',file);
    }
    std::fputs("],\"span_totals\":[",file);bool first=true;
    for(uint32_t cause=0;cause<GCN_HITCH_CAUSE_COUNT;++cause) {
        const auto spans=span_count[cause].load(std::memory_order_relaxed);if(!spans)continue;
        std::fprintf(file,"%s{\"cause\":\"%s\",\"spans\":%llu,\"duration_ns\":%llu}",first?"":",",
            gcn_hitch_cause_name(cause),(unsigned long long)spans,
            (unsigned long long)span_ns[cause].load(std::memory_order_relaxed));
        first=false;
    }
    std::fputs("],\"counters\":[",file);first=true;
    for(uint32_t cause=0;cause<GCN_HITCH_CAUSE_COUNT;++cause)
        for(uint32_t detail=0;detail<GCN_HITCH_DETAIL_COUNT;++detail) {
            const auto value=gcn_hitch_counter(cause,detail);if(!value)continue;
            std::fprintf(file,"%s{\"cause\":\"%s\",\"detail\":%u",first?"":",",gcn_hitch_cause_name(cause),detail);
            if(refusal_detail(cause))
                std::fprintf(file,",\"reason\":\"%s\"",gcn_fallback_reason_name(detail));
            else if(cause==GCN_HITCH_FALLBACK_DRAW)
                std::fprintf(file,",\"specialized\":\"%s\"",
                    detail==GCN_FALLBACK_SPECIALIZED_UNSUPPORTED?"unsupported":"available");
            std::fprintf(file,",\"count\":%llu}",(unsigned long long)value);first=false;
        }
    std::fputs("]}\n",file);return !std::ferror(file);
}
