/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
static void function_publish_state(DrNativeCpu* native,u32 pc) {
    GcnNativeMachine* m=native->host;CPUState* cpu=m->cpu;
    memcpy(cpu->gpr,native->gpr,sizeof native->gpr);
    memcpy(cpu->gpr+14,native->nonvolatile_gpr,sizeof native->nonvolatile_gpr);
    cpu->pc=pc;cpu->lr=native->lr;cpu->ctr=native->ctr;
    cpu->cr=native->cr;cpu->xer=native->xer;cpu->fpscr=native->fpscr;
    for(unsigned i=0;i<32;++i) {
        const DrNativeFloat* f=i<14?native->fpr+i:native->nonvolatile_fpr+i-14;
        cpu->fpr[i]=f->lane[0];cpu->ps1[i]=f->lane[1];
    }
}

static inline void function_import_state(GcnNativeMachine* m) {
    memcpy(m->function_cpu.gpr,m->cpu->gpr,sizeof(m->function_cpu.gpr));
    memcpy(m->function_cpu.nonvolatile_gpr,m->cpu->gpr+14,sizeof m->function_cpu.nonvolatile_gpr);
    m->function_cpu.lr=m->cpu->lr;m->function_cpu.ctr=m->cpu->ctr;
    m->function_cpu.cr=m->cpu->cr;m->function_cpu.xer=m->cpu->xer;
    m->function_cpu.fpscr=m->cpu->fpscr;
    for(unsigned i=0;i<32;++i) {
        DrNativeFloat* f=i<14?m->function_cpu.fpr+i:m->function_cpu.nonvolatile_fpr+i-14;
        f->lane[0]=m->cpu->fpr[i];f->lane[1]=m->cpu->ps1[i];
    }
}
