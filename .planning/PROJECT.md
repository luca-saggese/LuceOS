# LuceOS

## What This Is

LuceOS is a reimplementation of Windows NT: an installable x86-64 operating system with its own kernel, system APIs, drivers, desktop, and applications. It is being built and validated by its developer on QEMU and physical PCs, with the goal of running compatible drivers and applications on real hardware.

## Core Value

A complete NT-compatible system must run on real PC hardware and render a usable, responsive desktop through the GPU.

## Requirements

### Validated

- ✓ LuceOS installs and boots on x86 PCs — confirmed by the developer.
- ✓ The installed system can start its desktop and accept pointer input — confirmed on the MacBook 6,1; accelerated rendering is not yet confirmed.

### Active

- [ ] The native graphics kernel path must initialize a compatible display driver and reach a successful GPU rendering and presentation path.
- [ ] The desktop compositor must produce and present complete frames through GPU acceleration, with responsive pointer-driven interaction.
- [ ] The graphics path must preserve the correct dimensions, pitch, tiling/layout, and memory ownership from driver allocation through physical scanout.
- [ ] Graphics initialization and frame submission must emit enough correlated diagnostics to identify the first failed operation on physical hardware and in QEMU.
- [ ] The native graphics kernel interfaces must be coherent with the NT driver contract and usable by existing compatible display drivers.
- [ ] Every distributable build must carry a newly incremented version, and the bootloader, kernel, logs, and image must identify the same build.

### Out of Scope

- [ ] Replacing the NVIDIA driver or compositor with a fallback as the resolution to the current graphics problem — the immediate objective is to repair the NVIDIA accelerated path.
- [ ] Expanding unrelated desktop features while GPU rendering and presentation remain unverified — defer until the graphics path is established.

## Context

- The codebase already includes a UEFI bootloader, an x86-64 kernel, a Windows-like userland, an installer, a desktop, and device-management tools. A codebase map is maintained under `.planning/codebase/`.
- The developer has repeatedly tested on a 2009 MacBook 6,1 with NVIDIA GeForce 9400M graphics, as well as in QEMU and on other PCs.
- The system has previously reached the desktop, but NVIDIA activation has produced black screens, corrupted bands, tiled or repeated rectangles, and slow rendering. A loaded driver or successful update result alone does not establish GPU rendering; evidence must cover submission, completion, and scanout.
- Earlier work established useful boot diagnostics, driver tracing, USB/live image workflows, and QEMU test infrastructure. Use logs and captured scanout to compare behavior across each stage of the graphics path.
- The project has also worked through installer behavior, USB boot, compositor CPU usage, network drivers, recovery behavior, and driver package management. These remain part of the broader operating-system effort; the current development focus is graphics acceleration.
- Repository paths and existing artifacts often use the NovaOS name. The project vision and planning identity here use LuceOS.

## Constraints

- **Compatibility**: Treat Windows NT driver and system interfaces as the compatibility target; keep kernel and user-mode ABI definitions consistent.
- **Graphics priority**: Focus first on working NVIDIA acceleration and the compositor's GPU path; do not make a fallback renderer the deliverable for this effort.
- **Test evidence**: Prefer tracing and reproducible QEMU or physical-device evidence that identifies a failing transition over repeated tests that do not narrow the cause.
- **Build identity**: Increment the version on each build and keep the existing image filename so the tested artifact is unambiguous.
- **Repository workflow**: Work on `main` and split commits into coherent, reviewable blocks. Preserve unrelated worktree changes.

## Key Decisions

| Decision | Rationale | Outcome |
|----------|-----------|---------|
| Reimplement Windows NT interfaces as a coherent system, including kernel, drivers, APIs, and applications | The intended result is a broad compatible operating system rather than a desktop look-alike | — Pending |
| Make NVIDIA GPU acceleration and compositor presentation the immediate priority | Installation and basic desktop startup already work; graphics remains the blocking user-visible issue | — Pending |
| Use QEMU and physical hardware as complementary evidence | QEMU helps isolate kernel behavior; the MacBook 6,1 exposes the target GPU and panel path | — Pending |
| Keep build versions monotonic and preserve the image name | Prevents confusion about which build was flashed and tested | — Pending |

## Evolution

This document evolves at phase transitions and milestone boundaries.

**After each phase transition** (via `$gsd-transition`):
1. Requirements invalidated? → Move to Out of Scope with reason
2. Requirements validated? → Move to Validated with phase reference
3. New requirements emerged? → Add to Active
4. Decisions to log? → Add to Key Decisions
5. "What This Is" still accurate? → Update if drifted

**After each milestone** (via `$gsd-complete-milestone`):
1. Full review of all sections
2. Core Value check — still the right priority?
3. Audit Out of Scope — reasons still valid?
4. Update Context with current state (users, feedback, metrics)

---
*Last updated: 2026-12-09 after project initialization from conversation history*
