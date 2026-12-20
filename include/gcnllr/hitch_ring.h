/* SPDX-License-Identifier: MIT */
#ifndef GCNLLR_HITCH_RING_H
#define GCNLLR_HITCH_RING_H
#include <stdint.h>
#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum GcnHitchCause {
    GCN_HITCH_PIPELINE_WAIT, GCN_HITCH_GENERAL_WAIT,
    GCN_HITCH_COMPILE_QUEUE, GCN_HITCH_COMPILE,
    GCN_HITCH_FRAME_SLOT, GCN_HITCH_STAGING,
    GCN_HITCH_READBACK, GCN_HITCH_MATERIALIZE,
    GCN_HITCH_SEGMENT_SUBMIT, GCN_HITCH_TEXTURE_DECODE,
    GCN_HITCH_TEXTURE_UPLOAD, GCN_HITCH_DISC_IO,
    GCN_HITCH_AUDIO_THROTTLE, GCN_HITCH_CACHE_PRUNE,
    GCN_HITCH_HELD_FIELD, GCN_HITCH_AUDIO_UNDERRUN,
    GCN_HITCH_FALLBACK_DRAW, GCN_HITCH_ASYNC_QUEUED,
    GCN_HITCH_REFUSAL, GCN_HITCH_RECORDING_LOCK, GCN_HITCH_EVENT_PUMP,
    GCN_HITCH_SURFACE_CONFIGURE, GCN_HITCH_CAUSE_COUNT
} GcnHitchCause;
typedef enum GcnFallbackReason {
    GCN_FALLBACK_READY, GCN_FALLBACK_LINE, GCN_FALLBACK_CULL_ALL,
    GCN_FALLBACK_LOGIC, GCN_FALLBACK_DST_ALPHA, GCN_FALLBACK_POLYGON_OFFSET,
    GCN_FALLBACK_NORMALIZE, GCN_FALLBACK_POST_MATRIX_INDEX,
    GCN_FALLBACK_NORMAL_TEXGEN, GCN_FALLBACK_BUMP_NORMAL,
    GCN_FALLBACK_HIGH_UV, GCN_FALLBACK_LIGHTING_NORMAL,
    GCN_FALLBACK_NO_SCOPE, GCN_FALLBACK_Z_TEXTURE,
    GCN_FALLBACK_EARLY_DEPTH, GCN_FALLBACK_ARRAY_ENDIAN,
    GCN_FALLBACK_ARRAY_MISSING, GCN_FALLBACK_PLAN,
    GCN_FALLBACK_CONSTANTS, GCN_FALLBACK_TEXGEN,
    GCN_FALLBACK_INDICES, GCN_FALLBACK_DEPTH_FORM,
    GCN_FALLBACK_CAPACITY, GCN_FALLBACK_OVERLAY,
    GCN_FALLBACK_SPECIALIZED_UNSUPPORTED,
    GCN_FALLBACK_PLAN_VCD_MISSING,
    GCN_FALLBACK_PLAN_PROJECTION,
    GCN_FALLBACK_PLAN_PAYLOAD_MISSING,
    GCN_FALLBACK_PLAN_VCD_WALK,
    GCN_FALLBACK_PLAN_STRIDE,
    GCN_FALLBACK_PLAN_OVERRUN,
    GCN_FALLBACK_PLAN_PRIMITIVE,
    GCN_FALLBACK_PLAN_ARRAY_UNRESOLVED,
    GCN_FALLBACK_PLAN_ARRAY_BOUNDS,
    GCN_FALLBACK_PLAN_GENMODE_CULL,
    GCN_FALLBACK_PLAN_CULL,
    GCN_FALLBACK_PLAN_EMPTY_INDICES,
    GCN_FALLBACK_REASON_COUNT
} GcnFallbackReason;
typedef struct GcnHitchEvent {
    uint64_t sequence,field,present,time_ns,duration_ns,key;
    uint32_t cause,detail;
} GcnHitchEvent;
enum { GCN_HITCH_CAPACITY=65536, GCN_HITCH_DETAIL_COUNT=64 };
typedef void (*GcnHitchEmit)(uint32_t cause,uint32_t detail,uint64_t key,
                           uint64_t begin_ns,uint64_t end_ns,uint64_t present);
typedef void (*GcnHitchCount)(uint32_t cause,uint32_t detail,uint64_t amount);
uint64_t gcn_hitch_now_ns(void);
void gcn_hitch_reset(void);
void gcn_hitch_context(uint64_t field,uint64_t present);
void gcn_hitch_record(uint32_t cause,uint32_t detail,uint64_t key,
                      uint64_t begin_ns,uint64_t end_ns,uint64_t present);
void gcn_hitch_count(uint32_t cause,uint32_t detail,uint64_t amount);
uint64_t gcn_hitch_counter(uint32_t cause,uint32_t detail);
/* Always-on totals of every recorded span, before the event threshold:
 * duration sum (ns) and span count per cause, all threads. Copies at most
 * capacity causes; returns the number copied. */
uint32_t gcn_hitch_span_totals(uint64_t* duration_ns,uint64_t* spans,uint32_t capacity);
uint64_t gcn_hitch_written(void);
uint32_t gcn_hitch_read(uint64_t after,GcnHitchEvent* out,uint32_t capacity);
const char* gcn_hitch_cause_name(uint32_t cause);
const char* gcn_fallback_reason_name(uint32_t detail);
int gcn_hitch_dump(FILE* file);
/* Optional sink export; independent of the renderer/configuration ABI. Install
 * before start and clear only after stop has joined all graphics workers. */
void gcnllr_native_gx_set_hitch_sink(GcnHitchEmit emit,GcnHitchCount count);
#ifdef __cplusplus
}
#endif
#endif
