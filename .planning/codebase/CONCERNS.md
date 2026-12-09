---
last_mapped_commit: 907b8f816f4026097d72e211e27d3329a8ec2e26
last_mapped_at: 2026-12-09
---
# Technical Concerns

**Analysis Date:** 2026-12-09

## Active Risk Areas

- Graphics and display paths span UEFI handoff, framebuffer/GOP, HAL devices, driver ABI, kernel graphics services, the desktop process, and scanout. A mismatch across layers can produce a boot that succeeds but displays corrupted or missing frames.
- The worktree currently contains substantial uncommitted changes across boot, kernel graphics, userland, tests, and build tooling. Any future commit should stage only its intended paths.
- Hardware-specific behavior differs from QEMU; the older Intel MacBook display and GPU path is a known area of ongoing investigation in conversation context.
- Userland packaging is generated into the kernel image, so manifest or build-dependency omissions can leave a source change out of a produced image.
- Large CMake builds include many vendored and bundled components, making incremental dependency tracking and host-tool availability important.

## Fragile Boundaries

- `include/boot_protocol.h` must remain consistent between `bootloader/` and `kernel/`.
- Kernel/user ABI definitions appear in both kernel and userland headers; layout drift can fail at runtime despite successful compilation.
- Driver loading, service startup, and PnP flows cross `kernel/io/`, `kernel/nt/`, and `kernel/um/`.
- Graphics frame ownership and presentation cross `kernel/hal/`, `kernel/nt/`, `kernel/um/`, `kernel/wm/`, and `userland/programs/nova-wm/`.
- Persistent disk and update operations can alter test state; validate with disposable media.

## Observability Gaps to Watch

- A successful driver load does not prove that the GPU rendered and presented the visible desktop; diagnostics should distinguish initialization, command submission, completion, and scanout.
- QEMU success does not prove compatibility on physical firmware or an older integrated GPU.
- Bootloader, kernel, and userland logs use different stages and destinations; correlate by build ID and timestamp where available.
- Performance needs workload-level data; CPU totals alone do not identify which subsystem or redraw path is consuming time.

## Suggested Mitigations

- Keep diagnostic builds and test images labeled by build ID and preserve boot logs and scanout captures.
- Add regression tests for shared ABI sizes, alignment, buffer pitch, dimensions, and lifecycle transitions.
- Use explicit source lists and verify generated userland manifests whenever adding sources or binaries.
- Stage commits by coherent subsystem and avoid sweeping unrelated dirty paths.
- Maintain a hardware validation matrix alongside QEMU coverage for the display/driver scenarios under active development.
