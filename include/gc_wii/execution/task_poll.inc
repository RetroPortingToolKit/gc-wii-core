/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Cooperative task list with a second, interrupt-protected pending list.
 * The title supplies the body identities and SDA layout of this pattern.
 * This is a whole-lap scheduler, never a replacement for a task call. */
typedef struct {
    u32 dispatcher,walker,disable,restore,kind,mode_offset,lock_offset;
    u64 dispatcher_hash,walker_hash,disable_hash,restore_hash;
} GcnTaskPoll;

static bool function_task_body(GcnNativeMachine* m,u32 pc,u32 size,u64 hash) {
    const DrNativeEntry* e=function_containing(dr_native_dol_entries,dr_native_dol_count,pc);
    return e && e->address==pc && e->size==size && e->digest==hash &&
           m->function_entries[(pc-GC_RAM_BASE)/4u]==e->run;
}

/* After each catalog refresh, including hook exclusions. An invalidation
 * before the next service forces a real side exit in function_check_code. */
static bool function_task_bound(GcnNativeMachine* m,const GcnTaskPoll* q) {
    return function_task_body(m,q->dispatcher,0x5cu,q->dispatcher_hash) &&
           function_task_body(m,q->walker,0xb8u,q->walker_hash) &&
           function_task_body(m,q->disable,0x14u,q->disable_hash) &&
           function_task_body(m,q->restore,0x24u,q->restore_hash);
}

/* No speculative readback. Reuse a resident page proof only for this
 * synchronous, read-only inspection between two services. */
static const u8* function_task_span(GcnNativeMachine* m,u32 address,u32 bytes,
                                    bool writing,u32 stack_page,u32* page) {
    const u32 current=address>>12;
    if((address&3u) || address-GC_RAM_BASE>=m->cpu->ram_size || current==stack_page)
        return NULL;
    const u8* data=dr_native_direct_span(&m->function_cpu,address,bytes,writing);
    if(!data || (*page!=current && !function_poll_readable(m,address)))return NULL;
    *page=current;
    return data;
}

static void function_task_poll(DrNativeCpu* n,u32 pc,const GcnTaskPoll* q) {
    GcnNativeMachine* m=n->host;
    const bool walking=pc==q->walker+0x28u;
    if(!walking && pc!=q->dispatcher+0x1cu)return;
    ++m->function_idle.task_checks;
    if(!m->task_bound || m->function_code_dirty || m->function_interrupt ||
       n->resume || !n->direct_stores || m->cpu->reserve_valid ||
       n->depth>=n->depth_limit-1u || n->work>=n->deadline ||
       n->deadline-n->work<=3u*47u || !(m->cpu->msr&PPC_MSR_RI) ||
       !(m->cpu->msr&PPC_MSR_EE) || !gcn_native_irq_quiet(&m->irqs,m->cpu))return;
    const u32 sda=n->gpr[13],sp=n->gpr[1]-(walking ? 0u : 0x20u);
    u32 page=UINT32_MAX;
    const u8* frame=function_task_span(m,sp,0x28u,true,UINT32_MAX,&page);
    if(!frame)return;
    if(walking) {
        /* The dispatcher alone may run a type-specific wait. Another
         * caller, altered return or nonzero pending-store value is live. */
        const u32 caller=q->dispatcher+0x24u;
        if(n->lr!=caller || n->nonvolatile_gpr[29-14]!=q->kind ||
           dr_native_read_be(frame+0x24,4)!=caller || dr_native_read_be(frame+0x1c,4))return;
    } else if(n->nonvolatile_gpr[31-14])return;
    const u32 stack_page=sp>>12;
    const u8* queue=function_task_span(m,sda-q->mode_offset,20,true,stack_page,&page);
    if(!queue || dr_native_read_be(queue+8,4) || dr_native_read_be(queue+16,4))return;
    const u8* run=function_task_span(m,sda-q->lock_offset,12,false,stack_page,&page);
    if(!run || dr_native_read_be(run,4) || dr_native_read_be(run+4,4) ||
       dr_native_read_be(run+8,4))return;
    const u8* low=function_task_span(m,GC_RAM_BASE+0xd4u,20,false,stack_page,&page);
    if(!low)return;
    const u32 thread=dr_native_read_be(low,4);
    if(!thread || thread!=dr_native_read_be(low+16,4) ||
       thread-GC_RAM_BASE>=m->cpu->ram_size)return;
    const u8* state=function_task_span(m,thread+0x2c8u,12,false,stack_page,&page);
    if(!state || dr_native_read_be(state,2)!=2u || dr_native_read_be(state+4,4) ||
       dr_native_read_be(state+8,4)>=32u)return;

    /* Sum the path actually taken, including the two MSR transitions.
     * Dispatcher 12, walker 22, disable 5 and restore-EE 8. The per-node
     * paths all include next, compare and the backedge. Reject cycles and
     * unproved shapes rather than assuming a bounded runnable workload. */
    u32 lap=47u;
    u32 at=dr_native_read_be(queue+12,4);
    bool found=!walking;
    for(unsigned i=0;at && i<128;++i) {
        const u8* node=function_task_span(m,at,0x12u,false,stack_page,&page);
        if(!node)return;
        if(at==n->gpr[4])found=true;
        if(dr_native_read_be(node+8,4)!=q->kind)lap+=7u;
        else if(node[0x11])lap+=10u;
        else if(queue[0] && dr_native_read_be(node+12,4))lap+=16u;
        else return; /* A callback is enabled. */
        at=dr_native_read_be(node+4,4);
    }
    if(at || !found)return;
    /* Both globals are already zero. Only the aliased frame spills
     * could change between laps. Excluding that whole page from all
     * read sets and leaving two real laps reproduces the complete
     * frame, live bank and interrupt phase before any observer. */
    const u64 room=(n->deadline-n->work-1u)/lap;
    if(room<=2u)return;
    const u64 advance=(room-2u)*lap;
    n->work+=advance;
    m->function_idle.skipped+=advance;
    m->function_idle.task_skipped+=advance;
}
