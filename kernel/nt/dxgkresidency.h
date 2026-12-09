#pragma once

#include "../include/types.h"
#include "dxgk.h"

/* Opaque pin for a device's native allocation. A kernel DMA producer keeps
 * the pin until retirement. If reset could not stop DMA, release with safe
 * false to quarantine the VRAM range and its native allocation. */
typedef struct DxgkAlloc DxgkLegacyPin;

void DxgkRenderUnpinLegacyAllocation(DxgkLegacyPin *pin, bool safe);


typedef enum {
    DXGK_LEGACY_CPU_READBACK,
    DXGK_LEGACY_CPU_WRITEBACK,
    DXGK_LEGACY_CPU_CANCEL,
    DXGK_LEGACY_CPU_PREPARE,
} DxgkLegacyCpuOp;

enum {
    DXGK_LEGACY_LOCK_ACQUIRE_APERTURE = 0x40,
    DXGK_LEGACY_LOCK_ALTERNATE_VA = 0x200,
};

typedef struct {
    UINT32 flags, private_data;
    UINT64 bytes;
} DxgkLegacyCpuLock;

/* Legacy CPU locks expose owned system pages. Copy from/to VRAM only
 * while the allocation is idle. No-op on modern render adapters. */
NT_STATUS DxgkRenderLegacyCpuAccess(UINT64 luid, UINT32 allocation, const PADDR *frames,
                                    UINT64 count, DxgkLegacyCpuOp op, DxgkLegacyCpuLock *request);

typedef struct {
    void *private_data;
    UINT32 private_size;
    UINT32 handle;
    UINT64 size;
} DxgkLegacyResourceAllocation;

/* Create and open the whole resource in one pair of native DDI calls.
 * Private data is already copied into kernel-owned memory by the caller. */
NT_STATUS DxgkRenderCreateLegacyResource(UINT64 luid, UINT32 device, const void *resource_priv, UINT32 resource_size,
                                        DxgkLegacyResourceAllocation *allocations, UINT32 count);
