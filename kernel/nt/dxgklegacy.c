#include "dxgklegacy.h"
#include "ntapi.h"
#include "../lib/string.h"
#include "../mm/pmm.h"

NT_API UINT64 nt_RtlCmDecodeMemIoResource(const NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r, UINT64 *start);
#define CM_MEMORY_PREFETCHABLE 0x0004u
#define ALLOCATION_FROM_END_OF_SEGMENT (1u << 6)

bool DxgkLegacyResourceContains(const NT_CM_RESOURCE_LIST *resources, UINT64 phys, UINT64 bytes)
{
    if (!resources || resources->Count != 1 || !bytes) return false;
    const NT_CM_PARTIAL_RESOURCE_LIST *list = &resources->List[0].PartialResourceList;
    for (UINT32 i = 0; i < list->Count; i++) {
        const NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r = &list->PartialDescriptors[i];
        if ((r->Type != NT_CmResourceTypeMemory && r->Type != 7 /* MemoryLarge */) ||
            (r->Flags & 3) != NT_CM_RESOURCE_MEMORY_READ_WRITE)
            continue;
        UINT64 start;
        UINT64 length = nt_RtlCmDecodeMemIoResource(r, &start);
        if (phys >= start && bytes <= length && phys - start <= length - bytes)
            return true;
    }
    return false;
}

static UINT64 visible_base(const DXGK_SEGMENTDESCRIPTOR3 *d, const NT_CM_RESOURCE_LIST *resources,
                           bool firmware_uma)
{
    /* Only these placements can use the CPU-visible segment directly. */
    const UINT32 unsupported = DXGK_SEGMENT_APERTURE | DXGK_SEGMENT_AGP | DXGK_SEGMENT_BANKED |
                               DXGK_SEGMENT_POPULATED_FROM_SYSMEM | DXGK_SEGMENT_RESERVED_SYSMEM;
    const UINT64 cpu = d->CpuTranslatedAddress;
    if (!(d->Flags & DXGK_SEGMENT_CPU_VISIBLE) || (d->Flags & unsupported) ||
        !cpu || (cpu & (PAGE_SIZE - 1)) || cpu > UINT64_MAX - d->Size || !resources || resources->Count != 1)
        return 0;
    if (DxgkLegacyResourceContains(resources, cpu, d->Size)) return cpu;
    /* Apple MCP79 exposes the linear, preserved UMA segment in reserved
     * DRAM instead of describing that range in the function's PCI BARs. */
    if (firmware_uma && d->BaseAddress == 0 && (d->Flags & DXGK_SEGMENT_DIRECT_FLIP) &&
        cpu < (1ull << 32) && d->Size <= (1ull << 32) - cpu &&
        pmm_boot_reserved_span(cpu, d->Size))
        return cpu;
    return 0;
}

NT_STATUS DxgkLegacyReadMemory(DxgkLegacyMemory *mem, const DXGK_QUERYSEGMENTOUT3 *query,
                               const DXGK_SEGMENTDESCRIPTOR3 *desc, const NT_CM_RESOURCE_LIST *resources,
                               bool firmware_uma)
{
    if (mem->ranges) return NT_STATUS_INVALID_DEVICE_REQUEST;
    if (!query->NbSegment || query->NbSegment > DXGK_LEGACY_MAX_SEGMENTS ||
        query->PagingBufferSegmentId > query->NbSegment) return NT_STATUS_INVALID_PARAMETER;

    DxgkLegacyMemory found = {0};
    found.firmware_uma = firmware_uma;
    found.count = query->NbSegment;
    found.paging_segment = query->PagingBufferSegmentId;
    found.paging_size = query->PagingBufferSize;
    found.paging_private_size = query->PagingBufferPrivateDataSize;
    for (UINT32 i = 0; i < found.count; i++) {
        const DXGK_SEGMENTDESCRIPTOR3 *d = &desc[i];
        if (!d->Size || (d->Size & (PAGE_SIZE - 1)) ||
            d->BaseAddress > UINT64_MAX - d->Size || d->CommitLimit > d->Size)
            return NT_STATUS_INVALID_PARAMETER;
        UINT64 commit = (d->Flags & (DXGK_SEGMENT_APERTURE | DXGK_SEGMENT_AGP)) ? d->CommitLimit : d->Size;
        found.segments[i] = (DxgkLegacySegment){d->Size, commit, d->BaseAddress,
                                               visible_base(d, resources, firmware_uma), d->Flags};
    }
    *mem = found;
    return NT_STATUS_SUCCESS;
}

void DxgkLegacyKeepPostScanout(DxgkLegacyMemory *mem, const NT_CM_RESOURCE_LIST *resources,
                              UINT64 phys, UINT64 bytes)
{
    mem->post_base = phys;
    mem->post_size = bytes;
    if (!mem->firmware_uma || !resources || resources->Count != 1 || !bytes) return;
    const NT_CM_PARTIAL_RESOURCE_LIST *list = &resources->List[0].PartialResourceList;
    for (UINT32 i = 0; i < list->Count; i++) {
        const NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r = &list->PartialDescriptors[i];
        if ((r->Type != NT_CmResourceTypeMemory && r->Type != 7 /* MemoryLarge */) ||
            !(r->Flags & CM_MEMORY_PREFETCHABLE)) continue;
        UINT64 start;
        UINT64 length = nt_RtlCmDecodeMemIoResource(r, &start);
        if (phys < start || bytes > length || phys - start > length - bytes) continue;
        UINT64 offset = phys - start;
        for (UINT32 j = 0; j < mem->count; j++) {
            const DxgkLegacySegment *s = &mem->segments[j];
            if (s->cpu_base && s->gpu_base == 0 && (s->flags & DXGK_SEGMENT_DIRECT_FLIP) &&
                bytes <= s->size && offset <= s->size - bytes) {
                mem->post_alias = s->cpu_base + offset;
                return;
            }
        }
    }
}

static UINT64 blocked_edge(UINT64 start, UINT64 end, UINT64 base, UINT64 size, bool from_end, UINT64 edge)
{
    if (!size || base >= end || base > UINT64_MAX - size || base + size <= start) return edge;
    if (from_end) return base < edge ? base : edge;
    return base + size > edge ? base + size : edge;
}

static bool reserve_segment(DxgkLegacyMemory *mem, UINT32 id, UINT64 size, UINT64 align,
                            bool from_end, bool reuse_post_alias, bool allow_aperture,
                            bool require_aperture, DxgkLegacyRange *range)
{
    const DxgkLegacySegment *s = &mem->segments[id - 1];
    const bool aperture = (s->flags & DXGK_SEGMENT_APERTURE) != 0;
    if ((aperture && !allow_aperture) || (!aperture && require_aperture)) return false;
    UINT64 limit = s->commit_limit;
    const UINT64 base = aperture ? 0 : s->cpu_base;
    if (aperture) {
        if (s->flags & (DXGK_SEGMENT_AGP | DXGK_SEGMENT_BANKED | DXGK_SEGMENT_RESERVED_SYSMEM))
            return false;
        UINT64 end = s->size;
        if (id == mem->paging_segment) {
            const UINT64 reserved = 2ull * mem->paging_size;
            if (reserved > end) return false;
            end -= reserved;
        }
        if (!limit || limit > end) limit = end;
    } else if (!base) return false;
    if (s->flags & DXGK_SEGMENT_USE_64KB_PAGES) {
        const UINT64 granule = 0x10000;
        if (size > UINT64_MAX - (granule - 1)) return false;
        size = (size + granule - 1) & ~(granule - 1);
        if (align < granule) align = granule;
    }
    if (size > limit) return false;
    const UINT64 last_offset = limit - size;
    const UINT64 align_mask = align - 1;
    for (UINT64 offset = from_end ? last_offset & ~align_mask : 0; offset <= last_offset;) {
        const UINT64 start = base + offset;
        const UINT64 end = start + size;
        const UINT64 clear = from_end ? end : start;
        UINT64 edge = clear;
        if (!aperture) {
            edge = blocked_edge(start, end, mem->post_base, mem->post_size, from_end, edge);
            if (!reuse_post_alias && mem->post_alias)
                edge = blocked_edge(start, end, mem->post_alias, mem->post_size, from_end, edge);
        }
        for (const DxgkLegacyRange *r = mem->ranges; r; r = r->next) {
            if (aperture && !r->cpu_phys && r->segment == id)
                edge = blocked_edge(start, end, r->offset, r->size, from_end, edge);
            else if (!aperture && r->cpu_phys)
                edge = blocked_edge(start, end, r->cpu_phys, r->size, from_end, edge);
        }
        if (edge == clear) {
            *range = (DxgkLegacyRange){mem->ranges, offset, aperture ? 0 : start, size, id};
            mem->ranges = range;
            return true;
        }
        if (from_end) {
            if (edge < base || edge - base < size) break;
            offset = (edge - base - size) & ~align_mask;
        } else {
            const UINT64 next = edge - base;
            if (next > UINT64_MAX - align_mask) break;
            offset = (next + align_mask) & ~align_mask;
        }
    }
    return false;
}

static bool reserve(DxgkLegacyMemory *mem, UINT32 set, UINT32 preferred, UINT64 size,
                    UINT64 alignment, UINT32 allocation_flags, bool reuse_post_alias,
                    bool allow_aperture, bool require_aperture, DxgkLegacyRange *range)
{
    if (range->segment || !size || size > UINT64_MAX - (PAGE_SIZE - 1)) return false;
    if (alignment && (alignment & (alignment - 1))) return false;
    if (alignment < PAGE_SIZE) alignment = PAGE_SIZE;
    size = (size + PAGE_SIZE - 1) & ~(UINT64)(PAGE_SIZE - 1);
    /* Each of the five preferences packs a one-based segment ID and direction. */
    for (UINT32 shift = 0; shift < 30; shift += 6) {
        const UINT32 choice = preferred >> shift;
        const UINT32 id = choice & 31u;
        if (!id || id > mem->count) continue;
        const UINT32 bit = 1u << (id - 1);
        if (!(set & bit)) continue;
        if (reserve_segment(mem, id, size, alignment, (choice & 32u) != 0, reuse_post_alias,
                            allow_aperture, require_aperture, range))
            return true;
        /* This segment has no hole large enough in either direction. */
        set &= ~bit;
    }
    const bool from_end = (allocation_flags & ALLOCATION_FROM_END_OF_SEGMENT) != 0;
    for (UINT32 i = 0; i < mem->count; i++)
        if ((set & (1u << i)) &&
            reserve_segment(mem, i + 1, size, alignment, from_end, reuse_post_alias,
                            allow_aperture, require_aperture, range))
            return true;
    return false;
}

bool DxgkLegacyReserveVisibleEx(DxgkLegacyMemory *mem, UINT32 set, UINT32 preferred, UINT64 size,
                               UINT64 alignment, UINT32 allocation_flags, bool reuse_post_alias,
                               DxgkLegacyRange *range)
{
    return reserve(mem, set, preferred, size, alignment, allocation_flags, reuse_post_alias, false, false, range);
}

bool DxgkLegacyReserveVisible(DxgkLegacyMemory *mem, UINT32 set, UINT32 preferred, UINT64 size,
                              UINT64 alignment, DxgkLegacyRange *range)
{
    return DxgkLegacyReserveVisibleEx(mem, set, preferred, size, alignment, 0, false, range);
}

bool DxgkLegacyReserveAllocation(DxgkLegacyMemory *mem, UINT32 set, UINT32 preferred, UINT64 size,
                                 UINT64 alignment, UINT32 allocation_flags, bool allow_aperture,
                                 bool require_aperture, DxgkLegacyRange *range)
{
    return reserve(mem, set, preferred, size, alignment, allocation_flags, false,
                   allow_aperture, require_aperture, range);
}

void DxgkLegacyRelease(DxgkLegacyMemory *mem, DxgkLegacyRange *range)
{
    DxgkLegacyRange **link = &mem->ranges;
    while (*link && *link != range) link = &(*link)->next;
    if (*link == range) {
        *link = range->next;
        memset(range, 0, sizeof(*range));
    }
}
