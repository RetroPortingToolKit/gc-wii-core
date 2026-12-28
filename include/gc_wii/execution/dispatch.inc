/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
static void function_resume_landed(DrNativeCpu* native) {
    GcnNativeMachine* m=native->host;
    m->function_resume_ticks+=gcn_frame_now()-m->function_resume_started;
    ++m->function_resume_samples;
    native->resume_landed=NULL;
}

static void function_resume(GcnNativeMachine* m,void* continuation,GcnNativeResumeEvent event) {
    DrNativeCpu* native=&m->function_cpu;
    if(!continuation || native->resume)function_fallback(native,m->cpu->pc,m->cpu->pc,DR_NATIVE_MISS_TARGET);
    ++m->function_resume_events[event];
    if((++m->function_resume_serial&63u)==0) {
        m->function_resume_started=gcn_frame_now();
        native->resume_landed=function_resume_landed;
    }
    native->resume=continuation;
}

/* Call-return continuation points. A set bit names a MEM1 word after a guest
 * call in a catalog body; whether it may be entered is decided by the
 * containing body's live, verified entry. */
static void function_points_mark(GcnNativeMachine* m,const DrNativeContinuations* set,u32 bias,bool on) {
    if(!m->function_points || !set)return;
    for(size_t i=0;i<set->count;++i) {
        const u32 offset=set->points[i]+bias-GC_RAM_BASE;
        if((offset&3u) || offset>=m->cpu->ram_size)continue;
        u32* word=&m->function_points[offset>>7];
        const u32 bit=1u<<((offset>>2)&31u);
        *word=on ? *word|bit : *word&~bit;
    }
}

static bool function_has_point(const DrNativeContinuations* set,u32 canonical) {
    size_t low=0,high=set->count;
    while(low<high) {
        const size_t mid=low+(high-low)/2u;
        if(set->points[mid]<canonical)low=mid+1u;else high=mid;
    }
    return low<set->count && set->points[low]==canonical;
}

static const DrNativeEntry* function_containing(const DrNativeEntry* entries,size_t count,u32 address) {
    size_t low=0,high=count;
    while(low<high) {
        const size_t mid=low+(high-low)/2u;
        if(entries[mid].address<=address)low=mid+1u;else high=mid;
    }
    if(!low)return NULL;
    const DrNativeEntry* entry=entries+low-1u;
    return address-entry->address<entry->size ? entry : NULL;
}

/* The native body for a guest PC: a verified entry, or the continuation of a
 * verified body at one of its call-return points (*continue_pc nonzero). */
static DrNativeFunction function_native_at(GcnNativeMachine* m,u32 pc,u32* continue_pc) {
    if(continue_pc)*continue_pc=0;
    const u32 offset=(pc&~0x40000000u)-GC_RAM_BASE;
    if(!m->function_entries || (offset&3u) || offset>=m->cpu->ram_size)return NULL;
    if(m->function_entries[offset/4u])return m->function_entries[offset/4u];
#ifdef GC_WII_TRY_MODULE
    const DrNativeFunction module=GC_WII_TRY_MODULE(m,offset+GC_RAM_BASE);
    if(module)return module;
#endif
    if(!m->function_points || !(m->function_points[offset>>7]&(1u<<((offset>>2)&31u))))return NULL;
    const u32 address=offset+GC_RAM_BASE;
    const DrNativeEntry* entry=function_containing(dr_native_dol_entries,dr_native_dol_count,address);
    if(entry) {
        if(!m->function_entries[(entry->address-GC_RAM_BASE)/4u] || !entry->continuations ||
           !entry->continuations->run || !function_has_point(entry->continuations,address))return NULL;
        if(continue_pc)*continue_pc=address;
        return entry->continuations->run;
    }
    for(size_t i=0;i<dr_native_rel_code_count;++i) {
        const DrNativeRelCode* code=dr_native_rel_codes[i];
        const u32 bias=code->bias ? *code->bias : 0u;
        if(!bias || address-(code->canonical+bias)>=code->size)continue;
        const u32 canonical=address-bias;
        entry=function_containing(code->entries,code->entry_count,canonical);
        if(!entry || m->function_entries[(entry->address+bias-GC_RAM_BASE)/4u]!=entry->run ||
           !entry->continuations || !entry->continuations->run ||
           !function_has_point(entry->continuations,canonical))return NULL;
        if(continue_pc)*continue_pc=address; /* the body maps its live PC to canonical */
        return entry->continuations->run;
    }
    return NULL;
}

/* Run native code from `pc` until a return target has no native body. A
 * return into a call-return point of a verified body continues natively
 * there, so a caller left by an earlier miss, restart or interpreted stretch
 * is native again from the call that returns into it. */
static u32 function_run_native(GcnNativeMachine* m,u32 pc) {
    DrNativeCpu* native=&m->function_cpu;
    for(;;) {
        if(m->function_code_dirty) {
            /* As at a function entry: drop every suspended stack once. */
            function_refresh_entries(m);
            function_fallback(native,pc,pc,DR_NATIVE_MISS_CODE);
        }
        u32 start;
        const DrNativeFunction run=function_native_at(m,pc,&start);
#if GC_WII_CHECKED_LEAF
        if(!run || m->function_force_page) {
            m->function_force_page=false;
            pc=function_checked_step(m,pc);
            if(native->resume) {
                if(native->resume==m->function_interrupt)return pc;
                function_fallback(native,pc,pc,DR_NATIVE_MISS_TARGET);
            }
            continue;
        }
#else
        if(!run)return pc;
#endif
        if(start)++m->function_continuations;
        ++m->native_dispatches;
        native->continue_pc=start;
        run(native,m->function_memory.base);
#if GC_WII_CHECKED_LEAF
        if(native->resume && native->resume==m->function_interrupt)return pc;
#endif
        if(native->resume)function_unsupported(native,pc,0);
        pc=native->lr&~3u;
    }
}

#include "gc_wii/execution/floating.inc"
#include "gc_wii/execution/threads.inc"

/* Called only after rfi has installed the destination bank. Returning to
 * our interrupted site also requires that the SDK restored its context.
 * Otherwise the bound loader can transfer control to another fiber. */
static bool function_return_context(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;
    if(m->function_interrupt && m->cpu->pc==m->function_interrupt->pc &&
       function_context_address(m)==m->function_interrupt->context) {
#if GC_WII_CHECKED_LEAF
        if(m->function_interrupt->sp!=native->gpr[1]) {
            ++m->rejected_tokens;
            function_restart(native,pc,m->cpu->pc);
        }
#endif
        function_resume(m,m->function_interrupt,GCN_RESUME_RFI_INTERRUPT);
        return true;
    }
    if(pc==dr_native_thread_load_rfi && (m->function_thread || m->function_interrupt)) {
        function_thread_switch(native,pc);
        return true;
    }
    return false;
}
