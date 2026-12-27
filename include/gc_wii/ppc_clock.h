/* SPDX-License-Identifier: GPL-3.0-or-later
 * Shared Gekko/Broadway register clock from gcnllr/src/recompcore/clock.c.
 * Both timebases run at one twelfth of the respective core frequency.
 * The binding owns the registers, pending interrupt latch and delivery.
 * Writing TB never changes the monotone machine cycle coordinate.
 */
#ifndef GC_WII_PPC_CLOCK_H
#define GC_WII_PPC_CLOCK_H
#include <stdbool.h>
#include <stdint.h>

typedef struct GcWiiPpcClockStep {
    uint64_t timebase;
    uint32_t decrementer, phase;
    bool expired;
} GcWiiPpcClockStep;

static inline GcWiiPpcClockStep gc_wii_ppc_clock_step(
        uint64_t timebase,uint32_t decrementer,uint32_t phase,uint64_t elapsed) {
    /* Split before adding the fractional phase to avoid overflowing a
     * long advance. The next falling edge is DEC = 0 -> FFFFFFFF, even
     * if a previously negative value has wrapped back through positive. */
    const uint32_t fraction=(uint32_t)(elapsed%12u)+phase;
    const uint64_t ticks=elapsed/12u+fraction/12u;
    const GcWiiPpcClockStep result={
        timebase+ticks,decrementer-(uint32_t)ticks,fraction%12u,
        ticks>=(uint64_t)decrementer+1u};
    return result;
}

/* This projection changes neither the register phase nor the pending
 * decrementer. Callers admit it only before their next observer. */
static inline uint32_t gc_wii_ppc_clock_read(
        uint64_t timebase,uint32_t phase,uint64_t elapsed,bool high) {
    const uint64_t value=gc_wii_ppc_clock_step(timebase,0,phase,elapsed).timebase;
    return high ? (uint32_t)(value>>32) : (uint32_t)value;
}

static inline uint64_t gc_wii_ppc_clock_distance(uint32_t decrementer,uint32_t phase) {
    if(decrementer&0x80000000u)return UINT64_MAX;
    const uint64_t cycles=((uint64_t)decrementer+1u)*12u;
    return cycles>phase ? cycles-phase : 1u;
}
#endif
