/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
/* The SDK installs one exception stub at every vector and patches only its
 * exception number. Accept the FP-unavailable copy as the verified
 * external/decrementer stub with exception number 7 and nothing else changed. */
static bool function_verify_fp_vector(GcnNativeMachine* m) {
    if(m->function_vectors&FUNCTION_CHECKED_FP)return true;
    if(!(function_sdk_vector(m,FUNCTION_EXTERNAL_VECTOR,4u) &&
         function_sdk_vector(m,FUNCTION_DECREMENTER_VECTOR,8u)) &&
       (!function_code_matches(m,FUNCTION_EXTERNAL_VECTOR,FUNCTION_OS_VECTOR_SIZE,0x7f41ec1c0454b407ull) ||
        !function_code_matches(m,FUNCTION_DECREMENTER_VECTOR,FUNCTION_OS_VECTOR_SIZE,0x50dd2883afdb9ef3ull)))
        return false;
    const u8* external=function_ram(m,FUNCTION_EXTERNAL_VECTOR,FUNCTION_OS_VECTOR_SIZE);
    const u8* decrementer=function_ram(m,FUNCTION_DECREMENTER_VECTOR,FUNCTION_OS_VECTOR_SIZE);
    const u8* floating=function_ram(m,FUNCTION_FP_VECTOR,FUNCTION_OS_VECTOR_SIZE);
    if(!external || !decrementer || !floating)return false;
    unsigned numbers=0;
    for(u32 i=0;i<FUNCTION_OS_VECTOR_SIZE;i+=4u) {
        const u32 a=dr_native_read_be(external+i,4),d=dr_native_read_be(decrementer+i,4);
        const u32 f=dr_native_read_be(floating+i,4);
        if(a==d) {
            if(f!=a)return false;
            continue;
        }
        if((a&0xffff0000u)!=(d&0xffff0000u) || (a&0xffffu)!=4u || (d&0xffffu)!=8u ||
           f!=((a&0xffff0000u)|FUNCTION_FP_EXCEPTION))return false;
        ++numbers;
    }
    if(numbers!=1u)return false;
    m->function_vectors|=FUNCTION_CHECKED_FP;
    return true;
}

/* Deliver the guest's lazy FP-unavailable exception natively. The SDK
 * handler switches the FPU owner and returns to the faulting instruction,
 * which the generated body then executes with FP enabled. Any precondition
 * that does not hold leaves the CPU unchanged and the body continues on the
 * interpreter, which takes the same trap. */
#define GC_WII_TAKEN_FP_TRAP 1
static bool function_deliver_fp(DrNativeCpu* native,u32 pc,bool taken) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    /* A checked instruction may already have saved its fault PC and MSR.
     * Never enter the vector twice or replace the saved fault context. */
    if(taken && (cpu->exception!=PPC_EXC_FP_UNAVAILABLE || cpu->pc!=FUNCTION_FP_VECTOR ||
                 cpu->srr0!=pc || (pc&3u) || (cpu->srr1&0x2000u)))return false;
    if(native->resume || !((taken?cpu->srr1:cpu->msr)&PPC_MSR_RI) ||
       !function_verify_fp_vector(m))return false;
    const u8* low=function_ram(m,0xc0u,0x18u);
    const u8* slot=function_ram(m,0x3000u+FUNCTION_FP_EXCEPTION*4u,4u);
    if(!low || !slot)return false;
    const u32 physical=dr_native_read_be(low,4);
    const u32 context_address=dr_native_read_be(low+0x14u,4);
    const u32 handler=dr_native_read_be(slot,4);
    u32 interior;
    if(!physical || context_address!=(physical|GC_RAM_BASE)
#if GC_WII_EXTENDED_CONTEXTS
       || !function_valid_context(m,context_address)
#endif
       || !function_native_at(m,handler,&interior) || interior)return false;
    u8* context=function_ram(m,physical,FUNCTION_OS_CONTEXT_SIZE);
    if(!context)return false;
    const u32 old_pc=cpu->pc,old_msr=cpu->msr,old_srr0=cpu->srr0,old_srr1=cpu->srr1,old_exception=cpu->exception;
    if(!taken)ppc_take_exception(cpu,PPC_EXC_FP_UNAVAILABLE,FUNCTION_FP_VECTOR,pc,0);
    if(cpu->pc!=FUNCTION_FP_VECTOR || !image_writing(m,physical,FUNCTION_OS_CONTEXT_SIZE) ||
       !dma_memory_written(m,physical,FUNCTION_OS_CONTEXT_SIZE)) {
        cpu->pc=old_pc;cpu->msr=old_msr;cpu->srr0=old_srr0;cpu->srr1=old_srr1;cpu->exception=old_exception;
        return false;
    }
    function_store_context(native,cpu,context);
    ++m->function_fp_deliveries;
    GCN_DEV(dev_exception(m,GCN_EXCEPTION_NATIVE_DELIVERY,FUNCTION_FP_VECTOR,native->gpr[1],native->gpr[3],native->lr));
    function_run_interrupt(native,pc,context_address,handler,FUNCTION_FP_EXCEPTION,true);
    return true;
}

static bool function_fp_unavailable(DrNativeCpu* native,u32 pc) {
    return function_deliver_fp(native,pc,false);
}

static void function_dispatch_vector(DrNativeCpu* native,u32 pc,bool external) {
    GcnNativeMachine* m=native->host;
    CPUState* cpu=m->cpu;
    const u32 vector=external ? FUNCTION_EXTERNAL_VECTOR : FUNCTION_DECREMENTER_VECTOR;
    if(cpu->pc!=vector || !(cpu->srr1&PPC_MSR_RI)) {
        GCN_DEV(dev_exception(m,GCN_EXCEPTION_RI_FALLBACK,cpu->pc,native->gpr[1],native->gpr[3],native->lr));
        function_fallback(native,pc,cpu->pc,DR_NATIVE_MISS_TARGET);
    }
    function_verify_vector(native,pc,vector,FUNCTION_OS_VECTOR_SIZE,
        external ? 0x7f41ec1c0454b407ull : 0x50dd2883afdb9ef3ull,
        external ? FUNCTION_CHECKED_EXTERNAL : FUNCTION_CHECKED_DECREMENTER);

    /* The installed SDK vectors dispatch the current OSContext through the
     * handler table. Capture the observable register bank and enter the
     * compiled handler directly on the suspended native call stack. */
    const u32 exception=external ? 4u : 8u;
    const u8* low=function_ram(m,0xc0u,0x18u);
    const u8* slot=function_ram(m,0x3000u+exception*4u,4u);
    if(!low || !slot)function_fallback(native,pc,vector,DR_NATIVE_MISS_TARGET);
    const u32 physical=dr_native_read_be(low,4);
    const u32 context_address=dr_native_read_be(low+0x14u,4);
    const u32 handler=dr_native_read_be(slot,4);
    if(!physical || context_address!=(physical|GC_RAM_BASE)
#if GC_WII_EXTENDED_CONTEXTS
       || !function_valid_context(m,context_address)
#endif
       )
        function_fallback(native,pc,vector,DR_NATIVE_MISS_TARGET);
#if GC_WII_CHECKED_LEAF
    /* A handler has no normal LR contract. An unbound handler must use
     * the original vector, before publishing any SDK context stores. */
    u32 interior;
    if(!function_native_at(m,handler,&interior) || interior)
        function_fallback(native,pc,vector,DR_NATIVE_MISS_TARGET);
#endif
    u8* context=function_ram(m,physical,FUNCTION_OS_CONTEXT_SIZE);
    if(!context || !image_writing(m,physical,FUNCTION_OS_CONTEXT_SIZE) ||
       !dma_memory_written(m,physical,FUNCTION_OS_CONTEXT_SIZE))
        function_fallback(native,pc,vector,DR_NATIVE_MISS_TARGET);
    function_store_context(native,cpu,context);

    GCN_DEV(dev_exception(m,GCN_EXCEPTION_NATIVE_DELIVERY,vector,native->gpr[1],native->gpr[3],native->lr));
    function_run_interrupt(native,pc,context_address,handler,exception,false);
}
