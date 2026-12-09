#pragma once

#include "dxgmms1_abi.h"

/* Private fields consumed by the implemented read-only entries. The
 * padding is deliberately opaque. It does not describe the rest of the
 * Windows objects or make them suitable for mutating callbacks. */
enum {
    DXGMMS1_SEGMENT_APERTURE = 0x01,
    DXGMMS1_SEGMENT_SYSTEM_MEMORY = 0x40,
    DXGMMS1_ALLOCATION_CPU_VISIBLE = 0x01,
    DXGMMS1_ALLOCATION_PINNED_PRIMARY = 0x40000000,
};

typedef struct {
    uint8_t opaque0[0x10];
    uint32_t index, padding;
    uint64_t gpu_base;
    uint8_t opaque1[8];
    uint64_t size;
    uint32_t flags;
    uint8_t opaque2[0xc8 - 0x34];
    uint64_t commit_limit;
} Dxgmms1VidMmSegment;

struct Dxgmms1VidMmAllocation {
    uint8_t opaque[0x68];
    const uint32_t *flags;
};

typedef struct {
    uint8_t opaque0[8];
    uint64_t size;
} Dxgmms1VidMmBacking;

typedef struct {
    uint8_t opaque0[0x80];
    const Dxgmms1VidMmSegment *segment;
    uint64_t segment_offset;
    uint8_t opaque1[0x0c];
    uint32_t pin_count;
    uint8_t opaque2[0x138 - 0xa0];
    const Dxgmms1VidMmBacking *const *backing;
    uint8_t opaque3[0x164 - 0x140];
    uint32_t instance_flags;
    uint8_t opaque4[0x188 - 0x168];
    Dxgmms1VidMmAllocation allocation;
} Dxgmms1VidMmPinnedAllocation;

struct Dxgmms1VidMmDmaBuffer {
    uint8_t opaque0[0x30];
    uint32_t length;
    uint8_t opaque1[8];
    uint32_t patch_list_length;
    uint8_t opaque2[0x70 - 0x40];
    const void *allocation_list, *patch_list, *private_data;
};

struct Dxgmms1VidMm {
    uint8_t opaque0[0xc38];
    uint32_t segment_count;
    uint32_t padding;
    const Dxgmms1VidMmSegment *const *segments;
    uint8_t opaque1[0x1910 - 0xc48];
    uint64_t aperture_limit;
    uint8_t opaque2[0x1b79 - 0x1918];
    uint8_t direct_flip;
};

struct Dxgmms1VidSchContext {
    uint8_t opaque0[0x38];
    void *dxg_context;
    uint8_t opaque1[0x2f0 - 0x40];
    uint32_t queued_packet_count;
    uint8_t opaque2[0x338 - 0x2f4];
    uint32_t context_kind;
};

struct Dxgmms1VidSchAdapter {
    uint8_t opaque0[0x508];
    uint64_t run_event_storage[3];
};

_Static_assert(offsetof(Dxgmms1VidMmSegment, commit_limit) == 0xc8, "VidMm segment commit limit");
_Static_assert(offsetof(Dxgmms1VidMmPinnedAllocation, allocation) == 0x188, "VidMm allocation view");
_Static_assert(offsetof(Dxgmms1VidMmPinnedAllocation, allocation.flags) == 0x1f0, "VidMm flags pointer");
_Static_assert(offsetof(Dxgmms1VidMmPinnedAllocation, backing) == 0x138, "VidMm backing pointer");
_Static_assert(offsetof(Dxgmms1VidMmPinnedAllocation, instance_flags) == 0x164, "VidMm allocation instance");
_Static_assert(offsetof(Dxgmms1VidMmDmaBuffer, length) == 0x30, "VidMm DMA length");
_Static_assert(offsetof(Dxgmms1VidMmDmaBuffer, patch_list_length) == 0x3c, "VidMm patch list length");
_Static_assert(offsetof(Dxgmms1VidMmDmaBuffer, allocation_list) == 0x70, "VidMm DMA allocation list");
_Static_assert(offsetof(Dxgmms1VidMm, segments) == 0xc40, "VidMm segment table");
_Static_assert(offsetof(Dxgmms1VidMm, direct_flip) == 0x1b79, "VidMm direct flip");
_Static_assert(offsetof(Dxgmms1VidSchContext, context_kind) == 0x338, "VidSch context kind");
_Static_assert(offsetof(Dxgmms1VidSchAdapter, run_event_storage) == 0x508, "VidSch adapter run event");
