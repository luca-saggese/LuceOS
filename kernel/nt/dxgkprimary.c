/*
 * A WDDM 1.3 shared primary in CPU-visible video memory.
 * The miniport supplies the allocation layout and owns its private handle.
 * VidMm reserves the range. The CPU can then copy compositor damage to it.
 */
#include "dxgkprimary.h"
#include "driver_trace.h"
#include "ntapi.h"
#include "../mm/vmm.h"
#include "../ke/printf.h"
#include "../lib/string.h"

#define MAX_STANDARD_PRIVATE_BYTES (64u * 1024u)
#define DXGK_ALLOCATION_RESOURCE 1u
/* Permanent system memory, cached/protected/existing backing and linked
 * adapter allocations still need a different placement path. */
#define UNSUPPORTED_PRIMARY_FLAGS (0x003eu | 0x3000u)
#define PRIMARY_CPU_VISIBLE 0x0001u
#define PRIMARY_SWIZZLED    0x0080u
#define PRIMARY_ALTERNATE_VA 0x0400u

struct DxgkLegacyPrimary {
    DxgkLegacyRange range;
    void *allocation, *resource, *pixels;
    UINT32 width, height, pitch, cpu_pitch;
    UINT64 aperture_phys, mapped_bytes;
    UINT32 swizzling_id;
    bool swizzled, alternate_va, swizzling_acquired;
};

/* MCP79's alternate CPU aperture pads each row to a power of two.
 * The DDI exposes the aperture length, while the VidPN reports the GPU
 * source stride. Accept the padded layout only when the length agrees. */
static UINT32 primary_cpu_pitch(const DxgkLegacyMemory *mem, const DxgkLegacyPrimary *p,
                                UINT64 phys, UINT64 bytes)
{
    if (!mem->firmware_uma || phys == p->range.cpu_phys || bytes <= p->range.size)
        return p->pitch;
    UINT64 pitch = p->pitch;
    if (pitch & (pitch - 1)) pitch = UINT64_C(1) << (64 - __builtin_clzll(pitch));
    if (pitch > UINT32_MAX || pitch * p->height != bytes) return 0;
    return (UINT32)pitch;
}

NT_STATUS DxgkLegacyPrimaryUnmap(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                                 DxgkLegacyMemory *mem, DxgkLegacyPrimary *p)
{
    if (!p) return NT_STATUS_SUCCESS;
    if (p->pixels) nt_MmUnmapIoSpace(p->pixels, p->mapped_bytes);
    p->pixels = NULL;
    if (!p->swizzling_acquired) return NT_STATUS_SUCCESS;
    DXGKARG_RELEASESWIZZLINGRANGE release = {
        .hAllocation = p->allocation, .RangeId = p->swizzling_id,
    };
    NtDriverTrace t = NtDriverTraceBegin("wddm", service, "Primary.ReleaseSwizzlingRange");
    NtDriverTracePoint(t, "range-id", p->swizzling_id);
    NT_STATUS st = ddi->DxgkDdiReleaseSwizzlingRange(ctx, &release);
    NtDriverTraceEnd(t, (UINT32)st);
    p->swizzling_acquired = false;
    /* A failed release may leave hardware programmed. Keep its slot out
     * of the free set for the rest of this adapter start. */
    if (NT_SUCCESS_(st)) mem->swizzling_ids &= ~(UINT64_C(1) << p->swizzling_id);
    else kprintf("[DXGK] %s: swizzling range %u release failed (0x%08x)\n",
                 service, p->swizzling_id, (UINT32)st);
    return st;
}

static NT_STATUS acquire_primary_range(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                                       DxgkLegacyMemory *mem, const NT_CM_RESOURCE_LIST *resources,
                                       DxgkLegacyPrimary *p)
{
    if (!p->swizzled || p->swizzling_acquired) return NT_STATUS_SUCCESS;
    UINT32 id = 0;
    UINT32 count = mem->swizzling_count < 64 ? mem->swizzling_count : 64;
    while (id < count && (mem->swizzling_ids & (UINT64_C(1) << id))) id++;
    if (id == count) return NT_STATUS_DEVICE_BUSY;
    DXGKARG_ACQUIRESWIZZLINGRANGE acquire = {
        .hAllocation = p->allocation, .RangeId = id, .SegmentId = p->range.segment,
        .RangeSize = p->range.size, .CPUTranslatedAddress = p->range.cpu_phys,
    };
    NtDriverTrace t = NtDriverTraceBegin("wddm", service, "Primary.AcquireSwizzlingRange");
    NtDriverTracePoint(t, "range-id", id);
    NtDriverTracePoint(t, "segment", p->range.segment);
    NtDriverTracePoint(t, "alternate-va", p->alternate_va);
    NtDriverTracePoint(t, "requested-address", acquire.CPUTranslatedAddress);
    NtDriverTracePoint(t, "requested-bytes", acquire.RangeSize);
    NT_STATUS st = ddi->DxgkDdiAcquireSwizzlingRange(ctx, &acquire);
    NtDriverTracePoint(t, "returned-address", acquire.CPUTranslatedAddress);
    NtDriverTracePoint(t, "returned-bytes", acquire.RangeSize);
    NtDriverTraceEnd(t, (UINT32)st);
    if (!NT_SUCCESS_(st)) return st;
    mem->swizzling_ids |= UINT64_C(1) << id;
    p->swizzling_id = id;
    p->swizzling_acquired = true;

    UINT64 phys = acquire.CPUTranslatedAddress;
    UINT32 pitch = primary_cpu_pitch(mem, p, phys, acquire.RangeSize);
    UINT64 bytes = (UINT64)pitch * p->height;
    bool inside_backing = phys >= p->range.cpu_phys && bytes <= p->range.size &&
                          phys - p->range.cpu_phys <= p->range.size - bytes;
    bool changed = phys != p->range.cpu_phys || acquire.RangeSize != p->range.size;
    if ((!p->alternate_va && changed) || !pitch || !phys || (phys & 3) || acquire.RangeSize < bytes ||
        phys >= PHYSMAP_SIZE || bytes > PHYSMAP_SIZE - phys ||
        (!inside_backing && !DxgkLegacyResourceContains(resources, phys, bytes))) {
        kprintf("[DXGK] %s: invalid swizzling window at 0x%llx (%llu bytes, alternate VA %u)\n",
                service, (unsigned long long)phys, (unsigned long long)acquire.RangeSize, p->alternate_va);
        DxgkLegacyPrimaryUnmap(ddi, ctx, service, mem, p);
        return NT_STATUS_INVALID_PARAMETER;
    }
    p->aperture_phys = phys;
    p->cpu_pitch = pitch;
    p->mapped_bytes = bytes;
    kprintf("[DXGK] %s: %ux%u primary source pitch %u, CPU aperture pitch %u, %llu bytes\n",
            service, p->width, p->height, p->pitch, pitch, (unsigned long long)bytes);
    return NT_STATUS_SUCCESS;
}

NT_STATUS DxgkLegacyPrimaryDescribe(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                                   const DxgkLegacyPrimary *p)
{
    if (!ddi->DxgkDdiDescribeAllocation) return NT_STATUS_NOT_SUPPORTED;
    DXGKARG_DESCRIBEALLOCATION info = {
        .hAllocation = p->allocation, .Flags = DXGK_DESCRIBE_CHECK_DISPLAY_MODE, .Rotation = -1,
    };
    NtDriverTrace t = NtDriverTraceBegin("wddm", service, "Primary.DescribeAllocation");
    NT_STATUS st = ddi->DxgkDdiDescribeAllocation(ctx, &info);
    if (NT_SUCCESS_(st)) {
        NtDriverTracePoint(t, "size", ((UINT64)info.Width << 32) | info.Height);
        NtDriverTracePoint(t, "format", (UINT32)info.Format);
        NtDriverTracePoint(t, "refresh", ((UINT64)info.RefreshRate.Numerator << 32) | info.RefreshRate.Denominator);
        NtDriverTracePoint(t, "private-format", info.PrivateDriverFormatAttribute);
        if (info.Width != p->width || info.Height != p->height ||
            (info.Format != D3DDDIFMT_X8R8G8B8 && info.Format != D3DDDIFMT_A8R8G8B8) ||
            info.MultisampleMethod.NumSamples > 1)
            st = NT_STATUS_NOT_SUPPORTED;
    }
    NtDriverTraceEnd(t, (UINT32)st);
    return st;
}

NT_STATUS DxgkLegacyPrimaryMap(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                               DxgkLegacyMemory *mem, const NT_CM_RESOURCE_LIST *resources,
                               DxgkLegacyPrimary *p)
{
    if (p->pixels) return NT_STATUS_SUCCESS;
    NT_STATUS st = acquire_primary_range(ddi, ctx, service, mem, resources, p);
    if (!NT_SUCCESS_(st)) return st;
    if (!p->swizzled) {
        p->cpu_pitch = p->pitch;
        p->mapped_bytes = (UINT64)p->pitch * p->height;
        p->aperture_phys = p->range.cpu_phys;
    }
    p->pixels = nt_MmMapIoSpace((INT64)p->aperture_phys, p->mapped_bytes, 0 /* MmNonCached */);
    if (p->pixels) return NT_STATUS_SUCCESS;
    if (!p->alternate_va) DxgkLegacyPrimaryUnmap(ddi, ctx, service, mem, p);
    return NT_STATUS_NO_MEMORY;
}

void DxgkLegacyPrimaryDestroy(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                              DxgkLegacyMemory *mem, DxgkLegacyPrimary *p)
{
    if (!p) return;
    if (ddi) DxgkLegacyPrimaryUnmap(ddi, ctx, service, mem, p);
    else if (p->pixels) nt_MmUnmapIoSpace(p->pixels, p->mapped_bytes);
    if (ddi && (p->allocation || p->resource)) {
        DXGKARG_DESTROYALLOCATION request = {p->allocation != NULL, p->allocation ? &p->allocation : NULL,
                                             p->resource, p->resource ? DXGK_ALLOCATION_RESOURCE : 0};
        NtDriverTrace t = NtDriverTraceBegin("wddm", service, "Primary.DestroyAllocation");
        NT_STATUS st = ddi->DxgkDdiDestroyAllocation(ctx, &request);
        NtDriverTraceEnd(t, (UINT32)st);
    }
    if (p->range.segment) DxgkLegacyRelease(mem, &p->range);
    kfree(p);
}

DxgkLegacyPrimary *DxgkLegacyPrimaryCreate(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx,
                                         const char *service, DxgkLegacyMemory *mem,
                                         const D3DKMDT_VIDPN_SOURCE_MODE *source,
                                         const D3DKMDT_VIDPN_TARGET_MODE *target)
{
    if (!source || !target || source->Type != D3DKMDT_RMT_GRAPHICS ||
        !ddi->DxgkDdiGetStandardAllocationDriverData || !ddi->DxgkDdiSetVidPnSourceAddress) return NULL;
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *format = &source->Format.Graphics;
    UINT32 width = format->PrimSurfSize.cx, height = format->PrimSurfSize.cy, pitch = format->Stride;
    if (!width || !height || !pitch || (pitch & 3) || width > pitch / 4 ||
        (format->PixelFormat != D3DDDIFMT_X8R8G8B8 && format->PixelFormat != D3DDDIFMT_A8R8G8B8))
        return NULL;

    DxgkLegacyPrimary *p = kzalloc(sizeof(*p));
    if (!p) return NULL;
    p->width = width;
    p->height = height;
    p->pitch = pitch;
    p->mapped_bytes = (UINT64)pitch * height;

    NtDriverTrace t = NtDriverTraceBegin("wddm", service, "Primary.Create");
    DXGK_SHARED_PRIMARY_DATA surface = {width, height, format->PixelFormat, target->VideoSignalInfo.VSyncFreq, 0};
    DXGKARG_STANDARD_PRIMARY std = {.StandardAllocationType = DXGK_STANDARD_SHARED_PRIMARY,
                                    .pCreateSharedPrimarySurfaceData = &surface};
    void *allocation_data = NULL, *resource_data = NULL;
    NtDriverTracePoint(t, "query-private-data-sizes", 0);
    NtDriverTrace standard = t;
    NT_STATUS st = ddi->DxgkDdiGetStandardAllocationDriverData(ctx, &std);
    if (!NT_SUCCESS_(st)) goto done;
    UINT32 allocation_bytes = std.AllocationPrivateDriverDataSize, resource_bytes = std.ResourcePrivateDriverDataSize;
    if (allocation_bytes > MAX_STANDARD_PRIVATE_BYTES || resource_bytes > MAX_STANDARD_PRIVATE_BYTES) {
        st = NT_STATUS_INVALID_PARAMETER;
        goto done;
    }
    if (allocation_bytes) allocation_data = kzalloc(allocation_bytes);
    if (resource_bytes) resource_data = kzalloc(resource_bytes);
    if ((allocation_bytes && !allocation_data) || (resource_bytes && !resource_data)) {
        st = NT_STATUS_NO_MEMORY;
        goto done;
    }
    if (allocation_bytes || resource_bytes) {
        std.pAllocationPrivateDriverData = allocation_data;
        std.pResourcePrivateDriverData = resource_data;
        NtDriverTracePoint(t, "query-private-data", ((UINT64)resource_bytes << 32) | allocation_bytes);
        st = ddi->DxgkDdiGetStandardAllocationDriverData(ctx, &std);
        if (!NT_SUCCESS_(st)) goto done;
        if (std.AllocationPrivateDriverDataSize > allocation_bytes || std.ResourcePrivateDriverDataSize > resource_bytes) {
            st = NT_STATUS_INVALID_PARAMETER;
            goto done;
        }
    }

    DXGK_ALLOCATIONINFO ai = {.pPrivateDriverData = allocation_data,
                              .PrivateDriverDataSize = std.AllocationPrivateDriverDataSize};
    DXGKARG_CREATEALLOCATION ca = {resource_data, std.ResourcePrivateDriverDataSize, 1, &ai, NULL,
                                    std.ResourcePrivateDriverDataSize ? DXGK_ALLOCATION_RESOURCE : 0};
    NtDriverTracePoint(t, "create-allocation", p->mapped_bytes);
    NtDriverTrace create = t;
    st = ddi->DxgkDdiCreateAllocation(ctx, &ca);
    if (!NT_SUCCESS_(st)) goto done;
    p->allocation = ai.hAllocation;
    p->resource = ca.hResource;
    NtDriverTracePoint(t, "allocation-bytes", ai.Size);
    NtDriverTracePoint(t, "allocation-flags", ai.Flags);
    p->alternate_va = (ai.Flags & PRIMARY_ALTERNATE_VA) != 0;
    p->swizzled = p->alternate_va || (ai.Flags & PRIMARY_SWIZZLED) != 0;
    if (!p->allocation || ai.Size < p->mapped_bytes || (ai.Flags & UNSUPPORTED_PRIMARY_FLAGS)) {
        st = NT_STATUS_NOT_SUPPORTED;
        goto done;
    }
    if (p->swizzled && (!(ai.Flags & PRIMARY_CPU_VISIBLE) || !mem->swizzling_count ||
                       !ddi->DxgkDdiAcquireSwizzlingRange || !ddi->DxgkDdiReleaseSwizzlingRange)) {
        NtDriverTracePoint(t, "swizzling-ranges", mem->swizzling_count);
        st = NT_STATUS_NOT_SUPPORTED;
        goto done;
    }
    UINT32 segments = ai.SupportedWriteSegmentSet;
    if (ai.SupportedReadSegmentSet) segments &= ai.SupportedReadSegmentSet;
    /* A pitch-aligned segment requires layout rules beyond the linear
     * source mode's stride. Select only simple linear segments here. */
    for (UINT32 i = 0; i < mem->count; i++)
        if (mem->segments[i].flags & DXGK_SEGMENT_PITCH_ALIGNMENT) segments &= ~(1u << i);
    /* A mode change can fail after CommitVidPn. Keep the whole POST surface
     * available while allocating and arming the replacement. */
    if (!DxgkLegacyReserveVisibleEx(mem, segments, ai.PreferredSegment, ai.Size, ai.Alignment,
                                  ai.Flags, false, &p->range)) {
        NtDriverTracePoint(t, "no-visible-linear-segment", segments);
        st = NT_STATUS_INSUFFICIENT_RESOURCES;
        goto done;
    }
    NtDriverTracePoint(t, "primary-segment", p->range.segment);
    NtDriverTracePoint(t, "primary-cpu-physical", p->range.cpu_phys);
done:
    kfree(resource_data);
    kfree(allocation_data);
    NtDriverTraceEnd(t, (UINT32)st);
    if (!NT_SUCCESS_(st)) {
        kprintf("[DXGK] %s: shared primary %ux%u failed (0x%08x)\n", service, width, height, (UINT32)st);
        DxgkLegacyPrimaryDestroy(ddi, ctx, service, mem, p);
        return NULL;
    }
    return p;
}

void *DxgkLegacyPrimaryHandle(const DxgkLegacyPrimary *p)
{
    return p->allocation;
}

NT_STATUS DxgkLegacyPrimarySelect(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx,
                                  const char *service, const DxgkLegacyPrimary *p)
{
    DXGKARG_LEGACY_SOURCE_ADDRESS address = {.PrimarySegment = p->range.segment, .PrimaryAddress = p->range.offset,
                                             .hAllocation = p->allocation, .Flags = DXGK_SOURCE_ADDRESS_MODE_CHANGE};
    NtDriverTrace t = NtDriverTraceBegin("wddm", service, "SetVidPnSourceAddress");
    NtDriverTracePoint(t, "primary-segment", p->range.segment);
    NT_STATUS st = ddi->DxgkDdiSetVidPnSourceAddress(ctx, &address);
    NtDriverTraceEnd(t, (UINT32)st);
    return st;
}

bool DxgkLegacyPrimaryCopy(DxgkLegacyPrimary *p, const UINT32 *px, int stride, int x, int y, int w, int h)
{
    if (!p || !p->pixels || !px || x < 0 || y < 0 || w <= 0 || h <= 0 ||
        (UINT64)x + w > p->width || (UINT64)y + h > p->height || (UINT64)x + w > (UINT32)stride || stride <= 0)
        return false;
    for (int row = 0; row < h; row++) {
        const UINT32 *src = px + (size_t)(y + row) * stride + x;
        UINT8 *dst = (UINT8 *)p->pixels + (size_t)(y + row) * p->cpu_pitch + (size_t)x * 4;
        memcpy(dst, src, (size_t)w * 4);
    }
    return true;
}
