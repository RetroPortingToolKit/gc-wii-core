/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
    DrNativeCpu function_cpu;
    DrNativeFunction* function_entries;
    struct GcnNativeInterruptFrame* function_interrupt;
    struct GcnNativeThread* function_thread;
    struct GcnNativeThread* function_root;
    struct GcnNativeThread* function_threads;
    struct GcnNativeThread* function_retired;
    GcnNativeFibers* function_fibers;
    u64 function_switches,function_entries_run;
    u64 function_resume_events[GCN_RESUME_EVENT_COUNT];
    u64 function_resume_serial,function_resume_started;
    u64 function_resume_samples,function_resume_ticks;
    jmp_buf function_exit;
    /* The root fiber's restart point: run native code again from the published PC. */
    jmp_buf function_restart;
    /* Bit per MEM1 word: a call-return continuation point of a catalog body. */
    u32* function_points;
    u64 function_continuations,function_restarts;
    u64 function_work;
    u64 function_services,function_generated_services,function_service_serial;
    bool function_running;
    bool function_code_dirty,function_fallback_requested;
    struct { u32 caller,parent; u64 samples; } function_save_callers[32];
