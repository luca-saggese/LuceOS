---
last_mapped_commit: 907b8f816f4026097d72e211e27d3329a8ec2e26
last_mapped_at: 2026-12-09
---
# Integrations

**Analysis Date:** 2026-12-09

## Firmware and Virtual Hardware

- UEFI GOP supplies the initial framebuffer; the loader gathers boot data and transfers control to the kernel.
- ACPI tables provide processor, power, interrupt, and device topology information.
- QEMU/OVMF models storage, display, networking, USB, audio, and other devices for repeatable test boots.
- Hardware drivers are implemented under `kernel/drivers/` and `kernel/nt/`, with shared bus and device services in `kernel/io/`.

## Storage and Boot Media

- FAT is used for EFI system partitions and boot files; NTFS is the installed system volume format.
- `scripts/create-disk.sh`, `scripts/create-iso.sh`, and `scripts/create-mac-usb.py` prepare local boot media.
- The bootloader reads kernel, recovery, update, and diagnostic files from attached media or installed volumes.
- Persistent system data and boot diagnostics are managed in `kernel/fs/`.

## Networking

- `third_party/lwip` provides core IP, TCP, and UDP functions.
- Network adapter drivers and configuration services connect hardware discovery to userland networking APIs.
- QEMU test peers such as `tools/h2server.js`, `tools/v6peer.py`, and `tools/ippprinter.py` simulate external services.
- Firmware and driver package download workflows use project scripts and configured test fixtures.

## Graphics

- The loader passes GOP framebuffer metadata and boot mode flags through `include/boot_protocol.h`.
- `kernel/hal/display.h`, `kernel/gdi/`, and `kernel/wm/` define display, raster, composition, and window-management paths.
- `kernel/nt/dxgkrnl.c`, related graphics modules, and `userland/gdi32/` implement the graphics kernel interface used by graphics drivers and applications.
- QEMU graphics devices include standard VGA and optional VirtIO/Venus configurations used by tests.

## Build and Test Services

- GitHub Actions workflows in `.github/workflows/` run manifest checks, host tests, builds, and QEMU suites.
- Python test tools launch QEMU and connect guest services through serial, monitor, network, or virtual devices.
- Third-party sources are vendored under `third_party/`; selected large binaries/firmware are fetched or staged locally.

## Credentials and External Access

- Core compilation does not require user credentials.
- Network-dependent build steps may fetch upstream packages and toolchain assets.
- Test fixtures are local and should not be confused with production endpoints.
