#include <assert.h>
#include "../../kernel/nt/dxgkpaging.h"

typedef struct {
    UINT32 calls, dma_bytes, private_bytes, next;
    NT_STATUS status;
} PagingReply;

static NT_STATUS NT_API build_paging(void *context, DXGKARG_BUILDPAGINGBUFFER *args)
{
    PagingReply *reply = context;
    reply->calls++;
    args->pDmaBuffer = (UINT8 *)args->pDmaBuffer + reply->dma_bytes;
    args->pDmaBufferPrivateData = (UINT8 *)args->pDmaBufferPrivateData + reply->private_bytes;
    args->MultipassOffset = reply->next;
    return reply->status;
}

int main(void)
{
    static _Alignas(PAGE_SIZE) UINT8 dma[PAGE_SIZE + 1];
    static UINT8 private_data[65];
    DxgkLegacyMemory mem = {
        .count = 1,
        .paging_size = PAGE_SIZE,
        .paging_private_size = 64,
        .segments = { { .size = 2 * PAGE_SIZE, .gpu_base = 0x10000 } },
    };
    DXGKARG_BUILDPAGINGBUFFER op = {
        .pDmaBuffer = dma,
        .DmaSize = mem.paging_size,
        .pDmaBufferPrivateData = private_data,
        .DmaBufferPrivateDataSize = mem.paging_private_size,
        .Operation = DXGK_OPERATION_TRANSFER,
        .Transfer = {
            .hAllocation = dma,
            .TransferSize = PAGE_SIZE,
            .Source = { .SegmentId = 1, .SegmentAddress = 0x10000 },
            .Destination = { .SegmentId = 1, .SegmentAddress = 0x11000 },
        },
    };
    UINT32 written, private_written, next;
    PagingReply reply = { .dma_bytes = 12, .private_bytes = 4 };
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &op, &written, &private_written, &next) == 0);
    assert(written == 12 && private_written == 4 && next == 0);

    DXGKARG_BUILDPAGINGBUFFER packed = op;
    packed.pDmaBuffer = dma + written;
    packed.DmaSize -= written;
    packed.pDmaBufferPrivateData = private_data + private_written;
    packed.DmaBufferPrivateDataSize -= private_written;
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &packed, &written, &private_written, &next) == 0);
    assert(written == 12 && private_written == 4 && next == 0);

    reply = (PagingReply){ .status = DXGK_STATUS_PAGING_BUFFER_FULL };
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &packed, &written, &private_written, &next) ==
           DXGK_STATUS_PAGING_BUFFER_FULL);
    assert(written == 0 && private_written == 0 && next == 0);
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &op, &written, &private_written, &next) ==
           NT_STATUS_INVALID_PARAMETER);

    reply = (PagingReply){ .status = DXGK_STATUS_PAGING_BUFFER_FULL, .dma_bytes = 16, .next = 1 };
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &op, &written, &private_written, &next) ==
           DXGK_STATUS_PAGING_BUFFER_FULL);
    assert(written == 16 && private_written == 0 && next == 1);

    reply = (PagingReply){ .dma_bytes = packed.DmaSize + 1 };
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &packed, &written, &private_written, &next) ==
           NT_STATUS_INVALID_PARAMETER);
    reply = (PagingReply){ .private_bytes = packed.DmaBufferPrivateDataSize + 1 };
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &packed, &written, &private_written, &next) ==
           NT_STATUS_INVALID_PARAMETER);

    reply = (PagingReply){0};
    packed.DmaSize++;
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &packed, &written, &private_written, &next) ==
           NT_STATUS_INVALID_PARAMETER);
    op.pDmaBuffer = (void *)(UINTPTR_MAX - PAGE_SIZE + 1);
    assert(DxgkBuildLegacyPaging(&mem, build_paging, &reply, &op, &written, &private_written, &next) ==
           NT_STATUS_INVALID_PARAMETER);
    assert(reply.calls == 0);
    return 0;
}
