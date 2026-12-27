/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Common 32-byte reservation granule, extracted from gcnllr's native DMA
 * owner (bacecdf). Both inputs are already canonical physical addresses.
 * A multi-byte writer can touch the reservation without starting in it. */
#ifndef GC_WII_RESERVATION_H
#define GC_WII_RESERVATION_H
#include <stdbool.h>
#include <stdint.h>
static inline bool gcn_reservation_overlaps(uint32_t reservation,uint32_t at,uint32_t size) {
    const uint32_t block=reservation&~31u;
    return size && (uint64_t)at<(uint64_t)block+32u && block<(uint64_t)at+size;
}
#endif
