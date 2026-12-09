---
last_mapped_commit: 907b8f816f4026097d72e211e27d3329a8ec2e26
last_mapped_at: 2026-12-09
---
# Code Conventions

**Analysis Date:** 2026-12-09

## Languages and Formatting

- Kernel and bootloader code is C, generally C11, with NASM for architecture-specific entry and ABI paths.
- C headers expose subsystem contracts; implementation files usually stay next to their headers.
- Python tools use standard-library modules where practical and accept CLI arguments for reusable workflows.
- Shell scripts use strict mode (`set -euo pipefail`) when they orchestrate builds or destructive image operations.

## C Patterns

- Subsystem prefixes and file ownership are visible in names, such as `Mm`, `Io`, `nt_`, `Wm`, and `Gdi`.
- Kernel-facing status values and explicit return checks are preferred at ABI boundaries.
- Hardware code is organized behind HAL/device interfaces; initialization ordering is documented near startup code.
- Shared boot structures live in `include/`; subsystem-local declarations live beside implementation files.
- Compile flags enable broad warnings and treat implicit function declarations as errors.

## Error and Logging Practices

- Validate firmware, user, driver, and on-disk input at the boundary before use.
- Use bootlog/serial diagnostics for early boot and structured driver logs for later device initialization.
- Return status codes across system and driver APIs; avoid silently dropping failures at important transitions.
- Include enough context in diagnostics to associate a failure with a device, operation, status, and lifecycle stage.

## Build and Generated Code

- Add kernel C and assembly sources to `kernel/CMakeLists.txt` so they participate in the proper freestanding build.
- Add or update userland manifest inputs through `tools/build_userland.py`; generated payloads should not be edited by hand.
- Keep image construction in scripts/tools, rather than embedding host-specific paths in kernel code.
- Feature-specific desktop and graphics experiments are selected via top-level CMake options.

## Change Hygiene

- Preserve unrelated worktree changes; the repository may have active multi-file subsystem work in progress.
- Keep tests and fixtures close to the subsystem or scenario they exercise.
- Prefer focused, behavior-named guest self-tests and isolated host tests for deterministic logic.
- Documentation should name concrete source paths and runnable commands when describing workflows.
