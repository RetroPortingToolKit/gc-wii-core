/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
typedef struct {
    DrNativeFloat nonvolatile[18];
    u32 fpscr;
    bool valid;
} GcnNativeFloatingState;

static void function_floating_save(GcnNativeFloatingState* state,const DrNativeCpu* native,u32 msr) {
    /* A thread saving with FP disabled does not own the physical FP bank. */
    state->valid=(msr&0x2000u)!=0;
    if(!state->valid)return;
    memcpy(state->nonvolatile,native->nonvolatile_fpr,sizeof(state->nonvolatile));
    state->fpscr=native->fpscr;
}

static void function_floating_restore(const GcnNativeFloatingState* state,DrNativeCpu* native,u32 msr) {
    /* With lazy FP disabled, the physical bank can still belong to another
     * thread. Preserve it for the interpreter's real FPU-owner trap. ABI 5
     * guards FP use after every resume; integer code can remain native. */
    if(!state->valid || !(msr&0x2000u))return;
    memcpy(native->nonvolatile_fpr,state->nonvolatile,sizeof(state->nonvolatile));
    native->fpscr=state->fpscr;
}

/* Return the bank captured when an interrupt was delivered. The handler can
 * switch threads before it returns here; another context may then own the
 * physical bank through the SDK's lazy FPU (__OSFPUContext). Writing the
 * snapshot over it would make that owner's next save store these values in
 * its OSContext. The interrupted context runs with FP disabled in that case
 * and reloads its own saved bank on its next FP-unavailable trap. */
static bool function_floating_interrupt_return(DrNativeCpu* native,const DrNativeFloat* fpr,
                                               const DrNativeFloat* nonvolatile,u32 fpscr,
                                               u32 owner,u32 context) {
    if(owner && owner!=context)return false;
    memcpy(native->fpr,fpr,sizeof(native->fpr));
    memcpy(native->nonvolatile_fpr,nonvolatile,sizeof(native->nonvolatile_fpr));
    native->fpscr=fpscr;
    return true;
}
