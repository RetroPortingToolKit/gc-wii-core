/* SPDX-License-Identifier: MIT */
#ifndef GCN_MEMORY_WRITE_EPOCH_H
#define GCN_MEMORY_WRITE_EPOCH_H
#include "cpu/cpu.h"
/* MEM1 allocation has the same zeroed, writable, stable-pointer contract.
 * Native Windows uses OS write-watch; the portable allocation remains calloc.
 * Epoch queries are synchronous on the emulation owner thread. A false result
 * requires the consumer to read/hash actual bytes instead of reusing a cache. */
u8* gcn_mem1_alloc(u32 size);
/* Borrowed read-only alias for proven unowned ranges only. NULL when the
 * allocation does not support aliasing. Expires with the primary mapping. */
const u8* gcn_mem1_read_alias(const u8* ram);
/* For one synchronous, observer-free store span on the machine owner.
 * Never retain the span across a device, interrupt or scheduling boundary. */
u8* gcn_mem1_store_alias(const u8* ram);
void gcn_mem1_release(u8* ram);
bool gcn_mem_write_epoch(CPUState*,u32 address,u32 size,u64* epoch);
#endif
