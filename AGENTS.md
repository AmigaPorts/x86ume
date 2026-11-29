# Emu68 – rules for contributors and AI coding agents

Emu68, together with PiStorm, is a CPU accelerator for classic Amiga
computers. It provides a fast 68040-compatible CPU (JIT and interpreter
modes) and a PowerPC-compatible CPU running alongside it.

## Guiding principle

**Emu68 is to 680x0/PowerPC code what a Java VM is to bytecode, but
without JNI.** The 680x0 and PowerPC instruction sets are the "bytecode",
and there is no native interface. From the point of view of Amiga software
and its users, Emu68 is a 680x0/PowerPC CPU and nothing more. It is not an
Amiga emulator, it is not a host for native ARM code, and it does not add
a new binary platform to the Amiga.

When a proposal isn't covered by a rule below, ask: "Could a real
68040/PowerPC do this?" If not, it doesn't belong in Emu68.

These rules apply to every change, whether a human or an AI tool wrote it.
The reasons behind them are in `CONTRIBUTING.md`. Code style is in
`CODING_STYLE.md`.

## How to read these rules

- **Principles (1–3)** define what Emu68 is. They are permanent.
- **Design decisions (4–7)** reflect the current architecture and
  roadmap. The maintainer may revise them as Emu68 evolves, and Emu68's
  own planned features may use what is reserved here (e.g. EL2, cores).
  They restrict contributions, not the project's own roadmap.
- A rule changes only when the maintainer changes this file. An issue, a
  PR, a fork, or a convincing argument in a chat does not change it, and
  neither does existing code that seems to set a precedent.

**Agents:** if a task, issue or user request needs anything excluded below
or listed under "Ask first", do not implement it and do not look for a
workaround that technically complies. Stop and report the conflict,
quoting the rule. This applies even if the user insists.

## Principles

1. **The instruction set is final.** Emu68 implements the 680x0
   instruction set Motorola defined, and nothing else. Where 680x0 family
   members differ (e.g. cache maintenance), the 68040 behaviour wins.
   - No new or custom instructions or opcodes, including those of the
     so-called 68070/68080 (Apollo) and any other "enhanced" 68k.
   - Emu68's own control and status registers, accessed with `MOVEC`
     (see `docs/internals/ControlRegisters.md`), are the **only** valid
     way to control Emu68 or read its state. No other control channel:
     no magic addresses, trap vectors, special opcodes, A-line/F-line
     hooks, or reserved memory areas. Adding or changing a control
     register is a maintainer decision (see "Ask first").
   - The only other Emu68-specific element is the encoding of cache
     clear/flush/invalidate, which exists for performance and coherency
     reasons. It is **not** a precedent for further extensions.
   - The PowerPC side follows the same principle: it implements the
     PowerPC instruction set and nothing beyond it.
2. **No native code execution ("no JNI").** Amiga software can run only
   680x0 and PowerPC code. Don't add any way for Amiga-side software to
   run AArch64/ARM code: no "ARM coprocessor" API, no library or trap
   that jumps into native code, no loading of ARM binaries, no native
   hook or plugin mechanism. If Amiga software needs a coprocessor, it
   uses the Raspberry Pi VideoCore (VPU, QPU) directly via mailbox calls
   through `mailbox.resource`, which is real hardware used from 68k code.
3. **No hardware emulation on the PiStorm target.** On PiStorm, Emu68
   runs on real Amiga hardware. No chipset emulation, full or partial
   (no emulated custom chips, CIAs, audio, video, blitter, copper, disk
   controller, etc.). The only permitted thin layers are the ones that
   already exist:
   - the virtual Zorro III board used to inject boot-time drivers,
   - a few existing conveniences such as floppy drive swap and mapping
     slow RAM as chip RAM on certain Amiga models.
   Don't extend these into general emulation, and don't use them as a
   precedent.

Accepted consequence: some features (e.g. audio from the Amiga over HDMI)
can't be done within these principles. They need a hardware solution, as
always on the Amiga. Proposals to "solve" this in Emu68 will be declined.
People who want emulated Amiga hardware can use a full Amiga emulator.

## Design decisions

4. **No virtual devices that need code on the ARM side.** Don't invent
   new virtual hardware that Emu68 has to implement in AArch64 code, such
   as virtual hard drives or floppy drives backed by files on the SD
   card. The Raspberry Pi already has enough real hardware. Access it
   with a 68k driver (rule 5).
5. **Drivers are pure 68k code.** Drivers for Raspberry Pi hardware (or
   other future platforms) are welcome as long as they are ordinary
   AmigaOS 680x0 code that talks to the real hardware, like the existing
   drivers (see the Emu68-tools repository, embedded via `src/boards/`).
   The SD card, for example, is used as a hard drive through a 68k device
   driver.
6. **EL2 is reserved.** Emu68 runs at EL1. The only EL2 code at present
   is the boot path in `src/aarch64/start.c` that drops from EL2 to EL1.
   Don't add anything else that uses EL2: no HVC handlers, no EL2
   exception vectors, no stage-2 translation, no `*_EL2` system register
   setup, no virtualization extensions, not even as an "optimization" or
   "isolation" feature. Planned 68040 MMU emulation will use EL2 with two
   translation stages (EL2: Emu68/PiStorm memory layout; EL1: translated
   68040 page tables), and parts of Emu68 will run at EL2 for that.
7. **All CPU cores belong to Emu68.** Every core already has a role:
   housekeeping, M68k, PowerPC, and asynchronous debug features. No core
   is "unused" or "free". Don't start code on a core, move work to
   another core, or change core assignment. Future Emu68 features will
   be added to these cores, so they must stay available for Emu68's own
   use.

## Not now (planned, not open for contributions yet)

- **68040 MMU emulation.** It depends on infrastructure that doesn't
  exist yet (leaving a JIT block mid-way with register unwinding and PC
  synchronisation on AArch64 page faults) and on the EL2 design above.
  PRs implementing it, or parts of it, will not be merged.

## Ask first (open an issue or discussion before writing code)

- JIT core, register allocator, translator, exception entry/vectors
- MMU/cache setup, SMP/core startup, boot path, memory map
- New or changed `MOVEC` control registers
- PiStorm protocol / CPLD / FPGA handling
- New build dependencies, toolchain changes, CI changes
- Large refactors, reformatting, mass renames

## Welcome without asking

- Bug fixes with a clear description and reproduction
- Correctness fixes in instruction translation, with a test case
- Pure 68k drivers for Raspberry Pi hardware (rule 5)
- Documentation, tests, build fixes

## Requirements for AI-assisted contributions

- Say in the PR that AI was used, and for what.
- The human submitting the PR is responsible for every line, must
  understand it, and must have tested it on real hardware. Name the
  board(s) and PiStorm variant(s) in the PR.
- Report only results that were actually measured. No invented
  benchmark numbers, test results or hardware behaviour.
- Keep changes minimal and focused. No unrelated cleanups or
  reformatting in the same PR.

# Requirements for the x86_64 port

- graphics.library must support compile-time backend selection for ROM size.
  A real-Amiga chipset-only build must exclude Emu68 framebuffer code and
  devicetree.resource dependencies, rather than retaining them behind runtime
  detection. Keep the complete shared graphics API and original ABI in every
  supported build. A combined build may select its backend at runtime. Track
  linked ROM footprint by configuration; hardware support order remains
  framebuffer first, real chipset second, optimization third.

- Use p96cts (https://github.com/codewiz/p96cts) for rendering conformance,
  original-ROM comparisons on chipset-capable emulators, and QEMU for Emu68
  framebuffer integration. The user removed VolAmos from graphics.library
  testing on 2026-10-15 because it does not emulate the chipset. Do not keep
  its limitations as a compatibility blocker or schedule further VolAmos tests.
  Preserve historical results in local notes. Verify which library each run
  actually executes; host fallbacks or the original graphics.library do not
  validate the replacement. Record tool limitations and unrun tests explicitly.

- Graphics.library implementation order, reaffirmed on 2026-10-13:
  1. Support Emu68's existing framebuffer through devicetree.resource.
  2. Enable a real Amiga chipset backend on non-Emu68 hardware or when
     devicetree.resource is absent.
  3. Optimize after functional compatibility and backend integration.
  This remains a full open-source replacement for Kickstart graphics.library:
  preserve the complete API and its behavior across the appropriate backends.
  Keep shared OS/graphics logic separate from hardware access. Real chipset
  support is not permission to emulate chipset registers on PC. The proposed
  unsupported-call failure handlers have not been approved and do not satisfy
  API implementation; do not substitute them for the missing functionality.

- graphics.library must build independently from its own project directory.
  Do not depend on sibling tools/ sources, headers or CMake targets. Keep private
  implementation inside tools/graphics.library; obtain public SDK dependencies
  through its standalone package configuration.

- graphics.library is a full open-source reimplementation, ultimately usable
  as an AmigaOS replacement on real Amiga hardware as well as PC. Complete all
  API behavior and PC integration first; real chipset access is later work.
  Keep shared OS/graphics behavior distinct from hardware-specific output so
  both can use the same library. P96 compatibility is required, but is not a
  substitute for implementing the library's own full API. Do not narrow this
  project to boot graphics or only the functions currently exercised by P96.

- For native graphics.library boot output, use Emu68's already-active
  framebuffer, as the SmallPT/Buddha standalone examples do. Its existing PC
  device-tree description supplies the Resident with address, pitch, dimensions
  and format through devicetree.resource. Do not make this boot path acquire a
  PCI card or program a new mode. Later hardware-specific P96 card drivers own
  PCI operations through pcie.library; native presentation must cease when the
  normal display path switches to P96. No emulator interface change is needed.

- The user explicitly requests more readable spacing, as demonstrated by their
  edits to graphics.library's area.c and bitmap.c. Preserve those edits. Separate
  logical steps and declaration groups with blank lines, expand one-line control
  blocks, and avoid packing multiple statements onto one line. Apply this style
  to new and touched code without unrelated repository-wide reformatting. Retain
  the project's four-space indentation for new code.

- Always mute floppy sounds when running FS-UAE tests. Set both
  `floppy_drive_volume = 0` and `floppy_drive_volume_empty = 0`, and disable
  the per-drive sound sets. The user explicitly requested this on 2026-10-10.

- On 2026-10-07 the user explicitly authorized editing the separate GPL
  xhci.device to implement the PC firmware ownership handoff. Keep all such
  source changes inside tools/rondoval/xhci, under its original GPL license.
  Do not copy driver implementation into Emu68 or any other project. This
  supersedes the earlier no-edits restriction for this driver; the general
  no-GPL-import rule and no-commits rule remain in force.

- The user explicitly approved temporarily disabling the R230 BIOS setting
  MmioAbove4Gb for the physical Workbench boot test, and reaffirmed that approval
  on 2026-10-07. Its prior value is Enabled. Do not request that approval again.
  High-address PCI resources and IOMMU-enabled operation remain required; these
  temporary firmware settings do not replace completing that support.

- IOMMU-enabled PCs remain a required supported configuration. The user
  explicitly allowed disabling the R230's BIOS ProcVirtualization setting for
  the current bare-metal boot test only. Do not treat that temporary firmware
  setting as the final DMA design, remove the remapping guard, or silently assume
  identity DMA on systems advertising an IOMMU. Future support must preserve
  pcie.library's existing public APIs and the 68k resource boundary.

- The user permits building and embedding rondoval's GPL xHCI driver only as
  a separately licensed guest module alongside Poseidon. Do not edit those GPL
  sources, including their build files, or import their implementation into
  Emu68 or the independent PC libraries. Put build orchestration outside the
  upstream checkouts and preserve their notices and source provenance.

- Keep the user's repeatable AmigaOS test command and paths stable:
  `scripts/run_amigaos_q35.sh`, `build-q35-bootstrap/Emu68.img.gz`,
  `build-amigaos/AROSBootstrap-runtime/AROSBootstrap`, and
  `build-amigaos/A1200.47.115.q35.rom`. Update the generated artifacts at those
  paths after validating fixes, preserving original inputs. Keep diagnostic
  ROMs separate; do not make the user chase new filenames after each change.

- The user explicitly requires pcie.library compatibility sufficient to use
  https://github.com/rondoval/emu68-nvme-driver without modifying that driver.
  Preserve existing APIs: signatures, vector offsets, register conventions,
  structures, tags, errors, semantics and library lookup/version requirements.
  Do not add, remove or change public APIs to simplify implementation. The NVMe
  driver's documented dependency is bcmpcie.library 2.0 or later; compatibility
  must use pcie.library as the primary name and bcmpcie.library as a runtime
  compatibility alias. Both names must share the same implementation, device
  ownership, DMA allocations and interrupt state; never initialize two drivers.
  This is an interoperability requirement, not permission to import GPL driver
  implementation into this repository. Keep the existing no-GPL rule in force.

These are explicit user requirements and apply to all subsequent port work.

- Standalone HUNK/ELF loading is the default on x86_64 as on AArch64. The
  temporary standalone Kickstart reset/mapping path is a test-only exception,
  gated by the explicit FORCE_ROM_BOOT build option (default OFF), never by
  __x86_64__ alone or automatic raw-ROM detection. Preserve M68K_InitContext's
  original public API. Evaluate the user-supplied APL-1.1 AROSBootstrap at
  revision 8408c1d21b78098722dbe0a47fc46b8c5b6ce959 as a guest bootstrap design
  reference; do not import its dependencies on running AmigaOS/custom chips
  into the emulator. Retain APL notices and attribution for any reused code.

- AROSBootstrap must load Kickstart as a separately supplied runtime input,
  selected by an input argument. Never embed the ROM in the executable or
  generate kickstart.h at build time. Keep the executable independent of the
  selected ROM, and preserve original input files.

- The user clarified that low memory on Amiga hardware is special Chip RAM.
  Do not equate a PC's first 2 MiB with Amiga Chip RAM or treat the ROM's chip
  memory probe as a generic RAM requirement. Keep Amiga memory allocation/DMA
  semantics distinct from PC physical addresses and from the fixed ExecBase
  pointer and exception-vector requirements. The no-custom-chip-emulation rule
  remains in force.

- After the fixed ExecBase-at-4 requirement and memory-layout proposal were
  presented, the user instructed continuation. An explicitly enabled Amiga
  memory layout with normal HUNK loading is approved: reuse the existing test
  layout's private RAM backing and extension-ROM mechanism, let AROSBootstrap
  load Kickstart, and keep the default standalone layout and public APIs
  unchanged. This is not permission for new guest services or custom-chip
  emulation. AMIGA_MEMORY_LAYOUT and FORCE_ROM_BOOT are separate, mutually
  exclusive, default-OFF build options.

- On 2026-10-06 the user explicitly instructed fixing the `0x00200000`
  memory-description fault. This supersedes the earlier rejection of the
  standalone ROM loader's `/memory` correction below. Describe the RAM the
  loader actually maps before exporting the extension-ROM device tree; retain
  the original devicetree.resource and validate its production Resident path.

- Prioritize the M68k implementation before PPC. The original M68k side is
  complete; the original PPC implementation is not. PPC and its ROM remain in
  the requested final scope, but must not delay the M68k port.

- Defer FMOD pending an upstream decision. The original quotient-byte path
  reads stale ARM X0 instead of its computed quotient. The user explicitly
  chose deferral; do not silently fix the quotient or emulate ARM scratch state.

- The user subsequently authorized correcting the confirmed PPC LHZ destination
  register bug on both architectures to unblock the production Q35 boot. Keep
  the correction explicit and tested; FMOD remains deferred.

- DCBZ: the user explicitly authorized correcting its address decoding and
  following Michal’s aligned 32-byte block on both architectures, independent
  of the host cache-zero granule (confirmed 2026-11-29).
- The proposed PPC reservation monitor using shared MMU write protection and
  CR0.WP manipulation was explicitly rejected. Do not apply that proposal.
  Preserve guest-visible behavior and the original design when implementing
  the remaining native reservation instructions. The user subsequently clarified:
  "Preserve guest behavior; allow necessary x86 internals." Internal tracking is
  authorized. The user then explicitly approved applying and validating
  `/tmp/emu68-reservation-review.patch`: shared MMU alias protection with a
  private supervisor commit alias, keeping CR0.WP enabled on every CPU.

- Respect the repository's license. Never introduce GPL code. Reused code must
  have an MPL-compatible license (MIT is acceptable); comply with its terms,
  retain required copyright/license notices, and document its source and license.
- Never create a commit unless the user explicitly instructs it. Keep all
  changes uncommitted and visible in the working tree for the user's review.
  Report the files changed and the verification performed.
- **Always 1:1.** This governs every implementation decision from the outset;
  it is not a later milestone. Preserve the original functionality, behavior,
  interfaces, structure and conventions, making only the substitutions required
  by the x86_64 host. No stepping-stone implementations, reduced substitutes or
  unrelated improvements. Do not present partial bring-up as fulfillment of the
  requested port or use it to justify deviations from the original design.
- Parity means identical guest-visible behavior, especially on the 68k side;
  it does not mean emulating AArch64 instructions or host-internal side effects.
  Generate efficient x86_64 code directly from guest semantics. Justify any
  compatibility correction by a guest-visible result or state dependency.
  Do not reproduce unused host FP status, upper vector lanes, or host flags.
  Keep required guest flags/state separate from temporary host machine state.
  In particular, do not add ARM NaN-selection/canonicalization wrappers around
  native x86 arithmetic merely to match raw AArch64 instruction traces. Establish
  required behavior at the 68k/PPC instruction level before adding corrections.
- Follow the original project's design, code style, naming, file organization,
  and implementation conventions. Read `CODING_STYLE.md` and the corresponding
  original implementation before making changes. Do not introduce shortcuts or
  hacks to reach a milestone faster.
- Keep existing opcode tables in their original source files. Do not extract
  them into `.inc` files or introduce broad table relocations for backend sharing;
  this adds avoidable conflicts when merging upstream changes. Keep architecture
  substitutions local to the native implementation.
- Guest CPU implementation filenames follow the existing `M68k_*` and `PPC_*`
  conventions, including `M68k_Context.c`, `PPC_Context.cpp` and `M68k_LRU.c`.
  The user's explicit naming requirement takes precedence over the general
  snake_case filename guidance in `CODING_STYLE.md`.
- Port the complete AArch64 startup implementation into `src/x86_64/start.c`.
  This requirement concerns the full implementation, not just the filename,
  assembly wrapper, or entry symbol. Follow `src/aarch64/start.c` function by
  function and preserve its initialization sequence, shared interfaces and
  behavior. Use file-scope startup assembly in `.startup`; do not use a
  separate `start.S`.
- Startup parity includes the original configuration and device-tree handling,
  allocators, memory reservations and mappings, kernel relocation, both JIT
  pools, platform hooks and initialization callbacks, secondary CPU/PPC startup,
  exceptions and timers, standalone image loading, guest context initialization,
  execution loops, and return/statistics handling. Preserve the original
  `boot(void *dtree)` contract. Adapt host hardware operations where required;
  do not replace these responsibilities with a different startup design.
- A test-defined `boot()` that loads examples at fixed addresses and executes
  selected instruction blocks is not the ported startup. Passing those tests
  cannot satisfy startup parity. Do not add placeholders, no-op replacements,
  disabled copies of original code, or independent reduced implementations to
  make missing subsystems appear complete.
- Deliver 1:1 functionality on x86_64. Both M68k and PPC translation, the PPC ROM
  build, and the existing standalone examples are required. Do not add guest
  features, change behavior, or introduce unrelated improvements.
- Preserve the project's focus on low native instruction counts per guest
  instruction. For x86_64, consider emitted instruction count, register pressure,
  spills and common-path overhead alongside correctness. Keep exceptional work
  off common paths where possible, and measure the generated code. Do not use
  performance shortcuts that change the original guest behavior.
- Compare final AArch64 and x86_64 performance using the existing, unchanged
  SysInfo and Dhrystone programs. Aim for comparable JIT efficiency so faster
  host hardware benefits emulation instead of compensating for poor generated
  code. Report throughput on real hardware with matching guest settings, plus
  generated instruction counts and spills. Initial comparisons must run both
  architectures under QEMU TCG on the same host, without KVM. Investigate worse
  x86 results using timings and generated-code evidence, accounting for QEMU's
  own architecture-dependent translation costs. QEMU timing is not hardware
  speed evidence. Preserve correctness throughout performance work.
- Preserve AArch64 support and keep changes easy to merge back into the original
  project. Keep architecture-specific implementation in the corresponding
  architecture directories and preserve the original shared interfaces.
- The initial x86_64 platform target is `q35`, a standalone bare-metal PC
  running in QEMU. `q35` is the platform; `x86_64` is its architecture.
  Keep PC hardware code in `src/pc` and architecture code in `src/x86_64`.
  Never put x86_64 sources or flags under the `raspi64` target. Shared code
  belongs in common build targets, outside platform-specific selections.
  Partial bring-up tests do not establish complete emulator functionality.
- Use the repository's build scripts and Docker definitions for the existing
  cross-toolchains. Use the installed native GCC/G++ for x86_64 when appropriate.

## AmigaOS on the standalone PC (explicit user request, 2026-10-04)

### Picasso96 direction (user clarification, 2026-10-06)

- The user explicitly rejected generating a patched copy of `rtg.library`:
  keep P96 unmodified and investigate alternatives. The native-display default
  and normal monitor/card activation must be investigated; do not patch P96
  binaries on disk or in RAM, spoof another machine, or emulate custom chips.

- The simple firmware-framebuffer `vesa-graphics.card` must initialize from
  the boot/extension ROM and provide boot graphics without requiring a boot
  disk. Publishing its Resident alone does not fulfill this requirement.
  Integrate the user-supplied P96 dependencies into that boot path. The later,
  fully featured hardware-specific card driver is loaded from the actual boot
  disk. Do not introduce a RAM-backed boot volume to make the simple card work;
  actual disk boot remains the native storage device driver's responsibility.

- The user explicitly requires `vesa-graphics.card` to work on generic PC
  graphics hardware, not only QEMU. Bochs DISPI is a device-specific protocol,
  not a generic VESA/VGA register interface. Keep any such backend separate
  from generic discovery and the public Picasso96 interface. Obtain firmware
  descriptions through devicetree.resource and PCI resources/ownership through
  pcie.library; do not use the old fixed-address display descriptor or add a
  private emulator mode-setting service. Do not claim generic runtime mode
  switching from access to a firmware-selected linear framebuffer alone.
- The user accepts the bootloader-selected mode for generic boot graphics.
  A hardware-specific accelerated Picasso96 `.card` may be loaded from disk
  later. Preserve that separation and normal P96 ownership/lifecycle; generic
  boot support must not require a particular PCI vendor/device or DISPI.
- The user explicitly permits P96 clock metadata to describe the software
  update cadence only for the simple firmware-framebuffer driver. Distinguish
  this from the monitor's physical refresh timing. This permission does not
  apply to hardware-specific or accelerated card drivers.

- The user subsequently proposed AROSBootstrap sideloading optional P96 files,
  and clarified that users must supply Picasso96 themselves, just as they
  supply Kickstart for patching. Keep both inputs external and unchanged;
  generated bootstrap/ROM artifacts are local builds. Do not bundle third-party
  binaries into the repository or require P96 for the default standalone path.
  This permits bootstrap-side staging, not a new private emulator interface.
- Preserve the original graphics.library and use Picasso96 for RTG drawing
  through the requested `vesa-graphics.card` Standard VGA/VESA driver. The user
  proposed bundling Picasso96 with that card in the extension-ROM package instead
  of rewriting graphics.library. Investigate and implement that path; do not
  continue expanding a replacement graphics library as the default approach.
- The user permits temporary patches for graphics.library paths which access
  absent Amiga custom chips. Keep these scoped to the pre-RTG startup requirement,
  identifiable and removable; preserve software state and public APIs. This
  does not authorize custom-chip emulation or private emulator services.
- Preserve Picasso96's existing interfaces and initialization dependencies.
  Card PCI access remains through pcie.library. Existing license requirements
  apply to bundled third-party binaries as well as source; availability in a
  public repository is not permission to relicense or redistribute them.

### Mandatory 68k-side resource boundary (reaffirmed by the user)

- The user instructed continuation after the proposed message-interrupt extension
  was presented and approval requested. Proceed with AllocMessageInterrupts at
  -186 and FreeMessageInterrupts at -192 as described in
  `documentation/interrupt-message-proposal.md`, preserving prior vectors and
  both aliases. Allocation, message encoding and delivery belong to the 68k
  interrupt library; this does not authorize an emulator service or PCI API change.

- After the CheckSetINTxMask discrepancy was presented, the user instructed
  continuation. Proceed with documented Boolean pending-guard behavior in the
  independent PCI implementation: any nonzero mask requests masking, only when
  pending; unmask only when no interrupt is pending. Keep the public ABI and
  record the correction in documentation/pcie-intx-mask-note.md. Do not copy the
  GPL reference implementation or change emulator interrupt behavior.

- The user instructed continuation after reviewing
  `documentation/interrupt-resolve-proposal.md`: ResolveInterrupt at -180 on
  interrupt.library and its gic400.library alias is approved. Keep every existing
  vector unchanged. Decode controller descriptors and registered domains inside
  the interrupt library; PCI clients use the public query. This query performs
  no MMIO, registration, allocation or IRQ state changes.

- The user instructed continuation after reviewing
  `/tmp/emu68-exec-wake-review.patch`: RequestWakeup at -174 on both library
  names is approved. Use the existing library-owned self-IPI independently of
  callback filters to notify deferred Exec work. Preserve prior vector offsets,
  public priority masks and callback gates; no private emulator service.

- After reviewing `documentation/exec-interrupt-gate-proposal.md`, the user
  instructed continuation of SetDispatchEnabled at -162 and CollectInterrupts
  at -168 on both interrupt.library aliases. Preserve all existing vectors.
  Implement these on the 68k side with CPU interrupt exclusion, without calling
  Exec Disable/Enable recursively or adding an emulator service. This approval
  includes the described guest integration, not unrelated API additions.

- The user explicitly approved appending `SetIntPolarity(irq, active_low)` to
  interrupt.library as a compatible PC extension. Preserve every existing GIC
  vector offset and signature, and the shared gic400.library alias. Keep polarity
  programming inside the 68k interrupt library; this does not authorize a new
  emulator service or direct I/O APIC access from timer/PCIe clients.

- The user explicitly allows patched AmigaOS to use native guest interrupt level
  6, including CIA-A and VBlank callbacks previously delivered at levels 2/3.
  Revisit this choice if compatibility problems appear. This authorizes the OS
  adaptation, not a change to the original emulator's interrupt semantics or a
  new private emulator service. Keep the existing public library/resource APIs.

- No hacks or hardcoded hardware discovery. Implement guest libraries, devices
  and resources from the 68k context, using the resources available there:
  the existing `devicetree.resource`, `interrupt.library` (with its
  `gic400.library` compatibility alias), `pcie.library`, and Amiga OS APIs.
  Treat Emu68 internals as a black box throughout implementation.
- Obtain hardware addresses and wiring from device-tree descriptions through
  `devicetree.resource`; do not substitute fixed addresses or private emulator
  service registers. In particular, `timer.device` must discover HPET through
  `devicetree.resource` and use `interrupt.library` for interrupt operations.
  PCI discovery and resource access must go through `pcie.library`.
- Keep driver responsibilities in the appropriate 68k library. Do not add or
  retain emulator-side shortcuts, private service interfaces, or changes to
  Emu68 behavior to make guest drivers easier to implement. Missing integration
  must be completed through these public resources, without a hidden fallback.
- These constraints apply to the production Resident/module execution path.
  An isolated backend or passing fixture does not satisfy them while the
  actual module still uses a forbidden path. Verify the production callers and
  dependencies before reporting compliance.
- Existing private PC timer/interrupt services are unfinished, noncompliant
  implementation, not precedent or authorization to keep using them. Earlier
  references below to native PC services do not override this boundary.

- Boot AmigaOS 3 in QEMU. Do not emulate Amiga custom chips, including CIA
  timers or display hardware. Implement the needed OS adaptation through a
  separately generated patched ROM and native PC services instead.
- Preserve original ROMs and disk images. Supply a tool to generate the patched
  ROM; never patch the input file in place.
- Write a Picasso96 driver for QEMU Standard VGA following VideoCore.card's
  design. The user explicitly clarified that VideoCore.card is MPL 2.0;
  document its source revision and retain attribution in derived files.
- The supplied boot disk for later testing is
  `/home/marlon/Downloads/Marlon3_1.img` (Picasso96 already installed).
- Provide `pcie.library` using the unchanged API of
  `rondoval/emu68-pcie-library`. Provide a PC interrupt-controller backend
  compatible with the API of `rondoval/emu68-gic400-library`, so callers of
  `gic400.library` remain compatible. This is native PC hardware support,
  not emulation of Amiga custom chips.
- The requested PCIe reference is GPL-2.0 (including Linux-derived code).
  Preserve its public ABI through an independent PC implementation; do not
  import its implementation. The GIC reference is dual MPL-2.0/GPL; use MPL.

- Base the native PC Amiga boot-disk driver on Michal Schulz’s MPL-2.0
  `brcm-sdhc.device`, preserving its device and RDB boot integration structure,
  with native PC storage access and required attribution.
- Publish the PC disk driver, pcie.library and compatible interrupt library
  through the existing PiStorm Emu68 extension-ROM mechanism in
  `src/boards/emu68rom.c`: mapped HUNK modules and the Amiga resident bootstrap.
  Do not replace this with disk-dependent startup or put those drivers into
  Kickstart padding. Kickstart patches adapt motherboard-dependent OS startup.

- Provide our own `cia.resource` and `timer.device` as modules in the existing
  Emu68 extension-ROM driver area. Preserve their Amiga public APIs, implement
  their services with native PC hardware, and do not emulate CIA registers.
- Both modules must depend on our native interrupt library (the gic400.library
  API equivalent). Initialize the interrupt library before CIA/timer, check
  dependencies before registering modules, and centralize interrupt routing and
  delivery there. Keep module implementations out of Kickstart padding.

- The user explicitly approved applying and validating
  `/tmp/emu68-interrupt-dispatch-review.patch`: native PC pending/active state,
  priority dispatch, source-aware x86 vector entries and callback completion.
  Validate with QEMU TCG; this authorization does not authorize commits.

- Replacement Amiga libraries, devices and resources under `src/amiga/` must
  follow brcm-sdhc.device's CMake and folder conventions: module directories use
  their Amiga names (`graphics.library`, `timer.device`, `cia.resource`, etc.),
  each with `CMakeLists.txt`, implementation in `src/`, and public headers in
  `include/` where applicable. Use the repository's Docker cross-toolchain.
- Picasso96 patches graphics.library to redirect drawing to its card driver.
  Account for that takeover when determining required native graphics work;
  distinguish boot-time initialization from paths supplied by Picasso96.
- Amiga-side PCI device discovery and PCI resource access must go through
  `pcie.library`. Do not expose a separate resource-access path for the graphics
  or storage drivers. Boot-mode/timing metadata is separate from PCI ownership.

- Develop Amiga libraries from the 68k context, treating Emu68 internals as a
  black box. Use Amiga APIs, devicetree.resource and documented guest-visible
  hardware access. PCI discovery, BAR management and ownership belong in
  pcie.library, not in an emulator-side PCI service or retained device catalog.
  Follow rondoval's standalone library design while preserving the public API
  through independently written MPL-compatible code. Describe platform hardware
  through the device tree; do not move driver responsibilities into Emu68.
- Do not change Emu68 behavior to make an Amiga library easier to implement.
  AArch64 remains the behavioral reference for the x86_64 port. The accepted
  standalone image-loading change is a temporary testing exception and must
  later be reverted to the original AArch64 loading behavior; it does not
  authorize other emulator-side behavior changes.

- Interrupt-controller operations belong in `gic400.library`: registration,
  hardware routing, masking, priorities, acknowledgement and dispatch.
  `pcie.library` may resolve PCI wiring from device-tree descriptions, but must
  use the interrupt library for actual interrupt operations. Do not introduce
  a second interrupt-controller implementation in PCI, CIA or timer modules.

- The user supplied the current tools, libraries, cards and resources checkout:
  `/home/marlon/nfs/storage/projects/amiga/pistorm/emu68/tools/`.
  Use it as the source reference when rebuilding these components, rather than
  relying on older downloaded snapshots. Continue checking component licenses
  and recording exact revisions; the no-GPL requirement still applies.
- The user explicitly directed generally useful changes to existing tools,
  libraries, cards or resources into that checkout, not duplicate implementations
  under `src/amiga`. `tools/devicetree.resource` now points to the user's fork
  (`mbeijer/devicetree.resource`); apply the initialization-reuse change there
  and build from its source. Do not commit in either repository without permission.

- Use the existing `michalsc/devicetree.resource` and its public API. Do not
  create a replacement resource. Local address/interrupt-description helpers
  are ordinary Amiga client code under `src/amiga/common`, not a resource.

- The PC interrupt module is named `interrupt.library`, with `gic400.library`
  retained as a runtime compatibility alias using the same API and shared
  controller state. New PC clients use `interrupt.library`; the Raspberry Pi
  module and existing GIC public ABI remain unchanged.

- Record these user-supplied references for later native USB keyboard and mouse
  support in AmigaOS: https://github.com/rondoval/emu68-xhci-driver and
  https://github.com/rondoval/poseidon-backport. Evaluate compatible xHCI/Poseidon
  versions together. Hardware access must use pcie.library, interrupt.library
  (with its gic400.library alias) and the existing devicetree.resource, treating
  Emu68 as a black box. This does not supersede the no-GPL requirement: the xHCI
  repository describes GPL-family, U-Boot-derived implementation; do not copy or
  adapt that code into this project. Check per-file licenses before any reuse.

- USB clarification from the user: rondoval's xHCI driver is tied to Raspberry
  Pi hardware and is a design/API reference only. Implement an API-compatible
  PC `xhci.device`; do not transplant its Raspberry Pi backend or GPL code.
  Poseidon is the USB stack required to use that device, not an alternative
  host-controller driver. Preserve the stack/driver interface and use
  `pcie.library`, `interrupt.library` and the existing `devicetree.resource`
  for PC hardware access and discovery.

## Tools ownership and build boundary (explicit user instruction, 2026-10-05)

- The user subsequently instructed continuation after reviewing
  `/tmp/emu68-rtc-access-review.md` and the explicit request to allow general
  x86 port-I/O passthrough. That reviewed scope is now authorized: dynamically
  selected guest port window described through the device tree, native IN/OUT
  transport only, and RTC/calendar/battery-clock logic entirely in the 68k
  `tools/battclock.resource`. Remove the old private RTC service. This supersedes
  the earlier prohibition on that general transport, not the rejected ROM-loader
  memory-map change. Complete RTC and battclock before returning to PCI work.

- Move the former `src/amiga` projects into `tools/`, alongside the existing
  Amiga projects. Match their per-project CMake, `cmake/`, `src/`, `include/`,
  and SFD conventions; generate extension-ROM headers with `bin_to_header`.
- Amiga projects must not include Emu68 implementation headers. Never conceal
  a private emulator dependency by copying its constants or renaming its API.
- Never propose or implement emulator changes as an easier route for guest
  drivers. Work through existing public 68k resources with Emu68 as a black box.
  In particular the proposed generic I/O-port bridge for battclock.resource
  is not approved. The old RTC command-page dependency must be corrected on
  the guest side, not hidden behind a new emulator interface.
- The user initially rejected changing the standalone ROM loader's `/memory`
  description to exclude its unmapped 2–16 MiB interval. The later explicit
  instruction on 2026-10-06 to fix this fault supersedes that rejection, as
  recorded at the top of this file. Keep the correction local to ROM loading.
- The user authorized reporting no battery clock if no existing public 68k
  access path is available, after checking I2C. Q35's RTC is a legacy port-I/O
  device, separate from its SMBus/I2C controller; the existing public resources
  cannot access it. Remove the private guest battclock implementation and make
  the patched ROM report it unavailable. Do not add hardcoded access, a private
  service, or an emulator bridge. This decision does not stop unrelated work.

- The user explicitly requires every ACPI device to be exported into the device
  tree at runtime, without a supported-device whitelist. Preserve the complete
  firmware description and the original public 68k device-tree/hardware-access
  contract. Missing x86 discovery or passthrough support is a port defect, not
  grounds to silently remove functionality or move device drivers into Emu68.
  In particular, reporting no battery clock does not complete the RTC work:
  missing runtime firmware export and missing general port-I/O passthrough are
  x86 port defects. The new full-export instruction authorizes the ACPI exporter,
  not the previously rejected loader patch or a private RTC service.

## Diskless display clarification (2026-10-07)

- Remove the diagnostic screen and its drawing from the normal launcher. The
  user expects the ROM's normal diskless boot flow and wants its actual graphics
  calls investigated; do not force an "Insert Disk" result by opening another
  screen, copying its bitmap into a manufactured display, or running a separate
  animation loop. Establish what the existing graphics.library/P96 path does.
- Keep diagnostic-only DOS entry and card tests separate from the normal boot
  artifact. The absence of a boot disk is expected; Workbench is not the current
  diskless-display goal. Preserve the unchanged external Kickstart/P96 inputs.

## Storage priority (2026-10-07)

- The user withdrew the proposed boot-RTG sibling library and instructed moving
  directly to sata.device. Do not continue early-DOS or boot-view RTG adaptation.
  The unbuilt sibling-library experiment was removed; retain the existing stable
  ROM and launcher behavior.
- Implement the real boot-disk device driver as generic AHCI SATA support, not a
  QEMU-only backend. Discovery, ownership and DMA use pcie.library; interrupts
  use interrupt.library through its public interfaces. Retain the requested
  brcm-sdhc.device structure and Amiga device/RDB/boot-node integration. Preserve
  original disk images. The user subsequently explicitly requires booting
  /home/marlon/Downloads/Marlon3_1.img directly: do not make a copy or overlay.
  QEMU's AHCI ide-hd device rejects read-only block nodes; direct attachment
  consequently permits guest writes to that file. Do not silently substitute a
  snapshot. This supersedes the earlier overlay instruction for this disk.
  No emulator-side disk-loading
  shortcuts, new private services or GPL implementation imports.

- On 2026-10-07 the user explicitly requested dummy DraCo resources after
  inspection showed that the supplied P96 monitor uses draco.resource and
  dracomouse.resource to avoid its direct custom-chip button probe. This
  authorizes the scoped guest-side dummy resources, including idle mouse
  returns, not DraCo hardware emulation or modifications to P96. Keep them
  confined to the explicit AmigaOS test layouts and document their limited API.

- The user subsequently explicitly required centralized handling of accesses
  to absent Amiga hardware addresses instead of per-program patches or fatal
  host faults. An inert motherboard-range handler is authorized in the explicit
  AmigaOS layouts: fixed reads and discarded writes, preserving CPU instruction
  results and flags. This supersedes the earlier requirement to leave those
  accesses fatal; it does not authorize working custom-chip emulation, simulated
  DMA/timers/graphics, changes to normal standalone mode, or application patches.

- On 2026-10-09 the user reaffirmed that `tools/rom` and `tools/Emu68rom`
  must apply only the minimum hardware adaptations needed to run AmigaOS.
  Preserve normal OS behavior. In particular, select the intended boot disk
  through its normal partition boot priority; never add a Kickstart, extension
  ROM, or emulator rule that prefers USB over SATA. The user explicitly chose
  changing partition boot priority for the current R230 boot conflict.

- On 2026-10-09 the user explicitly required booting an unmodified Kickstart:
  no build-time or runtime instruction patches to the Kickstart ROM. Perform
  only necessary hardware adaptations from the extension ROM, using AmigaOS
  resource/device/library interfaces (including CIA and timer replacements).
  Preserve normal OS behavior. Moving fixed-address instruction patches into
  an extension-ROM installer does not satisfy this requirement. Remove the
  dependency on a particular Kickstart's private addresses and ROM padding;
  do not claim compatibility with newer Kickstarts without validation. This
  supersedes the earlier permission to generate patched Kickstart images.

- On 2026-10-09, after the original graphics initializer's private hardware
  polling loop was demonstrated, the user explicitly authorized necessary
  runtime hardware patches installed from the extension ROM. The original ROM
  file must remain untouched. This supersedes the runtime-instruction prohibition
  immediately above, not the requirements for minimal hardware-only adaptation,
  preserved OS behavior, original public APIs, or no custom-chip emulation.
  Prefer public vector/resource hooks where possible. Validate code before
  changing it; do not move the whole old patch profile into a runtime installer
  or claim that one ROM's private offsets support other Kickstart versions.
  The user immediately clarified that runtime instruction patches are a last
  resort: apply only the absolute necessary patches after ruling out public
  hooks, and justify each hardware dependency separately.

- The user subsequently explicitly instructed "NO BYTE PATCHES TO ROM".
  This supersedes the runtime-patch permission above. Keep Kickstart unchanged
  both on disk and in its live mapped bank. Do not install instruction bypasses
  from extension ROM, patch copied Kickstart routines, or migrate the old patch
  profile into a runtime installer. Continue with necessary extension-ROM
  resource/device replacements and public OS interfaces. The experimental
  graphics calibration/beam-wait byte patcher has been removed.

- The user explicitly required removing the central tools/rom adaptation,
  version-specific ExecBase assumptions, private ROM-address calls, and all
  direct Kickstart-file patch generation. Legitimate public AmigaOS interfaces
  may remain. Replacement devices/resources own their initialization and
  replacement within their own modules, published through the existing Zorro
  III board alongside devicetree.resource/mailbox.resource. Do not reintroduce
  the removed machinery as a renamed helper, generated payload or runtime patch.

- The remaining experimental Exec wrappers in tools/rom were subsequently
  removed too, along with their installer and dedicated wrapper tests. There
  are no production users justifying that layer. Do not restore or relocate
  it on the assumption that using public SetFunction alone makes it necessary.

- The user explicitly reaffirmed that missing port behavior must be diagnosed
  against the original implementation, not bypassed with guest-side bridges.
  AutoConfig must use the original board table, enumeration and assignment
  callback. Do not restore the fixed-address board mapping or ConfigChain ROM
  workaround. Board discovery, diagnostic relocation and module initialization
  are separate stages; verify each before claiming the replacement modules run.

- On 2026-10-09 the user authorized investigating a complete API-compatible
  graphics.library replacement, conditional on compatibility with unmodified
  Picasso96. Public vector compatibility alone is not proof of P96 compatibility;
  verify its structures, saved-function calls, initialization and takeover too.
  This supersedes the earlier restriction on investigating a replacement, not
  the prohibitions on ROM byte patches, private ROM calls or chipset emulation.
  The user explicitly permits this library to draw to the boot framebuffer used
  by Emu68 for its logo. Discover that framebuffer through public 68k resources;
  retain PCI ownership through pcie.library. The library must reside in the
  existing Zorro III board ROM alongside the other modules, not in Kickstart,
  a private emulator service or a separate bootstrap payload. Establish its
  legitimate early initialization path before claiming it resolves startup.

- The user subsequently clarified that the entire graphics.library public API
  must be present, with its original vector offsets, signatures, register
  conventions and data structures. Dummy implementations are permitted for
  unnecessary functions that Picasso96 replaces. This is a scoped exception to
  the no-placeholder rule, not permission to leave required behavior absent:
  check pre-P96 callers, P96's saved original-function fallbacks and operation
  without P96 before classifying a function as unnecessary. Record the evidence
  for each dummy; do not infer that every vector patched by P96 can be a no-op.

- On 2026-10-10 the user explicitly authorized GetColorMap to initialize entries
  above the original 256 default colours to black. Preserve the first 256
  defaults; do not reproduce the original out-of-bounds read into adjacent ROM
  instructions for oversized palettes.

- On 2026-10-10 the user rejected correcting FindColor's default search range:
  "1:1 means 1:1, no exceptions." Preserve the original inclusive Count bound
  for a negative maximum when PalExtra is absent, including its extra table
  entry read. Do not substitute Count - 1 or silently clamp the search range.
  The earlier explicit GetColorMap palette-tail decision remains separate.

- On 2026-10-10 the user directed graphics.library's private headers into
  `include/internal/`, with release headers under `include/graphics/`. The
  intended result is an open-source alternative to the AmigaOS graphics.library.
  Public headers must be redistributable with preserved licenses and provenance,
  and retain the classic AmigaOS/Picasso96 ABI. Do not install internal headers
  as part of the public developer package.

- On 2026-10-10 the user requested an AROS-derived, redistributable local
  `graphics_lib.sfd`, complete against the NDK 3.2 interface rather than limited
  to AROS or AmigaOS 3.1. Keep graphics binding generation independent of NDK
  downloads, preserve the entire classic ABI and retain APL provenance.

- On 2026-10-13, after the queued-blit callback limitation was explained, the
  user explicitly chose "Keep chipset emulation prohibited" rather than a
  scoped software blitter. Do not emulate Amiga blitter registers to execute
  those callbacks or supply dummy successful transfers. Hardware-dependent
  queued-blit paths remain unavailable on PC under this decision.

- On 2026-10-13 the user rejected the generated size-9 Topaz alternative and
  explicitly selected the linked AROS Topaz font. Use the supplied size-9
  glyphs, character mapping and metrics, retaining Michael Malyshev's font
  notice and provenance. Do not substitute the rejected expanded size-8
  artwork or extract proprietary Kickstart font data. This font selection
  supersedes the pending question about that generated alternative.

- On 2026-10-13 the user explicitly approved VBeamPos reporting a logical
  scan position derived from graphics.library's software frame cadence on the
  generic framebuffer backend. This is not the monitor's physical beam position.
  Keep it backend-specific; a future chipset backend must read the real beam.
  This does not authorize chipset emulation or queued-blitter substitutions.

- On 2026-10-13 the user explicitly directed QBlit and QBSBlit to fail silently
  on the framebuffer backend, rejecting the proposed fatal Exec alert. Those
  entries may return without submitting work, invoking callbacks or fabricating
  completion. This permits initialization of the remaining framebuffer library;
  keep the real shared queue implementation for the later chipset backend.
  Report the two unsupported operations explicitly rather than claiming full
  behavioral coverage. No chipset emulation, ROM patch or emulator change is
  authorized by this exception.

- On 2026-10-13 the user rejected the proposed native Exec hardware adaptation
  in documentation/native-exec-interrupt-boundary.md: "Don't do any changes to
  exec". Exec must remain unchanged. Do not implement that proposal, use its
  reserved interrupt/scheduling vectors, replace Exec, restore the removed
  wrappers, or relocate the same adaptation under another module name. The
  first native interrupt remains an unresolved boot dependency, not permission
  for a ROM patch, chipset emulation or an emulator behavior change. Continue
  independent graphics.library work without claiming native boot succeeds.

- On 2026-10-13, after the original PiStorm interrupt handshake was traced and
  the precise exception was requested, the user instructed continuation of
  INTENA/INTREQ enable, pending and acknowledgement handling, including Exec's
  software interrupt requests. This narrowly supersedes the fixed-read,
  discarded-write policy for those interrupt registers in the explicit Amiga
  layouts. Keep Exec and Kickstart unchanged. HPET/APIC and the existing guest
  libraries retain timer/controller ownership. No CIA timer, graphics, DMA or
  other custom-chip emulation, default standalone change or public API change
  is authorized by this exception.
