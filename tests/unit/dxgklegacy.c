#include <assert.h>
#include "../../kernel/nt/dxgklegacy.h"
#include "../../kernel/nt/ntapi.h"

/* The placement tests start with validated segments and never decode resources. */
NT_API UINT64 nt_RtlCmDecodeMemIoResource(const NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r, UINT64 *start)
{
    (void)r;
    (void)start;
    assert(false);
    return 0;
}

bool pmm_boot_reserved_span(UINT64 base, UINT64 bytes)
{
    (void)base;
    (void)bytes;
    assert(false);
    return false;
}

int main(void)
{
    const UINT64 base = 0x100000;
    const UINT32 from_end = 1u << 6;
    const UINT32 top_down = 1u << 5;
    DxgkLegacyMemory mem = {
        .count = 4,
        .segments = {
            {.size = 0x10000, .commit_limit = 0x10000, .cpu_base = base},
            {.size = 0x10000, .commit_limit = 0x10000},
            {.size = 0x10000, .commit_limit = 0x1000, .cpu_base = 0x300000},
            {.size = 0x10000, .commit_limit = 0x10000, .cpu_base = 0x400000},
        },
        .post_base = base,
        .post_size = 0x2000,
        .post_alias = base + 0xe000,
    };
    DxgkLegacyRange low = {0}, high = {0}, gap = {0};
    assert(DxgkLegacyReserveVisibleEx(&mem, 1, 1, 0x2000, 0x2000, from_end, false, &low));
    assert(low.offset == 0x2000 && low.size == 0x2000 && low.cpu_phys == base + 0x2000);
    assert(DxgkLegacyReserveVisibleEx(&mem, 1, 1 | top_down, 0x2000, 0x4000, 0, false, &high));
    assert(high.offset == 0xc000);
    assert(DxgkLegacyReserveVisibleEx(&mem, 1, 0, 0x2000, 0x2000, from_end, false, &gap));
    assert(gap.offset == 0xa000);
    assert(!DxgkLegacyReserveVisibleEx(&mem, 1, 1, 0x2000, 0x2000, 0, false, &low));
    DxgkLegacyRelease(&mem, &low);
    DxgkLegacyRelease(&mem, &high);
    DxgkLegacyRelease(&mem, &gap);

    assert(DxgkLegacyReserveVisibleEx(&mem, 1, 0, 0x2000, 0x2000, from_end, true, &high));
    assert(high.offset == 0xe000);
    DxgkLegacyRelease(&mem, &high);
    mem.post_alias = 0;
    mem.post_base -= 0x1000;
    mem.post_size = 0x11000;
    assert(!DxgkLegacyReserveVisibleEx(&mem, 1, 1 | top_down, 0x1000, 0, 0, false, &high));
    assert(!high.segment && !mem.ranges);

    mem.post_size = 0;
    const UINT32 preferences = 3u | (2u << 6) | ((4u | top_down) << 24);
    assert(DxgkLegacyReserveVisibleEx(&mem, 0xf, preferences, 0x2000, 0, 0, false, &high));
    assert(high.segment == 4 && high.offset == 0xe000);
    DxgkLegacyRelease(&mem, &high);
    assert(DxgkLegacyReserveVisibleEx(&mem, 0x7, preferences, 0x2000, 0, 0, false, &low));
    assert(low.segment == 1 && low.offset == 0);
    DxgkLegacyRelease(&mem, &low);

    mem.segments[0].flags = DXGK_SEGMENT_USE_64KB_PAGES;
    mem.segments[0].size = mem.segments[0].commit_limit = 0x31000;
    assert(DxgkLegacyReserveVisibleEx(&mem, 1, 1 | top_down, 0x1001, 0, 0, false, &high));
    assert(high.offset == 0x20000 && high.size == 0x10000);
    DxgkLegacyRelease(&mem, &high);
    assert(!mem.ranges);

    /* MacBook boot record: the GOP aperture at c0010000 aliases a tiled
     * range in stolen memory with a stride of 8192 bytes. */
    mem = (DxgkLegacyMemory){
        .count = 1,
        .segments = {{.size = 0xe000000, .commit_limit = 0xe000000,
                      .cpu_base = 0xaf000000, .flags = DXGK_SEGMENT_USE_64KB_PAGES}},
        .post_base = 0xc0010000,
        .post_alias = 0xaf010000,
        .post_size = 0x628000,
    };
    assert(DxgkLegacyReserveVisibleEx(&mem, 1, 1, 0x3f0000, 0x10000, 0, false, &low));
    assert(low.offset == 0x640000 && low.cpu_phys == 0xaf640000);
    DxgkLegacyRelease(&mem, &low);

    /* NVIDIA's first protected allocation on MCP79 requires segment 2. */
    mem.count = 2;
    mem.segments[1] = mem.segments[0];
    mem.segments[0] = (DxgkLegacySegment){0};
    assert(DxgkLegacyReserveAllocation(&mem, 0x2, 0x2, 0x50000, 0x10000, 0x8,
                                       true, false, &low));
    assert(low.segment == 2 && low.offset == 0x640000 && low.size == 0x50000);
    DxgkLegacyRelease(&mem, &low);

    mem = (DxgkLegacyMemory){
        .count = 3,
        .paging_segment = 2,
        .paging_size = 0x2000,
        .segments = {
            {.size = 0x10000, .commit_limit = 0x10000, .cpu_base = base},
            {.size = 0x10000, .flags = DXGK_SEGMENT_APERTURE},
            {.size = 0x10000, .commit_limit = 0x4000, .flags = DXGK_SEGMENT_APERTURE},
        },
    };
    assert(DxgkLegacyReserveAllocation(&mem, 7, 2 | top_down, 0x2000, 0, 0, true, false, &high));
    assert(high.segment == 2 && high.offset == 0xa000 && !high.cpu_phys);
    assert(DxgkLegacyReserveAllocation(&mem, 3, 1, 0x2000, 0, 0, true, true, &low));
    assert(low.segment == 2 && low.offset == 0 && !low.cpu_phys);
    assert(!DxgkLegacyReserveAllocation(&mem, 2, 0, 0x9000, 0, 0, true, true, &gap));
    assert(!DxgkLegacyReserveAllocation(&mem, 4, 0, 0x5000, 0, 0, true, true, &gap));
    assert(!DxgkLegacyReserveAllocation(&mem, 2, 0, 0x1000, 0, 0, false, false, &gap));
    assert(DxgkLegacyReserveVisibleEx(&mem, 3, 2, 0x2000, 0, 0, false, &gap));
    assert(gap.segment == 1 && gap.cpu_phys == base);
    DxgkLegacyRelease(&mem, &gap);
    DxgkLegacyRelease(&mem, &low);
    DxgkLegacyRelease(&mem, &high);
    assert(!mem.ranges);
    return 0;
}
