---
last_mapped_commit: 907b8f816f4026097d72e211e27d3329a8ec2e26
last_mapped_at: 2026-12-09
---
# Repository Structure

**Analysis Date:** 2026-12-09

## Top-Level Layout

- `bootloader/` — UEFI loader sources, protocols, console, framebuffer, and build definition.
- `kernel/` — kernel, executive, HAL, drivers, filesystem, networking, graphics, desktop, and app code.
- `userland/` — system DLLs, APIs, programs, desktop process, bundled files, and generated manifests.
- `include/` — contracts shared across loader, kernel, and selected userland components.
- `third_party/` — vendored libraries and upstream projects.
- `scripts/` — host build, image creation, USB preparation, and QEMU launch workflows.
- `tools/` — generators, package preparation, analyzers, test runners, and QEMU device peers.
- `tests/` — host/unit tests, guest self-test suites, hardware descriptions, and fixtures.
- `docs/` — user-facing, build, platform, and design documentation.
- `.github/workflows/` — CI, build, release, and scheduled validation.

## Kernel Areas

- `kernel/arch/x86_64/` — CPU-specific assembly and low-level processor support.
- `kernel/hal/` — firmware, PCI, display, timers, ACPI, and hardware abstraction.
- `kernel/mm/`, `kernel/ke/` — memory management, scheduling, synchronization, and executive primitives.
- `kernel/nt/`, `kernel/io/`, `kernel/ldr/`, `kernel/ps/`, `kernel/ob/`, `kernel/cm/`, `kernel/se/` — driver ABI, I/O, loader, processes, objects, registry, and security.
- `kernel/fs/`, `kernel/net/`, `kernel/drivers/` — filesystems, networking, and device implementations.
- `kernel/um/`, `kernel/wm/`, `kernel/gdi/`, `kernel/apps/` — user-mode coordination, desktop, graphics primitives, and built-in app support.

## Userland Areas

- `userland/include/` contains common ABI and SDK-like headers.
- One directory per API DLL holds implementations and export metadata.
- `userland/programs/` contains system tools, shell components, and `nova-wm`.
- `userland/files/` holds system payloads installed or embedded with the OS.
- `userland/netsurf/` and other larger trees contain integrated applications or upstream source.

## Tests and Tools

- `tests/host/` contains C host-side tests for isolated kernel logic and protocols.
- `tests/unit/` contains targeted subsystem tests.
- `tests/selftest/` contains guest-side scripts grouped into core, graphics, network, and device scenarios.
- `tools/selftest.py` orchestrates guest tests; `tools/novarun.py` provides QEMU run helpers.
- `tools/ci/` contains CI planning, staging, image verification, and test support scripts.

## Naming and Generated Files

- C implementation and header pairs generally use `.c` and `.h` names matching a subsystem.
- Userland export/import definitions and manifests are consumed by `tools/build_userland.py`.
- `kernel/ke/assets/` and build-directory generated C/header files are packaging inputs or generated artifacts.
- `build/`, `selftest-out/`, and selected downloaded packages are intentionally ignored outputs.
