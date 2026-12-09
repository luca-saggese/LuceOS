# Graphics research synthesis

**Research date:** 2026-12-09  
**Roadmap purpose:** prioritize completing the native NVIDIA graphics path on the MacBook 6,1 GeForce 9400M (MCP79/NV50), then connect a fully GPU-rendered, responsive desktop compositor. Installation, boot, basic desktop and pointer input are the established baseline; they are not the current research priority.

## Decision

Make the NVIDIA path the first workstream. Preserve the existing C/NASM/CMake and NT/WDDM architecture while proving the exact NVIDIA driver, adapter and display path already in the tree. Do not start broad compositor feature work or performance tuning until the NVIDIA GPU can render, complete and show a known frame. QEMU virtio-gpu is a control for shared software behavior; only the physical 9400M can establish MCP79 register, memory-layout and panel behavior.

Treat “NVIDIA works” as a chain of evidence, not a device-start status: correct PCI device and loaded package/DDI → committed active mode → verified primary allocation and CPU mapping → validated GPU command and completed fence → compositor frame presented by that same adapter and observed at scanout. CPU-written primary pixels prove only the display/mapping slice. A successful present callback, queue submission, fence return without hardware completion, or screenshot alone does not establish GPU execution.

## What the repository currently establishes

- LuceOS has a freestanding x86-64 UEFI system and a broad NT/WDDM graphics skeleton: driver registration, VidPN, allocation/segment support, command dispatch, scheduler/fence paths, diagnostics, and an NVIDIA NV50/MCP79 scanout bridge.
- The targeted path stages NVIDIA 342.01 Win7/8 x64 notebook package content. That pins a package artifact, not the physical adapter's PCI identity, selected INF section, loaded image, exact DDI version, or successful compatibility with LuceOS.
- GOP is a known-good initial reference, with pitch in pixels-per-scanline and a borrowed framebuffer lifetime. NVIDIA scanout is a separate tiled/storage-aware path with BAR/PFB ownership checks and reversible mapping probes. Never apply GOP linear assumptions to MCP79 memory.
- The desktop compositor currently rasterizes in CPU code and stages scene output through the window manager/GDI/HAL. The native NVIDIA display path can copy CPU pixels into a pinned primary. The supplied research does not establish a vertical path where GPU-rendered compositor output is completed and then scanned out from that same resource.
- Some allocation residency/eviction and GPU-executed paging behavior is explicitly incomplete. The immediate compatibility slice may need a narrowly documented fixed-resident allocation path, but must first confirm what the selected legacy driver actually requires.

These are source-level observations, not proof of successful behavior on the MacBook. The current symptoms—black output, repeated/tiled rectangles, a narrow band, slow desktop and “Error 10”—remain symptoms, not root-cause findings.

## Key findings

### Stack and compatibility

Keep the current freestanding x86-64 C/NASM/CMake stack, NT-style WDDM interfaces, VidMm compatibility layer, scheduler, and targeted NV50/MCP79 scanout code. Preserve x64 ABI assertions and make the negotiated DDI version, callback table, segments, ownership, and status semantics explicit. For the 342.01 Win7/8 package, legacy WDDM 1.x DMA/segment behavior is the best current target hypothesis; confirm it from the image and runtime negotiation. Do not mix in WDDM 2.x GPUVA or residency assumptions without evidence that the selected driver requires them.

**Core technologies and boundaries:** UEFI GOP for initial reference output; NT/WDDM 1.x path for the NVIDIA miniport and command lifecycle; NV50-aware allocation/layout mapping for the physical primary; existing user-mode compositor plus GDI/HAL presentation as the integration point; QEMU virtio-gpu for generic control runs.

### Required outcomes

**Table stakes:** correct adapter/package/DDI activation; committed output mode; allocation ownership, residency, pitch/format/tile correctness; actual GPU submission and completion; a complete compositor frame at scanout; responsive pointer updates; durable evidence linked across stages.

**After the first correct frame:** deterministic frame captures and IDs, frame pacing and input-to-present latency, repeatability across QEMU and physical hardware, measured damage updates, and bounded failure recovery.

**Defer:** broad 3D/API support, modern WDDM feature coverage, multi-monitor polish, overlays/HDR, power management, virtualization, advanced scheduling, and performance tuning before correctness. Do not substitute firmware/virtio or a software fallback for the user's prioritized NVIDIA deliverable.

### Architecture and high-risk mistakes

The path crosses GOP/boot memory, HAL display ownership, WDDM adapter/VidPN, allocation and residency management, KMD submission/scheduler, user-mode compositor, and physical scanout. Each boundary needs a clear owner, layout, lifetime, status, and correlation ID. The highest-risk mistakes are (1) treating successful driver start or present as visible accelerated output, (2) confusing linear GOP pitch with tiled MCP79 layout or CPU aperture pitch, (3) publishing/reusing buffers before hardware completion, (4) inferring a cause from “Error 10” or a visual symptom, and (5) treating QEMU success or newer NVIDIA source as proof for MCP79.

## Recommended roadmap sequence

### Phase 1 — Freeze identity and find the first failing NVIDIA boundary

On each physical and QEMU boot, record build/run identity, PCI vendor/device/revision/subsystem ID, BAR ranges and decode state, selected NVIDIA INF/service/image hash, negotiated DDI version, adapter generation, callbacks, and mode. Confirm that the physical device is the expected `10de:0863`; do not infer identity from the product name. Preserve the original callback/status and identify whether “Error 10” is Windows `CM_PROB_FAILED_START` or a LuceOS label.

Emit a monotonic, correlated trace from PnP/DriverEntry/StartDevice through child/output discovery, VidPN selection and commit, allocation, residency, render, submit, interrupt/fence retirement, primary selection and scanout. Report the first failing transition and raw status. Keep WDDM 1.x legacy DMA/segment semantics as the working hypothesis for the 342.01 Win7/8 package and current VidMm port; confirm the actual negotiated version before relying on that assumption or adding WDDM 2.x GPUVA concepts.

**Exit evidence:** exact hardware/package/DDI identity; callback/version contract; one connected target and committed mode; active plane readback matches that mode; firmware rollback remains available.

**Research flag:** yes. The physical PCI function, selected package section and actual DDI negotiation are not established in the research inputs. Verify runtime evidence before planning fixes beyond the earliest failure.

### Phase 2 — Prove the primary allocation and CPU-visible scanout

Use the existing MCP79 display and primary code as the subject of focused verification. Establish one authoritative allocation tuple: allocation ID/owner, segment, GPU base, CPU physical/aperture mapping, byte size, dimensions, format, source pitch, CPU pitch, tile/storage metadata, cache attributes, reservation and lifetime. Check the armed plane and DMA object on both heads after commit. Validate range arithmetic and keep the GOP surface reserved and immutable after ownership moves.

Only after mapping is proven, use reversible, unique markers and a deterministic CPU-written pattern. Compare pixel samples/checksums at corners, odd coordinates, row boundaries and tile boundaries with expected scanout. This isolates mode, format, pitch, BAR alias, stolen memory and tiling from command execution. Repeated rectangles make layout/pitch a plausible lead, but do not by themselves prove it.

**Exit evidence:** mapping matches one verified layout and reserved span; CPU-written pattern is visible at the committed plane; rollback/removal behavior is understood.

**Research flag:** yes. MCP79 BAR aliasing, active-plane semantics and tile geometry require physical evidence; public Nouveau/Envytools references are non-normative.

### Phase 3 — Prove one real GPU command and completion

Start with the smallest command supported by the selected UMD/KMD pair. Trace validated user command input, KMD DMA output/hash and bounds, allocation/patch list, residency, engine/channel, physical or GPU address, queue sequence, submitted fence, hardware interrupt/status, completed fence and memory result. Hold backing allocations until completion and retire each fence once. Then separately prove a present/copy that changes a known primary region and verify the resulting scanout.

Do not treat CPU copies into the primary as GPU acceleration. If the first break is ABI or DDI negotiation, fix that before interpreting command symptoms. If the break is mapping/layout, do not debug command execution against an unverified target. Implement only the residency, paging or reset behavior demanded by measured driver requirements; avoid expanding to general modern WDDM coverage as a prerequisite.

**Exit evidence:** a GPU-produced known result, correlated completed hardware fence, no timeout/reset, and that result visible in the correct scanout allocation.

**Research flag:** yes. Exact legacy UMD/KMD compatibility, residency and paging requirements depend on the loaded image and observed command path.

### Phase 4 — Join the NVIDIA path to the compositor and make it responsive

Give a deterministic compositor frame ID through scene/damage production, render submission, completion, present and scanout capture. First use the existing CPU compositor as a golden image, move/upload it through the verified GPU allocation and presentation path, and compare output. Then move rasterization into GPU commands. Define explicit producer, render-completion, scanout and reuse ownership; support full-frame output before optimizing damage rectangles. Add pointer motion, window movement, resize and sustained interaction only after a stable full frame is proven.

Measure input-to-visible-present latency, p50/p95 frame time, missed refreshes, damage area/rectangles, CPU and GPU time, bytes copied, queue depth and fence waits. “Slow” alone does not identify a bottleneck. Optimize only the measured stage while retaining image and fence evidence.

**Exit evidence:** NVIDIA-owned frame ID reaches completed GPU work and captured physical scanout; no corruption; pointer-driven updates are repeatable and meet an explicit responsiveness target. Repeat shared lifecycle checks in QEMU and target-specific checks on the MacBook.

**Research flag:** yes for GPU compositor integration and interaction targets; standard compositor damage/frame-pacing patterns can guide implementation once the target render contract is proven.

## Dependencies and ordering constraints

1. Driver/device identity and exact DDI ABI precede interpreting any later callback behavior.
2. Display mode, active plane, ownership and primary mapping precede rendering tests.
3. Allocation size/layout/residency and address translation precede GPU command submission.
4. Hardware completion precedes buffer reuse, primary publication and claims of rendering success.
5. A stable GPU-produced frame precedes compositor GPU integration; stable full-frame output precedes damage/performance optimization.
6. QEMU can validate generic software protocol and correlation, but cannot validate NVIDIA BAR aliasing, MCP79 tiling/stolen memory, or the physical panel.

The minimum end-to-end proof is: `compositor frame N → validated KMD DMA N → submitted fence F → hardware completion F → primary and mode still match → scanout frame N visible`.

## Confidence, open questions, and hypotheses

| Area | Confidence | Notes |
|---|---|---|
| Stack | Medium-high | Existing source and Microsoft/UEFI contracts are clear; exact NVIDIA image compatibility and negotiated DDI remain unverified. |
| Features | High | User's target and required proof gates are explicit; responsiveness thresholds still need a numeric target. |
| Architecture | High for source boundaries; medium for runtime behavior | Source map is detailed, but no end-to-end accelerated physical frame is established. |
| Pitfalls | High for contract risks; low for symptom attribution | WDDM and layout risks are grounded; individual symptom causes remain hypotheses. |
| **Overall** | **Medium-high for roadmap sequencing; low for diagnosing the current hardware fault** | Sequence is well-supported; root cause must be measured on target. |

### Research flags

- **Phase 1:** inspect exact driver/device identity, DDI version, and first failing callback.
- **Phase 2:** validate MCP79 active plane, BAR mapping, stolen-memory reservation, and tiled access on the physical machine.
- **Phase 3:** establish selected driver's command, fence, and residency requirements from the actual runtime path.
- **Phase 4:** define a measurable interaction target and prove compositor frame ownership from render through scanout.
- **Standard patterns:** UEFI GOP pitch, WDDM callback separation, and generic frame/damage tracing are documented well enough to plan without additional broad research.

| Claim | Confidence | What would resolve uncertainty |
|---|---|---|
| WDDM separates driver setup, residency/paging, submission, completion and scanout; success at one stage does not prove later stages. | High; primary Microsoft contract sources. | Correlated runtime trace for the current implementation. |
| GOP pitch and framebuffer ownership differ from NVIDIA tiled scanout assumptions. | High; UEFI contract plus current source architecture. | Per-boot GOP and plane snapshots. |
| Current code contains useful NV50 mapping/plane validation and a CPU-to-primary route. | High as source observation; not as hardware success. | Physical run artifacts and visible marker/checksum results. |
| 342.01 should be approached as a legacy WDDM 1.x target. | Medium-high inference from package era and current port; exact DDI is unknown. | Record selected image's registration version and actual negotiation. |
| Repeated rectangles may be tiled/linear or pitch/offset mismatch. | Plausible hypothesis, not diagnosed. | Unique reversible markers and layout-aware raw/scanout comparisons. |
| Black output may be modeset/head/address/engine/firmware/scanout failure. | Open; symptom is non-specific. | Locate last successful lifecycle event and inspect active plane/clock/fence state. |
| Narrow band may be stride, extent, format, clipping or incomplete execution. | Open; symptom is non-specific. | Compare row checksums and all per-layer pitch/format/extent with completion state. |
| Slow desktop may be CPU composition/copy, mapping attributes, sync stalls or excess damage. | Open. | Stage-level timing and workload measurements. |
| “Error 10” is a device-start failure. | Conditional; only if it is the standard Windows problem code. | Identify reporting layer and underlying callback/NTSTATUS. |

Do not transfer exact GOB/block-linear parameters from newer NVIDIA architectures to MCP79. Nouveau and Envytools are reverse-engineered references for NV50-family behavior, not vendor programming specifications. NVIDIA's current open kernel modules target Turing and later and are not an implementation source for the 9400M.

## Primary-source references

- Microsoft, [WDDM architecture](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/windows-vista-and-later-display-driver-model-architecture) and [operation flow](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/windows-vista-and-later-display-driver-model-operation-flow)
- Microsoft, [Initializing the display miniport](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/initializing-the-display-miniport-driver), [VidPN objects and interfaces](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/vidpn-objects-and-interfaces), and [enumerating child devices](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/enumerating-child-devices-of-a-display-adapter)
- Microsoft, [`DxgkDdiRender`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_render), [`DxgkDdiPresent`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_present), [submitting a command buffer](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/submitting-a-command-buffer), and [`DxgkDdiSubmitCommand`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_submitcommand)
- Microsoft, [GPU segments](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-segments), [initializing memory segments](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/initializing-use-of-memory-segments), [WDDM 2.0 residency](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/driver-residency-in-wddm-2-0), and [GPU virtual addresses](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-virtual-address)
- UEFI Forum, [UEFI 2.11 Graphics Output Protocol](https://uefi.org/specs/UEFI/2.11/12_Protocols_Console_Support.html#graphics-output-protocol)
- Linux DRM, [KMS framebuffer and layout documentation](https://docs.kernel.org/gpu/drm-kms.html); Linux Nouveau, [NV50 register definitions](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/nouveau/nouveau_reg.h) and [driver tree](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/nouveau); [Envytools hardware documentation](https://envytools.readthedocs.io/en/latest/hw/) (hardware reverse engineering, not normative)
- Microsoft, [`CM_PROB_FAILED_START`](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/cm-prob-failed-start); NVIDIA, [open GPU kernel module README](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/main/README.md)

## Local research inputs

This synthesis reconciles `.planning/research/STACK.md`, `FEATURES.md`, `ARCHITECTURE.md`, and `PITFALLS.md`. Local source observations are summarized above; the full paths most relevant to follow-up are `kernel/nt/dxgk.h`, `dxgkrnl.c`, `dxgkcommands.c`, `dxgkprimary.c`, `dxgknv50.c`, `kernel/hal/display.c`, `kernel/um/um_d3dkmt.c`, `kernel/um/um_wm.c`, `kernel/wm/wm.c`, and `userland/programs/nova-wm/`.
