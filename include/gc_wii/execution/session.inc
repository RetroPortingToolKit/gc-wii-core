/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
static void function_session_run(GcnNativeMachine* m) {
    if(setjmp(m->function_exit)==0) {
        /* A restart of the root fiber re-enters here with the guest state
         * already published in the native bank and m->cpu->pc. */
        (void)setjmp(m->function_restart);
        const u32 end=function_run_native(m,m->cpu->pc);
        function_clock_commit(m,NATIVE_TIME_SHUTDOWN);
        function_publish_state(&m->function_cpu,end);
    }
}

static void function_session_close(GcnNativeMachine* m) {
    m->function_running=false;
    function_threads_close(m);
    m->function_interrupt=NULL;
    m->function_cpu.frame=NULL;
}
