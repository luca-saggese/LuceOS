/* Host-side regression using the 0.1.44 RAMHT and head 0 register values. */
#include <assert.h>
#include <stddef.h>
#include "../../kernel/nt/dxgknv50.h"

int main(void)
{
    Nv50DisplayPacket packet = {0};
    uint32_t method;
    assert(!nv50_display_word(&packet, 0x60000fff, &method));
    assert(!nv50_display_word(&packet, 0x000800c0, &method));
    assert(nv50_display_word(&packet, 0xff1fe201, &method) && method == 0xc0);
    assert(nv50_display_word(&packet, 0x00040080, &method) && method == 0xc4);
    assert(!nv50_display_word(&packet, 0x00040080, &method));
    assert(nv50_display_word(&packet, 0, &method) && method == 0x80);
    assert(!nv50_display_word(&packet, 0x40080084, &method));
    assert(nv50_display_word(&packet, 0, &method) && method == 0x84);
    assert(nv50_display_word(&packet, 0x10, &method) && method == 0x84);

    static uint32_t table[NV50_INSTANCE_BYTES / sizeof(uint32_t)];
    const uint32_t handle = 0xff1fe201;
    const uint32_t storage = 0x5003;
    table[0x09 * 2] = handle;
    table[0x09 * 2 + 1] = 0x10488001;
    table[0x29 * 2] = handle;
    table[0x29 * 2 + 1] = 0x00488001;
    table[0x69 * 2] = handle;
    table[0x69 * 2 + 1] = 0x20488001;

    uint32_t *words = table + 0x1220 / sizeof(uint32_t);
    words[0] = 0x0019003d;
    words[1] = 0x1fff;
    Nv50DmaDescriptor dma;
    assert(nv50_decode_dma(table, 0x10488001, &dma));
    assert(dma.object == 0x1220 && dma.flags == 0x0019003d);
    assert(dma.base == 0 && dma.limit == 0x1fff);
    assert(nv50_mcp79_boot_dma(table, &dma));
    table[0x0a * 2] = 0xff1fe130;
    table[0x0a * 2 + 1] = 0x10488001;
    assert(!nv50_mcp79_boot_dma(table, &dma));
    table[0x0a * 2] = 0;
    table[0x69 * 2] = 0;
    assert(!nv50_mcp79_boot_dma(table, &dma));
    table[0x69 * 2] = handle;
    assert(nv50_dma_coverage(table, 0, handle, 0, storage, 1280, 800) == NV50_DMA_SHORT);
    assert(nv50_dma_coverage(table, 1, handle, 0, storage, 1280, 800) == NV50_DMA_SHORT);
    assert(nv50_dma_coverage(table, 3, handle, 0, storage, 1280, 800) == NV50_DMA_UNKNOWN);
    assert(nv50_image_bytes(storage, 1280, 800) == 0x3e8000);
    words[1] = 0x3effff;
    assert(nv50_dma_coverage(table, 0, handle, 0, storage, 1280, 800) == NV50_DMA_COVERS_IMAGE);
    assert(nv50_dma_coverage(table, 1, handle, 0, storage, 1280, 800) == NV50_DMA_COVERS_IMAGE);

    words[1] = 0x3e7fff;
    assert(nv50_dma_coverage(table, 1, handle, 0, storage, 1280, 800) == NV50_DMA_COVERS_IMAGE);
    assert(nv50_dma_coverage(table, 1, handle, 1, storage, 1280, 800) == NV50_DMA_SHORT);
    words[1]--;
    assert(nv50_dma_coverage(table, 1, handle, 0, storage, 1280, 800) == NV50_DMA_SHORT);

    words[3] = 0x01000001;
    assert(nv50_decode_dma(table, 0x10488001, &dma));
    assert(dma.base == UINT64_C(0x100000000) && dma.limit == UINT64_C(0x1003e7ffe));
    words[0] = 0x001b003d; /* PCI nosnoop notifier object */
    assert(nv50_dma_coverage(table, 1, handle, 0, storage, 1280, 800) == NV50_DMA_UNKNOWN);
    words[0] = 0x0019003d;
    table[0x0a * 2] = handle;
    table[0x0a * 2 + 1] = 0x10488001;
    assert(nv50_dma_coverage(table, 1, handle, 0, storage, 1280, 800) == NV50_DMA_UNKNOWN);
    assert(nv50_dma_coverage(table, 0, handle, 0, storage, 1280, 800) == NV50_DMA_SHORT);
    assert(!nv50_decode_dma(table, 0x10000001, &dma));
    assert(nv50_dma_coverage(NULL, 0, handle, 0, storage, 1280, 800) == NV50_DMA_UNKNOWN);

    /* A per-allocation DMA object can put the segment offset in its base
     * even when the head's relative offset is zero. */
    table[0x0a * 2] = 0;
    words[3] = 0;
    words[2] = 0x650000;
    words[1] = 0xa3ffff;
    words[0] |= NV50_DMA_KIND_UNCOMPRESSED_32 << 22;
    assert(!nv50_mcp79_boot_dma(table, &dma));
    uint64_t address = 0;
    assert(nv50_resolve_scanout_dma(table, 1, handle, 0, storage, 1280, 800, &address) ==
           NV50_DMA_COVERS_IMAGE);
    assert(address == 0x650000);
    assert(nv50_resolve_scanout_dma(table, 1, handle, 1, storage, 1280, 800, &address) ==
           NV50_DMA_COVERS_IMAGE);
    assert(address == 0x650100);
    assert(nv50_image_bytes(0x8003, 1280, 800) == 0x628000);
    return 0;
}
