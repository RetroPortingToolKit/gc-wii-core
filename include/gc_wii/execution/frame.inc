/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
typedef struct GcnNativeInterruptFrame {
    struct GcnNativeInterruptFrame* previous;
    u32 pc, context;
#if GC_WII_CHECKED_LEAF
    u32 sp;
    struct GcnNativeThread* owner;
    jmp_buf* retry;
    unsigned depth;
#endif
} GcnNativeInterruptFrame;
