/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef GCN_MEMORY_RESERVATION_H
#define GCN_MEMORY_RESERVATION_H
#include "memory/memory.h"
#include "gc_wii/reservation.h"
/* Call at logical publication. Replaying the bytes for a later reader
 * must not invalidate a reservation taken after that publication. */
static inline void gcn_reservation_written(CPUState* cpu,u32 address,u32 size) {
    if(cpu->reserve_valid && gcn_reservation_overlaps(gcn_reservation_key(cpu->reserve_addr),
                                                       gcn_reservation_key(address),size))
        cpu->reserve_valid=false;
}
#endif
