# Graphics stack research: NVIDIA 9400M path

**Research date:** 2026-12-09  
**Scope:** Practical stack and contracts for completing LuceOS's native NT-compatible graphics path on the existing C/NASM/CMake codebase, with the NVIDIA GeForce 9400M / MCP79 as the physical target. This is a focused technical research note, not a proposal to replace the current implementation.

## Executive recommendation

Treat the work as three separately provable paths that must meet at scanout:

1. **Driver and NT graphics contract:** select and load the intended NVIDIA miniport, negotiate the exact WDDM DDI version, enumerate VidPN modes and memory segments, and prove that the initialized context and the display state belong to the same adapter instance.
2. **Rendering and synchronization:** for the compositor's current submission model, prove the complete command lifecycle: validated UMD command input → KMD DMA generation → allocation/patch or residency handling → GPU submission → fence/interrupt completion. A successful DDI return or an updated primary is not proof of GPU execution.
3. **Primary allocation and physical scanout:** establish a single authoritative tuple for each frame: physical/GPU base, width, height, format, source pitch, CPU mapping pitch, tiled/swizzled layout, byte span, cache policy, and ownership/lifetime. Verify that the active display plane reads that allocation and that the observed image changes after a synchronized present.

The codebase already has a coherent legacy WDDM 1.x path, VidMm shims, a compositor GPU path, NV50/MCP79 scanout handling, and diagnostics. Keep the hardware-specific 9400M investigation narrow: identify the first broken boundary using correlated IDs and before/after state snapshots. Do not equate NVIDIA package activation, `DxgkDdiPresent` success, CPU copies into the primary, or a changing plane register with completed GPU rendering.

**Recommended order:** freeze the target hardware/driver identity and DDI contract; get repeatable display-only mode setup; validate one CPU-written frame in the exact primary allocation; then validate one trivial GPU-produced command and fence; finally exercise compositor damage and sustained pointer interaction. Use QEMU virtio-gpu as a control for generic compositor/submission regressions, not as evidence of MCP79 behavior.

## Existing implementation context

- The project is a freestanding x86-64 UEFI system with C11 kernel and libraries, NASM low-level stubs, Python build/package tooling and CMake orchestration. That is the implementation constraint; the recommendations below fit this stack.
- The kernel already defines NT-style `dxgkrnl`, WDDM 1.x structures and DDI entry points, `dxgmms1`/VidMm compatibility code, render/command dispatch, paging, TDR/watchdog and tracing. `kernel/nt/dxgk.h` contains explicit x64 ABI size/offset assertions; those assertions are valuable contract tests and should remain the authority for layouts.
- The NVIDIA-specific code in `kernel/nt/dxgknv50.c` identifies MCP79/NV50 display registers, validates PCI BAR ownership, reads active plane state and PFB stolen memory, detects the firmware surface's BAR alias/layout with reversible markers, and has a tiled CPU-copy path. `kernel/nt/dxgkprimary.c` adapts WDDM primary allocation metadata, VidMm pinning, and swizzling-range CPU translation. This is a custom bridge for an old GPU generation, not a substitute for the full NT KMD/UMD contract.
- `tools/prepare_nvidia_9400m.py` stages NVIDIA's 342.01 Windows 7/8 x64 notebook package with a pinned SHA-256. That identifies the package artifact, but local hardware PCI ID, INF-selected device section, loaded module, and negotiated `DXGKDDI_INTERFACE_VERSION` still need to be recorded per run. Do not assume every product branded 9400M has the same PCI ID or exact memory topology.
- The bootloader's UEFI GOP framebuffer is useful as a known-good initial display and reference surface. Its lifetime and layout may change when the miniport initializes; snapshot them before and after ownership/mode transitions, and stop writing a firmware surface once its ownership or active plane changes.

## Contracts that matter

### NT / WDDM boundary

Microsoft's WDDM documentation describes a KMD that registers a versioned `DRIVER_INITIALIZATION_DATA` table and supplies DDIs to Dxgkrnl. WDDM's KMD and UMD are a pair; Dxgkrnl mediates the user-mode runtime, memory manager, scheduler, modes, and miniport. LuceOS should therefore treat the KMD entry-point table, callback table, structure packing, pointer ownership, status semantics, and DDI version as one exact ABI contract, not as approximately compatible C declarations. ([WDDM architecture](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/windows-vista-and-later-display-driver-model-architecture), [initializing a display miniport](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/initializing-the-display-miniport-driver))

For legacy WDDM render submission, the KMD translates user-mode command buffers into hardware DMA buffers, validates user-supplied command/patch data before copying, and returns output patch locations so VidMm can patch references. The scheduler later submits paging and render buffers; completion is reported from the hardware interrupt/fence path. These phases must be traced individually. ([WDDM operation flow](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/windows-vista-and-later-display-driver-model-operation-flow), [`DxgkDdiRender`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_render))

`DxgkDdiPresent` has a distinct role: it creates hardware work to copy between source and destination allocations (usually to the primary); the OS passes the actual present scenario and allocation handles. It does not itself mean scanout was updated or that an arbitrary rendering command executed. Log present source/destination allocation identity, rectangles, DMA size, submission sequence, fence ID, completion and subsequent primary/plane state. ([`DxgkDdiPresent`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_present))

WDDM 2.0 GPU virtual addressing and explicit residency are later contracts. Microsoft documents GPUVA, residency lists and associated behavior as WDDM 2.0+ concepts. The 342.01 Win7/8 package and current `dxgmms1` port point toward a WDDM 1.x compatibility target; avoid accidentally mixing WDDM 2.x assumptions into this path. Confirm the exact supported interface version from the selected driver's `DriverEntry`/registration metadata and observed negotiation before building more functionality on top. ([WDDM residency model](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/driver-residency-in-wddm-2-0), [GPU virtual address](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-virtual-address))

VidMm requires the miniport to describe GPU address-space segments. Segment IDs, segment bases, offsets, allocation sizes, alignment and CPU visibility must agree across the KMD, VidMm port and primary mapping code. For WDDM 1.x, segment descriptions are the memory manager's basis for managing GPU-address ranges; do not infer CPU physical addresses from GPU segment bases unless the adapter contract explicitly makes them equivalent. ([memory segments](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/using-memory-segments-to-describe-the-gpu-address-space), [initializing memory segments](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/initializing-use-of-memory-segments))

### Firmware framebuffer and PCI resources

UEFI GOP mode information supplies framebuffer base/size, resolution, pixel format and `PixelsPerScanLine`; row pitch must be derived from the mode metadata rather than assumed to equal width. GOP's PixelBltOnly mode does not promise a linear framebuffer. Snapshot the GOP mode before miniport start and treat the firmware framebuffer as a borrowed, transitional resource after display ownership changes. ([UEFI Specification, GOP mode information](https://uefi.org/sites/default/files/resources/UEFI_Spec_2_10_Aug29.pdf))

The PCI BARs are the resource boundary for device MMIO and framebuffer apertures. Validate BAR type, size, enabled decode bits and resource descriptors before mapping; ensure the mapped physical ranges are reserved and mapped with the correct memory attributes. Avoid ordinary cached stores through an MMIO/UC alias and avoid aliasing the same physical framebuffer simultaneously with incompatible cache attributes. The current code's resource ownership checks and verified PFB stolen span are a sound safety direction; retain explicit checks rather than guessing BAR offsets.

### MCP79 / NV50 display and memory layout

The GeForce 9400M is part of the MCP79 family; public Nouveau register definitions document NV50 display blocks and CRTC framebuffer size/pitch registers, while Envytools' hardware documentation lists MCP79 IDs and documents NVIDIA hardware families. These are reverse-engineered references, not a vendor-guaranteed programming contract. Use them as corroboration for the existing targeted code and cross-check every register/layout assumption against Linux Nouveau behavior or captured hardware state. ([Linux Nouveau NV50 register definitions](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nouveau_reg.h), [Envytools nVidia hardware documentation](https://envytools.readthedocs.io/en/latest/hw/))

For MCP79, a display plane's base/offset, pitch, dimensions, format, tiling/storage mode and DMA object jointly determine what memory is scanned out. Matching only width/height or seeing a nonzero pixel clock is insufficient. The code's tiled GOB copy and measured BAR1 alias show why a linear `y * pitch + x` assumption is unsafe. Keep source pitch (GPU display stride) distinct from CPU aperture pitch, and validate byte-span arithmetic with overflow-safe bounds before mapping or writing.

The firmware surface is an unusually valuable controlled baseline: measure its corresponding physical RAM/PFB offset while GOP remains live, verify multiple unique markers against candidate linear/tiled layouts, restore the original pixels, and accept the mapping only if it is unique and fully inside reserved memory. After the miniport commits a mode, re-read active plane registers and verify the allocation/format/layout again; changes indicate ownership transition and require revalidation. Avoid destructive tests against an unverified active allocation.

## Actionable investigation plan

### 1. Freeze identity and versioned ABI evidence

For each QEMU and MacBook run, record one header line with build ID, boot mode, PCI vendor/device/revision/subsystem ID, BAR addresses/sizes and command register, INF-selected package section, loaded miniport image/hash, miniport DDI version, adapter handle/generation, and selected VidPN mode. The code's `0x0863` match must be confirmed against physical logs; MCP79 products have multiple IDs.

At driver load, log `DriverEntry` registration version and every required DDI pointer that is null or present. Log exact `sizeof`/offset contract revision once, then fail early on incompatible ABI instead of allowing partially populated callbacks to fail much later. Keep the kernel's static ABI assertions and add boundary checks for callback table size/version and caller-owned buffer ranges.

### 2. Prove display-only setup and mode handoff

Trace milestones with a monotonic sequence number and adapter generation: PCI resources acquired → miniport `StartDevice` → child/output discovery → VidPN source/target/mode chosen → commit/atomic mode update → post-display ownership callback → active display plane registers read. For each stage capture status, relevant input/output structure fields, selected connector/CRTC, clock, dimensions, format, pitch, base and active state.

Use the Microsoft Display-Only Miniport contract only as a boundary comparison if code paths have ambiguity: a display-only driver presents a primary framebuffer but does not support rendering. It can isolate mode setup from GPU command execution, but it is a diagnostic configuration, not the desired final path. ([Display-only miniport entry points](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/driverentry-of-display-miniport-driver))

### 3. Prove allocation and CPU-visible primary correctness

For one primary, correlate allocation handle, private driver metadata, segment ID, GPU address, CPU physical/aperture address, memory size, dimensions, source pitch, CPU pitch, format, swizzle/tile metadata, mapping cache policy and lifetime. At `DescribeAllocation`, pin/map, swizzling acquire/release and primary teardown, emit before/after values and explicit reasons for rejecting mismatches.

First perform a CPU-written diagnostic pattern only after the mapping is verified. Record source checksum and a captured framebuffer/scanout checksum or image at the same generation. Check corner, odd-coordinate, row boundary and tile boundary pixels, with expected and observed values. Retain the current reversible marker principle; never stream the whole surface before the layout is proven.

### 4. Prove GPU execution and display presentation separately

Start with the smallest supported GPU command buffer. Record command bytes/hash, allocation list and patch-list counts, validated DMA bytes/hash, DMA physical address/segment, submission sequence and status, engine/channel, fence sequence, interrupt status, completed fence and timeout/reset/TDR events. Require a completed fence before claiming GPU execution. Next issue a present/copy that updates a known primary region and verify the active scanout shows it. A DMA queue return is acceptance, not completion; fence/interrupt plus changed output is the evidence chain.

The compositor frame should receive a frame ID propagated into invalidation/damage generation, render submission, present, fence completion and scanout diagnostic. Use a fixed test window/pointer move to create predictable damage. Ensure logs correlate through frame ID, adapter generation and command/fence ID rather than timestamps alone.

### 5. Compare failure signatures across QEMU and physical hardware

Use QEMU virtio-gpu to validate compositor scheduling, generic NT interfaces and frame-ID tracing. It cannot validate NVIDIA PCI resource layout, MCP79 tile layout, firmware stolen memory or the MacBook panel's actual scanout. Compare shared contract stages, then attribute differences to hardware-specific steps.

On physical hardware, capture the same exact sequence before/after driver initialization and after one present. Interpret visual symptoms as clues only: repeated rectangular blocks suggest pitch/tile/origin mismatch; colored bands can indicate channel/format or row stride mismatch; black output can be blanking/route/clock, invalid base, or no completion. Confirm with register and memory evidence rather than symptom-only changes.

## Observability schema (minimum useful fields)

Use structured log records or stable key/value text with: `build`, `run`, `adapter`, `generation`, `stage`, `seq`, `status`, `pci_id`, `ddi`, `mode`, `alloc`, `segment`, `gpu_base`, `cpu_phys`, `bytes`, `width`, `height`, `format`, `src_pitch`, `cpu_pitch`, `tile`, `plane_base`, `dma_seq`, `fence_submitted`, `fence_completed`, and `frame`. Avoid logging raw untrusted command streams; hashes, sizes and validated opcode summaries are enough.

Minimum proof chain for a claimed accelerated desktop frame:

`compositor frame N` → `validated KMD DMA N` → `submitted DMA/fence F` → `completion F` → `primary allocation/mode still matches` → `scanout frame N visible`.

If the chain breaks, report the last completed transition and first failure status; avoid a generic “GPU initialized” pass result.

## Tradeoffs and confidence

| Recommendation | Tradeoff | Confidence |
|---|---|---|
| Preserve WDDM 1.x legacy DMA/segment semantics as the immediate contract while the 342.01 Win7/8 package is the target | Less modern than WDDM 2.x GPUVA/residency; avoids incompatible abstractions | High for the current package/code evidence; exact negotiated version still must be logged |
| Prove mode/primary CPU mapping before GPU rendering | Adds a diagnostic checkpoint and temporarily exercises CPU writes | High; isolates display/layout bugs from command submission |
| Require fence completion and visible scanout evidence | Requires reliable interrupt/fence observability and image capture | High; these are distinct stages in Microsoft's documented flow |
| Treat MCP79/NV50 register/layout references as evidence, not specification | Reverse-engineered docs can be incomplete or chipset-variant-sensitive | High confidence in caution; medium on any individual register interpretation until validated against exact device |
| Use QEMU virtio-gpu for generic regressions only | Physical hardware still needed for final target proof | High |
| Verify ownership, reservation and cache mapping for every framebuffer alias | More validation/logging code | High; prevents memory corruption and cache alias inconsistencies |

## Primary sources

- Microsoft Learn, [WDDM architecture](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/windows-vista-and-later-display-driver-model-architecture)
- Microsoft Learn, [WDDM operation flow](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/windows-vista-and-later-display-driver-model-operation-flow)
- Microsoft Learn, [Initializing the display miniport driver](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/initializing-the-display-miniport-driver)
- Microsoft Learn, [`DxgkDdiRender`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_render)
- Microsoft Learn, [`DxgkDdiPresent`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_present)
- Microsoft Learn, [Using memory segments to describe the GPU address space](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/using-memory-segments-to-describe-the-gpu-address-space)
- Microsoft Learn, [Initializing use of memory segments](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/initializing-use-of-memory-segments)
- Microsoft Learn, [WDDM 2.0 driver residency](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/driver-residency-in-wddm-2-0)
- Microsoft Learn, [GPU virtual address](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-virtual-address)
- UEFI Forum, [UEFI Specification 2.10](https://uefi.org/sites/default/files/resources/UEFI_Spec_2_10_Aug29.pdf)
- Linux kernel source, [Nouveau NV50 register definitions](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nouveau_reg.h)
- Envytools, [NVIDIA hardware documentation](https://envytools.readthedocs.io/en/latest/hw/)
- PCI-SIG, [PCI Express Base Specification overview](https://pcisig.com/specification-overview/pci-express-base)

## Local implementation references

- `.planning/PROJECT.md` — active graphics requirements, target hardware, failure history and scope constraints.
- `.planning/codebase/STACK.md` and `.planning/codebase/ARCHITECTURE.md` — current stack and subsystem boundaries.
- `kernel/nt/dxgk.h`, `kernel/nt/dxgkcore.c`, `kernel/nt/dxgkcommands.c`, `kernel/nt/dxgkrender_dispatch.c`, `kernel/nt/dxgkpaging.c`, `kernel/nt/dxgktdr.c` — ABI and command/memory/scheduler compatibility path.
- `kernel/nt/dxgkprimary.c`, `kernel/nt/dxgknv50.c` — primary allocation, MCP79 scanout, tiled layout and firmware-surface validation.
- `kernel/hal/display.c`, `kernel/hal/pci.c`, `bootloader/src/main.c` — GOP and PCI resource provenance.
- `userland/programs/nova-wm/wddm_render.c` — compositor's graphics submission boundary.
- `tools/prepare_nvidia_9400m.py` — NVIDIA package source URL and SHA-256 pin.
