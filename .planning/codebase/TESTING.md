---
last_mapped_commit: 907b8f816f4026097d72e211e27d3329a8ec2e26
last_mapped_at: 2026-12-09
---
# Testing Strategy

**Analysis Date:** 2026-12-09

## Test Layers

**Host tests (`tests/host/`):** Compile and exercise deterministic C logic outside the guest, including memory, graphics, protocols, networking, and window-manager behavior.

**Unit tests (`tests/unit/`):** Focused subsystem checks for kernel contracts and state machines.

**Guest self-tests (`tests/selftest/`):** Python scenarios boot NovaOS in QEMU and validate behavior through serial output, virtual devices, network peers, files, or UI automation.

**Compatibility smoke (`tools/compat_smoke.py`):** Runs targeted application/API behavior against a built image.

**CI checks:** `.github/workflows/ci.yml` validates manifests and host tests, builds images, and runs core, network, graphics, and sharded device suites.

## Running Tests

- Host test baseline: `python3 -m unittest discover -s tests/tools -v`.
- List guest suites: `python3 tools/selftest.py --suite core --list` (also `network`, `devices`, or `graphics`).
- Run a guest suite with an image: `python3 tools/selftest.py --suite core --img build/nova.img --out selftest-core`.
- QEMU launch: `./scripts/run-qemu.sh build/nova.img`.
- macOS build/QEMU steps are documented in `AGENT.md` and `docs/macos.md`.

## Test Organization

- Guest scenarios live in numbered Python files under `tests/selftest/<suite>/` and `tests/selftest/devices/<device>/`.
- Device scenarios use QEMU models and local peers in `tools/` to cover hardware interaction and failure handling.
- `tests/acpi/` contains ACPI input tables used by targeted laptop and power-management scenarios.
- `tests/reference/` and `tests/appcorpus/` hold reference data and application compatibility inputs.
- Host C tests are paired with Python wrappers or CI discovery where appropriate.

## Practical Notes

- Build artifacts and guest logs are usually written under `build/` or a caller-selected output folder.
- Graphics coverage may require a QEMU build with VirtIO/Venus support and a display server.
- Physical-device behavior is not fully proven by QEMU; hardware-specific driver paths need separate validation.
- Test suites can boot repeatedly and modify their supplied disk image, so use disposable test images.
