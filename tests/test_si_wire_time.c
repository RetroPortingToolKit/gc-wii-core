/* SPDX-License-Identifier: GPL-3.0-or-later
 * SI command-buffer transfers take wire time (si.h): TSTART stays busy, the
 * device sees the request and the end of its reply at their own cycles, and
 * TCINT latches only at the reply's end. Spacing with the SDK's 60 us GBA
 * delay reaches the hardware 280.5 / 312.5 us. */
#include "si/si.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define US(x) ((u64)(x) * 486u)

typedef struct {
    u32 requests, finishes, last_port, finish_code;
    u64 request_cycle, finish_cycle;
    u8 seen[8];
    int answer;
} Device;

static bool device_transfer(void* user, u32 port, u64 cycle, u8* buffer, u32 out, u32 in, u32* finish) {
    Device* d = user;
    d->requests++; d->last_port = port; d->request_cycle = cycle;
    memcpy(d->seen, buffer, out < 8 ? out : 8);
    if (!d->answer) return false;
    for (u32 i = 0; i < in; i++) buffer[i] = (u8)(0xA0 + i);
    *finish = 0x40u | buffer[0];
    return true;
}
static void device_finish(void* user, u32 port, u64 cycle, u32 code) {
    Device* d = user;
    d->finishes++; d->last_port = port; d->finish_cycle = cycle; d->finish_code = code;
}
static int irq_level;
static void irq(void* user, int level) { (void)user; irq_level = level; }

static void start(GcnSi* si, const GcnSiDevices* dev, u32 chan, u32 out, u32 in, u32 word0) {
    gcn_si_write_devices(si, GCN_SI_BASE + GCN_SI_IOBUF, word0, 4, dev);
    gcn_si_write_devices(si, GCN_SI_BASE + GCN_SI_COMCSR,
                         GCN_SI_CSR_TCINTMSK | (out << 16) | (in << 8) | (chan << 1) | GCN_SI_CSR_TSTART, 4, dev);
}
static u32 csr(GcnSi* si) { return gcn_si_read(si, NULL, GCN_SI_BASE + GCN_SI_COMCSR, 4); }
static void ack(GcnSi* si, const GcnSiDevices* dev) {
    gcn_si_write_devices(si, GCN_SI_BASE + GCN_SI_COMCSR, GCN_SI_CSR_TCINT | GCN_SI_CSR_TCINTMSK, 4, dev);
}

int main(void) {
    /* Wire time: Dolphin SIDevice_GetGBATransferTime and the 4 us pad bit. */
    u64 head;
    CHECK(gcn_si_transfer_cycles(true, 1, 5, &head) == 107163u && head == US(40) + 3159u);   /* 220.5 us */
    CHECK(gcn_si_transfer_cycles(true, 5, 1, &head) == 122715u && head == US(200) + 3159u);  /* 252.5 us */
    CHECK(gcn_si_transfer_cycles(true, 1, 3, NULL) == 76059u);                              /* 156.5 us */
    CHECK(gcn_si_transfer_cycles(false, 1, 3, &head) == US(136) && head == US(36));
    CHECK(gcn_si_transfer_cycles(false, 3, 8, NULL) == US(360));
    CHECK(gcn_si_transfer_cycles(false, 1, 10, NULL) == US(360));

    GcnSi si;
    gcn_si_init(&si);
    gcn_si_set_irq(&si, irq, NULL);
    gcn_si_advance(&si, 1000, NULL);

    /* Standard controller: busy, untouched buffer and no TCINT before the
     * wire time; the direct report lands at it. */
    const GcnSiPadInput pad = {0x100, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    gcn_si_set_input(&si, &pad);
    start(&si, NULL, 0, 3, 8, 0x40000000u);
    CHECK((csr(&si) & GCN_SI_CSR_TSTART) && !(csr(&si) & GCN_SI_CSR_TCINT) && !irq_level);
    CHECK(gcn_si_deadline(&si, 1000) == US(100));                  /* (3*8+1)*4 us */
    gcn_si_advance(&si, 1000 + US(360) - 1, NULL);
    CHECK((csr(&si) & GCN_SI_CSR_TSTART) && !(csr(&si) & GCN_SI_CSR_TCINT));
    CHECK(gcn_si_read(&si, NULL, GCN_SI_BASE + GCN_SI_IOBUF, 4) == 0x40000000u);
    CHECK(gcn_si_deadline(&si, 1000 + US(360) - 1) == 1u);
    gcn_si_advance(&si, 1000 + US(360), NULL);
    CHECK(!(csr(&si) & GCN_SI_CSR_TSTART) && (csr(&si) & GCN_SI_CSR_TCINT) && !(csr(&si) & GCN_SI_CSR_COMERR));
    CHECK(irq_level && gcn_si_deadline(&si, 1000 + US(360)) == UINT64_MAX);
    CHECK(gcn_si_read(&si, NULL, GCN_SI_BASE + GCN_SI_IOBUF, 4) == 0x01801122u);
    CHECK(gcn_si_read(&si, NULL, GCN_SI_BASE + GCN_SI_IOBUF + 4, 4) == 0x33445566u);
    ack(&si, NULL);
    CHECK(!irq_level);

    /* No device at all: answered at once, unchanged outcome. */
    start(&si, NULL, 1, 1, 3, 0);
    CHECK(!(csr(&si) & GCN_SI_CSR_TSTART) && (csr(&si) & (GCN_SI_CSR_COMERR | GCN_SI_CSR_TCINT)) ==
          (GCN_SI_CSR_COMERR | GCN_SI_CSR_TCINT));
    CHECK(si.ch[1].norep && gcn_si_deadline(&si, si.now_cycles) == UINT64_MAX);
    ack(&si, NULL);
    gcn_si_write(&si, NULL, GCN_SI_BASE + GCN_SI_SISR, GCN_SI_NOREP_BIT(1), 4);

    /* Device port: request at its request point, finish at the end of the
     * reply, each on its own cycle even when the host serves them late. */
    Device d = {0};
    d.answer = 1;
    const GcnSiDevices dev = {device_transfer, device_finish, &d, 0x4u};
    u64 now = 1000000;
    gcn_si_advance(&si, now, &dev);
    start(&si, &dev, 2, 5, 1, 0x15123456u);
    CHECK(d.requests == 0 && (csr(&si) & GCN_SI_CSR_TSTART));
    gcn_si_write_devices(&si, GCN_SI_BASE + GCN_SI_COMCSR, GCN_SI_CSR_TCINTMSK | (5u << 16) | (1u << 8) | (1u << 1), 4,
                         &dev);                                  /* CHANNEL write mid-transfer */
    CHECK(csr(&si) & GCN_SI_CSR_TSTART);
    gcn_si_advance(&si, now + US(200) + 3159u - 1, &dev);
    CHECK(d.requests == 0);
    gcn_si_advance(&si, now + 122715u + 5000u, &dev);             /* one late service */
    CHECK(d.requests == 1 && d.finishes == 1 && d.last_port == 2);
    CHECK(d.request_cycle == now + US(200) + 3159u && d.finish_cycle == now + 122715u);
    CHECK(d.seen[0] == 0x15 && d.seen[1] == 0x12 && d.finish_code == 0xE0u);
    CHECK((csr(&si) & GCN_SI_CSR_TCINT) && !(csr(&si) & GCN_SI_CSR_COMERR));
    CHECK(si.iobuf[0] == 0xA0);
    ack(&si, &dev);

    /* SDK spacing: SITransfer fires at XferTime (TC interrupt) + 60 us. */
    u64 last = 0, gaps[2] = {0, 0};
    for (int i = 0; i < 4; i++) {
        const int write = i & 1;
        now = si.now_cycles;
        if (last) gaps[!write] = now - last;                  /* gap after the previous kind */
        last = now;
        start(&si, &dev, 2, write ? 5 : 1, write ? 1 : 5, write ? 0x15000000u : 0x14000000u);
        const u64 due = now + gcn_si_transfer_cycles(true, write ? 5 : 1, write ? 1 : 5, NULL);
        gcn_si_advance(&si, due, &dev);
        CHECK(csr(&si) & GCN_SI_CSR_TCINT);
        ack(&si, &dev);
        gcn_si_advance(&si, due + US(60), &dev);
    }
    CHECK(gaps[0] == 107163u + US(60) && gaps[1] == 122715u + US(60));   /* 280.5 / 312.5 us */

    /* A device that does not answer: COMERR + NOREP at the end, not before. */
    d.answer = 0;
    now = si.now_cycles;
    start(&si, &dev, 2, 1, 5, 0x14000000u);
    gcn_si_advance(&si, now + 107163u - 1, &dev);
    CHECK(!si.ch[2].norep && !(csr(&si) & GCN_SI_CSR_TCINT));
    gcn_si_advance(&si, now + 107163u, &dev);
    CHECK(si.ch[2].norep && (csr(&si) & GCN_SI_CSR_COMERR) && (csr(&si) & GCN_SI_CSR_TCINT));
    ack(&si, &dev);

    /* TSTART while busy abandons the transfer in flight (Dolphin removes
     * its pending event); only the new one completes. */
    d.answer = 1;
    const u32 before = d.finishes;
    now = si.now_cycles;
    start(&si, &dev, 2, 1, 5, 0x14000000u);
    gcn_si_advance(&si, now + US(100), &dev);                     /* past its request point */
    start(&si, &dev, 2, 1, 3, 0x00000000u);
    CHECK(si.xfer_start == now + US(100));
    gcn_si_advance(&si, now + US(100) + 76059u, &dev);
    CHECK(d.finishes == before + 1 && d.seen[0] == 0x00);
    puts("si wire time: busy, request/reply points, spacing, NOREP, restart passed");
    return 0;
}
