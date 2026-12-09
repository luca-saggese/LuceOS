---
last_mapped_commit: 907b8f816f4026097d72e211e27d3329a8ec2e26
last_mapped_at: 2026-12-09
---
# Architecture

**Analysis Date:** 2026-12-09

## Pattern Overview

**Overall:** A freestanding monolithic kernel with a UEFI bootloader and a PE-based userland, built as an integrated image.

**Key Characteristics:**
- Separate EFI loader and kernel builds, joined by a shared boot protocol.
- Kernel subsystems are organized by responsibility but linked into one kernel image.
- Userland binaries/resources are generated and embedded for the system image.
- Driver support combines native device stacks with NT-style kernel interfaces.

## Layers

**UEFI bootloader (`bootloader/`):** Initializes console and GOP, reads boot files and policy markers, gathers firmware state, and constructs boot parameters.

**Kernel foundation (`kernel/arch`, `kernel/hal`, `kernel/mm`, `kernel/ke`):** Owns CPU setup, interrupts, timers, physical/virtual memory, scheduling, and early diagnostics.

**Kernel executive (`kernel/ob`, `kernel/ps`, `kernel/cm`, `kernel/se`, `kernel/io`, `kernel/nt`):** Provides object, process, registry, security, I/O, PnP, and driver-facing services.

**System services (`kernel/fs`, `kernel/net`, `kernel/um`, `kernel/wm`, `kernel/gdi`):** Implements storage, network plumbing, user-mode service mediation, window management, rasterization, and desktop composition.

**Userland (`userland/`):** Contains runtime DLLs, APIs, shell, desktop process, built-in applications, and compatibility libraries.

**Build and verification (`tools/`, `scripts/`, `tests/`):** Generates assets, packages the image, launches VMs, and checks host and guest behavior.

## Boot and Runtime Flow

1. UEFI invokes `efi_main` in `bootloader/src/main.c`.
2. The loader selects boot/recovery flags, initializes GOP, loads the kernel ELF, and populates structures from `include/boot_protocol.h`.
3. Kernel startup in `kernel/ke/main.c` establishes serial/framebuffer output, memory, CPU tables, interrupt/timer support, and core executive managers.
4. Filesystem, embedded userland, device discovery, and system services are initialized before the interactive session.
5. The user-mode system manager in `kernel/um/um.c` launches session roles including the desktop/window manager.
6. `kernel/wm/` owns desktop state and composition; clients submit surfaces and invalidations through the system's windowing interfaces.
7. HAL and driver paths present frames to the active display device.

## Key Boundaries

- `include/boot_protocol.h` is the loader/kernel handoff contract.
- `kernel/hal/` mediates hardware primitives; higher layers should use these interfaces rather than direct platform assumptions.
- `kernel/nt/` exposes NT-style kernel services and driver ABI; `kernel/um/` connects user-mode APIs and system processes to kernel objects.
- `kernel/wm/` and `userland/programs/nova-wm/` separate core window-management state from the desktop process implementation.
- `tools/build_userland.py` is a generation boundary: userland source/manifests become kernel-embedded files.

## Error Handling and Observability

- Bootloader logging records firmware and loader progress; kernel boot logging and serial output capture later initialization.
- Assertions, explicit NT status values, and structured device/driver logs are common failure surfaces.
- QEMU serial logs and guest boot logs are the main artifacts used to diagnose startup and driver failures.
