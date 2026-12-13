/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Serial Interface (SI) model — controllers + the SI/EXI clock lock.
 *
 * The SI drives the four controller ports. Register + bit semantics are
 * transcribed from Dolphin's SerialInterface (oracle/dolphin/.../SI/SI.{h,cpp}
 * and SI_DeviceGCController.cpp), our independent oracle.
 *
 * Two things the IPL boot path exercises:
 *   - SIEXILK (0xCC00643C): the SI/EXI clock lock — plain read/write control
 *     register (early boot writes it and reads it back).
 *   - SICOMCSR (0xCC006434) RDSTINT: the IPL reads the communication CSR and the
 *     oracle returns bit 28 (RDSTINT) set. RDSTINT is DERIVED: it is 1 whenever
 *     any channel's RDST ("read status") bit is set (SI.cpp UpdateInterrupts).
 *     RDST is latched by Dolphin's continuous VI-driven background poll whenever
 *     a connected controller's GetData() returns Success (SI.cpp:536) and cleared
 *     by reading that channel's input buffer (SI.cpp:344-357).
 *
 * Beam-scheduled poll model (retires the earlier timing-free replay). Dolphin
 * does NOT poll on register reads: SICOMCSR and SISR are plain DirectReads of
 * stored state (SI.cpp:364,393) — a read never mutates anything. The poll
 * itself is scheduled off the VI beam (VideoInterface.cpp:950-968), which we
 * already model (vi.c half_line_count / vi_advance_halfline):
 *   - Every halfline, vi.c fires its si_poll_hook (vi.h GcnViSiPollFn) with the
 *     CURRENT (pre-increment) half_line_count and whether this halfline is a
 *     field boundary — unconditionally, independent of any SI register access.
 *     gcn_si_beam_poll (below) is that hook.
 *   - If half_line_count == next_poll_halfline: run one poll (si_poll: GetData
 *     on every channel, SI.cpp:529-548) then end in UpdateInterrupts
 *     (SI.cpp:550, our si_update_interrupts), then reschedule
 *     next_poll_halfline += 2*SIPOLL.X halflines (VideoInterface.cpp:959,
 *     SI.cpp GetPollXLines — SIPOLL.X is USIPoll bits 16-25, GCN_SI_POLL_X_*
 *     below; EN0-3 do NOT gate this poll, they only gate SendCommand on an
 *     SISR.WR write). X multiplies rather than divides, so X==0 just parks the
 *     schedule at the current halfline (next matched only by the field-
 *     boundary reset below) — never a div-by-zero or a spin.
 *   - If this halfline is a field boundary: next_poll_halfline is
 *     unconditionally reset to half_line_count + GCN_SI_NUM_HALF_LINES_FOR_POLL
 *     (VideoInterface.cpp:968, "first results start at vsync"), overriding
 *     whatever the periodic reschedule above just computed — checked in that
 *     order, matching Update()'s statement order exactly.
 * Dolphin keeps this schedule state (m_half_line_of_next_si_poll) on the VI
 * object, but nothing feeds it besides half_line_count and the boundary flag
 * (both passed into the hook), so it lives here (next_poll_halfline, below)
 * instead — vi.c stays free of any si.h dependency, mirroring the
 * GcnPiFifoResetFn / irq-trampoline pattern. Per SI.cpp:529-548, one poll:
 *   - a connected controller answers GetData()==Success: latch RDST and deposit
 *     its pad report into that channel's in_hi/in_lo (SI.cpp:536, the same
 *     neutral bytes CMD_DIRECT returns — factored into si_pad_report so the
 *     polled and direct-command paths cannot drift). RDST is transiently 0
 *     between an input-buffer read and the next poll that re-arms it.
 *   - a channel with no device answers GetData()==ErrorNoResponse (SI_DeviceNull
 *     .cpp:20): SetNoResponse latches NOREP for that channel (SI.cpp:538-539) —
 *     a genuine per-channel latch (GcnSiChannel.norep), same lifecycle as RDST:
 *     set at poll time, cleared by a SISR W1C write (SI.cpp:398-433, mirrored
 *     in gcn_si_write), and re-set only by the NEXT scheduled poll — no longer
 *     re-derived from `connected` on every read (that would show NOREP live
 *     regardless of the beam schedule, which is not what Dolphin does). TSTART
 *     against a disconnected channel latches it too (RunSIBuffer's negative-
 *     response path also calls SetNoResponse, SI.cpp:191-192) — si_run_buffer
 *     mirrors that.
 * Dolphin's default config connects a standard controller on channel 0 only, so
 * ch0 reads RDST=1 (=> RDSTINT) with the neutral report once a poll has run,
 * and ch1-3 read NOREP. A wrong controller-presence choice diverges loudly
 * from the oracle — presence here is the modeled hardware state, never a fudge.
 * gcn_si_init seeds next_poll_halfline = GCN_SI_NUM_HALF_LINES_FOR_POLL (the
 * same "first sampling starts at vsync" Dolphin seeds at Preset — VI.cpp:175)
 * WITHOUT an extra manual poll call: the beam reaches that halfline (and any
 * SIPOLL-default periodic polls after it, SI.cpp:275-276 default X=492, also
 * modeled at init below) well before the IPL's first SISR read deep into BS2
 * init, so RDST0 is genuinely poll-latched by then — not special-cased.
 */
#ifndef GCN_SI_SI_H
#define GCN_SI_SI_H

#ifdef GCNLLR_SI_DEVICE_ONLY
#include "common/scalars.h"
typedef struct CPUState CPUState;
#else
#include "cpu/cpu.h"
#endif

#define GCN_SI_BASE      0xCC006400u
#define GCN_SI_SIZE      0x100u        /* channel regs + control + 128B I/O buf */
#define GCN_SI_CHANNELS  4u
#define GCN_SI_CH_STRIDE 0x0Cu         /* out / in_hi / in_lo per channel */

/* Register offsets (YAGCD / Dolphin SI.cpp:37-56). */
#define GCN_SI_POLL      0x30u         /* SIPOLL   */
#define GCN_SI_COMCSR    0x34u         /* SICOMCSR: communication control/status */
#define GCN_SI_SISR      0x38u         /* SISR: status (per-channel RDST + errors) */
#define GCN_SI_EXILK     0x3Cu         /* SIEXILK: SI/EXI clock lock */
#define GCN_SI_IOBUF     0x80u         /* SI I/O buffer (128 bytes) */

/* SIPOLL bits (SI.h USIPoll:137-153). X is "polls per X lines" — GetPollXLines
 * returns it raw, un-gated by EN0-3 (those only gate SendCommand on WR). */
#define GCN_SI_POLL_X_SHIFT   16u
#define GCN_SI_POLL_X_MASK    0x3FFu   /* BitField<16,10,u32> */
/* Dolphin's power-on default (SI.cpp Init:275-276), before the IPL ever
 * writes SIPOLL: X=492 polls-per-line period, all EN/VBCPY/Y bits 0. */
#define GCN_SI_POLL_DEFAULT   (492u << GCN_SI_POLL_X_SHIFT)
/* VideoInterface.cpp:56: NUM_HALF_LINES_FOR_SI_POLL = (7*2)+1 — halflines from
 * a field boundary to that field's first scheduled poll. */
#define GCN_SI_NUM_HALF_LINES_FOR_POLL 15u

/* SICOMCSR bits (raw u32; SI.h:156-180). */
#define GCN_SI_CSR_TSTART     0x00000001u
#define GCN_SI_CSR_CHANNEL    0x00000006u  /* transfer channel select */
#define GCN_SI_CSR_INLNGTH    0x00007F00u
#define GCN_SI_CSR_OUTLNGTH   0x007F0000u
#define GCN_SI_CSR_RDSTINTMSK 0x08000000u
#define GCN_SI_CSR_RDSTINT    0x10000000u  /* read-status interrupt (derived) */
#define GCN_SI_CSR_COMERR     0x20000000u  /* communication error (no response) */
#define GCN_SI_CSR_TCINTMSK   0x40000000u
#define GCN_SI_CSR_TCINT      0x80000000u  /* transfer-complete interrupt (W1C) */

/* Writable/persistent SICOMCSR fields (the rest are status or W1C). */
#define GCN_SI_CSR_PERSIST \
    (GCN_SI_CSR_CHANNEL | GCN_SI_CSR_INLNGTH | GCN_SI_CSR_OUTLNGTH | \
     GCN_SI_CSR_RDSTINTMSK | GCN_SI_CSR_TCINTMSK)

/* SISR bits (SI.h:183-219). WR triggers SendCommand on all channels. */
#define GCN_SI_SR_WR          0x80000000u
/* RDST bit for channel n (SI.cpp GetRDSTBit): ch0=0x20000000 .. ch3=0x20. */
#define GCN_SI_RDST_BIT(n)    (0x20000000u >> ((n) * 8u))
/* NOREP (no-response error) bit for channel n (SI.h USIStatusReg NOREP0..3:
 * bit27,19,11,3): ch0=0x08000000 .. ch3=0x08 — 0x08 in each per-channel byte. */
#define GCN_SI_NOREP_BIT(n)   (0x08000000u >> ((n) * 8u))

/* Controller mode (SI_DeviceGCController.h:49): default 3. */
#define GCN_SI_CTRL_MODE_DEFAULT 3u

/* GC pad button bits (SI_DeviceGCController.h PadButton / GCPadStatus.h,
 * verified against oracle/dolphin/Source/Core/InputCommon/GCPadStatus.h). ORed
 * with PAD_USE_ORIGIN (0x0080) by MapPadStatus regardless of which of these
 * are set — see GCN_SI_PAD_USE_ORIGIN below. */
#define GCN_SI_PAD_LEFT   0x0001u
#define GCN_SI_PAD_RIGHT  0x0002u
#define GCN_SI_PAD_DOWN   0x0004u
#define GCN_SI_PAD_UP     0x0008u
#define GCN_SI_PAD_Z      0x0010u
#define GCN_SI_PAD_R      0x0020u
#define GCN_SI_PAD_L      0x0040u
#define GCN_SI_PAD_A      0x0100u
#define GCN_SI_PAD_B      0x0200u
#define GCN_SI_PAD_X      0x0400u
#define GCN_SI_PAD_Y      0x0800u
#define GCN_SI_PAD_START  0x1000u
/* PAD_USE_ORIGIN (GCPadStatus.h): MapPadStatus ORs this into the button word
 * unconditionally (SI_DeviceGCController.cpp:234) — it coexists with every
 * real button bit above, it is never itself a "button pressed" signal. */
#define GCN_SI_PAD_USE_ORIGIN 0x0080u

/* Injectable pad state for one GameCube controller.
 * Defaults to the power-on-neutral report: no buttons, sticks centered,
 * triggers released (GCPadStatus.h MAIN/C_STICK_CENTER = 0x80). si_pad_report
 * packs these into the SI_DeviceGCController mode-3 hi/lo words exactly as
 * MapPadStatus/GetData do (SI_DeviceGCController.cpp:178-236). */
typedef struct {
    u16 buttons;      /* raw GCN_SI_PAD_* bits, no PAD_USE_ORIGIN (added at report time) */
    u8  stick_x;      /* main stick X, default 0x80 (centered)       */
    u8  stick_y;      /* main stick Y, default 0x80 (centered)       */
    u8  substick_x;   /* C-stick X, default 0x80 (centered)          */
    u8  substick_y;   /* C-stick Y, default 0x80 (centered)          */
    u8  trigger_l;    /* analog L, default 0 (released)              */
    u8  trigger_r;    /* analog R, default 0 (released)               */
} GcnSiPadInput;

#define GCN_SI_PAD_INPUT_NEUTRAL { 0, 0x80, 0x80, 0x80, 0x80, 0, 0 }

typedef struct {
    u32 out;         /* SI_CHANNEL_n_OUT  (poll/command word)      */
    u32 in_hi;       /* SI_CHANNEL_n_IN_HI                          */
    u32 in_lo;       /* SI_CHANNEL_n_IN_LO                          */
    u8  connected;   /* 1 = standard GC controller present          */
    u8  rdst;        /* latched read-status for this channel        */
    u8  norep;       /* latched no-response (SetNoResponse, SI.cpp:70-87):
                       * set on a poll/TSTART that finds no device, cleared by
                       * a SISR W1C write, re-set by the NEXT poll — a real
                       * latch, not re-derived from `connected` on every read */
    u8  mode;        /* controller reporting mode                   */
} GcnSiChannel;

/* Level change on the SI->PI interrupt line (level: 1 assert, 0 deassert). */
typedef void (*GcnSiIrqFn)(void* user, int level);

/* ---- Command-buffer (TSTART) transfer wire time ----
 * A TSTART transfer occupies the Joy Bus for its wire time: TSTART stays set
 * (busy) and TCINT latches only when the reply's last bit has arrived.
 * Times are guest core cycles (486 MHz, Dolphin SystemTimers ticks/s).
 *
 * Device ports (GcnSiDevices: linked Game Boy Advance handhelds) use
 * Dolphin's GBA link timing, SI_Device.cpp:31-34 and :101-137
 * (SIDevice_GetGBATransferTime): console bytes at GC_BITS_PER_SECOND=200000,
 * handheld bytes at GBA_BITS_PER_SECOND=250000, plus the two stop bits
 * GC_STOP_BIT_NS=6500 + GBA_STOP_BIT_NS=14000. Dolphin counts bytes per
 * command; every command the handheld answers has exactly the COMCSR
 * lengths used here (0x00/0xFF 1->3, 0x14 1->5, 0x15 5->1):
 *   0x14 read : 1*8/200k + 5*8/250k + 20.5 us = 40 + 160 + 20.5 = 220.5 us
 *   0x15 write: 5*8/200k + 1*8/250k + 20.5 us = 200 + 32 + 20.5 = 252.5 us
 *   0x00/0xFF : 1*8/200k + 3*8/250k + 20.5 us = 40 +  96 + 20.5 = 156.5 us
 * With the SDK's 60 us GBA delay (__GBA delay, OSMicrosecondsToTicks(60);
 * SITransfer fires at XferTime[chan]+delay, and CompleteTransfer stamps
 * XferTime at the TC interrupt) consecutive starts are >= 280.5 / 312.5 us.
 *
 * Standard controllers use the hardware bit time Dolphin's RunSIBuffer
 * documents but does not model (SI.cpp:179-185): 4 us per bit, request and
 * response each ending in a stop bit, (N*8+1 + M*8+1) * 4 us, controller
 * processing time K unknown and taken as 0. 0x00 status 1->3: 136 us;
 * 0x40 direct 3->8 and 0x41/0x42 origin 1->10: 360 us.
 *
 * Each transfer has two guest-time points: REQUEST ends when the console's
 * request and its stop bit have reached the device (the device latches the
 * request and starts its reply); REPLY ends when the reply's stop bit has
 * reached the console (device end-of-transfer flags, TCINT). The host
 * delivers time through gcn_si_advance and wakes at gcn_si_deadline; nothing
 * waits in host time. A channel with no device at all answers at once, as
 * SI_DeviceNull's RunBuffer -1 does in Dolphin (SI.cpp:187-193).
 * Mid-transfer reads: SICOMCSR shows TSTART=1 with TCINT/COMERR as last
 * acknowledged; SISR and the I/O buffer are unchanged until REPLY (Dolphin's
 * GBA device writes its reply only in ReceiveResponse, SI_DeviceGBAEmu.cpp:
 * 50-110). The beam poll runs independently of a transfer, as Dolphin's
 * UpdateDevices (SI.cpp:505-552) never consults TSTART; device ports are not
 * polled. A second TSTART restarts (see si_start_transfer). */
#define GCN_SI_CORE_HZ            486000000ull
#define GCN_SI_GC_BITS_PER_SECOND 200000ull   /* SI_Device.cpp:31 */
#define GCN_SI_GBA_BITS_PER_SECOND 250000ull  /* SI_Device.cpp:32 */
#define GCN_SI_GC_STOP_BIT_NS     6500ull     /* SI_Device.cpp:33 */
#define GCN_SI_GBA_STOP_BIT_NS    14000ull    /* SI_Device.cpp:34 */
#define GCN_SI_PAD_BIT_NS         4000ull     /* SI.cpp:183, 4 us per bit */
enum { GCN_SI_XFER_IDLE = 0u, GCN_SI_XFER_REQUEST = 1u, GCN_SI_XFER_REPLY = 2u };

typedef struct {
    GcnSiChannel ch[GCN_SI_CHANNELS];
    u32 poll;        /* SIPOLL   */
    u32 comcsr;      /* SICOMCSR persistent bits (masks/lengths/TCINT/COMERR) */
    u32 sisr;        /* SISR error/WR bits (RDST computed on read)  */
    u32 exilk;       /* SIEXILK  */
    u8  iobuf[128];  /* SI I/O buffer for TSTART transfers          */
    int irq_level;   /* last SI->PI line level (edge detect for the ring) */
    /* In-flight TSTART transfer (Dolphin's pending SITransferPending event).
     * Guest state: saved and restored with the register file above. Channel
     * and lengths are latched at TSTART; xfer_buf holds the latched request
     * and, after REQUEST, the reply that lands in iobuf at REPLY. */
    u64 now_cycles;  /* core clock last delivered by gcn_si_advance */
    u64 xfer_start, xfer_turn, xfer_due;
    u32 xfer_finish; /* device end-of-transfer code from the REQUEST point */
    u8  xfer_stage, xfer_chan, xfer_device, xfer_result;
    u32 xfer_tx, xfer_rx;
    u8  xfer_buf[128];
    GcnSiIrqFn irq;  /* sink for the SI interrupt line (boot.c -> PI) */
    void*      irq_user;
    GcnSiPadInput input; /* debug-surface-injected report (see gcn_si_set_input) */
    GcnSiPadInput other_inputs[GCN_SI_CHANNELS - 1];
    u32 next_poll_halfline; /* beam halfline the next SI poll is scheduled for
                              * (Dolphin's m_half_line_of_next_si_poll, parked
                              * here — see the header's beam-schedule doc) */
} GcnSi;

/* Optional command-driven devices. Host wiring is supplied by the caller
 * and never serialized with the SI register file. Lengths are in bytes
 * from the console perspective. `cycle` is the absolute core cycle of the
 * point on the wire (see the wire-time doc above), never the host's later
 * service time. `transfer` runs when the request has arrived: the device
 * latches it, writes its reply in place and may store an end-of-transfer
 * code in *finish; false means no response (COMERR + NOREP at REPLY).
 * `finish` (optional) runs with that code when the reply has arrived. */
typedef bool (*GcnSiTransferFn)(void* user, u32 port, u64 cycle, u8* buffer, u32 out_size, u32 in_size,
                                u32* finish);
typedef void (*GcnSiFinishFn)(void* user, u32 port, u64 cycle, u32 finish);
typedef struct {
    GcnSiTransferFn transfer;
    GcnSiFinishFn finish;
    void* user;
    u32 ports;
} GcnSiDevices;

void gcn_si_write_devices(GcnSi* si, u32 addr, u32 value, u8 size, const GcnSiDevices* devices);
void gcn_si_beam_poll_devices(GcnSi* si, u32 halfline, int field, const GcnSiDevices* devices);
/* Wire time of one transfer: total cycles, and *request (optional) the
 * cycles until the request point. `device` selects the device-port rates. */
u64  gcn_si_transfer_cycles(bool device, u32 out_size, u32 in_size, u64* request);
/* Deliver the core clock (monotonic): records it as the start time of a
 * later TSTART and runs every transfer point at or before `now`. */
void gcn_si_advance(GcnSi* si, u64 now, const GcnSiDevices* devices);
/* Cycles from `now` to the next transfer point; UINT64_MAX when idle, 1 when
 * already due (the DI pending-read convention). */
u64  gcn_si_deadline(const GcnSi* si, u64 now);
/* LLE dispatch loop: gcn_si_advance on the registered instance, no devices
 * (mirrors gcn_vi_tick's absolute running total). */
void gcn_si_tick(u64 absolute_cycles);
void gcn_si_init(GcnSi* si);
/* Register the SI interrupt-line sink (boot.c trampoline into PI INT_CAUSE_SI). */
void gcn_si_set_irq(GcnSi* si, GcnSiIrqFn fn, void* user);
u32  gcn_si_read(void* user, CPUState* cpu, u32 addr, u8 size);
void gcn_si_write(void* user, CPUState* cpu, u32 addr, u32 value, u8 size);
/* VI-beam per-halfline hook (GcnViSiPollFn, vi.h): matches the Update() schedule
 * transcribed in the header doc above. Wired in boot.c via
 * gcn_vi_set_si_poll_hook(&vi, gcn_si_beam_poll, &si) so vi.c never includes
 * si.h. `user` is the GcnSi*. */
void gcn_si_beam_poll(void* user, u32 half_line_count, int is_at_field_boundary);

/* Replace the whole injected pad state (debug-surface setter). */
void gcn_si_set_input(GcnSi* si, const GcnSiPadInput* input);
/* Reset the injected pad state to the power-on-neutral report. */
void gcn_si_reset_input(GcnSi* si);
/* Set one controller's report and presence. NULL disconnects that port. */
bool gcn_si_set_port(GcnSi* si, u32 port, const GcnSiPadInput* input);
bool gcn_si_debug_set_port(u32 port, const GcnSiPadInput* input);
bool gcn_si_host_set_port(u32 port, const GcnSiPadInput* input);

/* ---- debug-server singleton accessors (mirrors vi.c's s_vi / gcn_vi_xfb_info:
 * the debug server has no other handle to the live SI instance boot.c owns) ---- */
/* Apply a partial patch to the registered SI instance's injected pad state:
 * each `have_*` flag selects whether the matching field is overwritten (0 =
 * leave unchanged). `reset` (if set) restores neutral and ignores every other
 * argument. Returns 0 if no SI is registered yet (server queried before boot
 * wired it up), else 1. */
int gcn_si_debug_set_input(int have_buttons, u32 buttons,
                            int have_stick_x, u32 stick_x,
                            int have_stick_y, u32 stick_y,
                            int have_substick_x, u32 substick_x,
                            int have_substick_y, u32 substick_y,
                            int have_trigger_l, u32 trigger_l,
                            int have_trigger_r, u32 trigger_r,
                            int reset);
/* Current injected pad state of the registered SI instance. Returns 0 (out
 * left neutral) if none is registered yet. */
int gcn_si_debug_get_input(GcnSiPadInput* out);
/* Diagnostic playback through real SI reports; ordered future VI fields. */
int gcn_si_debug_schedule_input(u64 field, const GcnSiPadInput* input);
void gcn_si_debug_schedule_state(u64* field, u32* pending, u64* applied);

#endif /* GCN_SI_SI_H */
