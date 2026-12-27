/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
typedef struct GcnNativeThread {
    struct GcnNativeThread* next;
    GcnNativeMachine* machine;
    GcnNativeFiber* fiber;
    GcnNativeInterruptFrame* interrupt;
    uintptr_t saved_interrupt;
    u32 context, resume_pc;
#if GC_WII_CHECKED_LEAF
    u32 resume_sp;
#endif
    void* saved;
    DrNativeFrame* frame;
#if DR_NATIVE_GUARDED_ADDRESSES
    unsigned depth;
#endif
    GcnNativeFloatingState floating;
    jmp_buf exit;
    jmp_buf restart;
} GcnNativeThread;

static _Noreturn void function_leave(GcnNativeMachine* m) {
    GcnNativeThread* current=m->function_thread;
    if(m->function_fallback_requested && current && current!=m->function_root) {
        /* Return on the root fiber before unwinding its C stack. The guest's
         * full architectural state has already been published for interpretation. */
        m->function_thread=m->function_root;
        (void)gcn_native_fiber_switch_to(m->function_fibers,m->function_root->fiber);
        /* The portable thread backend wakes suspended fibers during close. */
        longjmp(current->exit,1);
    }
    if(current && current!=m->function_root)longjmp(current->exit,1);
    longjmp(m->function_exit,1);
}

static GcnNativeThread* function_root_thread(GcnNativeMachine* m,u32 context) {
    if(m->function_root)return m->function_root;
    GcnNativeThread* root=calloc(1,sizeof(*root));
    if(!root)return NULL;
    GcnNativeFibers* fibers=gcn_native_fibers_open();
    if(!fibers) {
        free(root);
        return NULL;
    }
    root->machine=m;
    root->fiber=gcn_native_fibers_root(fibers);
    root->context=context;
    m->function_fibers=fibers;
    m->function_root=m->function_thread=m->function_threads=root;
    return root;
}

/* Sample the original SDK save's caller and its parent. The generated ABI
 * publishes the guest stack pointer at this call boundary. The guest's own
 * frame links supply return PCs even though execution is on the host stack. */
static void function_sample_thread_save(GcnNativeMachine* m,u32 sp) {
    const u8* frame=function_ram(m,sp-0x80000000u,4);
    if(!frame)return;
    const u32 caller_sp=dr_native_read_be(frame,4);
    if(caller_sp<=sp)return;
    const u8* caller_frame=function_ram(m,caller_sp-0x80000000u,8);
    if(!caller_frame)return;
    const u32 caller=dr_native_read_be(caller_frame+4,4);
    const u32 parent_sp=dr_native_read_be(caller_frame,4);
    const u8* parent_frame=parent_sp>caller_sp
        ? function_ram(m,parent_sp-0x80000000u,8) : NULL;
    const u32 parent=parent_frame ? dr_native_read_be(parent_frame+4,4) : 0u;
    for(unsigned i=0;i<sizeof(m->function_save_callers)/sizeof(m->function_save_callers[0]);i++) {
        if(m->function_save_callers[i].samples &&
           (m->function_save_callers[i].caller!=caller || m->function_save_callers[i].parent!=parent))
            continue;
        m->function_save_callers[i].caller=caller;
        m->function_save_callers[i].parent=parent;
        ++m->function_save_callers[i].samples;
        break;
    }
}

static void function_thread_save(DrNativeCpu* native,u32 context,u32 resume_pc,
                                 void* continuation,const u32* registers) {
    GcnNativeMachine* m=native->host;
#if GC_WII_EXTENDED_CONTEXTS
    if(!function_valid_context(m,context) || !function_saving_thread(m,context))
        function_unsupported(native,resume_pc,context);
#endif
    if(!m->function_thread && !function_root_thread(m,context))
        function_unsupported(native,resume_pc,context);
    GcnNativeThread* thread=m->function_thread;
    const u32 offset=context-0x80000000u;
#if GC_WII_EXTENDED_CONTEXTS
    if(thread->context!=context || thread->saved)
#else
    if(offset>=m->cpu->ram_size || thread->context!=context || thread->saved)
#endif
        function_unsupported(native,resume_pc,context);
    /* The original SDK serialized the current context using guest registers.
     * The native caller owns its nonvolatile registers as C locals. */
    u8 high[18*4u];
    for(unsigned i=14;i<32;++i)dr_native_write_be(high+(i-14u)*4u,4,registers[i]);
    if(!host_write_ram(m,offset+14u*4u,high,sizeof(high)))
        function_unsupported(native,resume_pc,context);
    thread->resume_pc=resume_pc;
#if GC_WII_CHECKED_LEAF
    thread->resume_sp=registers[1];
#endif
    thread->saved=continuation;
    thread->saved_interrupt=(uintptr_t)m->function_interrupt;
    function_floating_save(&thread->floating,native,m->cpu->msr);
    if((++m->function_resume_events[GCN_RESUME_THREAD_SAVE]&4095u)==0)
        function_sample_thread_save(m,registers[1]);
}

static void function_threads_reap(GcnNativeMachine* m) {
    GcnNativeThread* retired=m->function_retired;
    if(!retired)return;
    if(!gcn_native_fiber_discard(m->function_fibers,retired->fiber))
        function_fallback(&m->function_cpu,m->cpu->pc,m->cpu->pc,DR_NATIVE_MISS_TARGET);
    GcnNativeThread** entry=&m->function_threads;
    while(*entry!=retired)entry=&(*entry)->next;
    *entry=retired->next;
    free(retired);
    m->function_retired=NULL;
}

#if GC_WII_CHECKED_LEAF
/* A checkpoint is reachable only while the innermost handler is still
 * active on this very fiber. Before the first thread is registered, only
 * the original stack may have acquired the root handle. A saved token
 * created in this handler would point into the calls we are about to shed;
 * let the ordinary whole-fiber restart discard it in that case. */
static void function_retry_interrupt(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;
    const GcnNativeInterruptFrame* irq=m->function_interrupt;
    if(!irq || native->resume || !irq->retry)return;
    const GcnNativeThread* active=m->function_thread;
    if(active!=(irq->owner ? irq->owner : m->function_root))return;
    if(active && (active->fiber!=gcn_native_fibers_current(m->function_fibers) ||
       (active->saved && active->saved_interrupt==(uintptr_t)irq)))return;
    ++m->interrupt_retries;
    native->depth=irq->depth;
    native->frame=NULL;
    native->continue_pc=native->unretired=0;
    m->cpu->pc=pc;
    longjmp(*irq->retry,1);
}
#endif

/* The guest moved the current thread to `pc` with no suspended native frame
 * there. Its C frames on this fiber are stale: run native code again from
 * the fiber's base at `pc`, or interpret when `pc` has no native body. */
static _Noreturn void function_restart(DrNativeCpu* native,u32 site,u32 pc) {
    GcnNativeMachine* m=native->host;
#if !GC_WII_CHECKED_LEAF
    if(!function_native_at(m,pc,NULL))function_fallback(native,site,pc,DR_NATIVE_MISS_TARGET);
#endif
    GcnNativeThread* current=m->function_thread;
    if(current) {
        current->saved=NULL;
        current->saved_interrupt=0;
        current->interrupt=NULL;
    }
    /* Interrupt frames of this thread lived on the discarded C frames. */
    m->function_interrupt=NULL;
#if DR_NATIVE_GUARDED_ADDRESSES
    native->depth=0;
#endif
    native->frame=NULL;native->resume=NULL;
    native->continue_pc=0;native->unretired=0;
    m->cpu->pc=pc;
    if(++m->function_restarts<=32)
        fprintf(stderr,"[system-function-native] native restart site=%08X pc=%08X\n",site,pc);
    longjmp(current && current!=m->function_root ? current->restart : m->function_restart,1);
}

static void function_thread_entry(void* user) {
    GcnNativeThread* thread=user;
    GcnNativeMachine* m=thread->machine;
    DrNativeCpu* native=&m->function_cpu;
    if(setjmp(thread->exit)!=0)return;
    function_threads_reap(m);
    /* A new context starts at a verified entry or call-return point; a
     * restart re-enters here with its new PC. Returns climb natively. */
    (void)setjmp(thread->restart);
    const u32 end=function_run_native(m,m->cpu->pc);
    function_fallback(native,end,end,DR_NATIVE_MISS_TARGET);
}

#if GC_WII_CHECKED_LEAF
/* Count a switched continuation only when the C address matched by
 * the generated saved-context branch or the exact nested IRQ frame
 * consumes its token. A transfer request alone proves no resumption. */
static void function_switched_landed(DrNativeCpu* native) {
    GcnNativeMachine* m=native->host;
    GcnNativeThread* owner=m->landing_owner;
    void (*profile)(DrNativeCpu*)=m->landing_profile;
    m->landing_owner=NULL;
    m->landing_profile=NULL;
    native->resume_landed=NULL;
    if(!owner || native->resume || m->function_thread!=owner ||
       gcn_native_fibers_current(m->function_fibers)!=owner->fiber) {
        ++m->landing_failures;
        function_fallback(native,m->cpu->pc,m->cpu->pc,DR_NATIVE_MISS_TARGET);
    }
    ++m->landings[m->landing_irq ? 1 : 0];
    if(profile)profile(native);
}

static void function_watch_landing(GcnNativeThread* thread,bool interrupt) {
    GcnNativeMachine* m=thread->machine;
    m->landing_owner=thread;
    m->landing_irq=interrupt;
    m->landing_profile=m->function_cpu.resume_landed;
    m->function_cpu.resume_landed=function_switched_landed;
}
#endif

static void function_thread_resume(GcnNativeThread* thread,bool switched) {
    GcnNativeMachine* m=thread->machine;
    const u32 target=m->cpu->pc;
    if(thread->interrupt && thread->interrupt->pc==target) {
#if GC_WII_CHECKED_LEAF
        /* A matching address with a different stack is not permission
         * to consume either this IRQ or a coincident saved-call token. */
        if(thread->interrupt!=m->function_interrupt ||
           thread->interrupt->context!=thread->context ||
           thread->interrupt->sp!=m->function_cpu.gpr[1]) {
            ++m->rejected_tokens;
            function_restart(&m->function_cpu,target,target);
        }
#endif
        if(thread->interrupt!=m->function_interrupt)
            ++m->function_resume_events[GCN_RESUME_FOREIGN_INTERRUPT];
        function_resume(m,thread->interrupt,switched ? GCN_RESUME_AFTER_FIBER_SWITCH : GCN_RESUME_SELF_INTERRUPT);
#if GC_WII_CHECKED_LEAF
        if(switched)function_watch_landing(thread,true);
#endif
        return;
    }
    if(thread->saved && thread->resume_pc==target) {
#if GC_WII_CHECKED_LEAF
        /* The verified SDK writes the call return to both LR and SRR0,
         * and r3=1 for the second return. Preserve a modded bank or a
         * reused stack by re-entering at the installed PC unchanged. */
        if(thread->saved_interrupt!=(uintptr_t)m->function_interrupt ||
           thread->resume_sp!=m->function_cpu.gpr[1] ||
           target!=m->function_cpu.lr || m->function_cpu.gpr[3]!=1u) {
            ++m->rejected_tokens;
            function_restart(&m->function_cpu,target,target);
        }
#endif
        function_floating_restore(&thread->floating,&m->function_cpu,m->cpu->msr);
        void* continuation=thread->saved;
        thread->saved=NULL;
        if(thread->saved_interrupt!=(uintptr_t)m->function_interrupt)
            ++m->function_resume_events[GCN_RESUME_FOREIGN_INTERRUPT];
        thread->saved_interrupt=0;
        function_resume(m,continuation,switched ? GCN_RESUME_AFTER_FIBER_SWITCH : GCN_RESUME_SELF_SAVED);
#if GC_WII_CHECKED_LEAF
        if(switched)function_watch_landing(thread,false);
#endif
        return;
    }
    /* A valid guest context can name an interior PC with no suspended C
     * continuation. Restart this fiber there natively, or interpret. */
    function_restart(&m->function_cpu,target,target);
}

static u32 function_context_address(GcnNativeMachine* m) {
    const u8* active=function_ram(m,0xd4u,4);
    return active ? dr_native_read_be(active,4) : 0;
}

static void function_thread_switch(DrNativeCpu* native,u32 observer) {
    GcnNativeMachine* m=native->host;
    if(!m->function_thread && (!m->function_interrupt ||
       !function_root_thread(m,m->function_interrupt->context)))
        function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);
    const u32 context=function_context_address(m);
#if GC_WII_EXTENDED_CONTEXTS
    /* Exception handlers may install an ordinary OSContext. Only a live
     * scheduled OSThread has a thread state beyond its OSContext. */
    if(!function_valid_context(m,context) || !function_current_thread(m,context) ||
       !function_valid_context(m,m->function_thread->context))
#else
    if(context-0x80000000u>=m->cpu->ram_size)
#endif
        function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);

    GcnNativeThread* source=m->function_thread;
    source->interrupt=m->function_interrupt;
    source->frame=native->frame;
#if DR_NATIVE_GUARDED_ADDRESSES
    source->depth=native->depth;
#endif
    GcnNativeThread* target=m->function_threads;
    while(target && target->context!=context)target=target->next;
    if(!target) {
        /* A newly scheduled context enters a verified function or one of its
         * call-return points; any other interior PC is interpreted. */
#if !GC_WII_CHECKED_LEAF
        if(!function_native_at(m,m->cpu->pc,NULL))
            function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);
#endif
        target=calloc(1,sizeof(*target));
        if(!target)function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);
        target->context=context;
        target->machine=m;
        target->fiber=gcn_native_fiber_create(m->function_fibers,function_thread_entry,target);
        if(!target->fiber) {
            free(target);
            function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);
        }
        target->next=m->function_threads;
        m->function_threads=target;
    }
    if(source==target) {
        function_thread_resume(target,false);
        return;
    }
    if(source!=m->function_root) {
        const u32 offset=source->context-0x80000000u;
        const u8* state=function_ram(m,offset+0x2c8u,2);
        if(!state)function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);
        const u32 status=dr_native_read_be(state,2);
        if(status==0 || status==8u)m->function_retired=source;
    }

    ++m->function_switches;
    m->function_thread=target;
    m->function_interrupt=target->interrupt;
    native->frame=target->frame;
#if DR_NATIVE_GUARDED_ADDRESSES
    native->depth=target->depth;
#endif
    if(!gcn_native_fiber_switch_to(m->function_fibers,target->fiber)) {
        m->function_thread=source;
        m->function_interrupt=source->interrupt;
        native->frame=source->frame;
#if DR_NATIVE_GUARDED_ADDRESSES
        native->depth=source->depth;
#endif
        /* The portable baton wakes suspended workers during root teardown.
         * Unwind this worker's own entry without touching the active owner. */
        if(m->failed || m->quit || m->function_fallback_requested) {
            if(source!=m->function_root)longjmp(source->exit,1);
            longjmp(m->function_exit,1);
        }
        /* RFI already installed the guest target and register bank. */
        function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);
    }
    if(m->failed || m->quit || m->function_fallback_requested) {
        if(source!=m->function_root)longjmp(source->exit,1);
        longjmp(m->function_exit,1);
    }
    if(m->function_thread!=source) {
        m->function_thread=source;m->function_interrupt=source->interrupt;native->frame=source->frame;
        function_fallback(native,observer,m->cpu->pc,DR_NATIVE_MISS_TARGET);
    }
    function_threads_reap(m);
    function_thread_resume(source,true);
}

static void function_threads_close(GcnNativeMachine* m) {
    gcn_native_fibers_close(m->function_fibers);
    GcnNativeThread* thread=m->function_threads;
    while(thread) {
        GcnNativeThread* next=thread->next;
        free(thread);
        thread=next;
    }
    m->function_fibers=NULL;
    m->function_root=m->function_thread=m->function_threads=m->function_retired=NULL;
}
