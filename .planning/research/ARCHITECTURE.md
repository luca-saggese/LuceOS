# Graphics architecture research

**Research date:** 2026-12-09  
**Scope:** LuceOS graphics path from UEFI GOP through display takeover, memory/allocation management, render submission, compositor, and scanout.

## Executive summary

LuceOS already has a broad graphics skeleton, but it is several connected paths rather than one end-to-end accelerated pipeline. UEFI establishes a linear firmware framebuffer and hands dimensions, byte span, pixel format and `PixelsPerScanLine` to the kernel. The HAL initially exposes that surface to the boot console and the built-in display driver. `dxgkrnl` can register display-only or full WDDM miniports, enumerate a VidPN, and hand control of the current output to a miniport. Full render adapters have a separate allocation/VA/context/scheduler interface. The desktop compositor currently paints in the Ring 3 `nova-wm` process on CPU, stages complete/partial scene frames through the kernel window manager, and ultimately reaches the display HAL's damage/present callbacks. For an active NVIDIA full miniport, the current display `present` callback copies CPU pixels into a pinned primary allocation; the NVIDIA-specific code verifies tiled scanout geometry and backing. That path is distinct from GPU-rendered frame submission.

The architecture therefore requires independently proven transitions: firmware framebuffer correctness; display driver ownership and mode commit; primary allocation geometry and ownership; render allocation mapping/residency; command translation and scheduler completion; a compositor-produced frame in the intended resource; and final scanout of that same resource/layout. Driver load, a successful API return, or a scheduler fence alone does not establish that the panel is scanning out the submitted pixels.

## LuceOS path and boundaries

### 1. UEFI GOP to kernel boot handoff

`bootloader/src/main.c:init_framebuffer` locates GOP, prefers a GOP handle with a linear framebuffer, selects the largest available 32-bit RGB/BGR mode, and stores the physical base, framebuffer byte size, dimensions, `PixelsPerScanLine`, and RGB/BGR format in `BootFramebuffer`. It also captures EDID. `include/boot_protocol.h` is the ABI boundary (`BOOT_PROTOCOL_VERSION` 8); its comments correctly note that scanline pitch can exceed visible width. The UEFI spec defines the line-to-line address step as `PixelElementSize * PixelsPerScanLine`, and the active framebuffer span as scanline count × vertical resolution × pixel element size. Kernel consumers must use the handed-off pitch and not infer `width * 4`.

Kernel `fb_init` maps the framebuffer at `PHYSMAP_BASE + base`, saves width/height/stride/format and paints the early console. This is a firmware-owned display surface, not a general RAM allocation: PMM must not recycle its physical range. The boot protocol currently transmits dimensions and pixel ordering but no explicit cache policy, mapping type, owner token, or tiling metadata. This is viable for the firmware's linear GOP framebuffer; it must not be confused with the NVIDIA adapter's tiled scanout surface.

### 2. HAL display ownership and WDDM display takeover

`kernel/hal/display.c` recognizes built-in GOP/VBE-like display drivers and publishes the active surface to GDI. A WDDM adapter registers a mode offer through `DisplayWddmOffer` / `DisplayWddmAttachNow`. The HAL allocates a linear CPU shadow surface sized for the largest offered mode, copies the previous visible frame into it with pixel-order conversion, asks the miniport to set the current mode, and only then transfers ownership. Display-only drivers receive dirty rectangles with `DxgkDdiPresentDisplayOnly`; full drivers receive pixel copies into the selected WDDM primary allocation through `DxgkLegacyPrimaryCopy`. A display mode change is represented as a VidPN with a pinned source mode and target mode and passed to `DxgkDdiCommitVidPn`.

`kernel/nt/dxgkrnl.c` implements driver registration/initialization and VidPN construction, validation, commit, display ownership, device/allocation APIs, and scheduler. `kernel/nt/dxgknv50.c` is a targeted MCP79/NV50 output bridge: it reads the armed hardware plane and DMA object, validates reserved stolen-memory ranges and DMA coverage, derives tiled storage geometry, maps the verified scanout surface, and offers it to the HAL. `DxgkLegacyPrimary` helpers coordinate a miniport-created primary allocation, pinning, mapping, selection, rollback, and CPU access. The current NVIDIA path explicitly depends on dimensions, pitch/storage tile parameters, bytes covered, and selected scanout offset agreeing. It must not be treated as a linear surface merely because the compositor buffer is linear.

Removal reverses ownership: the miniport reports post-display ownership, HAL restores firmware scanout state if possible, and allocations/mappings must outlive all hardware fetches. Display transitions are serialized against scanout writers (`UmScanout*` / `kernel/um/um_scanout_turn.h`). This is a separate lifetime problem from GPU execution fences.

### 3. Physical memory, GPU-visible memory and ownership

`kernel/mm/pmm.c` owns system RAM in 4 KiB pages from the UEFI map. `pmm_alloc_pages[_below]`, `pmm_claim_pages`, `pmm_mark_used`, and reserved-span checks serve physical runs, low-address DMA and firmware/device reservations. It does not by itself implement video-memory eviction/residency or the complete VidMm contract. In `dxgkrnl.c`, adapter-reported WDDM segments describe GPU address spaces; allocation creation calls the miniport to obtain size/segment preferences and LuceOS places allocations, opens them with the miniport, and tracks global and per-device handles. The WDDM 1.x physical DMA path pins legacy allocations and maintains bounded/aperture mappings; the WDDM 2.x GPUVA path reserves process virtual ranges, maps pages, builds CPU-updated page tables, and sets context root page tables.

Memory ownership must be tracked across four different spaces: CPU virtual address, system physical address, GPU virtual address, and local/aperture/scanout offset. For every allocation preserve byte size, page alignment, segment, CPU mapping, GPU mapping, layout/swizzle, and outstanding GPU/scanout references. CPU pitch is bytes per row; the GOP ABI carries pixels per row. WDDM allocation metadata and the driver's tiled storage pitch can differ from either. A copy/present operation is only correct if its source and destination strides and layout are explicit and bounds checked.

The kernel's scheduler queues render/paging packets to contexts and nodes, assigns fence IDs, calls the driver's submit DDI, retires only on completion interrupt/fence, and retains unsafe physical-DMA backing until it knows the GPU can no longer read it. Current source comments call out that allocation eviction/residency and GPU-executed paging buffers are not fully implemented. Those are relevant limits for drivers whose paths rely on them; a reliable fixed-resident/CPU-updated-PTE slice can be an incremental milestone but is not a general VidMm implementation.

### 4. Render command submission

User-mode graphics APIs flow through `userland/gdi32/d3dkmt.c` and the private syscall/interface boundary into `kernel/nt/dxgkrnl.c` (`DxgkRender*`). Device/context/allocation handles are validated and translated to miniport objects. `DxgkRenderSubmit` is the GPUVA-style path; physical-DMA and legacy snapshot submission validate the DMA buffer, allocation list, patch entries and retained pins. The scheduler calls `DxgkDdiSubmitCommandVirtual` for the supported GPUVA mode, or patch/submit DDI for physical DMA, and uses the miniport's completion/fence reporting before releasing backing. Paging has its own build/submit pathway.

The Windows contract separates user-mode command generation from kernel-mode validation/patching and hardware submission. Microsoft describes the miniport `DxgkDdiRender` callback as translating/validating user command buffers and emitting DMA plus patch locations; the video memory manager ensures referenced resources are resident before command submission. Keep LuceOS's NT ABI structures and callback ordering consistent at this seam. A KMT call returning success means only that the request crossed the software API boundary; log the callback, queued packet/fence, hardware completion and resulting output separately.

### 5. Compositor and frame production

Window state and ownership live in `kernel/wm/wm.c`; kernel-to-desktop scene grants, validation, staging and present acknowledgements live in `kernel/um/um_wm.c`. The Ring 3 `userland/programs/nova-wm` process renders scene surfaces and sends scene frames. Its active scene rasterizer is currently logged as CPU. Kernel code validates generation/sequence, composes/stages the scene into a GDI target, then `WmPresentScene` calls `GdiPresentScene` and flips when permitted. Ordinary UI uses kernel GDI/raster routines and `GdiPresent` as well. `kernel/gdi/gdi.c` copies dirty rectangles from a linear back buffer to the display surface; the display HAL decides whether that means page flip, built-in framebuffer damage, a WDDM primary copy, or a virtual GPU transfer. Scene transactions acknowledge only after presentation or explicit staged completion (including the GL/virtio scanout fence path).

There is not yet a demonstrated direct path where the desktop compositor renders its complete frame into a GPU allocation, submits GPU work, waits for completion, and then scans out that same allocation. Existing native render submission and existing compositor presentation must be joined explicitly. A first vertical slice should avoid mixing producer ownership with scanout ownership: choose one compositor frame resource, establish who writes it, who waits on its GPU work, and who releases/reuses it after display completion.

### 6. Physical scanout

Generic scanout uses the active HAL display surface and its dimensions/stride; the firmware GOP surface is linear. NVIDIA MCP79 is a special case: `kernel/nt/dxgknv50.c` validates the active NV50 plane, DMA descriptor, stolen-memory reservation, storage geometry, format and full image span, then accesses tiled pixels via tile-aware routines. `dxgkrnl.c` additionally checks that the committed primary maps to the armed scanout plane and waits for the hardware's armed state before drawing. The destination format, plane offset, tile dimensions, storage stride and visible resolution must agree end to end. Preserve the existing firmware image until a verified WDDM handoff succeeds; rollback keeps the prior primary/mode when possible.

## Current gaps and dependencies

1. **Output works before acceleration:** GOP handoff, memory-map reservation, early console, built-in HAL, and GDI frame path must remain a known-good reference while WDDM initializes.
2. **Display adapter registration precedes render proof:** DriverEntry/NT callbacks, PnP START, adapter caps/segments, child/output discovery, VidPN modes, commit, and verified primary scanout must all succeed before render tests can be trusted.
3. **Allocation correctness precedes submission:** segment choice, size/alignment, physical or GPUVA mapping, page-table updates, CPU access and tiled layout must be validated before submit.
4. **Submission completion precedes presentation:** distinguish command translation, submit queueing, hardware execution, fence/interrupt retirement, and output update. Keep references until both GPU reads and scanout fetches are done.
5. **Compositor producer is a separate integration task:** current CPU rasterizer can produce a known-good golden frame. Integrate GPU rendering only after frame contents, source pitch and expected destination layout are captured and compared.
6. **Observability crosses all boundaries:** correlate one frame/sequence through compositor, allocation handle and layout, KMT call, KMD callback, DMA/fence ID, primary/scanout plane state, and captured output pixels. Existing WDDM tracing, NVIDIA plane/DMA tracing and scanout capture provide a base; add stable correlation IDs rather than relying on timestamps alone.

## Recommended incremental end-to-end order

1. **Lock down GOP invariants.** Log base/size/width/height/pixels-per-scanline/format; validate `size >= pitch * height * 4`; reserve it from PMM; capture a known color-bar image. Exercise odd padding and RGB/BGR where available.
2. **Prove display takeover without render acceleration.** Keep GOP visible, enumerate output/mode, commit the current mode, initialize a primary, verify ownership and pitch/layout against hardware, copy the known pattern, capture scanout, then test rollback/removal. On NV50, require the existing armed-plane/DMA coverage checks.
3. **Prove allocation lifecycle and CPU views.** Start with one allocation and one segment; verify requested bytes/alignment/placement, open/close, pin/map/unmap, and CPU read/write pattern. Verify all coordinate conversions and retain/release points before adding paging complexity.
4. **Prove one minimal GPU submission.** Create one device/context and a tiny command buffer; validate its references, submit through the appropriate WDDM ABI, observe the hardware fence/interrupt, retire exactly once, and verify memory changed. Then test error/fault and device removal cleanup.
5. **Prove resource residency and address translation.** Add GPUVA reserve/map/free, PTE update/flush, paging submit if required by the target driver, and multi-allocation patching. Keep eviction out until basic fixed residency works; document any temporary restriction as a compatibility boundary.
6. **Join compositor output to GPU work.** Start with an existing CPU-generated golden scene. Copy/upload it into a GPU render/primary resource, wait on render completion, transition/resolve to scanout-compatible layout, present, wait for presentation completion, capture physical output, and compare. Then move rasterization into GPU commands and test dirty rectangles, resize, modesetting, pointer interaction and resource reuse.
7. **Stress lifecycle and hardware variants.** Test QEMU plus the MacBook 6,1 NVIDIA MCP79, cold boot and reboot, mode switch, suspend/removal where supported, repeated allocations, concurrent contexts and missed fences. Log the first failed transition with consistent IDs.

Each step should have a positive success artifact: boot log/descriptor check; VidPN + plane state + captured scanout; allocation/layout record; DMA/fence retirement; frame sequence + pixels on screen. This makes regressions localizable and keeps user-visible output available during experiments.

## External architectural contracts (primary sources)

- UEFI Forum, [UEFI Specification 2.11, Graphics Output Protocol](https://uefi.org/specs/UEFI/2.11/12_Protocols_Console_Support.html#graphics-output-protocol): GOP framebuffer, pixel format and `PixelsPerScanLine` semantics. Row address advances by pixel size × scanline count; the visible width is not necessarily the memory pitch.
- Microsoft Learn, [WDDM operation flow](https://learn.microsoft.com/windows-hardware/drivers/display/windows-vista-and-later-display-driver-model-operation-flow): driver initialization, allocation residency/paging, DMA patching/submission, interrupts and fence completion order.
- Microsoft Learn, [DXGKDDI_RENDER](https://learn.microsoft.com/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_render): miniport command translation/validation and DMA/patch output responsibilities.
- Microsoft Learn, [Paging video memory resources](https://learn.microsoft.com/windows-hardware/drivers/display/paging-video-memory-resources): VidMm must make resources resident before the scheduler submits DMA; miniport builds paging buffers for the transfer.
- Microsoft Learn, [GPU virtual address](https://learn.microsoft.com/windows-hardware/drivers/display/gpu-virtual-address): WDDM 2.0 GPUVA page-table architecture and system/local memory mapping concepts.
- Microsoft Learn, [Initializing use of memory segments](https://learn.microsoft.com/windows-hardware/drivers/display/initializing-use-of-memory-segments): adapter memory segments and paging-buffer segment contract.
- Microsoft Learn, [Initializing the display miniport driver](https://learn.microsoft.com/windows-hardware/drivers/display/initializing-the-display-miniport-driver): `DriverEntry` registers `DXGKDDI_INTERFACE_VERSION` and supported DDI function pointers.

These Microsoft pages specify the Windows WDDM contract; LuceOS source remains authoritative for what is implemented today. The GPU-specific NV50 layout and stolen-memory assumptions are project implementation details, not generic WDDM rules.

## Principal source files

- `include/boot_protocol.h`, `bootloader/src/main.c` — GOP and firmware/kernel handoff.
- `kernel/hal/framebuffer.c`, `kernel/hal/display.c`, `kernel/hal/display.h` — early console, display ownership and HAL presentation.
- `kernel/mm/pmm.c`, `kernel/mm/pmm.h` — physical pages and reserved ranges.
- `kernel/nt/dxgkrnl.c`, `kernel/nt/dxgklegacy*`, `kernel/nt/dxgknv50.c` — WDDM registration, VidPN, allocations, GPU scheduler and NV50 scanout.
- `kernel/um/um_d3dkmt.c`, `kernel/nt/dxgkrender_dispatch.c`, `include/nova_kmt.h` — user/kernel render API boundary and dispatch.
- `kernel/wm/wm.c`, `kernel/um/um_wm.c`, `userland/programs/nova-wm/`, `kernel/gdi/gdi.c`, `kernel/gdi/present.c` — compositor, scene transactions and frame presentation.
- `tools/drivertest/wddmtest.c`, `tools/drivertest/wddmdod.c`, `tests/selftest/devices/wddmphys/010-physical-render.py`, `tests/selftest/devices/wddmprimary/010-scanout.py` — current synthetic WDDM and scanout verification surfaces.
