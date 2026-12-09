#include "dxgkpaging.h"

static bool mdl_contains(const NT_MDL *mdl, UINT32 first, UINT64 bytes)
{
    if (!mdl || !(mdl->MdlFlags & (NT_MDL_PAGES_LOCKED | NT_MDL_SOURCE_IS_NONPAGED_POOL)) ||
        mdl->ByteOffset || mdl->Size < (short)sizeof(*mdl)) return false;
    UINT64 offset = (UINT64)first * PAGE_SIZE;
    UINT64 pfns = ((UINT32)mdl->Size - sizeof(*mdl)) / sizeof(UINT64);
    return offset <= mdl->ByteCount && bytes <= mdl->ByteCount - offset &&
           offset <= pfns * PAGE_SIZE && bytes <= pfns * PAGE_SIZE - offset;
}

static bool transfer_location(const DxgkLegacyMemory *mem, const DXGK_TRANSFERLOCATION *loc,
                              UINT32 offset, UINT32 mdl_offset, UINT64 bytes)
{
    if (!loc->SegmentId) return mdl_contains(loc->pMdl, mdl_offset, bytes);
    if (loc->SegmentId > mem->count) return false;
    const DxgkLegacySegment *seg = &mem->segments[loc->SegmentId - 1];
    if (loc->SegmentAddress < seg->gpu_base) return false;
    UINT64 start = loc->SegmentAddress - seg->gpu_base;
    return start <= seg->size && offset <= seg->size - start && bytes <= seg->size - start - offset;
}

static bool aperture_contains(const DxgkLegacyMemory *mem, UINT32 id, UINT64 first, UINT64 count)
{
    if (!id || id > mem->count || !count) return false;
    const DxgkLegacySegment *seg = &mem->segments[id - 1];
    UINT64 pages = seg->size / PAGE_SIZE;
    return (seg->flags & DXGK_SEGMENT_APERTURE) && first <= pages && count <= pages - first;
}

static bool valid_operation(const DxgkLegacyMemory *mem, const DXGKARG_BUILDPAGINGBUFFER *op)
{
    switch (op->Operation) {
    case DXGK_OPERATION_TRANSFER: {
        const DXGK_BUILDPAGINGBUFFER_TRANSFER *p = &op->Transfer;
        UINT64 bytes = p->TransferSize;
        return p->hAllocation && bytes && !(bytes & (PAGE_SIZE - 1)) &&
               !(p->TransferOffset & (PAGE_SIZE - 1)) && (p->Source.SegmentId || p->Destination.SegmentId) &&
               transfer_location(mem, &p->Source, p->TransferOffset, p->MdlOffset, bytes) &&
               transfer_location(mem, &p->Destination, p->TransferOffset, p->MdlOffset, bytes);
    }
    case DXGK_OPERATION_FILL: {
        const DXGK_BUILDPAGINGBUFFER_FILL *p = &op->Fill;
        UINT32 id = p->Destination.SegmentId;
        if (!p->hAllocation || !id || id > mem->count || !p->FillSize || (p->FillSize & 3))
            return false;
        const DxgkLegacySegment *seg = &mem->segments[id - 1];
        UINT64 addr = p->Destination.SegmentAddress;
        if (addr < seg->gpu_base || (addr & 3)) return false;
        UINT64 offset = addr - seg->gpu_base;
        return offset <= seg->size && p->FillSize <= seg->size - offset;
    }
    case DXGK_OPERATION_MAP_APERTURE: {
        const DXGK_BUILDPAGINGBUFFER_MAPAPERTURE *p = &op->MapApertureSegment;
        return !op->MultipassOffset && aperture_contains(mem, p->SegmentId, p->OffsetInPages, p->NumberOfPages) &&
               mdl_contains(p->pMdl, p->MdlOffset, p->NumberOfPages * PAGE_SIZE);
    }
    case DXGK_OPERATION_UNMAP_APERTURE: {
        const DXGK_BUILDPAGINGBUFFER_UNMAPAPERTURE *p = &op->UnmapApertureSegment;
        return !op->MultipassOffset && p->DummyPage && !(p->DummyPage & (PAGE_SIZE - 1)) &&
               aperture_contains(mem, p->SegmentId, p->OffsetInPages, p->NumberOfPages);
    }
    default:
        return false;
    }
}

static bool cursor_within(const void *start, UINT32 size, const void *end, UINT32 remaining)
{
    const uintptr_t base = (uintptr_t)start, cursor = (uintptr_t)end;
    return cursor >= base && cursor - base <= size && remaining <= size;
}

static bool paging_window(const void *cursor, UINT32 remaining, UINT32 capacity)
{
    uintptr_t address = (uintptr_t)cursor;
    return remaining <= capacity && (!capacity || address > capacity - remaining) &&
           address <= UINTPTR_MAX - remaining;
}

NT_STATUS DxgkBuildLegacyPaging(const DxgkLegacyMemory *mem, DxgkBuildPagingDdi build, void *ctx,
                               const DXGKARG_BUILDPAGINGBUFFER *op, UINT32 *written, UINT32 *priv_written, UINT32 *next)
{
    *written = *priv_written = 0;
    *next = op->MultipassOffset;
    if (!build || !mem->paging_size) return NT_STATUS_NOT_SUPPORTED;
    if (!paging_window(op->pDmaBuffer, op->DmaSize, mem->paging_size) ||
        !paging_window(op->pDmaBufferPrivateData, op->DmaBufferPrivateDataSize, mem->paging_private_size) ||
        !valid_operation(mem, op))
        return NT_STATUS_INVALID_PARAMETER;
    UINT32 used = mem->paging_size - op->DmaSize;
    uintptr_t dma_base = (uintptr_t)op->pDmaBuffer - used;
    if (!dma_base || (dma_base & (PAGE_SIZE - 1)))
        return NT_STATUS_INVALID_PARAMETER;

    DXGKARG_BUILDPAGINGBUFFER call = *op;
    NT_STATUS st = build(ctx, &call);
    if (!NT_SUCCESS_(st) && st != DXGK_STATUS_PAGING_BUFFER_FULL) return st;
    if (!cursor_within(op->pDmaBuffer, op->DmaSize, call.pDmaBuffer, call.DmaSize) ||
        !cursor_within(op->pDmaBufferPrivateData, op->DmaBufferPrivateDataSize,
                       call.pDmaBufferPrivateData, call.DmaBufferPrivateDataSize))
        return NT_STATUS_INVALID_PARAMETER;
    UINT32 bytes = (UINT32)((uintptr_t)call.pDmaBuffer - (uintptr_t)op->pDmaBuffer);
    bool packed = used || op->DmaBufferPrivateDataSize < mem->paging_private_size;
    if (st == DXGK_STATUS_PAGING_BUFFER_FULL && !packed &&
        (op->Operation != DXGK_OPERATION_TRANSFER || !bytes || call.MultipassOffset == op->MultipassOffset))
        return NT_STATUS_INVALID_PARAMETER;
    *written = bytes;
    *priv_written = (UINT32)((uintptr_t)call.pDmaBufferPrivateData - (uintptr_t)op->pDmaBufferPrivateData);
    *next = call.MultipassOffset;
    return st;
}
