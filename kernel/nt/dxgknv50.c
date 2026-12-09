/*
 * Present the NovaOS desktop on the active MCP79 display plane.
 * The native WDDM driver owns mode setup. NovaOS writes only pixels to
 * a verified, firmware-reserved surface, using the GPU's storage layout.
 */
#include "dxgknv50.h"
#include "ntapi.h"
#include "../arch/x86_64/cpu.h"
#include "../hal/display.h"
#include "../hal/pci.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../lib/string.h"
#include "../mm/pmm.h"
#include "../um/um.h"

enum { NV50_DISP = 0x610000, NV50_DISP_BYTES = 0x2000, MCP79_STOLEN = 0x100e10 };

typedef struct {
    UINT32 offset, size, storage, format, iso;
} Nv50Plane;

typedef struct {
    const volatile UINT32 *mmio, *instance;
    volatile UINT32 *pixels;
    Nv50Plane plane;
    Nv50DmaDescriptor dma;
    UINT32 instance_register;
    unsigned head, channel, columns, rows, width, height;
    bool reported_change, firmware_plane;
    unsigned present_reports;
} Nv50Scanout;

static Nv50Scanout g_scanout;
static struct {
    UINT64 stolen, bytes, offset;
    Nv50Plane plane;
    unsigned head;
    bool verified;
} g_firmware;

static UINT64 display_bar(int *w, int *h, UINT64 *aperture)
{
    static const UINT16 chips[] = {0x0863};
    PciDevice dev;
    UINT64 framebuffer, bytes;
    if (!DisplayBootFramebuffer(&framebuffer, &bytes, w, h) ||
        !PciFind(0x10de, chips, 1, &dev) ||
        !(PciRead16(dev.bus, dev.dev, dev.func, 4) & 2)) return 0;
    UINT64 bar0 = PciBarAddress(&dev, 0), bar1 = PciBarAddress(&dev, 1);
    PciRange ranges[6];
    int count = PciRanges(&dev, ranges, 6);
    bool owns_fb = false, owns_regs = false;
    for (int i = 0; i < count; i++) {
        const PciRange *r = &ranges[i];
        if (r->io) continue;
        if (bar1 == r->base && framebuffer >= r->base && bytes <= r->size &&
            framebuffer - r->base <= r->size - bytes) owns_fb = true;
        if (bar0 == r->base && r->size >= NV50_DISP + NV50_DISP_BYTES) owns_regs = true;
    }
    if (aperture) *aperture = bar1;
    return owns_fb && owns_regs ? bar0 : 0;
}

/* The +4 mirror contains the armed state. The adjacent registers report
 * the staging state, which may belong to a rejected UPDATE. */
static Nv50Plane read_plane(const volatile UINT32 *mmio, unsigned head, bool base)
{
    const volatile UINT32 *r = mmio + (head * 0x540 + 4) / 4;
    if (base)
        return (Nv50Plane){r[0x8f0 / 4], r[0x90c / 4], r[0x914 / 4], r[0x904 / 4], r[0x86c / 4]};
    return (Nv50Plane){r[0xa84 / 4], r[0xb18 / 4], r[0xb20 / 4], r[0xac8 / 4], r[0xa38 / 4]};
}

static UINT32 pixel_clock(const volatile UINT32 *mmio, unsigned head)
{
    return mmio[(head * 0x540 + 0xad4) / 4] & 0x003fffff;
}

void NtNv50ReportBootScanout(const char *stage)
{
    int w, h;
    UINT64 bar = display_bar(&w, &h, NULL);
    if (!bar) return;
    const volatile UINT32 *mmio = nt_MmMapIoSpace(bar + NV50_DISP, NV50_DISP_BYTES, 0);
    if (!mmio) return;
    for (unsigned head = 0; head < 2; head++) {
        Nv50Plane core = read_plane(mmio, head, false), base = read_plane(mmio, head, true);
        kprintf("[NV50 SCANOUT] %s head=%u clock=%u core=%08x/%08x/%08x/%08x/%08x base=%08x/%08x/%08x/%08x/%08x\n",
                stage, head, pixel_clock(mmio, head), core.offset, core.size, core.storage,
                core.format, core.iso, base.offset, base.size, base.storage, base.format, base.iso);
    }
    nt_MmUnmapIoSpace((void *)mmio, NV50_DISP_BYTES);
}

static bool stolen_range(UINT64 bar, UINT64 *stolen, UINT64 *bytes)
{
    const volatile UINT32 *pfb = nt_MmMapIoSpace(bar + MCP79_STOLEN, 8, 0);
    if (!pfb) return false;
    *stolen = (UINT64)pfb[0] << 12;
    *bytes = (UINT64)pfb[1] << 12;
    nt_MmUnmapIoSpace((void *)pfb, 8);
    if (*stolen && pmm_boot_reserved_span(*stolen, *bytes)) return true;
    kprintf("[NV50 SCANOUT] PFB range %llx + %llx is not verified reserved memory\n",
            (unsigned long long)*stolen, (unsigned long long)*bytes);
    return false;
}

/* The firmware's Core DMA handle may be absent from the RAMHT namespace
 * used by the miniport. Establish the CPU alias while GOP is still live.
 * Several independent pixels prove the offset, pitch and tile permutation. */
void NtNv50VerifyFirmwareScanout(void)
{
    g_firmware.verified = false;
    int w, h, pitch;
    UINT64 aperture, phys, stolen, bytes;
    UINT64 bar = display_bar(&w, &h, &aperture);
    if (!bar || !DisplayPostInfo(&phys, &w, &h, &pitch, NULL) ||
        phys < aperture || w < 34 || h < 4 || pitch / 4 < w ||
        !stolen_range(bar, &stolen, &bytes)) return;

    const volatile UINT32 *mmio = nt_MmMapIoSpace(bar + NV50_DISP, NV50_DISP_BYTES, 0);
    if (!mmio) return;
    if (!!pixel_clock(mmio, 0) == !!pixel_clock(mmio, 1)) goto done;
    unsigned head = pixel_clock(mmio, 0) ? 0 : 1;
    Nv50Plane p = read_plane(mmio, head, false);
    UINT64 offset = (UINT64)p.offset << 8;
    UINT64 span = nv50_image_bytes(p.storage, w, h);
    if (!p.iso || read_plane(mmio, head, true).iso || p.format != 0xcf00 ||
        (p.size & 0x7fff) != (UINT32)w || ((p.size >> 16) & 0x7fff) != (UINT32)h ||
        !span || offset != phys - aperture || offset > bytes || span > bytes - offset)
        goto done;

    /* Search around the Core offset and the start of VRAM. A BAR can
     * translate to a different physical offset or expose raw dwords once
     * the miniport has changed the aperture. Keep the writes reversible. */
    const UINT64 window = 8u << 20;
    UINT64 begin = offset > window / 2 ? offset - window / 2 : 0;
    UINT64 end = begin + window;
    if (end > bytes) end = bytes;
    const volatile UINT32 *raw = nt_MmMapIoSpace(stolen + begin, end - begin, 0);
    if (!raw) goto done;
    unsigned columns = (p.storage >> 8) & 0x3ff, rows = 4u << (p.storage & 15);
    const unsigned samples[][2] = {{0, 0}, {1, 0}, {1, 1}, {16, 0}, {17, 3}, {32, 17}};
    enum { count = sizeof(samples) / sizeof(samples[0]) };
    if (h <= 17) {
        nt_MmUnmapIoSpace((void *)raw, end - begin);
        goto done;
    }
    const UINT32 markers[count] = {0x168ffe21, 0x2643ed81, 0x368ab417,
                                   0x467c29be, 0x56b57df3, 0x66216ae5};
    volatile UINT32 *slots[count];
    UINT32 saved[count];
    UINT64 matches[2] = {UINT64_MAX, UINT64_MAX};
    bool ambiguous[2] = {false, false};

    DesktopLockAlone();
    volatile UINT32 *gop = PHYS_TO_VIRT(phys);
    for (unsigned i = 0; i < count; i++) {
        slots[i] = gop + (size_t)samples[i][1] * (pitch / 4) + samples[i][0];
        saved[i] = *slots[i];
        *slots[i] = markers[i];
    }
    sfence();
    for (UINT64 word = 0; word < (end - begin) / 4; word++) {
        if (raw[word] != markers[0]) continue;
        UINT64 at = begin + word * 4;
        if ((at & 255) || span > bytes - at) continue;
        for (unsigned layout = 0; layout < 2; layout++) {
            bool all = true;
            for (unsigned i = 1; i < count; i++) {
                unsigned x = samples[i][0], y = samples[i][1];
                UINT64 sample_word = layout ? (UINT64)y * (pitch / 4) + x
                                            : nv50_mcp79_pixel(columns, rows, x, y);
                if (sample_word >= (end - begin) / 4 - word ||
                    raw[word + sample_word] != markers[i]) {
                    all = false;
                    break;
                }
            }
            if (!all) continue;
            ambiguous[layout] |= matches[layout] != UINT64_MAX;
            matches[layout] = at;
        }
    }
    for (unsigned i = 0; i < count; i++) *slots[i] = saved[i];
    sfence();
    DesktopUnlockAlone();

    nt_MmUnmapIoSpace((void *)raw, end - begin);
    bool tiled = matches[0] != UINT64_MAX && !ambiguous[0];
    bool linear = matches[1] != UINT64_MAX && !ambiguous[1];
    if (tiled != linear && !ambiguous[tiled ? 1 : 0]) {
        UINT64 measured = matches[tiled ? 0 : 1];
        kprintf("[NV50 SCANOUT] BAR1 measured %s at PFB offset=%llx (Core offset=%llx)\n",
                tiled ? "tile-translated" : "raw", (unsigned long long)measured,
                (unsigned long long)offset);
        g_firmware = (__typeof__(g_firmware)){stolen, bytes, measured, p, head, true};
    } else {
        kprintf("[NV50 SCANOUT] BAR1 markers not uniquely mapped in PFB range %llx-%llx\n",
                (unsigned long long)begin, (unsigned long long)end);
    }
done:
    nt_MmUnmapIoSpace((void *)mmio, NV50_DISP_BYTES);
}

static bool lookup_dma(const volatile UINT32 *table, unsigned channel,
                       UINT32 handle, Nv50DmaDescriptor *dma)
{
    bool found = false;
    for (unsigned i = 0; i < NV50_RAMHT_BYTES / sizeof(UINT32); i += 2) {
        if (table[i] != handle) continue;
        UINT32 context = table[i + 1];
        if (context >> 28 != channel) continue;
        if (found || !nv50_decode_dma(table, context, dma)) return false;
        found = true;
    }
    return found;
}

static bool NOVA_KERNEL_CALLBACK matches_mode(void *ctx, int w, int h)
{
    const Nv50Scanout *s = ctx;
    return w > 0 && h > 0 && (unsigned)w == s->width && (unsigned)h == s->height;
}

/* Stolen video RAM has the ordinary cached direct mapping. Stream writes
 * through a matching cacheable alias instead of writing one UC dword at a
 * time. A complete 64-byte x 4-row GOB is emitted in physical order. */
static inline void stream_pixel(volatile UINT32 *dst, UINT32 pixel)
{
    __asm__ volatile ("movnti %1, %0" : "=m"(*dst) : "r"(pixel));
}

static inline void stream_pair(volatile UINT32 *dst, UINT64 pair)
{
    __asm__ volatile ("movnti %1, %0" : "=m"(*(volatile UINT64 *)dst) : "r"(pair));
}

static void stream_row(const Nv50Scanout *s, const UINT32 *src, unsigned y,
                       unsigned x, unsigned end)
{
    if (x < end && (x & 1)) {
        stream_pixel(s->pixels + nv50_mcp79_pixel(s->columns, s->rows, x, y), src[x]);
        x++;
    }
    for (; x + 1 < end; x += 2) {
        UINT64 pair = src[x] | ((UINT64)src[x + 1] << 32);
        stream_pair(s->pixels + nv50_mcp79_pixel(s->columns, s->rows, x, y), pair);
    }
    if (x < end)
        stream_pixel(s->pixels + nv50_mcp79_pixel(s->columns, s->rows, x, y), src[x]);
}

static void stream_tiles(const Nv50Scanout *s, const UINT32 *src, unsigned stride,
                         unsigned x, unsigned y, unsigned w, unsigned h)
{
    unsigned right = x + w, bottom = y + h;
    unsigned aligned_x = (x + 15) & ~15u;
    unsigned aligned_end = right & ~15u;
    for (; y < bottom && (y & 3); y++)
        stream_row(s, src + (size_t)y * stride, y, x, right);
    for (; y + 3 < bottom && aligned_x < aligned_end; y += 4) {
        for (unsigned col = aligned_x; col < aligned_end; col += 16) {
            UINT64 gob[32];
            for (unsigned row = 0; row < 4; row++) {
                const UINT32 *line = src + (size_t)(y + row) * stride + col;
                for (unsigned pair = 0; pair < 8; pair++) {
                    unsigned index = (unsigned)nv50_mcp79_pixel(1, 4, pair * 2, row) / 2;
                    gob[index] = line[pair * 2] | ((UINT64)line[pair * 2 + 1] << 32);
                }
            }
            volatile UINT32 *dst = s->pixels + nv50_mcp79_pixel(s->columns, s->rows, col, y);
            for (unsigned pair = 0; pair < 32; pair++)
                stream_pair(dst + pair * 2, gob[pair]);
        }
        for (unsigned row = y; row < y + 4; row++) {
            const UINT32 *line = src + (size_t)row * stride;
            stream_row(s, line, row, x, aligned_x);
            stream_row(s, line, row, aligned_end, right);
        }
    }
    for (; y < bottom; y++)
        stream_row(s, src + (size_t)y * stride, y, x, right);
}

static bool NOVA_KERNEL_CALLBACK present(void *ctx, const UINT32 *px, int stride,
                                        int x, int y, int w, int h)
{
    Nv50Scanout *s = ctx;
    if (!px || x < 0 || y < 0 || w <= 0 || h <= 0 || stride <= 0 ||
        (UINT64)x + w > s->width || (UINT64)x + w > (UINT32)stride ||
        (UINT64)y + h > s->height) return false;

    bool base = s->channel != 0;
    Nv50Plane current = read_plane(s->mmio, s->head, base);
    Nv50Plane overlay = read_plane(s->mmio, s->head, true);
    Nv50DmaDescriptor dma;
    bool same_dma = s->firmware_plane ||
        (s->mmio[0x10 / 4] == s->instance_register &&
         lookup_dma(s->instance, s->channel, current.iso, &dma) &&
         dma.flags == s->dma.flags && dma.base == s->dma.base && dma.limit == s->dma.limit);
    if (!pixel_clock(s->mmio, s->head) || (!base && overlay.iso) ||
        memcmp(&current, &s->plane, sizeof(current)) || !same_dma) {
        if (!s->reported_change)
            kprintf("[NV50 SCANOUT] Active plane changed; stopping writes to the old surface\n");
        s->reported_change = true;
        return false;
    }

    UINT64 start = rdtsc();
    stream_tiles(s, px, stride, x, y, w, h);
    sfence();
    UINT64 us = sched_tsc_100ns(rdtsc() - start) / 10;
    if (s->present_reports < 8 &&
        ((UINT32)w * (UINT32)h >= 65536 || us >= 20000)) {
        s->present_reports++;
        kprintf("[NV50 SCANOUT] CPU tile copy %dx%d in %llu us\n", w, h, (unsigned long long)us);
    }
    return true;
}

static const DisplayWddm g_output = {
    .name = "NVIDIA MCP79 tiled scanout",
    .ctx = &g_scanout,
    .set_mode = matches_mode,
    .present = present,
};

/* Map a uniquely identified surface. Addresses are relative to VRAM,
 * whose backing on MCP79 is the range reported by PFB. Confirm this
 * whole range against the boot memory map before mapping any pixels. */
static bool select_plane(Nv50Scanout *s, UINT64 stolen, UINT64 bytes)
{
    bool found = false;
    for (unsigned head = 0; head < 2; head++) {
        if (!pixel_clock(s->mmio, head)) continue;
        Nv50Plane base = read_plane(s->mmio, head, true);
        Nv50Plane p = base.iso ? base : read_plane(s->mmio, head, false);
        unsigned channel = base.iso ? head + 1 : 0;
        if (!p.iso || p.format != 0xcf00 || (p.size & 0x7fff) != s->width ||
            ((p.size >> 16) & 0x7fff) != s->height) continue;
        UINT64 span = nv50_image_bytes(p.storage, s->width, s->height);
        Nv50DmaDescriptor dma;
        if (!span || !lookup_dma(s->instance, channel, p.iso, &dma)) {
            kprintf("[NV50 SCANOUT] Head %u has no verified tiled DMA object for handle %08x\n", head, p.iso);
            continue;
        }
        UINT32 kind = (dma.flags >> 22) & 0x7f;
        UINT64 offset = (UINT64)p.offset << 8;
        if ((dma.flags & 0x0003ffff) != 0x0001003d || kind != NV50_DMA_KIND_UNCOMPRESSED_32 ||
            (dma.flags >> 29) || offset > dma.limit - dma.base ||
            span - 1 > dma.limit - dma.base - offset || dma.base > bytes ||
            offset > bytes - dma.base || span > bytes - dma.base - offset) {
            kprintf("[NV50 SCANOUT] Head %u DMA flags=%08x base=%llx limit=%llx offset=%llx span=%llx rejected\n",
                    head, dma.flags, (unsigned long long)dma.base, (unsigned long long)dma.limit,
                    (unsigned long long)offset, (unsigned long long)span);
            continue;
        }
        if (found) return false;
        found = true;
        s->head = head;
        s->channel = channel;
        s->plane = p;
        s->dma = dma;
    }
    if (!found) return false;

    s->columns = (s->plane.storage >> 8) & 0x3ff;
    s->rows = 4u << (s->plane.storage & 15);
    UINT64 span = nv50_image_bytes(s->plane.storage, s->width, s->height);
    UINT64 phys = stolen + s->dma.base + ((UINT64)s->plane.offset << 8);
    s->pixels = nt_MmMapIoSpace(phys, span, 1);
    if (!s->pixels) return false;
    kprintf("[NV50 SCANOUT] Head %u channel %u backing=%llx dimensions=%ux%u tiles=%ux%u\n",
            s->head, s->channel, (unsigned long long)phys, s->width, s->height, s->columns, s->rows);
    return true;
}

static bool select_firmware_plane(Nv50Scanout *s, UINT64 stolen, UINT64 bytes)
{
    if (!g_firmware.verified || stolen != g_firmware.stolen || bytes != g_firmware.bytes)
        return false;
    unsigned head = g_firmware.head;
    Nv50Plane p = read_plane(s->mmio, head, false);
    if (!pixel_clock(s->mmio, head) || pixel_clock(s->mmio, head ^ 1) ||
        read_plane(s->mmio, head, true).iso ||
        memcmp(&p, &g_firmware.plane, sizeof(p))) return false;

    /* If the miniport did publish this handle, only accept the firmware
     * alias when the surviving DMA descriptor still maps that offset. */
    Nv50DmaDescriptor dma;
    UINT64 span = nv50_image_bytes(p.storage, s->width, s->height);
    if (!span || g_firmware.offset > bytes || span > bytes - g_firmware.offset) return false;
    if (s->instance && lookup_dma(s->instance, 0, p.iso, &dma) &&
        (dma.base + ((UINT64)p.offset << 8) != g_firmware.offset ||
         dma.limit < g_firmware.offset + span - 1 ||
         (dma.flags & 0x0003ffff) != 0x0001003d || (dma.flags >> 29))) return false;

    s->pixels = nt_MmMapIoSpace(stolen + g_firmware.offset, span, 1);
    if (!s->pixels) return false;
    s->head = head;
    s->channel = 0;
    s->plane = p;
    s->columns = (p.storage >> 8) & 0x3ff;
    s->rows = 4u << (p.storage & 15);
    s->firmware_plane = true;
    kprintf("[NV50 SCANOUT] Using verified Core surface at %llx tiles=%ux%u\n",
            (unsigned long long)(stolen + g_firmware.offset), s->columns, s->rows);
    return true;
}

static void release_scanout(Nv50Scanout *s)
{
    if (s->pixels)
        nt_MmUnmapIoSpace((void *)s->pixels, nv50_image_bytes(s->plane.storage, s->width, s->height));
    if (s->instance) nt_MmUnmapIoSpace((void *)s->instance, NV50_INSTANCE_BYTES);
    if (s->mmio) nt_MmUnmapIoSpace((void *)s->mmio, NV50_DISP_BYTES);
    *s = (Nv50Scanout){0};
}

static bool attach_boot_scanout(bool firmware_only)
{
    int w, h;
    UINT64 bar = display_bar(&w, &h, NULL);
    if (!bar || w <= 0 || h <= 0 || DisplayWddmPrimary()) return false;
    if (!firmware_only && !g_firmware.verified) NtNv50VerifyFirmwareScanout();
    Nv50Scanout s = {.width = w, .height = h};
    UINT64 stolen, bytes;
    if (!stolen_range(bar, &stolen, &bytes)) return false;

    s.mmio = nt_MmMapIoSpace(bar + NV50_DISP, NV50_DISP_BYTES, 0);
    if (!s.mmio) return false;
    s.instance_register = s.mmio[0x10 / 4];
    UINT64 instance = (UINT64)(s.instance_register & ~0xffu) << 8;
    if ((s.instance_register & 0xff) == 9 && instance && instance <= bytes &&
        NV50_INSTANCE_BYTES <= bytes - instance)
        s.instance = nt_MmMapIoSpace(stolen + instance, NV50_INSTANCE_BYTES, 0);

    bool attached = false;
    if ((!firmware_only && s.instance && select_plane(&s, stolen, bytes)) ||
        select_firmware_plane(&s, stolen, bytes)) {
        DesktopLockAlone();
        if (!DisplayWddmPrimary()) {
            g_scanout = s;
            DisplayMode mode = {w, h};
            attached = DisplayWddmAttachNow(&g_output, &mode, 1, mode);
            if (!attached) g_scanout = (Nv50Scanout){0};
        }
        DesktopUnlockAlone();
    }
    if (attached) return true;
    release_scanout(&s);
    kprintf("[NV50 SCANOUT] Could not attach tiled desktop output\n");
    return false;
}

bool NtNv50AttachBootScanout(void)
{
    return attach_boot_scanout(false);
}

bool NtNv50BootScanoutActive(void)
{
    return DisplayWddmPrimary() == &g_output;
}

bool NtNv50AttachFirmwareScanout(void)
{
    return attach_boot_scanout(true);
}

bool NtNv50DetachFirmwareScanout(void)
{
    if (!g_scanout.firmware_plane) return false;
    bool active = DisplayWddmPrimary() == &g_output;
    DisplayWddmWithdraw(&g_output, (DisplayMode){(int)g_scanout.width, (int)g_scanout.height});
    release_scanout(&g_scanout);
    return active;
}
