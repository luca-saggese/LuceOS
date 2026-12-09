#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define DXGMMS1_CALL
#else
#define DXGMMS1_CALL __attribute__((ms_abi))
#endif

/* Windows 8.1 x64 dxgmms1.sys 6.3.9600.17041 exports these v1
 * tables as data. Each opaque slot is one native pointer. */
enum {
    DXGMMS1_ABI_VERSION = 1,
    DXGMMS1_VIDMM_SIZE = 0x2f0,
    DXGMMS1_VIDSCH_SIZE = 0x2e8,
    DXGMMS1_VIDMM_COUNT_SLOT = 0x40,
    DXGMMS1_VIDMM_TOTAL_SLOT = 0x48,
    DXGMMS1_VIDMM_CPU_VISIBLE_SLOT = 0xb8,
    DXGMMS1_VIDMM_PINNED_INFO_SLOT = 0xd0,
    DXGMMS1_VIDMM_INSTANCE_SLOT = 0x100,
    DXGMMS1_VIDMM_DMA_LENGTH_SLOT = 0x200,
    DXGMMS1_VIDMM_PATCH_LENGTH_SLOT = 0x208,
    DXGMMS1_VIDMM_PATCH_LIST_SLOT = 0x210,
    DXGMMS1_VIDMM_ALLOCATION_LIST_SLOT = 0x218,
    DXGMMS1_VIDMM_DMA_PRIVATE_DATA_SLOT = 0x220,
    DXGMMS1_VIDMM_SYSTEM_MEMORY_SIZE_SLOT = 0x270,
    DXGMMS1_VIDMM_DIRECT_FLIP_SLOT = 0x2b0,
    DXGMMS1_VIDSCH_QUEUE_COUNT_SLOT = 0x148,
    DXGMMS1_VIDSCH_CONTEXT_SLOT = 0x150,
    DXGMMS1_VIDSCH_RUN_EVENT_SLOT = 0x2d0,
};

typedef struct Dxgmms1VidMm Dxgmms1VidMm;
typedef struct Dxgmms1VidMmAllocation Dxgmms1VidMmAllocation;
typedef struct Dxgmms1VidMmDmaBuffer Dxgmms1VidMmDmaBuffer;
typedef struct Dxgmms1VidSchAdapter Dxgmms1VidSchAdapter;
typedef struct Dxgmms1VidSchContext Dxgmms1VidSchContext;
typedef const Dxgmms1VidMmAllocation *const *Dxgmms1AllocationHandle;
typedef uint32_t (DXGMMS1_CALL *Dxgmms1SegmentCount)(const Dxgmms1VidMm *);
typedef void (DXGMMS1_CALL *Dxgmms1SegmentTotals)(const Dxgmms1VidMm *, uint64_t *, uint64_t *, uint64_t *);
typedef uint8_t (DXGMMS1_CALL *Dxgmms1IsCpuVisible)(const Dxgmms1VidMm *, Dxgmms1AllocationHandle);
typedef void (DXGMMS1_CALL *Dxgmms1PinnedInfo)(const Dxgmms1VidMm *, Dxgmms1AllocationHandle, uint32_t *, uint64_t *);
typedef uint32_t (DXGMMS1_CALL *Dxgmms1AllocationInstance)(const Dxgmms1VidMm *, Dxgmms1AllocationHandle);
typedef uint64_t (DXGMMS1_CALL *Dxgmms1BackingSize)(const Dxgmms1VidMm *, Dxgmms1AllocationHandle);
typedef uint32_t (DXGMMS1_CALL *Dxgmms1DmaLength)(const Dxgmms1VidMmDmaBuffer *);
typedef const void *(DXGMMS1_CALL *Dxgmms1DmaData)(const Dxgmms1VidMmDmaBuffer *);
typedef uint8_t (DXGMMS1_CALL *Dxgmms1DirectFlip)(const Dxgmms1VidMm *);
typedef uint32_t (DXGMMS1_CALL *Dxgmms1PacketCount)(const Dxgmms1VidSchContext *);
typedef void *(DXGMMS1_CALL *Dxgmms1GetContext)(const Dxgmms1VidSchContext *);
typedef void *(DXGMMS1_CALL *Dxgmms1GetRunEvent)(Dxgmms1VidSchAdapter *);

typedef struct {
    uint32_t size, version;
    void *unimplemented_before_count[7];
    Dxgmms1SegmentCount segment_count;
    Dxgmms1SegmentTotals segment_totals;
    void *unimplemented_before_cpu_visible[13];
    Dxgmms1IsCpuVisible is_cpu_visible;
    void *unimplemented_before_pinned_info[2];
    Dxgmms1PinnedInfo pinned_info;
    void *unimplemented_before_instance[5];
    Dxgmms1AllocationInstance allocation_instance;
    void *unimplemented_before_dma[31];
    Dxgmms1DmaLength dma_length;
    Dxgmms1DmaLength patch_list_length;
    Dxgmms1DmaData patch_list;
    Dxgmms1DmaData allocation_list;
    Dxgmms1DmaData dma_private_data;
    void *unimplemented_before_backing_size[9];
    Dxgmms1BackingSize system_memory_size;
    void *unimplemented_before_direct_flip[7];
    Dxgmms1DirectFlip direct_flip;
    void *unimplemented_tail[7];
} Dxgmms1VidMmInterface;

typedef struct {
    uint32_t size, version;
    void *unimplemented_before_queue_count[40];
    Dxgmms1PacketCount queued_packet_count;
    Dxgmms1GetContext dxg_context;
    void *unimplemented_before_run_event[47];
    Dxgmms1GetRunEvent run_event;
    void *unimplemented_tail[2];
} Dxgmms1VidSchInterface;

_Static_assert(sizeof(Dxgmms1VidMmInterface) == DXGMMS1_VIDMM_SIZE, "VidMm v1 table size");
_Static_assert(sizeof(Dxgmms1VidSchInterface) == DXGMMS1_VIDSCH_SIZE, "VidSch v1 table size");
_Static_assert(offsetof(Dxgmms1VidMmInterface, segment_count) == DXGMMS1_VIDMM_COUNT_SLOT, "VidMm count slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, segment_totals) == DXGMMS1_VIDMM_TOTAL_SLOT, "VidMm total slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, is_cpu_visible) == DXGMMS1_VIDMM_CPU_VISIBLE_SLOT,
               "VidMm CPU visibility slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, pinned_info) == DXGMMS1_VIDMM_PINNED_INFO_SLOT,
               "VidMm pinned info slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, allocation_instance) == DXGMMS1_VIDMM_INSTANCE_SLOT,
               "VidMm allocation instance slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, dma_length) == DXGMMS1_VIDMM_DMA_LENGTH_SLOT, "VidMm DMA length slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, patch_list_length) == DXGMMS1_VIDMM_PATCH_LENGTH_SLOT,
               "VidMm patch length slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, patch_list) == DXGMMS1_VIDMM_PATCH_LIST_SLOT, "VidMm patch list slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, allocation_list) == DXGMMS1_VIDMM_ALLOCATION_LIST_SLOT,
               "VidMm allocation list slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, dma_private_data) == DXGMMS1_VIDMM_DMA_PRIVATE_DATA_SLOT,
               "VidMm DMA private data slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, system_memory_size) == DXGMMS1_VIDMM_SYSTEM_MEMORY_SIZE_SLOT,
               "VidMm system memory size slot");
_Static_assert(offsetof(Dxgmms1VidMmInterface, direct_flip) == DXGMMS1_VIDMM_DIRECT_FLIP_SLOT, "VidMm flip slot");
_Static_assert(offsetof(Dxgmms1VidSchInterface, queued_packet_count) == DXGMMS1_VIDSCH_QUEUE_COUNT_SLOT,
               "VidSch packet-count slot");
_Static_assert(offsetof(Dxgmms1VidSchInterface, dxg_context) == DXGMMS1_VIDSCH_CONTEXT_SLOT, "VidSch context slot");
_Static_assert(offsetof(Dxgmms1VidSchInterface, run_event) == DXGMMS1_VIDSCH_RUN_EVENT_SLOT, "VidSch run event slot");
