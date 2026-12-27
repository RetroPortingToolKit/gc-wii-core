/* SPDX-License-Identifier: MIT */
/* Shared with gcnllr. Extracted from its function-native runtime (bacecdf). */
#ifndef GCNLLR_NATIVE_FIBER_H
#define GCNLLR_NATIVE_FIBER_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GcnNativeFibers GcnNativeFibers;
typedef struct GcnNativeFiber GcnNativeFiber;
typedef void (*GcnNativeFiberEntry)(void*);

/* The opening thread is the root. Only the running fiber can call in. A
 * completed entry returns control to root. Close from the root. On the
 * thread backend, closing wakes suspended entries so they can unwind. */
GcnNativeFibers* gcn_native_fibers_open(void);
GcnNativeFiber* gcn_native_fibers_root(GcnNativeFibers*);
GcnNativeFiber* gcn_native_fibers_current(GcnNativeFibers*);
GcnNativeFiber* gcn_native_fiber_create(GcnNativeFibers*, GcnNativeFiberEntry, void*);
bool gcn_native_fiber_switch_to(GcnNativeFibers*, GcnNativeFiber*);
/* Discard a suspended fiber whose guest thread has already exited. */
bool gcn_native_fiber_discard(GcnNativeFibers*, GcnNativeFiber*);
void gcn_native_fibers_close(GcnNativeFibers*);

#ifdef __cplusplus
}
#endif
#endif
