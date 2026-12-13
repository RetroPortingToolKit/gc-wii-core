/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Serial Interface (SI) model. See include/si/si.h for scope and the Dolphin
 * source the register/poll/transfer semantics are transcribed from.
 */
#include "si/si.h"
#ifndef GCNLLR_SI_DEVICE_ONLY
#include "debug/rings.h"
#endif

#include <stdint.h>
#include <string.h>

void gcn_si_set_irq(GcnSi* si, GcnSiIrqFn fn, void* user) {
    si->irq = fn;
    si->irq_user = user;
}

/* Debug-server singleton (mirrors vi.c's s_vi / gcn_vi_xfb_info): the debug
 * server has no other handle to the live SI instance boot.c owns. */
static GcnSi* s_si = NULL;
typedef struct {u64 field;GcnSiPadInput input;} ScheduledInput;
static ScheduledInput s_inputs[64];
static u32 s_input_head,s_input_count;
static u64 s_input_field,s_inputs_applied;

int gcn_si_debug_schedule_input(u64 field,const GcnSiPadInput* input) {
    if (!s_si || !input || field<=s_input_field || s_input_count==64) return 0;
    if (s_input_count && field<=s_inputs[(s_input_head+s_input_count-1)%64].field) return 0;
    s_inputs[(s_input_head+s_input_count)%64]=(ScheduledInput){field,*input};
    s_input_count++;return 1;
}
void gcn_si_debug_schedule_state(u64* field,u32* pending,u64* applied) {
    *field=s_input_field;*pending=s_input_count;*applied=s_inputs_applied;
}

/* Standard-controller pad report (SI_DeviceGCController.cpp:168-236, reporting
 * mode 3 = the power-on default, SI_DeviceGCController.h). MapPadStatus packs
 * the high word as (button|PAD_USE_ORIGIN)<<16 | stickX<<8 | stickY —
 * PAD_USE_ORIGIN (0x0080) is ORed in unconditionally and coexists with every
 * real button bit, never gated by one; mode-3 GetData packs the low word as
 * substickX<<24 | substickY<<16 | triggerLeft<<8 | triggerRight. Single source
 * for both the polled channel registers and the CMD_DIRECT buffer so they
 * cannot drift. Reads the selected port's state — neutral at init
 * (buttons=0, sticks centered 0x80, triggers 0) until the debug-surface
 * set_input command (or a live client) changes it.
 *
 * !!! KNOWN GAP (unresolved, 2026-07-11 M3 session) !!!
 * In the IPL Calendar edit UI, ONLY the analog stick edits values; injected
 * D-pad / C-stick / trigger / X/Y/Z state was observed completely inert at the
 * value-editing level (dozens of controlled holds; the SI ring confirmed every
 * injected bit propagates into this report correctly). We BELIEVE that is the
 * real IPL behavior (its Adjust screen says "Select: [stick glyph]"), but it
 * has NOT been cross-checked by driving the same UI in Dolphin with a real
 * pad. If real hardware/Dolphin DOES respond to the D-pad there, the suspect
 * is this report — most likely the reporting MODE (we hardwire mode 3; the
 * IPL may set a different mode via SI_DIRECT/SIPOLL and expect a different
 * byte layout, SI_DeviceGCController.cpp:168-236 switch) or ORIGIN handling
 * (CMD_ORIGIN returns centered constants; a real pad returns calibration the
 * PAD lib subtracts). Cross-check before building anything on stick-only
 * assumptions. */
static void si_pad_report(const GcnSi* si, u32 port, u32* hi, u32* lo) {
    const GcnSiPadInput* in = port == 0 ? &si->input : &si->other_inputs[port - 1];
    *hi = (u32)in->stick_y | ((u32)in->stick_x << 8) |
          (((u32)in->buttons | GCN_SI_PAD_USE_ORIGIN) << 16);
    *lo = (u32)in->trigger_r | ((u32)in->trigger_l << 8) |
          ((u32)in->substick_y << 16) | ((u32)in->substick_x << 24);
}

/* One VI-scheduled SI poll (SI.cpp UpdateDevices:529-548): each connected
 * controller answers Success, so we latch RDST and deposit its pad report
 * into in_hi/in_lo; each disconnected channel answers ErrorNoResponse, so we
 * latch NOREP (SetNoResponse, SI.cpp:538-539) — both real per-channel latches,
 * not values re-derived on read. Called only from gcn_si_beam_poll, the beam-
 * scheduled hook (see the header doc). */
static void si_poll(GcnSi* si, const GcnSiDevices* devices) {
    for (u32 n = 0; n < GCN_SI_CHANNELS; n++) {
        if (devices && (devices->ports & (1u << n))) continue;
        if (si->ch[n].connected) {
            si->ch[n].rdst = 1;
            si_pad_report(si, n, &si->ch[n].in_hi, &si->ch[n].in_lo);
        } else {
            si->ch[n].norep = 1;
        }
    }
}

void gcn_si_init(GcnSi* si) {
    memset(si, 0, sizeof *si);
    for (u32 n = 0; n < GCN_SI_CHANNELS; n++)
        si->ch[n].mode = (u8)GCN_SI_CTRL_MODE_DEFAULT;
    /* Dolphin's default config connects a standard GC controller on channel 0
     * only (MainSettings.cpp:171-172). */
    si->ch[0].connected = 1;
    si->input = (GcnSiPadInput)GCN_SI_PAD_INPUT_NEUTRAL;
    for (u32 n = 0; n < GCN_SI_CHANNELS - 1; n++)
        si->other_inputs[n] = (GcnSiPadInput)GCN_SI_PAD_INPUT_NEUTRAL;
    /* SI.cpp Init:275-276 default poll period (before the IPL ever writes
     * SIPOLL), and VideoInterface.cpp:175 "first sampling starts at vsync" —
     * seed the schedule from beam zero rather than a special-case poll here.
     * The beam (vi.c, ticking from cycle 0 alongside the CPU) reaches
     * next_poll_halfline, and any further default-period polls after it, well
     * before BS2's own init code reaches its first SISR read — so RDST0 ends
     * up genuinely poll-latched by then, matching Dolphin's continuous
     * background poll without faking the result here. */
    si->poll = GCN_SI_POLL_DEFAULT;
    si->next_poll_halfline = GCN_SI_NUM_HALF_LINES_FOR_POLL;
    s_si = si;   /* register for the debug-surface set_input/get_input accessors */
    s_input_head=s_input_count=0;s_input_field=s_inputs_applied=0;
}

void gcn_si_set_input(GcnSi* si, const GcnSiPadInput* input) {
    si->input = *input;
}

void gcn_si_reset_input(GcnSi* si) {
    si->input = (GcnSiPadInput)GCN_SI_PAD_INPUT_NEUTRAL;
}

bool gcn_si_set_port(GcnSi* si, u32 port, const GcnSiPadInput* input) {
    if (!si || port >= GCN_SI_CHANNELS) return false;
    GcnSiPadInput* state = port == 0 ? &si->input : &si->other_inputs[port - 1];
    *state = input ? *input : (GcnSiPadInput)GCN_SI_PAD_INPUT_NEUTRAL;
    si->ch[port].connected = input != NULL;
    return true;
}

bool gcn_si_debug_set_port(u32 port, const GcnSiPadInput* input) {
    if (!gcn_si_set_port(s_si, port, input)) return false;
    if (port == 0) s_input_head = s_input_count = 0;
    return true;
}

bool gcn_si_host_set_port(u32 port, const GcnSiPadInput* input) {
    return gcn_si_set_port(s_si, port, input);
}

int gcn_si_debug_set_input(int have_buttons, u32 buttons,
                            int have_stick_x, u32 stick_x,
                            int have_stick_y, u32 stick_y,
                            int have_substick_x, u32 substick_x,
                            int have_substick_y, u32 substick_y,
                            int have_trigger_l, u32 trigger_l,
                            int have_trigger_r, u32 trigger_r,
                            int reset) {
    if (!s_si) return 0;
    /* A live/manual input change takes ownership back from diagnostic playback. */
    s_input_head=s_input_count=0;
    if (reset) {
        gcn_si_reset_input(s_si);
        return 1;
    }
    GcnSiPadInput* in = &s_si->input;
    if (have_buttons)    in->buttons    = (u16)buttons;
    if (have_stick_x)    in->stick_x    = (u8)stick_x;
    if (have_stick_y)    in->stick_y    = (u8)stick_y;
    if (have_substick_x) in->substick_x = (u8)substick_x;
    if (have_substick_y) in->substick_y = (u8)substick_y;
    if (have_trigger_l)  in->trigger_l  = (u8)trigger_l;
    if (have_trigger_r)  in->trigger_r  = (u8)trigger_r;
    return 1;
}

int gcn_si_debug_get_input(GcnSiPadInput* out) {
    if (!s_si) {
        *out = (GcnSiPadInput)GCN_SI_PAD_INPUT_NEUTRAL;
        return 0;
    }
    *out = s_si->input;
    return 1;
}

static u32 si_any_rdst(const GcnSi* si) {
    for (u32 n = 0; n < GCN_SI_CHANNELS; n++)
        if (si->ch[n].rdst) return 1;
    return 0;
}

/* ---- interrupt line (SI.cpp UpdateInterrupts:98-116) ----
 * Dolphin derives RDSTINT = OR of the live per-channel RDST bits, then raises
 * the line on (RDSTINT & RDSTINTMSK) || (TCINT & TCINTMSK). We mirror the
 * derivation here from the same live RDST bits gcn_si_read exposes (never a
 * stored RDSTINT), so the line matches what a SICOMCSR read would return. RDST
 * is re-armed only by a scheduled beam poll (gcn_si_beam_poll) now, never by a
 * register read; this evaluation reads whatever the current bits are, so an
 * input-buffer read that clears RDST correctly drops the line until the next
 * scheduled poll re-arms it. Pushed to PI on EVERY evaluation (PI INTSR is W1C). */
static void si_update_interrupts(GcnSi* si) {
    int rdstint = si_any_rdst(si);
    int level = (rdstint && (si->comcsr & GCN_SI_CSR_RDSTINTMSK)) ||
                ((si->comcsr & GCN_SI_CSR_TCINT) && (si->comcsr & GCN_SI_CSR_TCINTMSK));
    if (si->irq)
        si->irq(si->irq_user, level);
    if (level != si->irq_level) {
#ifndef GCNLLR_SI_DEVICE_ONLY
        gcn_ring_event(level ? GCN_EV_IRQ_RAISE : GCN_EV_IRQ_CLEAR,
                       /*source*/ 3u /* PI cause bit index of INT_CAUSE_SI=0x8 */,
                       0u, 0u);
#endif
        si->irq_level = level;
    }
}

/* VI-beam per-halfline hook (vi.h GcnViSiPollFn), fired unconditionally by
 * vi_advance_halfline for EVERY halfline (not just when a poll is due — the
 * due-check happens here). Transcribes VideoInterface.cpp:950-968 exactly,
 * including the statement order (poll-and-reschedule, THEN the field-boundary
 * override) — see the si.h header doc for the full citation. Needs
 * si_update_interrupts, hence sits after it. */
void gcn_si_beam_poll(void* user, u32 half_line_count, int is_at_field_boundary) {
    GcnSi* si = (GcnSi*)user;
    gcn_si_beam_poll_devices(si, half_line_count, is_at_field_boundary, NULL);
}

void gcn_si_beam_poll_devices(GcnSi* si, u32 half_line_count, int is_at_field_boundary,
                              const GcnSiDevices* devices) {
    if (is_at_field_boundary) {
        s_input_field++;
        while (s_input_count && s_inputs[s_input_head].field<=s_input_field) {
            si->input=s_inputs[s_input_head].input;s_inputs_applied++;
            s_input_head=(s_input_head+1)%64;s_input_count--;
        }
    }

    if (half_line_count == si->next_poll_halfline) {
        si_poll(si, devices);
        si_update_interrupts(si);   /* UpdateDevices ends in UpdateInterrupts, SI.cpp:550 */
        u32 x = (si->poll >> GCN_SI_POLL_X_SHIFT) & GCN_SI_POLL_X_MASK;
        si->next_poll_halfline += 2u * x;
    }

    if (is_at_field_boundary)
        si->next_poll_halfline = half_line_count + GCN_SI_NUM_HALF_LINES_FOR_POLL;
}

/* Standard-controller reply, written in place over the latched request.
 * Command/response bytes are from SI_DeviceGCController.cpp; the pad state
 * reflects the Observability input-injection surface for the channel. Exact
 * command responses are validated against the extended (post-sc) oracle. */
static void si_pad_command(const GcnSi* si, u32 chan, u8* buf) {
    switch (buf[0]) {
    case 0x00:                              /* CMD_STATUS */
    case 0xFF:                              /* CMD_RESET  */
        /* SI_GC_CONTROLLER = 0x09000000, high 3 bytes (SI_Device.cpp:92-99). */
        buf[0] = 0x09; buf[1] = 0x00; buf[2] = 0x00;
        break;
    case 0x40: {                            /* CMD_DIRECT: 8-byte pad report */
        u32 hi, lo;
        si_pad_report(si, chan, &hi, &lo);   /* same report the VI poll deposits */
        buf[0] = (u8)(hi >> 24); buf[1] = (u8)(hi >> 16);
        buf[2] = (u8)(hi >> 8);  buf[3] = (u8)hi;
        buf[4] = (u8)(lo >> 24); buf[5] = (u8)(lo >> 16);
        buf[6] = (u8)(lo >> 8);  buf[7] = (u8)lo;
        break;
    }
    case 0x41:                              /* CMD_ORIGIN */
    case 0x42:                              /* CMD_RECALIBRATE: 10-byte centered origin */
        memset(buf, 0, 10);
        buf[2] = 0x80; buf[3] = 0x80;       /* stick X/Y centered */
        buf[4] = 0x80; buf[5] = 0x80;       /* substick X/Y centered */
        break;
    default:
        break;                              /* unknown command: leave buffer as-is */
    }
}

u64 gcn_si_transfer_cycles(bool device, u32 out_size, u32 in_size, u64* request) {
    u64 head, total;
    if (device) {   /* SIDevice_GetGBATransferTime, SI_Device.cpp:101-137 */
        head = (u64)out_size * 8u * GCN_SI_CORE_HZ / GCN_SI_GC_BITS_PER_SECOND;
        const u64 tail = (u64)in_size * 8u * GCN_SI_CORE_HZ / GCN_SI_GBA_BITS_PER_SECOND;
        const u64 stops = (GCN_SI_GC_STOP_BIT_NS + GCN_SI_GBA_STOP_BIT_NS) * GCN_SI_CORE_HZ / 1000000000ull;
        total = head + tail + stops;
        head += GCN_SI_GC_STOP_BIT_NS * GCN_SI_CORE_HZ / 1000000000ull;
    } else {        /* (N*8+1 + M*8+1) * 4 us, SI.cpp:179-185 */
        const u64 bit = GCN_SI_PAD_BIT_NS * GCN_SI_CORE_HZ / 1000000000ull;
        head = ((u64)out_size * 8u + 1u) * bit;
        total = head + ((u64)in_size * 8u + 1u) * bit;
    }
    if (request) *request = head;
    return total;
}

/* TSTART: begin a transfer (mirror of Dolphin's TSTART handler + RunSIBuffer,
 * SI.cpp:146-201 and :381-386). A TSTART while busy abandons the pending
 * transfer and starts over, as Dolphin removes its pending event; the
 * abandoned transfer never reaches REPLY. Channel and lengths are latched
 * here (Dolphin re-reads them at completion; a mid-transfer CHANNEL write
 * changes only the register). */
static void si_start_transfer(GcnSi* si, const GcnSiDevices* devices) {
    const u32 chan = (si->comcsr & GCN_SI_CSR_CHANNEL) >> 1u;
    const u32 tx = (si->comcsr & GCN_SI_CSR_OUTLNGTH) >> 16;
    const u32 rx = (si->comcsr & GCN_SI_CSR_INLNGTH) >> 8;
    const bool external = devices && (devices->ports & (1u << chan));
    si->xfer_stage = GCN_SI_XFER_IDLE;
    if ((external && !devices->transfer) || (!external && !si->ch[chan].connected)) {
        /* No device: Dolphin's RunSIBuffer gets actual_response_length < 0 at
         * once, sets COMERR and calls SetNoResponse (SI.cpp:187-193) — latch
         * NOREP here too, the same per-channel latch a beam poll sets. */
        si->comcsr &= ~GCN_SI_CSR_TSTART;
        si->comcsr |= GCN_SI_CSR_COMERR | GCN_SI_CSR_TCINT;
        si->ch[chan].norep = 1;
        return;
    }
    si->comcsr |= GCN_SI_CSR_TSTART;        /* busy until REPLY */
    si->xfer_chan = (u8)chan;
    si->xfer_device = external;
    si->xfer_tx = tx ? tx : 128u;
    si->xfer_rx = rx ? rx : 128u;
    si->xfer_result = 0;
    si->xfer_finish = 0;
    memcpy(si->xfer_buf, si->iobuf, sizeof si->xfer_buf);
    u64 request;
    const u64 total = gcn_si_transfer_cycles(external, si->xfer_tx, si->xfer_rx, &request);
    si->xfer_start = si->now_cycles;
    si->xfer_turn = si->now_cycles + request;
    si->xfer_due = si->now_cycles + total;
    si->xfer_stage = GCN_SI_XFER_REQUEST;
}

/* REQUEST point: the device has the request and prepares its reply. */
static void si_transfer_request(GcnSi* si, const GcnSiDevices* devices) {
    const u32 chan = si->xfer_chan;
    if (si->xfer_device)
        si->xfer_result = devices && devices->transfer &&
            devices->transfer(devices->user, chan, si->xfer_turn, si->xfer_buf, si->xfer_tx, si->xfer_rx,
                              &si->xfer_finish);
    else if ((si->xfer_result = si->ch[chan].connected) != 0)
        si_pad_command(si, chan, si->xfer_buf);
    si->xfer_stage = GCN_SI_XFER_REPLY;
}

/* REPLY point: the reply is in the I/O buffer and TCINT latches; a device
 * that did not answer gives COMERR + NOREP, as before. */
static void si_transfer_complete(GcnSi* si, const GcnSiDevices* devices) {
    const u32 chan = si->xfer_chan;
    si->xfer_stage = GCN_SI_XFER_IDLE;
    si->comcsr &= ~GCN_SI_CSR_TSTART;
    if (si->xfer_result) {
        memcpy(si->iobuf, si->xfer_buf, si->xfer_rx);
        si->comcsr &= ~GCN_SI_CSR_COMERR;
        if (si->xfer_device && devices && devices->finish)
            devices->finish(devices->user, chan, si->xfer_due, si->xfer_finish);
    } else {
        si->comcsr |= GCN_SI_CSR_COMERR;
        si->ch[chan].norep = 1;
    }
    si->comcsr |= GCN_SI_CSR_TCINT;
    si_update_interrupts(si);
}

void gcn_si_advance(GcnSi* si, u64 now, const GcnSiDevices* devices) {
    if (now > si->now_cycles) si->now_cycles = now;
    while (si->xfer_stage != GCN_SI_XFER_IDLE) {
        if (si->xfer_stage == GCN_SI_XFER_REQUEST) {
            if (si->xfer_turn > si->now_cycles) return;
            si_transfer_request(si, devices);
        } else {
            if (si->xfer_due > si->now_cycles) return;
            si_transfer_complete(si, devices);
        }
    }
}

u64 gcn_si_deadline(const GcnSi* si, u64 now) {
    if (si->xfer_stage == GCN_SI_XFER_IDLE) return UINT64_MAX;
    const u64 at = si->xfer_stage == GCN_SI_XFER_REQUEST ? si->xfer_turn : si->xfer_due;
    return at > now ? at - now : 1u;
}

void gcn_si_tick(u64 absolute_cycles) {
    if (s_si) gcn_si_advance(s_si, absolute_cycles, NULL);
}

u32 gcn_si_read(void* user, CPUState* cpu, u32 addr, u8 size) {
    (void)cpu; (void)size;
    GcnSi* si = (GcnSi*)user;
    u32 off = addr - GCN_SI_BASE;

    if (off < 0x30u) {                      /* channel out / in_hi / in_lo */
        u32 n = off / GCN_SI_CH_STRIDE;
        u32 sub = off % GCN_SI_CH_STRIDE;
        GcnSiChannel* c = &si->ch[n];
        if (sub == 0x4u || sub == 0x8u) {
            c->rdst = 0;                    /* reading input clears read-status */
            u32 v = (sub == 0x4u) ? c->in_hi : c->in_lo;
            si_update_interrupts(si);       /* cleared RDST may drop RDSTINT */
            return v;
        }
        return c->out;
    }

    switch (off) {
    case GCN_SI_POLL:  return si->poll;
    case GCN_SI_COMCSR: {
        /* Pure DirectRead (SI.cpp:364): RDST/RDSTINT are re-armed ONLY by a
         * scheduled beam poll (gcn_si_beam_poll) now, never by a register read.
         * RDSTINT is derived from the live RDST bits on every read (SI.cpp:
         * 98-108) but that derivation has no side effect — it just reflects
         * whatever the last poll (or input-buffer read) left behind. */
        u32 v = si->comcsr & ~GCN_SI_CSR_RDSTINT;
        if (si_any_rdst(si)) v |= GCN_SI_CSR_RDSTINT;
        return v;
    }
    case GCN_SI_SISR: {
        /* Pure DirectRead of m_status_reg (SI.cpp:393): no side effect. RDST and
         * NOREP are both real per-channel latches (GcnSiChannel.rdst/.norep):
         * RDST is latched by gcn_si_beam_poll (scheduled off the VI beam,
         * VideoInterface.cpp:950-968 / SI.cpp:529-548) and cleared by reading
         * that channel's input buffer; NOREP is latched the same way (or by a
         * disconnected-channel TSTART, si_run_buffer) and cleared by a SISR W1C
         * write (gcn_si_write). A read here only OBSERVES the current latches,
         * it never re-polls. The IPL's PAD path tests RDST0 through SISR only
         * (SIGetResponseRaw: read SISR -> RDST set? -> read in_hi/in_lo); it now
         * genuinely sees RDST0 only once the beam's next scheduled poll has
         * actually run, not on every read. */
        u32 derived = 0;
        for (u32 n = 0; n < GCN_SI_CHANNELS; n++)
            derived |= GCN_SI_RDST_BIT(n) | GCN_SI_NOREP_BIT(n);
        u32 v = si->sisr & ~derived;
        for (u32 n = 0; n < GCN_SI_CHANNELS; n++) {
            if (si->ch[n].rdst)  v |= GCN_SI_RDST_BIT(n);
            if (si->ch[n].norep) v |= GCN_SI_NOREP_BIT(n);
        }
        return v;
    }
    case GCN_SI_EXILK: return si->exilk;
    default: break;
    }

    if (off >= GCN_SI_IOBUF && off < GCN_SI_SIZE) {
        u32 v = 0; u32 p = off - GCN_SI_IOBUF;
        for (u32 i = 0; i < (u32)size && p + i < sizeof si->iobuf; i++)
            v |= (u32)si->iobuf[p + i] << (24u - 8u * i);
        return v;
    }
    return 0;
}

void gcn_si_write(void* user, CPUState* cpu, u32 addr, u32 value, u8 size) {
    (void)cpu;
    gcn_si_write_devices((GcnSi*)user, addr, value, size, NULL);
}

void gcn_si_write_devices(GcnSi* si, u32 addr, u32 value, u8 size, const GcnSiDevices* devices) {
    u32 off = addr - GCN_SI_BASE;

    if (off < 0x30u) {                      /* channel out / in_hi / in_lo */
        u32 n = off / GCN_SI_CH_STRIDE;
        u32 sub = off % GCN_SI_CH_STRIDE;
        GcnSiChannel* c = &si->ch[n];
        if (sub == 0x0u)      c->out = value;
        else if (sub == 0x4u) c->in_hi = value;
        else                  c->in_lo = value;
        return;
    }

    switch (off) {
    case GCN_SI_POLL:  si->poll = value; return;
    case GCN_SI_COMCSR:
        si->comcsr = (si->comcsr & ~GCN_SI_CSR_PERSIST) | (value & GCN_SI_CSR_PERSIST);
        if (value & GCN_SI_CSR_TCINT) si->comcsr &= ~GCN_SI_CSR_TCINT;  /* W1C ack */
        /* RDSTINT is derived from RDST, not stored — its write-1 ack is absorbed
         * by recomputation on the next read (SI.cpp:375-378). */
        /* TSTART is a status bit: a COMCSR write without it never clears a
         * transfer in flight (SI.cpp:364-391 keeps m_com_csr.TSTART). */
        if (value & GCN_SI_CSR_TSTART)
            si_start_transfer(si, devices);      /* busy; TCINT latches at REPLY */
        /* Mask/ack changes and a completed transfer's TCINT all move the line
         * (SI.cpp CSR write handler ends in UpdateInterrupts:390). */
        si_update_interrupts(si);
        return;
    case GCN_SI_SISR:
        /* Error bits are write-1-to-clear; NOREP is the same W1C shape but
         * lives per-channel (SI.cpp:398-433) rather than in si->sisr. WR
         * triggers per-channel SendCommand (mode/rumble) and self-clears. The
         * IPL boot path does not use WR yet, so we clear it and defer
         * SendCommand until the oracle shows it. */
        si->sisr &= ~(value & 0x0FFFFFFFu);
        for (u32 n = 0; n < GCN_SI_CHANNELS; n++)
            if (value & GCN_SI_NOREP_BIT(n)) si->ch[n].norep = 0;
        si_update_interrupts(si);       /* SI.cpp:355 SISR write -> UpdateInterrupts */
        return;
    case GCN_SI_EXILK: si->exilk = value; return;
    default: break;
    }

    if (off >= GCN_SI_IOBUF && off < GCN_SI_SIZE) {
        u32 p = off - GCN_SI_IOBUF;
        for (u32 i = 0; i < (u32)size && p + i < sizeof si->iobuf; i++)
            si->iobuf[p + i] = (u8)(value >> (24u - 8u * i));
        return;
    }
}
