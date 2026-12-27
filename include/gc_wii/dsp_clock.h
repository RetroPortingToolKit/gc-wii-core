/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Extracted from gcnllr/src/native_audio/audio.c (bacecdf).
 * A CPU budget and a scheduled DSP update are different things. Both
 * consoles clock one DSP cycle per six CPU cycles. Consume whole idle
 * cycles now so a future mailbox cannot inherit an earlier budget.
 * The engine contract keeps the firmware provider permanently pending.
 * Machine-specific DMA, AI, mailbox and interrupt ordering stays outside. */
#ifndef GC_WII_DSP_CLOCK_H
#define GC_WII_DSP_CLOCK_H
#include "gcnllr/native_dsp.h"
static inline bool gcn_dsp_flush_budget(GcnDspEngine* engine,uint64_t* owed,
                                        bool* pending,uint64_t* budget_total,
                                        uint64_t* updates) {
    uint64_t budget=*owed/6u;
    *budget_total+=budget;
    *owed%=6u;
    while(budget && *pending) {
        const uint32_t slice=budget>UINT32_MAX ? UINT32_MAX:(uint32_t)budget;
        if(!gcn_dsp_engine_run(engine,slice))return false;
        ++*updates;budget-=slice;
        *pending=gcn_dsp_engine_update_pending(engine);
    }
    return true;
}
#endif
