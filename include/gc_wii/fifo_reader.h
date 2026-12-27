/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Extracted from gcnllr/src/recompcore/graphics.c (bacecdf).
 * Consume the live RAM ring on its machine owner. Every chunk has the
 * same breakpoint, pointer, watermark and IRQ boundaries on both machines.
 * The provider chooses the memory representation and renderer. A failed
 * ingest leaves the reader at that block. A failed post-commit hook is
 * terminal and must never cause a second ingest. */
#ifndef GC_WII_FIFO_READER_H
#define GC_WII_FIFO_READER_H
#include "cp/cp.h"
#include <string.h>
/* GC's public burst and the shared GP device publish bytes in RAM before
 * exposing the new write pointer or raising CP status/interrupts. The
 * owner handles address admission, journals and reservations first. Its
 * callback publishes dirty content and records this burst. Only a legacy
 * unbacked GP write may pass no destination. Reader timing is independent. */
static inline void gcn_cp_publish_gather(
        GcnCp* cp,u32* wptr,u32 at,const u32* base,const u32* end,
        u8* destination,const u8* source,void* user,
        void (*published)(void*,u32,const u8*,bool),u64* bursts) {
    if(destination)memcpy(destination,source,GCN_CP_GATHER_PIPE_SIZE);
    published(user,at,source,destination!=NULL);
    const u32 next=at==*end ? *base : at+GCN_CP_GATHER_PIPE_SIZE;
    *wptr=next;
    if(bursts)++*bursts;
    gcn_cp_gather_pipe_bursted(cp,next);
}

static inline bool gcn_cp_read_pending(const GcnCp* cp) {
    return cp->gp_read_enable && gcn_cp_fifo_rw_distance(cp)>=GCN_CP_GATHER_PIPE_SIZE &&
        !gcn_cp_at_breakpoint(cp);
}
static inline bool gcn_cp_consume_pending(GcnCp* cp,void* user,
                                          bool (*ingest)(void*,u32),
                                          bool (*committed)(void*)) {
    while(gcn_cp_read_pending(cp)) {
        if(!ingest(user,gcn_cp_fifo_read_pointer(cp)))return false;
        gcn_cp_gpu_consume_chunk(cp);
        if(committed && !committed(user))return false;
    }
    return true;
}
#endif
