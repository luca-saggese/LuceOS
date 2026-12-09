#pragma once

#include "dxgklegacy.h"
#include "dxgkdma.h"

#define DXGK_STATUS_PAGING_BUFFER_FULL ((NT_STATUS)0xC01E0001u)

typedef NT_STATUS (NT_API *DxgkBuildPagingDdi)(void *ctx, DXGKARG_BUILDPAGINGBUFFER *args);

/* Prepare one WDDM 1.x fill, transfer or aperture operation. The caller holds
 * the adapter lock and owns the paging buffers and the allocations/MDLs
 * through packet retirement. The DMA buffer base is page aligned. Each input
 * cursor points at the next free byte and its size is the remaining capacity.
 * Output sizes are the bytes added by this call, measured from cursor deltas.
 * On BUFFER_FULL, submit the accumulated packet and resume in a fresh buffer
 * with the returned multipass offset. A successful call can emit no DMA. */
NT_STATUS DxgkBuildLegacyPaging(const DxgkLegacyMemory *mem, DxgkBuildPagingDdi build, void *ctx,
                               const DXGKARG_BUILDPAGINGBUFFER *op, UINT32 *written, UINT32 *priv_written, UINT32 *next);

/* Build and queue one page-transfer or aperture operation. On successful
 * queueing the producer receives completion through dma->release. A
 * CPU-only operation completes inline and transfers no ownership. For a
 * split transfer, more is true and the next cursor is returned. */
NT_STATUS DxgkRenderSubmitPaging(UINT64 luid, const DXGKARG_BUILDPAGINGBUFFER *op,
                                const DxgkPhysicalDma *dma, UINT32 *next, bool *queued, bool *more);
