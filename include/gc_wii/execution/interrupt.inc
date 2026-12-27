/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
/* The SDK exception stub saves the interrupted registers in the current
 * OSContext before it dispatches through the handler table. */
static void function_store_context(const DrNativeCpu* native,const CPUState* cpu,u8* context) {
    for(unsigned i=0;i<32;++i)
        dr_native_write_be(context+i*4u,4,i<14?native->gpr[i]:native->nonvolatile_gpr[i-14]);
    dr_native_write_be(context+0x80u,4,native->cr);
    dr_native_write_be(context+0x84u,4,native->lr);
    dr_native_write_be(context+0x88u,4,native->ctr);
    dr_native_write_be(context+0x8cu,4,native->xer);
    dr_native_write_be(context+0x198u,4,cpu->srr0);
    dr_native_write_be(context+0x19cu,4,cpu->srr1);
    dr_native_write_be(context+0x1a2u,2,dr_native_read_be(context+0x1a2u,2)|2u);
    for(unsigned i=1;i<8;++i)dr_native_write_be(context+0x1a4u+i*4u,4,native->gqr[i]);
}

/* A frame stays on its interrupted fiber even when an interrupt handler
 * enables nested IRQs or the scheduler switches to a different context. */
static void function_run_interrupt(DrNativeCpu* native,u32 pc,u32 context_address,
                                    u32 handler,u32 exception,bool floating_trap) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    GcnNativeInterruptFrame frame={.previous=m->function_interrupt,.pc=pc,.context=context_address};
    DrNativeFloat floating[sizeof(native->fpr)/sizeof(*native->fpr)];
    DrNativeFloat nonvolatile_floating[18];
    if(!floating_trap) {
        memcpy(floating,native->fpr,sizeof(floating));
        memcpy(nonvolatile_floating,native->nonvolatile_fpr,sizeof nonvolatile_floating);
    }
    const u32 fpscr=native->fpscr;
    m->function_interrupt=&frame;
    if(floating_trap)cpu->exception&=~PPC_EXC_FP_UNAVAILABLE;
    else cpu->exception=0;
    cpu->msr|=PPC_MSR_IR|PPC_MSR_DR;
    native->gpr[3]=exception;
    native->gpr[4]=context_address;
    native->gpr[5]=handler;
    DrNativeFrame* interrupted_frame=native->frame;
    native->frame=NULL; /* Host-installed handler arguments now own the bank. */
#if GC_WII_CHECKED_LEAF
    /* A declined instruction in this handler can shed its nested C
     * calls without discarding the interrupted activation. Save only on
     * this stack. An IRQ nested by the handler installs its own boundary.
     * No C++ guest guard spans this call or the recovery transfer. */
    jmp_buf retry;
    frame.sp=native->gpr[1];
    frame.retry=&retry;
    frame.owner=m->function_thread;
    frame.depth=native->depth;
    if(setjmp(retry)==0)
        dr_native_linked(native,pc,handler)(native,m->function_memory.base);
    else
        (void)function_run_native(m,cpu->pc);
    if(native->resume!=&frame || m->function_interrupt!=&frame)
        function_fallback(native,pc,native->lr&~3u,DR_NATIVE_MISS_TARGET);
#else
    dr_native_linked(native,pc,handler)(native,m->function_memory.base);
    if(native->resume!=&frame)function_unsupported(native,pc,handler);
#endif
    native->resume=NULL;
    if(native->resume_landed)native->resume_landed(native);
    m->function_interrupt=frame.previous;
#if GC_WII_CHECKED_LEAF
    if(m->function_thread && m->function_thread->interrupt==&frame)
        m->function_thread->interrupt=frame.previous;
#endif
    /* A lazy FPU handler installed the new owner's bank. Keep it. */
    if(!floating_trap) {
        const u8* owner=function_ram(m,0xd8u,4u);
        function_floating_interrupt_return(native,floating,nonvolatile_floating,fpscr,
            owner ? dr_native_read_be(owner,4) : 0u,context_address);
    }
    native->frame=interrupted_frame;
}
