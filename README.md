# gc-wii-core

VI consumers may register `gcn_vi_set_scanout_hook` to observe the framebuffer
at the start of active video, after the guest-programmed equalization and
pre-blanking region. Field pacing, SI polls and retrace interrupts retain their
existing boundaries. The active-video event also participates in beam skipping;
no host delay or additional guest time is introduced. The `GCN_WINDOW` host
presenter samples the XFB at the same active-video point (a new copy or a
flip to another framebuffer presents); its input/status poll keeps the field
boundary.

`gc_wii/di_read_timing.h` exposes the maintained optical read-delay and read-ahead
policy to native disc consumers. Callers own its guest clock, buffer state and
completion scheduling; the helper performs no host I/O or waits. The reference
DI device uses the same implementation and retains its existing register/state
layout.

The optional `gcnllr_native_gx_ui_transform(sx,sy,ax,ay)` entry scales GUI
projection and clipping about an anchor in whole-EFB coordinates after viewport
mapping. Identity is the default. It is independent of legacy uniform viewport
framing, and its state participates in same-process renderer checkpoints.

`GCNLLR_DISPLAY_FILL_WINDOW` selects adaptive presentation independently of a
guest-memory aspect publication address. Existing consumers using
`GCNLLR_DISPLAY_PIXEL_ASPECT` retain their framing behavior.

The native-first CPU fallback uses the instruction semantics in
`powerpc-recomp-core/include/powerpc/interpreter.inc`. Consumers must supply a
PowerPC core containing that interface through `GC_WII_POWERPC_CORE_DIR`.
Instruction accounting and native-miss capture remain owned by this runtime.

Interpreter instruction fetch and decode lookahead read mapped RAM/ROM only;
they never enter the data-device bus. An unbacked or unaligned executed fetch
stops with a diagnostic (the current floor does not deliver ISI). Speculative
cache-loop lookahead simply declines batching when a word is unavailable.
DI INQUIRY validates its complete RAM destination before DMA and completes an
invalid destination through the drive's DEINT path, without a PPC data fault.

`GCN_DIAGNOSTIC_RINGS` and `GCN_COST_RING` are development build properties,
both off for player builds. Disabling history preserves the functional XFB
publication counter. Shared maintainer tools live in `tools/debug_transport.py`,
`tools/artifact_closure.py` and `tools/workflow_support.py`; engines import these
implementations from their pinned runtime core.

Current licensing and the grant for existing owner contributions are documented in [LICENSE-SCOPE.md](LICENSE-SCOPE.md).

Shared low-level machine/device source package extracted from `mstan/gcnllr`
commit `f07bfb9515082a964c36a4bbafb095dbb2d584b7`, directory
`third_party/lle/runtime`. Original runtime sources are unchanged. The initial
package retains the GameCube executable and reference GX renderer as compatible
consumers; it does not establish a working Wii machine.

Consumers add this directory through CMake. Supply `GC_WII_POWERPC_CORE_DIR`,
`GC_WII_IPL_TOOLS_DIR` and `GC_WII_TRACE_INCLUDE_DIR` when using a layout other
than gcnllr's. The IPL descrambler and trace-format header are included with
their original provenance. DSP instruction execution comes from the pinned `gc-dsp-core`
submodule; initialize submodules recursively.

The reusable low-level implementations cover memory/CPU glue, native REL
binding/invalidation, portable allocation/write epochs, interrupts,
GX/FIFO/VI, DSP registers, AI, disc, EXI, SI and persistence. Console composition,
memory-map extensions, firmware policy and host integration remain consumers'
responsibility. Wii-specific IOS, NAND, IPC and input integration is pending.

The package retains its GPL license and imported file notices. DSP ancestry is
documented in `dsp_lle/UPSTREAM.md`. Firmware, games, generated guest code and
native saves must never be committed.

The native Aurora GX service is in `native/gx`, with its consumer memory and
completion ABI in `include/gcnllr/native_gx.h`. Its donor dependency graph is
supplied by the consumer. Wii address fields are a separate build selection;
GameCube defaults and the software GX reference remain available. See the
service README for the explicit bank callbacks and focused GPU check.

CP initialization can select Wii FIFO address masks while the existing entry
point retains GameCube masks. Gather bursts resolve main-memory banks through
the shared bus, and consumers may supply an ordered drain hook. The extracted
audio-DMA register/pump functions serve both the legacy DSP wrapper and native
consumers, with explicit transfer periods and optional multi-bank CPU memory.

The portable row/token ownership manager in `resident_memory.h` and
`src/resident_memory.c` is shared from gcnllr commit
`87dd82c54f72724e5e42f1479f8abf4ee4aaee99`, with its MIT notices retained.
Consumers own memory-access guards and physical-bank normalization; merely
publishing a retained generation does not make stale RAM safe to access.

CPU DMAU/DMAL transfers use the locked-L1 backing and the ordinary memory bus,
including MEM2 when supplied by a Wii consumer. Split block lengths, the
zero-length 128-line encoding, direction and the self-clearing trigger are
modeled. Transfers complete synchronously; hardware queue latency is not
modeled. Writes retain native-code invalidation and reservation handling.

The shared native providers retain both the owned-VI and typed-output profiles.
`GCNLLR_NATIVE_TYPED_OUTPUT` selects the typed frame/raster presentation owner;
GPU-owned display/copy profiles retain their established ownership contracts.
Native GX ABI 13 assigns distinct capability bits to display color and serial
RAM writes, and rejects older provider layouts at lookup. The shared resident
memory manager also exposes page bounds and partial-page observations, while
the domain scheduler supports the original four-domain callback profile and
an explicit Wii time domain under the same cached deadline owner.

## Consumer requirements

The native GX service (`native/gx`) requires two shared host cores from the
consumer, added before `native/gx/CMakeLists.txt` is included:
`recomp-input::core` (RetroPortingToolKit/recomp-input-core) for GameCube
controller policy and `retro-runtime::presentation`
(RetroPortingToolKit/recomp-presentation-core) for the scanout fit and pointer
mapping. Configuration fails without them. See `CHANGELOG.md`.

## Used by

Public repositories that pin this core as a submodule today:

- [wiillr](https://github.com/mstan/wiillr) — Nintendo Wii

---

<p align="center">
  <sub><b>R.A.I.D. — Retro AI Development</b> · a Discord for AI-assisted retro reverse-engineering, decomp &amp; recomp</sub>
</p>

<p align="center">
  <a href="https://discord.gg/Ad9BwSzctP"><img src=".github/raid-discord.png" alt="Join the Retro AI Development (R.A.I.D.) Discord" width="200"></a>
</p>
