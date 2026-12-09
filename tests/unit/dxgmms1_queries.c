/* Host harness for leaf callbacks in the pinned Windows 8.1 ABI.
 * The launcher supplies their executable RVAs in a PE virtual image.
 * Nothing calls DriverEntry or exposes host objects to these callbacks. */
#include "../../kernel/nt/wddm/dxgmms1_legacy.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    SEGMENT_COUNT, SEGMENT_TOTALS, CPU_VISIBLE, PINNED_INFO, ALLOCATION_INSTANCE,
    DMA_LENGTH, PATCH_LIST_LENGTH, PATCH_LIST, ALLOCATION_LIST, DMA_PRIVATE_DATA,
    SYSTEM_MEMORY_SIZE, DIRECT_FLIP, QUEUED_PACKET_COUNT, DXG_CONTEXT, RUN_EVENT,
    CALLBACK_COUNT,
};

int main(int argc, char **argv)
{
    if (argc != CALLBACK_COUNT + 2) return 2;
    struct stat status;
    int file = open(argv[1], O_RDONLY);
    if (file < 0 || fstat(file, &status) || status.st_size <= 0) return 2;
    size_t bytes = (size_t)status.st_size;
    uint8_t *image = mmap(NULL, bytes, PROT_READ | PROT_EXEC, MAP_PRIVATE, file, 0);
    close(file);
    if (image == MAP_FAILED) return 2;

    void *entries[CALLBACK_COUNT];
    for (unsigned i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        char *end;
        unsigned long offset = strtoul(argv[i + 2], &end, 0);
        if (*end || !offset || offset >= bytes) return 2;
        entries[i] = image + offset;
    }

    Dxgmms1SegmentCount count = (Dxgmms1SegmentCount)entries[SEGMENT_COUNT];
    Dxgmms1SegmentTotals totals = (Dxgmms1SegmentTotals)entries[SEGMENT_TOTALS];
    Dxgmms1IsCpuVisible cpu_visible = (Dxgmms1IsCpuVisible)entries[CPU_VISIBLE];
    Dxgmms1PinnedInfo pinned_info = (Dxgmms1PinnedInfo)entries[PINNED_INFO];
    Dxgmms1AllocationInstance instance = (Dxgmms1AllocationInstance)entries[ALLOCATION_INSTANCE];
    Dxgmms1DmaLength dma_length = (Dxgmms1DmaLength)entries[DMA_LENGTH];
    Dxgmms1DmaLength patch_length = (Dxgmms1DmaLength)entries[PATCH_LIST_LENGTH];
    Dxgmms1DmaData patch_list = (Dxgmms1DmaData)entries[PATCH_LIST];
    Dxgmms1DmaData allocation_list = (Dxgmms1DmaData)entries[ALLOCATION_LIST];
    Dxgmms1DmaData private_data = (Dxgmms1DmaData)entries[DMA_PRIVATE_DATA];
    Dxgmms1BackingSize backing_size = (Dxgmms1BackingSize)entries[SYSTEM_MEMORY_SIZE];
    Dxgmms1DirectFlip direct_flip = (Dxgmms1DirectFlip)entries[DIRECT_FLIP];
    Dxgmms1PacketCount packet_count = (Dxgmms1PacketCount)entries[QUEUED_PACKET_COUNT];
    Dxgmms1GetContext get_context = (Dxgmms1GetContext)entries[DXG_CONTEXT];
    Dxgmms1GetRunEvent get_run_event = (Dxgmms1GetRunEvent)entries[RUN_EVENT];
    const Dxgmms1VidMmSegment backing[] = {
        {.size = 600, .commit_limit = 512},
        {.size = 128, .commit_limit = 256, .flags = DXGMMS1_SEGMENT_SYSTEM_MEMORY},
        {.size = 256, .commit_limit = 128, .flags = DXGMMS1_SEGMENT_APERTURE},
        {.size = 256, .commit_limit = 200, .flags = DXGMMS1_SEGMENT_APERTURE | DXGMMS1_SEGMENT_SYSTEM_MEMORY},
        {.size = 4096, .commit_limit = 0},
    };
    const Dxgmms1VidMmSegment *pointers[] = {&backing[0], &backing[1], &backing[2], &backing[3], &backing[4]};
    const uint64_t limits[] = {0, 130, 328, 1024};
    Dxgmms1VidMm memory = {.segments = pointers};
    for (unsigned n = 0; n <= 5; n++) {
        memory.segment_count = n;
        memory.direct_flip = n & 1;
        for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
            uint64_t dedicated = UINT64_MAX, system = UINT64_MAX, aperture = UINT64_MAX;
            memory.aperture_limit = limits[i];
            totals(&memory, &dedicated, &system, &aperture);
            uint64_t expected_aperture = n < 3 ? 0 : n == 3 ? 128 : 328;
            if (expected_aperture > limits[i]) expected_aperture = limits[i];
            if (count(&memory) != n || direct_flip(&memory) != (n & 1) ||
                dedicated != (n ? 512 : 0) || system != (n >= 2 ? 128 : 0) || aperture != expected_aperture)
                return 1;
            printf("%u %u %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                   count(&memory), direct_flip(&memory), dedicated, system, aperture);
        }
    }

    DxgkLegacyMemory legacy = {
        .count = 2,
        .segments = {
            {.size = 0x10000, .commit_limit = 0x10000},
            {.size = 0x10000, .commit_limit = 0x10000, .cpu_base = 0x200000, .gpu_base = 0x900000},
        },
        .post_base = 0x200000, .post_size = 0x3000,
    };
    DxgkLegacyRange range = {0}, copy;
    Dxgmms1LegacyPinnedView view;
    if (!DxgkLegacyReserveVisibleEx(&legacy, 2, 2, 0x2000, 0x1000, 0, false, &range)) return 1;
    copy = range;
    if (Dxgmms1ProjectPinnedLegacyRange(&view, &legacy, &copy) ||
        !Dxgmms1ProjectPinnedLegacyRange(&view, &legacy, &range)) return 1;
    const Dxgmms1VidMmAllocation *allocation = &view.pinned.allocation;
    uint32_t segment = UINT32_MAX;
    uint64_t address = UINT64_MAX;
    pinned_info(&memory, &allocation, &segment, &address);
    if (!cpu_visible(&memory, &allocation) || segment != 2 || address != 0x903000) return 1;
    view.allocation_flags = DXGMMS1_ALLOCATION_PINNED_PRIMARY;
    view.pinned.pin_count = 0;
    pinned_info(&memory, &allocation, &segment, &address);
    if (cpu_visible(&memory, &allocation) || segment != 2 || address != 0x903000) return 1;
    const Dxgmms1VidMmBacking sysmem = {.size = UINT64_C(0x123456789ab)};
    const Dxgmms1VidMmBacking *attached = &sysmem;
    view.pinned.backing = &attached;
    view.pinned.instance_flags = 0xfedcba9a;
    if (instance(&memory, &allocation) != 0x1a || backing_size(&memory, &allocation) != sysmem.size) return 1;
    printf("VidMm allocation instance %u, backing size %" PRIu64 "\n",
           instance(&memory, &allocation), backing_size(&memory, &allocation));
    DxgkLegacyRelease(&legacy, &range);
    if (Dxgmms1ProjectPinnedLegacyRange(&view, &legacy, &range)) return 1;
    printf("VidMm pinned legacy allocation %u at %" PRIx64 "\n", segment, address);

    uint8_t bytes_dma[256] = {0}, bytes_private[16] = {0};
    DXGK_ALLOCATIONLIST allocations[2] = {0};
    D3DDDI_PATCHLOCATIONLIST patches[4] = {0};
    DXGKARG_PATCH patch = {
        .pDmaBuffer = bytes_dma, .DmaBufferSize = sizeof(bytes_dma),
        .DmaBufferSubmissionStartOffset = 16, .DmaBufferSubmissionEndOffset = 64,
        .pAllocationList = allocations, .AllocationListSize = 2,
        .pPatchLocationList = patches, .PatchLocationListSize = 4,
        .PatchLocationListSubmissionStart = 1, .PatchLocationListSubmissionLength = 2,
        .pDmaBufferPrivateData = bytes_private, .DmaBufferPrivateDataSize = sizeof(bytes_private),
    };
    Dxgmms1VidMmDmaBuffer dma;
    if (!Dxgmms1ProjectLegacyDmaPatch(&dma, &patch) ||
        dma_length(&dma) != sizeof(bytes_dma) || patch_length(&dma) != 4 ||
        patch_list(&dma) != patches || allocation_list(&dma) != allocations || private_data(&dma) != bytes_private)
        return 1;
    patch.PatchLocationListSubmissionLength = 4;
    if (Dxgmms1ProjectLegacyDmaPatch(&dma, &patch)) return 1;
    printf("VidMm DMA patch view: %u bytes, %u locations\n", dma_length(&dma), patch_length(&dma));

    Dxgmms1VidSchContext context = {.dxg_context = &memory, .queued_packet_count = UINT32_MAX};
    if (get_context(NULL) || get_context(&context) != &memory || packet_count(&context) != UINT32_MAX)
        return 1;
    context.context_kind = 1;
    context.queued_packet_count = 0;
    if (get_context(&context) || packet_count(&context)) return 1;
    Dxgmms1VidSchAdapter adapter = {0};
    if (get_run_event(&adapter) != adapter.run_event_storage) return 1;
    puts("VidSch context, absent context and packet count verified");
    munmap(image, bytes);
    return 0;
}
