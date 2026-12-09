#ifndef LUCE_DXGKNV50_H
#define LUCE_DXGKNV50_H

#include <stdbool.h>
#include <stdint.h>

enum { NV50_INSTANCE_BYTES = 0x10000, NV50_RAMHT_BYTES = 0x1000 };
#define NV50_MCP79_BOOT_PRIMARY_DMA UINT32_C(0xff1fe201)
enum { NV50_DMA_KIND_UNCOMPRESSED_32 = 0x70 };

typedef struct {
    uint32_t method, remaining, step;
} Nv50DisplayPacket;

/* NV507C DMA stream, also used by the GT200 Base channel. */
static inline bool nv50_display_word(Nv50DisplayPacket *p, uint32_t word, uint32_t *method)
{
    if (!p->remaining) {
        uint32_t opcode = word >> 29;
        if (opcode == 0 || opcode == 2) {
            p->method = word & 0x0ffcu;
            p->remaining = (word >> 18) & 0x3ff;
            p->step = opcode == 0 ? 4 : 0;
        }
        return false;
    }
    *method = p->method;
    p->method += p->step;
    p->remaining--;
    return true;
}

typedef enum {
    NV50_DMA_UNKNOWN,
    NV50_DMA_COVERS_IMAGE,
    NV50_DMA_SHORT,
} Nv50DmaCoverage;

typedef struct {
    uint32_t flags, object;
    uint64_t base, limit;
} Nv50DmaDescriptor;

/* Nouveau nv50_disp_dmac_bind / nv50_dmaobj_bind. The instance offset
 * occupies bits 25:14 and points to a 16-byte aligned, six-word object. */
static inline bool nv50_decode_dma(const volatile uint32_t *table, uint32_t context,
                                   Nv50DmaDescriptor *dma)
{
    uint32_t object = (context >> 10) & 0xfff0;
    if (object < NV50_RAMHT_BYTES || object > NV50_INSTANCE_BYTES - 24) return false;
    const volatile uint32_t *words = table + object / sizeof(uint32_t);
    uint32_t flags = words[0], limit = words[1], base = words[2], high = words[3];
    *dma = (Nv50DmaDescriptor){
        .flags = flags, .object = object,
        .base = ((uint64_t)(high & 0xff) << 32) | base,
        .limit = ((uint64_t)(high >> 24) << 32) | limit,
    };
    return flags && flags != UINT32_MAX && dma->base <= dma->limit;
}

/* Match the NVIDIA 342.01 startup object shared by Core and both Base
 * channels. Reject ambiguous handles and aliases to any other object. */
static inline bool nv50_mcp79_boot_dma(const volatile uint32_t *table, Nv50DmaDescriptor *dma)
{
    unsigned channels = 0;
    for (unsigned i = 0; i < NV50_RAMHT_BYTES / sizeof(uint32_t); i += 2) {
        if (table[i] != NV50_MCP79_BOOT_PRIMARY_DMA) continue;
        uint32_t context = table[i + 1], channel = context >> 28;
        Nv50DmaDescriptor entry;
        if (channel > 2 || (channels & (1u << channel)) ||
            !nv50_decode_dma(table, context, &entry) || entry.flags != 0x0019003d ||
            entry.base || entry.limit != 0x1fff || (channels && entry.object != dma->object))
            return false;
        *dma = entry;
        channels |= 1u << channel;
    }
    if (channels != 7) return false;
    for (unsigned i = 0; i < NV50_RAMHT_BYTES / sizeof(uint32_t); i += 2)
        if (table[i] && table[i] != NV50_MCP79_BOOT_PRIMARY_DMA &&
            ((table[i + 1] >> 10) & 0xfff0) == dma->object) return false;
    return true;
}

/* MCP79's raw stolen-memory view. The intra-GOB permutation
 * matches the coordinate pattern captured from the hardware. */
static inline uint64_t nv50_mcp79_pixel(unsigned columns, unsigned rows,
                                       unsigned x, unsigned y)
{
    uint64_t tile = (uint64_t)(y / rows) * columns + x / 16;
    unsigned col = x % 16;
    unsigned row = y % rows;
    unsigned column_bits = (col & 1) | ((col & 2) << 1) | ((col & 12) << 2);
    unsigned row_bits = ((row & 1) << 1) | ((row & 2) << 2) | ((row & ~3u) << 4);
    return tile * rows * 16 + (row_bits | column_bits);
}

void NtNv50VerifyFirmwareScanout(void);
void NtNv50ReportBootScanout(const char *stage);
bool NtNv50AttachBootScanout(void);
bool NtNv50BootScanoutActive(void);
bool NtNv50AttachFirmwareScanout(void);
bool NtNv50DetachFirmwareScanout(void); /* caller holds the desktop lock */

/* Blocklinear storage groups four rows per GOB. */
static inline uint64_t nv50_image_bytes(uint32_t storage, uint32_t width, uint32_t height)
{
    unsigned pitch = (storage >> 8) & 0x3ff;
    uint64_t columns = ((uint64_t)width + 15) / 16;
    unsigned block_height = storage & 15;
    if (!height || !columns || columns > pitch || (storage & ~0x3ff0fu) || block_height > 5) return 0;
    uint64_t rows = 4u << block_height;
    uint64_t last_tile = ((height - 1) / rows) * pitch + columns - 1;
    uint64_t in_tile = (height - 1) % rows;
    return (last_tile * rows + (in_tile | 3) + 1) * 64;
}

/* The surface offset is in 256-byte units relative to the DMA base. */
static inline Nv50DmaCoverage nv50_resolve_scanout_dma(const volatile uint32_t *table,
                                                      unsigned channel, uint32_t handle,
                                                      uint32_t offset, uint32_t storage,
                                                      uint32_t width, uint32_t height,
                                                      uint64_t *address)
{
    uint64_t bytes = nv50_image_bytes(storage, width, height);
    if (!table || !handle || !bytes) return NV50_DMA_UNKNOWN;
    uint64_t last = ((uint64_t)offset << 8) + bytes - 1;
    uint64_t resolved = 0;
    Nv50DmaCoverage coverage = NV50_DMA_UNKNOWN;
    for (unsigned i = 0; i < NV50_RAMHT_BYTES / sizeof(uint32_t); i += 2) {
        if (table[i] != handle) continue;
        uint32_t context = table[i + 1];
        if ((context >> 28) != channel) continue;
        Nv50DmaDescriptor dma;
        /* Duplicate entries for one channel make a linear inspection ambiguous. */
        if (coverage != NV50_DMA_UNKNOWN || !nv50_decode_dma(table, context, &dma) ||
            (dma.flags & 0x3ffffu) != 0x1003du) return NV50_DMA_UNKNOWN;
        coverage = last <= dma.limit - dma.base ? NV50_DMA_COVERS_IMAGE : NV50_DMA_SHORT;
        resolved = dma.base + ((uint64_t)offset << 8);
    }
    if (coverage == NV50_DMA_COVERS_IMAGE && address) *address = resolved;
    return coverage;
}

static inline Nv50DmaCoverage nv50_dma_coverage(const volatile uint32_t *table,
                                               unsigned channel, uint32_t handle,
                                               uint32_t offset, uint32_t storage,
                                               uint32_t width, uint32_t height)
{
    return nv50_resolve_scanout_dma(table, channel, handle, offset, storage, width, height, 0);
}

#endif
