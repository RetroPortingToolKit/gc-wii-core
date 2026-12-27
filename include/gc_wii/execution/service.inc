/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
/* Native work stays in one coordinate across calls and fibers. Advancing
 * an idle device's time does not advance work. A new horizon starts after
 * any native work the service itself ran. */
static u64 function_deadline_after(DrNativeCpu* native,u64 remaining) {
    const u64 distance=remaining<=(u64)INT64_MAX ? remaining : (u64)INT64_MAX;
    if(distance>UINT64_MAX-native->work) {
        GcnNativeMachine* m=native->host;
        function_unsupported(native,m->cpu->pc,0);
    }
    return native->work+distance;
}

static void function_service_owned(DrNativeCpu* native,u32 pc,bool catalog_frame) {
    GcnNativeMachine* m=native->host;
    GCN_DEV(++m->dev_function_services);
    ++m->function_services;++m->function_service_serial;
    m->cpu->pc=pc;
    function_clock_commit(m,NATIVE_TIME_SERVICE);
    function_poll_host(native,pc);
    /* A checked leaf may deliberately run a page excluded from the
     * function catalog. A real publication still retires all stacks. */
    if(catalog_frame || m->function_code_dirty)function_check_code(native,pc);
    const u64 next=machine_device_deadline(m);
    native->deadline=function_deadline_after(native,next);
}

static void function_service(DrNativeCpu* native, u32 pc) {
    function_service_owned(native,pc,true);
}

/* Skip whole iterations only for a proven, read-only MEM1 poll:
 * lwz rD,d(rA) / cmplwi or cmpwi rD,0 / beq -8. The branch already
 * took the loop edge. Revalidate the instructions and live word after
 * each service (including interrupts and mod writes). The generated body
 * performs the final load, comparison and deadline-crossing branch. */
static void function_poll_wait(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;
    if(native->resume || native->deadline<=native->work ||
       native->deadline-native->work<=3 || (pc&3))return;
    // A speculative poll must never materialize producer data or bypass
    // an observed byte, an alias override or a device callback.
    const u8* code=dr_native_mem1_read_span(native,pc,12);
    if(!code)return;
#if GC_WII_CHECKED_LEAF
    /* A generated interior PC need not read the original instructions.
     * Do not fault in a resident host page just to recognize a wait,
     * including an unrelated neighbor of the final instruction. */
    if((pc&4095u)>4096u-12u || !function_poll_readable(m,pc))return;
#endif
    const u32 load=dr_native_read_be(code,4),cmp=dr_native_read_be(code+4,4);
    const u32 rd=(load>>21)&31u,ra=(load>>16)&31u;
    if((load>>26)!=32 || !ra || ra==rd ||
       (cmp&~0x04000000u)!=(0x28000000u|(rd<<16)) ||
       dr_native_read_be(code+8,4)!=0x4182fff8u)return;
    const u32 base=ra<14 ? native->gpr[ra] : native->nonvolatile_gpr[ra-14];
    const u32 address=base+(u32)(int16_t)load;
    if(address&3u)return;
    const u8* word=dr_native_mem1_read_span(native,address,4);
#if GC_WII_CHECKED_LEAF
    if(!word || !function_poll_readable(m,address))return;
#endif
    if(!word || dr_native_read_be(word,4)!=0)return;
    const u64 skip=(native->deadline-native->work-1)/3*3;
    native->work+=skip;
    m->function_idle.skipped+=skip;
}

static void function_limit_deadline_from(GcnNativeMachine* m,DrNativeCpu* native,u64 committed) {
    if(committed>=native->deadline)return;
    const u64 event=machine_device_deadline(m);
    if(event<native->deadline-committed)native->deadline=committed+event;
}
static inline void function_limit_deadline(GcnNativeMachine* m,DrNativeCpu* native) {
    function_limit_deadline_from(m,native,native->work);
}
