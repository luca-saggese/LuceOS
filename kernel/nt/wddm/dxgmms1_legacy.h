#pragma once

#include "dxgmms1_query.h"
#include "../dxgklegacy.h"

typedef struct {
    Dxgmms1VidMmSegment segment;
    Dxgmms1VidMmPinnedAllocation pinned;
    uint32_t allocation_flags;
} Dxgmms1LegacyPinnedView;

/* Snapshot a live NovaOS reservation after pinning. Keep the view at
 * the same address while the consumer uses it. The reservation remains
 * owned by the native allocator and is never cast to a Windows object. */
static inline bool Dxgmms1ProjectPinnedLegacyRange(Dxgmms1LegacyPinnedView *view, const DxgkLegacyMemory *memory,
                                                  const DxgkLegacyRange *range)
{
    if (!range->segment || range->segment > memory->count || range->segment > DXGK_LEGACY_MAX_SEGMENTS || !range->size)
        return false;
    const DxgkLegacySegment *segment = &memory->segments[range->segment - 1];
    if (!segment->cpu_base || range->offset > segment->commit_limit ||
        range->size > segment->commit_limit - range->offset || range->offset > UINT64_MAX - segment->gpu_base)
        return false;
    const DxgkLegacyRange *live = memory->ranges;
    while (live && live != range) live = live->next;
    if (!live) return false;

    view->segment = (Dxgmms1VidMmSegment){
        .index = range->segment - 1, .gpu_base = segment->gpu_base,
        .size = segment->size, .commit_limit = segment->commit_limit,
    };
    view->allocation_flags = DXGMMS1_ALLOCATION_CPU_VISIBLE;
    view->pinned = (Dxgmms1VidMmPinnedAllocation){
        .segment = &view->segment, .segment_offset = range->offset, .pin_count = 1,
        .allocation = {.flags = &view->allocation_flags},
    };
    return true;
}

/* Preserve the existing patch packet's byte lengths and entry counts.
 * The returned pointers borrow buffers owned by that live packet. */
static inline bool Dxgmms1ProjectLegacyDmaPatch(Dxgmms1VidMmDmaBuffer *view, const DXGKARG_PATCH *patch)
{
    if ((patch->DmaBufferSize && !patch->pDmaBuffer) ||
        patch->DmaBufferSubmissionStartOffset > patch->DmaBufferSubmissionEndOffset ||
        patch->DmaBufferSubmissionEndOffset > patch->DmaBufferSize ||
        (patch->AllocationListSize && !patch->pAllocationList) ||
        (patch->PatchLocationListSize && !patch->pPatchLocationList) ||
        patch->PatchLocationListSubmissionStart > patch->PatchLocationListSize ||
        patch->PatchLocationListSubmissionLength > patch->PatchLocationListSize - patch->PatchLocationListSubmissionStart ||
        (patch->DmaBufferPrivateDataSize && !patch->pDmaBufferPrivateData))
        return false;
    *view = (Dxgmms1VidMmDmaBuffer){
        .length = patch->DmaBufferSize,
        .patch_list_length = patch->PatchLocationListSize,
        .allocation_list = patch->pAllocationList,
        .patch_list = patch->pPatchLocationList,
        .private_data = patch->pDmaBufferPrivateData,
    };
    return true;
}
