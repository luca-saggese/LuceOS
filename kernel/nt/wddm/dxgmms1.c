#include "dxgmms1_query.h"

static uint32_t DXGMMS1_CALL segment_count(const Dxgmms1VidMm *memory)
{
    return memory->segment_count;
}

static void DXGMMS1_CALL segment_totals(const Dxgmms1VidMm *memory, uint64_t *dedicated,
                                        uint64_t *system, uint64_t *aperture)
{
    *dedicated = *system = *aperture = 0;
    for (uint32_t i = 0; i < memory->segment_count; i++) {
        const Dxgmms1VidMmSegment *segment = memory->segments[i];
        uint64_t size = segment->size < segment->commit_limit ? segment->size : segment->commit_limit;
        if (segment->flags & DXGMMS1_SEGMENT_APERTURE) *aperture += size;
        else if (segment->flags & DXGMMS1_SEGMENT_SYSTEM_MEMORY) *system += size;
        else *dedicated += size;
    }
    if (*aperture > memory->aperture_limit) *aperture = memory->aperture_limit;
}

static uint8_t DXGMMS1_CALL direct_flip(const Dxgmms1VidMm *memory)
{
    return memory->direct_flip;
}

static uint8_t DXGMMS1_CALL is_cpu_visible(const Dxgmms1VidMm *memory, Dxgmms1AllocationHandle handle)
{
    (void)memory;
    return (*(*handle)->flags & DXGMMS1_ALLOCATION_CPU_VISIBLE) != 0;
}

static const Dxgmms1VidMmPinnedAllocation *allocation_record(Dxgmms1AllocationHandle handle)
{
    return (const void *)((uintptr_t)*handle - offsetof(Dxgmms1VidMmPinnedAllocation, allocation));
}

static void DXGMMS1_CALL pinned_info(const Dxgmms1VidMm *memory, Dxgmms1AllocationHandle handle,
                                    uint32_t *segment, uint64_t *address)
{
    (void)memory;
    const Dxgmms1VidMmPinnedAllocation *pinned = allocation_record(handle);
    if (!pinned->pin_count && !(*pinned->allocation.flags & DXGMMS1_ALLOCATION_PINNED_PRIMARY)) {
        *segment = 0;
        *address = 0;
        return;
    }
    *segment = pinned->segment->index + 1;
    *address = pinned->segment->gpu_base + pinned->segment_offset;
}

static uint32_t DXGMMS1_CALL allocation_instance(const Dxgmms1VidMm *memory, Dxgmms1AllocationHandle handle)
{
    (void)memory;
    return allocation_record(handle)->instance_flags & 0x3f;
}

static uint64_t DXGMMS1_CALL system_memory_size(const Dxgmms1VidMm *memory, Dxgmms1AllocationHandle handle)
{
    (void)memory;
    const Dxgmms1VidMmBacking *const *backing = allocation_record(handle)->backing;
    return backing && *backing ? (*backing)->size : 0;
}

static uint32_t DXGMMS1_CALL dma_length(const Dxgmms1VidMmDmaBuffer *buffer)
{
    return buffer->length;
}

static uint32_t DXGMMS1_CALL patch_list_length(const Dxgmms1VidMmDmaBuffer *buffer)
{
    return buffer->patch_list_length;
}

static const void *DXGMMS1_CALL patch_list(const Dxgmms1VidMmDmaBuffer *buffer)
{
    return buffer->patch_list;
}

static const void *DXGMMS1_CALL allocation_list(const Dxgmms1VidMmDmaBuffer *buffer)
{
    return buffer->allocation_list;
}

static const void *DXGMMS1_CALL dma_private_data(const Dxgmms1VidMmDmaBuffer *buffer)
{
    return buffer->private_data;
}

static uint32_t DXGMMS1_CALL queued_packet_count(const Dxgmms1VidSchContext *context)
{
    return context->queued_packet_count;
}

static void *DXGMMS1_CALL dxg_context(const Dxgmms1VidSchContext *context)
{
    return context && !context->context_kind ? context->dxg_context : NULL;
}

static void *DXGMMS1_CALL run_event(Dxgmms1VidSchAdapter *adapter)
{
    return adapter->run_event_storage;
}

const Dxgmms1VidMmInterface VidMmInterface = {
    .size = sizeof(VidMmInterface), .version = DXGMMS1_ABI_VERSION,
    .segment_count = segment_count, .segment_totals = segment_totals,
    .is_cpu_visible = is_cpu_visible, .pinned_info = pinned_info, .allocation_instance = allocation_instance,
    .dma_length = dma_length, .patch_list_length = patch_list_length, .patch_list = patch_list,
    .allocation_list = allocation_list, .dma_private_data = dma_private_data, .system_memory_size = system_memory_size,
    .direct_flip = direct_flip,
};

const Dxgmms1VidSchInterface VidSchInterface = {
    .size = sizeof(VidSchInterface), .version = DXGMMS1_ABI_VERSION,
    .queued_packet_count = queued_packet_count, .dxg_context = dxg_context, .run_event = run_event,
};

/* The query tables are ready for a consumer that checks which entries
 * are present. Full driver initialization needs the ownership/lifetime
 * contract of the original provider and fails closed until implemented. */
int32_t DXGMMS1_CALL DriverEntry(void *driver, void *registry)
{
    (void)driver;
    (void)registry;
    return (int32_t)0xc00000bb;
}
