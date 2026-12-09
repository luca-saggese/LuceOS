# Requirements: LuceOS

**Defined:** 2026-12-09
**Core Value:** A complete NT-compatible system must run on real PC hardware and render a usable, responsive desktop through the GPU.

## v1 Requirements

Scope for the first roadmap is the current graphics milestone: one complete NVIDIA accelerated desktop path on the MacBook 6,1, with QEMU as a complementary test environment.

### Driver Activation and Diagnostics

- [ ] **DRV-01**: On each diagnostic boot, the system records the NVIDIA PCI identity, selected driver package/image, negotiated graphics interface version, and initialization statuses through adapter start.
- [ ] **DRV-02**: A driver start failure identifies the first failing lifecycle operation and preserves its raw status and device state in the boot or driver log.
- [ ] **DRV-03**: Each graphics event from mode selection through rendering completion and scanout includes a correlated build/run identity and sequence or resource identifier.

### Display Mode and Memory

- [ ] **DISP-01**: The NVIDIA path enumerates and commits the intended panel mode, and diagnostics verify the active display plane agrees with the committed dimensions and format.
- [ ] **DISP-02**: For the active primary, the system reports and validates allocation size, owner, segment, GPU address, CPU mapping, pixel format, source pitch, CPU pitch, and storage/tiling metadata.
- [ ] **DISP-03**: A deterministic full-frame pattern written through the mapped primary appears at the physical scanout without missing rows, repeated tiles, bands, or unrelated memory content.

### GPU Rendering and Desktop Composition

- [ ] **GPU-01**: The NVIDIA driver accepts a real rendering workload, submits it to the GPU, and reports completion only after the associated hardware fence or completion state is observed.
- [ ] **GPU-02**: A known GPU-rendered frame can be identified in the primary allocation and at final scanout, proving that the GPU rendered the displayed pixels rather than only copying CPU output.
- [ ] **COMP-01**: The desktop compositor renders its complete scene through the NVIDIA GPU path and presents the result on the same active adapter and display target.
- [ ] **COMP-02**: Moving the pointer causes correct, repeatable compositor updates without corrupting the desktop image or visibly stalling interaction.
- [ ] **COMP-03**: The graphics evidence for a boot includes the captured final scanout and enough log data to distinguish driver activation, mode commit, memory mapping, GPU submission, completion, and presentation.

## v2 Requirements

- **GPU-04**: Extend validated acceleration beyond the NVIDIA 9400M to additional GPU families and hardware configurations.
- **DISP-04**: Add broad multi-monitor, hotplug, color-management, and advanced display-mode support.
- **GPU-05**: Expand general 3D/API and advanced scheduling support beyond what the selected NVIDIA desktop path requires.
- **PERF-01**: Tune frame pacing, damage tracking, and input-to-present latency after correct full-frame rendering is established.

## Out of Scope

| Feature | Reason |
|---------|--------|
| Replacing the NVIDIA path with a software, firmware-only, or virtual-GPU fallback as the graphics milestone deliverable | The user has made NVIDIA acceleration the immediate priority. |
| Broad desktop feature work before the GPU-produced frame reaches scanout | It does not resolve the current blocking graphics path. |
| Performance tuning before correctness and completion are evidenced | Timing results are not useful until the path being measured is correct. |

## Traceability

| Requirement | Phase | Status |
|-------------|-------|--------|
| DRV-01 | Pending roadmap | Pending |
| DRV-02 | Pending roadmap | Pending |
| DRV-03 | Pending roadmap | Pending |
| DISP-01 | Pending roadmap | Pending |
| DISP-02 | Pending roadmap | Pending |
| DISP-03 | Pending roadmap | Pending |
| GPU-01 | Pending roadmap | Pending |
| GPU-02 | Pending roadmap | Pending |
| COMP-01 | Pending roadmap | Pending |
| COMP-02 | Pending roadmap | Pending |
| COMP-03 | Pending roadmap | Pending |

**Coverage:**
- v1 requirements: 11 total
- Mapped to phases: 0
- Unmapped: 11

---
*Requirements defined: 2026-12-09*
*Last updated: 2026-12-09 after initial project scoping from conversation history and research*
