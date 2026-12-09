#pragma once

#include "../include/types.h"
#include "dxgk.h"

#define DXGK_LEGACY_MAX_SEGMENTS 8

typedef struct {
    UINT64 size, commit_limit, gpu_base, cpu_base;
    UINT32 flags;
} DxgkLegacySegment;

typedef struct DxgkLegacyRange {
    struct DxgkLegacyRange *next;
    UINT64 offset, cpu_phys, size;
    UINT32 segment;                  /* WDDM segment ID, starting at 1 */
} DxgkLegacyRange;

typedef struct {
    UINT32 count, paging_segment, paging_size, paging_private_size;
    DxgkLegacySegment segments[DXGK_LEGACY_MAX_SEGMENTS];
    DxgkLegacyRange *ranges;
    UINT64 post_base, post_size;     /* the existing scanout, kept available for fallback */
    UINT64 post_alias;              /* the same POST range through the UMA memory segment */
    UINT64 swizzling_ids;
    UINT32 swizzling_count;
    bool firmware_uma;
} DxgkLegacyMemory;

bool DxgkLegacyResourceContains(const NT_CM_RESOURCE_LIST *resources, UINT64 phys, UINT64 bytes);
void DxgkLegacyKeepPostScanout(DxgkLegacyMemory *mem, const NT_CM_RESOURCE_LIST *resources,
                              UINT64 phys, UINT64 bytes);
/* Publish a CPU address within a translated resource or a verified UMA
 * reservation for an adapter whose platform uses firmware-stolen memory. */
NT_STATUS DxgkLegacyReadMemory(DxgkLegacyMemory *mem, const DXGK_QUERYSEGMENTOUT3 *query,
                               const DXGK_SEGMENTDESCRIPTOR3 *desc, const NT_CM_RESOURCE_LIST *resources,
                               bool firmware_uma);

/* Serialize on the adapter's lock. The caller owns an initially zeroed
 * range for the duration of the reservation. Offset and size are within
 * the WDDM segment, while cpu_phys is the validated CPU mapping address.
 * The initial UMA primary can reuse the POST alias when it takes over scanout. */
bool DxgkLegacyReserveVisible(DxgkLegacyMemory *mem, UINT32 set, UINT32 preferred, UINT64 size,
                              UINT64 alignment, DxgkLegacyRange *range);
bool DxgkLegacyReserveVisibleEx(DxgkLegacyMemory *mem, UINT32 set, UINT32 preferred, UINT64 size,
                               UINT64 alignment, UINT32 allocation_flags, bool reuse_post_alias,
                              DxgkLegacyRange *range);
bool DxgkLegacyReserveAllocation(DxgkLegacyMemory *mem, UINT32 set, UINT32 preferred, UINT64 size,
                                 UINT64 alignment, UINT32 allocation_flags, bool allow_aperture,
                                 bool require_aperture, DxgkLegacyRange *range);
void DxgkLegacyRelease(DxgkLegacyMemory *mem, DxgkLegacyRange *range);
