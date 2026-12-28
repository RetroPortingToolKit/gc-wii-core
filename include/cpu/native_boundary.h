/* SPDX-License-Identifier: MIT */
#ifndef GCNLLR_NATIVE_BOUNDARY_H
#define GCNLLR_NATIVE_BOUNDARY_H
#include "cpu/cpu.h"

/* Read-only bindings to the owning machine's live latches. Bind after machine
 * initialization, and bind again if their owner is replaced. No flags here
 * acknowledge interrupts, suppress observations or manufacture a quiet CPU. */
typedef struct {
    const u32 *pi_cause,*pi_mask;
    const bool* decrementer_pending;
    const int *cosim,*checkpoint_armed,*checkpoint_field,*checkpoint_gpr,*checkpoint_lr;
    bool bound;
} GcnNativeBoundary;
bool gcn_native_boundary_bind(GcnNativeBoundary*);
bool gcn_pi_native_boundary(GcnNativeBoundary*);
const bool* ppc_native_decrementer_pending(void);
void ppc_restore_decrementer(bool pending);
/* One checked dispatch on the current machine thread. A successful RFI
 * ends its block. Unbind before any transfer to another execution stack. */
void gcn_native_watch_rfi(CPUState* cpu,u32* site);

/* Hosts with their own control and watchpoint boundary can bind the
 * interrupt latches alone. Never substitute those for debug admission. */
static inline bool gcn_native_irq_quiet(const GcnNativeBoundary* b,const CPUState* cpu) {
    return b->bound && !cpu->exception && !cpu->halted &&
        (!(cpu->msr&0x8000u) || (!*b->decrementer_pending &&
         (__atomic_load_n(b->pi_cause,__ATOMIC_ACQUIRE)&*b->pi_mask)==0));
}

static inline bool gcn_native_boundary_quiet(const GcnNativeBoundary* b,const CPUState* cpu) {
    if (!b->bound || cpu->exception || cpu->halted || *b->cosim) return false;
    if (*b->checkpoint_armed &&
        (!*b->checkpoint_field || *b->checkpoint_gpr || *b->checkpoint_lr)) return false;
    return gcn_native_irq_quiet(b,cpu);
}
#endif
