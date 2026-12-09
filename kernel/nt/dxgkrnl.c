/*
 * dxgkrnl.c — NovaOS's stand-in for dxgkrnl.sys, the DirectX graphics
 * kernel Windows display drivers are miniports of
 *
 * A WDDM display driver (Intel's, AMD's, NVIDIA's, Microsoft's KMDOD
 * sample) knows its hardware and nothing else; dxgkrnl does the rest.  Its
 * DriverEntry links displib.lib's DxgkInitialize or
 * DxgkInitializeDisplayOnlyDriver, which open \Device\DxgKrnl
 * (IoGetDeviceObjectPointer), ask it with IOCTL_VIDEO_DDI_FUNC_REGISTER for
 * dxgkrnl's initialisation function and call it with the driver's DDI
 * table.  From there, as Windows documents it (dispmprt.h, d3dkmddi.h):
 *
 *   DpiInitialize       the driver object's AddDevice, IRP dispatch and
 *                       unload become dxgkrnl's
 *   AddDevice           an FDO on the PCI function's PDO (pnp.c), and the
 *                       driver's DxgkDdiAddDevice for its context
 *   START_DEVICE        passed down first; then DxgkDdiStartDevice with the
 *                       DXGKRNL_INTERFACE callbacks, the driver's caps
 *                       (DxgkDdiQueryAdapterInfo), its children
 *                       (DxgkDdiQueryChildRelations/Status: the outputs)
 *                       and its modes: a VidPN with one path, source 0 to
 *                       the first output, that DxgkDdiEnumVidPnCofuncModality
 *                       fills with the source and target mode sets
 *   the screen          offered to the display layer (hal/display.c's
 *                       DisplayWddmOffer), which takes it over between two
 *                       frames: each mode change is a VidPN with that mode
 *                       pinned, checked (DxgkDdiIsSupportedVidPn) and
 *                       committed (DxgkDdiCommitVidPn), and each drawn
 *                       rectangle of the desktop's picture goes to
 *                       DxgkDdiPresentDisplayOnly
 *   REMOVE_DEVICE       DxgkDdiStopDeviceAndReleasePostDisplayOwnership:
 *                       the driver stops and says what it left on the
 *                       screen, and the display layer's built-in driver
 *                       takes it back from there; DxgkDdiRemoveDevice
 *
 * The VidPN manager's objects (a VidPN, its topology and its mode sets)
 * are this file's own, behind the interfaces DxgkCbQueryVidPnInterface
 * returns.  This is step 1 of docs/design/intel-gpu.md: the display-only
 * path, enough for a KMDOD-like driver (tools/drivertest/wddmdod.c drives
 * QEMU's Bochs VBE adapter with it).
 *
 * Step 3's second part: a full driver's DRIVER_INITIALIZATION_DATA
 * (DxgkInitialize), as a render miniport.  At START its segments
 * (DXGKQAITYPE_QUERYSEGMENT4) are read and it becomes a render adapter with
 * a LUID, which the D3DKMT* calls (um/um_d3dkmt.c) list beside Basic Render
 * and reach through DxgkRender* below:
 *
 *   D3DKMTCreateDevice      DxgkDdiCreateDevice
 *   D3DKMTCreateAllocation  DxgkDdiCreateAllocation sizes it and names the
 *                           segments it may live in; VidMm (here) places it
 *                           in one with room and opens it on the device
 *                           (DxgkDdiOpenAllocation, the driver finding its
 *                           allocation from dxgkrnl's handle through
 *                           DxgkCbGetHandleData); its pages are system
 *                           memory the caller gives it
 *   destroying them         DxgkDdiCloseAllocation, DestroyAllocation,
 *                           DestroyDevice; whatever a removed adapter still
 *                           has goes before it stops
 *
 * Step 3's third part: GPU virtual addresses, WDDM 2.0's GpuMmu model.  A
 * driver that says GpuMmuSupported describes its page tables
 * (DXGKQAITYPE_GPUMMUCAPS, DXGKQAITYPE_PAGETABLELEVELDESC per level, the
 * root's size from DxgkDdiGetRootPageTableSize when there are two levels);
 * each process gets the driver's process object (DxgkDdiCreateProcess,
 * passed to DxgkDdiCreateDevice) and one address space on the adapter,
 * which its devices share.  VidMm (here) owns the address space: it picks
 * or checks the ranges (D3DKMTReserveGpuVirtualAddress,
 * D3DKMTMapGpuVirtualAddress, D3DKMTFreeGpuVirtualAddress), makes the
 * page tables, in system memory, and has the driver write their entries
 * from DXGK_PTEs (DxgkDdiBuildPagingBuffer, DXGK_OPERATION_UPDATE_PAGE_TABLE,
 * then DXGK_OPERATION_FLUSH_TLB).  Only drivers that update their page
 * tables with the CPU (DXGK_PAGETABLEUPDATE_CPU_VIRTUAL) are served yet: a
 * paging buffer with GPU commands in it waits for submission, the next part.
 * An allocation destroyed while mapped leaves its range reserved but
 * unmapped.
 *
 * Step 3's fourth part: contexts and submission.  A driver that takes
 * submissions gets a scheduler (VidSch, a thread per adapter): a context
 * (DxgkDdiCreateContext, DxgkDdiSetRootPageTable) queues DMA buffers at GPU
 * virtual addresses, fences to signal and fences to wait for; the thread
 * gives the buffers to DxgkDdiSubmitCommandVirtual in order with a fence ID
 * per node and retires them when the driver's interrupt routine reports
 * that ID (DxgkCbNotifyInterrupt, then DxgkCbNotifyDpc from its DPC), then
 * raises the fences queued after them (um_d3dkmt.c's, through
 * DxgkFenceOps).  Its interrupt line, if it has one, is connected here.
 *
 * Step 3's fifth part: preemption and timeout detection and recovery (TDR).
 * A node whose buffer has run a quantum while another context's work waits
 * (or TDR_TICKS with none waiting, or whose context is being destroyed) is
 * asked to stop (DxgkDdiPreemptCommand, with a new fence ID of the node's,
 * for a driver whose DXGK_DRIVERCAPS PreemptionCaps say it can); when its
 * interrupt reports DMA_PREEMPTED the buffers it did not finish go back to
 * their contexts' queues, the preempted context last in line.  A
 * preemption not done in TDR_TICKS (Windows' TdrDelay, 2 s), or a GPU
 * fault (DMA_FAULTED), resets the engine (DxgkDdiResetEngine when the
 * driver says SupportPerEngineTDR, else the adapter:
 * DxgkDdiResetFromTimeout then DxgkDdiRestartFromTimeout): the context
 * whose buffer hung or faulted is lost (its later submissions fail with
 * STATUS_DEVICE_REMOVED; the fences its queue would have signalled are
 * raised to the maximum so their waiters wake) and the other contexts'
 * unfinished buffers are given to the driver again.
 *
 * Tested by tools/drivertest/wddmtest.c, a render miniport whose GPU is
 * software.  Not yet: eviction (allocations stay where they are placed;
 * residency is counted, um_d3dkmt.c), paging buffers the GPU runs,
 * message-signalled interrupts, and a full driver's display (step 2, on the T14:
 * the host probes its outputs and modes before it can offer scanout), power
 * states, more than one source, and monitor interfaces.
 */
#include "driver_trace.h"
#include "ntapi.h"
#include "dxgk.h"
#include "dxgkcommands.h"
#include "dxgkpaging.h"
#include "dxgklegacy.h"
#include "dxgkfixture.h"
#include "dxgkresidency.h"
#include "dxgkprimary.h"
#include "../hal/display.h"
#include "../ke/irql.h"
#include "../ke/spinlock.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../lib/string.h"
#include "../mm/pmm.h"
#include "../mm/vmm.h"
#include "../um/um.h"
#include "dxgkrender.h"

#define MAX_MODES   DISPLAY_MAX_MODES
#define MAX_PATHS   4
#define MAX_IDS     4                      /* mode sets of each kind per VidPN */
#define MAX_CHILDREN 128                    /* bound on the driver's child-relation buffer */
#define MAX_MAPS    8
#define MAX_SEGS    8
#define MAX_LEVELS  4                      /* page table levels (DXGK_MAX_PAGE_TABLE_LEVEL_COUNT) */
#define VA_ALIGN    0x10000ull             /* ranges VidMm picks: 64 KiB aligned, as Windows' are */
#define ST_NO_VIDEO_MEMORY ((NT_STATUS)0xC01E0100)   /* STATUS_GRAPHICS_NO_VIDEO_MEMORY */
#define MAX_NODES   8                      /* engines (DXGK_DRIVERCAPS' GpuEngineTopology) */
#define MAX_INFLIGHT 16                    /* DMA buffers one node has at the driver at once */
#define MAX_DMA_PRIV 4096                  /* a submission's private driver data */
#define MAX_LEGACY_DMA_PRIV (64u * 1024u)
#define MAX_LEGACY_COMMAND_BYTES (4u * 1024u * 1024u)
#define MAX_LEGACY_DMA_LIST 4096u
#define RANGE_PAGES 0xFFFFFFFFu            /* a range's "allocation": pages VidMm mapped itself (a fence's) */
#define QUANTUM_TICKS 20                   /* a buffer's run before another context's work preempts it (200 ms) */
#define TDR_TICKS   200                    /* Windows' TdrDelay: 2 s for a preemption, or of one buffer alone */
#define ST_DEVICE_REMOVED ((NT_STATUS)0xC00002B6)    /* STATUS_DEVICE_REMOVED: a lost context's calls */

typedef struct DxgkDriver {
    struct DxgkDriver *next;
    NT_DRIVER_OBJECT  *obj;
    char               service[64];
    KMDDOD_INITIALIZATION_DATA ddi;        /* a display-only driver's, or a full one's entries of the same names */
    DRIVER_INITIALIZATION_DATA full;       /* a full driver's (render) */
    bool               render;
    NT_UNICODE_STRING  regpath;
    NT_WCHAR           regbuf[160];
    int                adapters;
} DxgkDriver;

enum DxgkCallbackTrace {
    TRACE_DEVICE_INFO, TRACE_READ_PCI, TRACE_WRITE_PCI, TRACE_MAP, TRACE_UNMAP,
    TRACE_IRQ, TRACE_QUEUE_DPC, TRACE_DPC, TRACE_SYNC, TRACE_NOTIFY_IRQ, TRACE_NOTIFY_DPC,
    TRACE_CALLBACK_COUNT,
};

typedef struct DxgkAdapter {
    struct DxgkAdapter *next;
    DxgkDriver        *drv;
    NT_DEVICE_OBJECT  *fdo, *pdo, *lower;
    void              *ctx;                /* the driver's (DxgkDdiAddDevice) */
    DXGKRNL_INTERFACE  cb;
    UINT32             traced_unsupported;  /* one checkpoint per unavailable callback */
    UINT32             callback_traces[TRACE_CALLBACK_COUNT];
    NT_CM_RESOURCE_LIST *xlat;
    NT_UNICODE_STRING  device_regpath;
    NT_WCHAR           device_regbuf[260];
    NT_KEVENT          lock;               /* a mutex: DDI calls one at a time */
    NT_KDPC            dpc;
    unsigned int       sources;
    D3DDDI_VIDEO_PRESENT_TARGET_ID target;
    bool               started, shown;     /* (shown: offered to the display layer) */
    bool               firmware_uma, display_committed;
    DisplayWddm        disp;
    DxgkLegacyPrimary  *primary, *failed_primary;
    DisplayMode        modes[MAX_MODES];
    int                nmodes;
    D3DKMDT_VIDPN_TARGET_MODE edid_mode;   /* verified timing matching the boot panel */
    /* the driver's own mode infos for them, and its target modes: what a
     * VidPN to commit pins (a driver checks every field of its own) */
    D3DKMDT_VIDPN_SOURCE_MODE smode[MAX_MODES];
    D3DKMDT_VIDPN_TARGET_MODE tmode[MAX_MODES];
    int                ntmodes;
    DisplayMode        cur;
    struct { void *va; UINT64 len; } map[MAX_MAPS];
    /* a render adapter's */
    UINT32             luid;               /* (its LowPart; HighPart 0) */
    NT_GUID            guid;               /* unchanged across stop/start of this adapter */
    int                wddm;               /* DXGK_WDDMVERSION */
    DxgkLegacyMemory   legacy_mem;
    int                nseg;
    struct { UINT64 size, used; UINT32 flags; } seg[MAX_SEGS];   /* (segment n + 1) */
    struct DxgkDev    *devs;
    struct DxgkAlloc  *allocs;
    struct DxgkGlobal *globals;            /* its allocations (each open on one device or more, or shared) */
    /* its GPU virtual addresses (gpummu: the driver said GpuMmuSupported and
     * its page tables are ones VidMm can make) */
    bool               gpummu;
    int                levels;             /* page table levels, 0 the root */
    UINT32             vabits;
    struct { UINT32 bits, shift, entries; } lvl[MAX_LEVELS];
    void              *pbuf;               /* the paging buffer DxgkDdiBuildPagingBuffer writes into */
    UINT32             pbuf_size;
    struct DxgkProc   *procs;
    /* its scheduler (VidSch): contexts, each node's DMA buffers at the
     * driver (in fence order), and the thread that runs them */
    void              *intr;               /* its interrupt, connected (IoConnectInterruptEx) */
    bool               sched;
    bool               physical_dma;
    int                nodes;
    struct DxgkCtx    *ctxs;
    struct DxgkCtx    *paging_ctx;         /* owns the WDDM 1.x global paging lane */
    struct DxgkCtx    *unsafe_contexts;    /* KMD context lifetimes pinned until PCI stop */
    UINT32             paging_node;
    UINT64             legacy_dma_limit;
    struct LegacyRenderDma *unsafe_render_dma;
    int                preempt;        /* PreemptionCaps.Graphics (D3DKMDT_GRAPHICS_PREEMPTION_*) */
    bool               engine_tdr;         /* SupportPerEngineTDR: DxgkDdiResetEngine */
    struct {
        UINT32             next_id;        /* the last SubmissionFenceId given */
        UINT32             last_submit;    /* latest DMA ID published to the interrupt side */
        volatile UINT32    done;           /* the last one the driver reported (DMA_COMPLETED) */
        struct DxgkPacket *head, *tail;
        int                n;
        UINT64             since;          /* (ticks) when the first unfinished buffer's turn began */
        bool               unsafe;         /* physical DMA could not be stopped */
        UINT32             preempt_id;     /* a preemption asked for: its fence ID (0: none) */
        UINT64             preempt_at;
        volatile UINT32    preempted;      /* DMA_PREEMPTED's PreemptionFenceId (0: none) */
        volatile UINT32    fault;          /* DMA_FAULTED's FaultedFenceId (0: none) */
        volatile NT_STATUS fault_status;
    } node[MAX_NODES];
    volatile int       moved;              /* the GPU wrote monitored fences (an interrupt said so) */
    volatile bool      busy;               /* buffers at the driver: the thread looks at the clock */
    NT_KEVENT          sch_lock;           /* a mutex: the contexts' queues and the nodes' lists */
    NT_KEVENT          sch_ev, sch_progress, sch_dead;
    volatile bool      sch_stop;
} DxgkAdapter;

/* A page table VidMm made: one page of system memory, and (above the
 * leaves) the tables its entries point to */
typedef struct DxgkTable {
    PADDR              pa;
    struct DxgkTable **child;
} DxgkTable;

/* A range of a process's GPU virtual addresses: reserved, or mapped to
 * (part of) an allocation */
typedef struct DxgkRange {
    struct DxgkRange *next;                /* (in address order) */
    UINT64           base, size;
    UINT32           alloc;                /* dxgkrnl's handle; 0: reserved only */
} DxgkRange;

/* A process's view of an adapter: the driver's process object and the
 * address space the process's devices share */
typedef struct DxgkProc {
    struct DxgkProc *next;
    void            *owner;                /* the NovaOS process */
    void            *kmd;                  /* the driver's (DxgkDdiCreateProcess) */
    int              devices;
    DxgkTable       *root;
    DxgkRange       *ranges;
} DxgkProc;

/* A render adapter's device and allocations: dxgkrnl's handle for each,
 * and the driver's */
typedef struct DxgkDev {
    struct DxgkDev *next;
    UINT32          handle;
    void           *kmd;
    DxgkProc       *proc;
    bool            closing;
} DxgkDev;

/* A context's queued work: a DMA buffer, fences to signal, or fences to wait for */
enum { PK_DMA, PK_SIGNAL, PK_WAIT };
typedef struct DxgkPacket {
    struct DxgkPacket *next;
    struct DxgkCtx    *ctx;                /* (NULL: its context went while the GPU had it) */
    int                kind;
    UINT64             va;                 /* PK_DMA: the buffer */
    UINT32             size, fence_id;
    void              *priv;
    UINT32             priv_size;
    DxgkPhysicalDma   *physical;
    bool               may_dma;
    NT_STATUS          dma_error;
    int                n;                  /* PK_SIGNAL, PK_WAIT: the fences (referenced) and their values */
    void             **fence;
    UINT64            *value;
} DxgkPacket;

typedef struct DxgkCtx {
    struct DxgkCtx *next;
    UINT32          handle;
    struct DxgkDev *dev;
    void           *kmd;                   /* the driver's (DxgkDdiCreateContext) */
    UINT32          node, priv_max, dma_max, dma_segments;
    UINT32          allocation_max, patch_max;
    DxgkPacket     *head, *tail;           /* queued, not yet at the driver */
    int             inflight;              /* its DMA buffers at the driver */
    bool            closing;
    bool            lost;                  /* its buffer hung or faulted: reset, nothing more runs */
} DxgkCtx;

/* An allocation the driver made (DxgkDdiCreateAllocation), with its place
 * in a segment: one per allocation however many devices have it open
 * (its creator's, and those of the processes it was shared with) */
typedef struct {
    void *kmd;
    UINT32 refs;
} DxgkLegacyResource;

typedef struct DxgkGlobal {
    struct DxgkGlobal *next;
    UINT32          handle;                /* (for a share: um_d3dkmt.c's NT handle object holds it) */
    int             refs;                  /* the opens, and each share's */
    void           *kmd;                   /* the driver's hAllocation */
    void           *kmd_resource;          /* native resource for the single-allocation legacy path */
    DxgkLegacyResource *batch_resource;    /* shared by all leaves of a batched resource */
    void           *resource_priv;
    UINT32          resource_priv_size;
    UINT64          size;
    int             seg;                   /* (an index into seg[]) */
    DxgkLegacyRange legacy_range;
    bool            legacy_writable, legacy_cpu_visible, legacy_protected, legacy_swizzled;
    void           *priv;                  /* the private driver data it was made with (DxgkDdiOpenAllocation's) */
    UINT32          priv_size;
} DxgkGlobal;

/* An allocation open on a device: dxgkrnl's handle and the driver's */
typedef struct DxgkAlloc {
    struct DxgkAlloc *next;
    UINT32          handle;
    DxgkDev        *dev;
    DxgkGlobal     *g;
    void           *devspec;               /* the driver's hDeviceSpecificAllocation */
    UINT32          pins;                   /* held by scheduler packets (atomic) */
    bool            closing;
    bool            quarantined;            /* may still be accessed by DMA (atomic) */
    bool            cpu_access;             /* CPU has a writable staging view */
    bool            swizzle_acquired;
    UINT32          swizzle_id, swizzle_private;
    UINT64          swizzle_phys, swizzle_bytes;
} DxgkAlloc;

static DxgkDriver  *g_drivers;
static KSpinLock    g_drivers_lock = KSPINLOCK_INIT;
static DxgkAdapter *g_adapters;
static NT_DRIVER_OBJECT g_dxgk;           /* owns \Device\DxgKrnl */
static NT_KEVENT    g_render;              /* a mutex: the adapter list, starts and stops, render calls */
static const DxgkFenceOps *g_fops;        /* um_d3dkmt.c's fences */
static UINT32       g_handles = 0x40000000u;
static UINT32       g_luids = 0x2000u;     /* (Basic Render's is 0x1000) */

typedef struct LegacyRenderDma {
    struct LegacyRenderDma *next;
    DxgkAdapter *adapter;
    PADDR phys;
    UINT32 pages, pin_count;
    DxgkLegacyPin **pins;
} LegacyRenderDma;

static void release_legacy_dma_backing(LegacyRenderDma *dma)
{
    if (dma->phys) pmm_free_pages(dma->phys, dma->pages);
    kfree(dma);
}

static void release_legacy_render_dma(void *owner, NT_STATUS status, bool safe)
{
    (void)status;
    LegacyRenderDma *dma = owner;
    for (UINT32 i = 0; i < dma->pin_count; i++)
        if (dma->pins[i]) DxgkRenderUnpinLegacyAllocation(dma->pins[i], safe);
    if (safe) { release_legacy_dma_backing(dma); return; }
    LegacyRenderDma **list = &dma->adapter->unsafe_render_dma;
    LegacyRenderDma *head = __atomic_load_n(list, __ATOMIC_RELAXED);
    do { dma->next = head; } while (!__atomic_compare_exchange_n(list, &head, dma, false,
                                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

static DxgkDriver *driver_of(NT_DRIVER_OBJECT *obj)
{
    IrqState irq = spin_lock_irqsave(&g_drivers_lock);
    DxgkDriver *driver = g_drivers;
    while (driver && driver->obj != obj) driver = driver->next;
    spin_unlock_irqrestore(&g_drivers_lock, irq);
    return driver;
}

static void lock(DxgkAdapter *a) { nt_KeWaitForSingleObject(&a->lock, 0, 0, 0, NULL); }
static void unlock(DxgkAdapter *a) { nt_KeSetEvent(&a->lock, 0, 0); }
static void render_lock(void) { nt_KeWaitForSingleObject(&g_render, 0, 0, 0, NULL); }
static void render_unlock(void) { nt_KeSetEvent(&g_render, 0, 0); }
static void sch_lock(DxgkAdapter *a) { nt_KeWaitForSingleObject(&a->sch_lock, 0, 0, 0, NULL); }
static void sch_unlock(DxgkAdapter *a) { nt_KeSetEvent(&a->sch_lock, 0, 0); }

/* -----------------------------------------------------------------------
 * The VidPN manager: VidPNs, their topology and mode sets
 * ----------------------------------------------------------------------- */
typedef struct {
    bool  target;                          /* a target mode set (else a source one) */
    bool  assigned;                        /* belongs to a VidPN (else freed when released) */
    bool  retired;                         /* replaced by an assigned one: freed with the VidPN */
    int   n, pinned;                       /* pinned: an index, or -1 */
    UINT32 next_id;                        /* what CreateNewModeInfo numbers the next one */
    union {
        D3DKMDT_VIDPN_SOURCE_MODE s[MAX_MODES];
        D3DKMDT_VIDPN_TARGET_MODE t[MAX_MODES];
    };
} ModeSet;

typedef struct {
    D3DKMDT_VIDPN_PRESENT_PATH path[MAX_PATHS];
    int      npaths;
    ModeSet *src[MAX_IDS];
    struct { UINT32 id; ModeSet *modes; } tgt[MAX_IDS];
    unsigned int ntargets;
    ModeSet *retired[2 * MAX_IDS];         /* (sets the driver may still hold a handle to) */
} VidPn;

static ModeSet *modeset_new(bool target)
{
    ModeSet *m = kzalloc(sizeof(*m));
    if (m) { m->target = target; m->pinned = -1; }
    return m;
}

static VidPn *vidpn_new(void) { return kzalloc(sizeof(VidPn)); }

static void vidpn_free(VidPn *v)
{
    if (!v) return;
    for (int i = 0; i < MAX_IDS; i++) kfree(v->src[i]);
    for (unsigned int i = 0; i < v->ntargets; i++) kfree(v->tgt[i].modes);
    for (int i = 0; i < 2 * MAX_IDS; i++) kfree(v->retired[i]);
    kfree(v);
}

/* (a mode info the set holds, as opposed to one CreateNewModeInfo made) */
static bool in_set(const ModeSet *m, const void *p)
{
    const UINT8 *b = (const UINT8 *)(m->target ? (const void *)m->t : (const void *)m->s);
    size_t each = m->target ? sizeof(m->t[0]) : sizeof(m->s[0]);
    return (const UINT8 *)p >= b && (const UINT8 *)p < b + MAX_MODES * each;
}

/* ---- topology ---- */
static NT_API NT_STATUS topo_num_paths(D3DKMDT_HVIDPNTOPOLOGY h, unsigned long long *n)
{
    *n = (unsigned long long)((VidPn *)h)->npaths;
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS topo_num_from_source(D3DKMDT_HVIDPNTOPOLOGY h, D3DDDI_VIDEO_PRESENT_SOURCE_ID s,
                                             unsigned long long *n)
{
    VidPn *v = h;
    *n = 0;
    for (int i = 0; i < v->npaths; i++) if (v->path[i].VidPnSourceId == s) (*n)++;
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS topo_enum_targets(D3DKMDT_HVIDPNTOPOLOGY h, D3DDDI_VIDEO_PRESENT_SOURCE_ID s,
                                          unsigned long long index, D3DDDI_VIDEO_PRESENT_TARGET_ID *t)
{
    VidPn *v = h;
    for (int i = 0; i < v->npaths; i++)
        if (v->path[i].VidPnSourceId == s && index-- == 0) { *t = v->path[i].VidPnTargetId; return NT_STATUS_SUCCESS; }
    return NT_STATUS_INVALID_PARAMETER;
}

static NT_API NT_STATUS topo_source_from_target(D3DKMDT_HVIDPNTOPOLOGY h, D3DDDI_VIDEO_PRESENT_TARGET_ID t,
                                                D3DDDI_VIDEO_PRESENT_SOURCE_ID *s)
{
    VidPn *v = h;
    for (int i = 0; i < v->npaths; i++)
        if (v->path[i].VidPnTargetId == t) { *s = v->path[i].VidPnSourceId; return NT_STATUS_SUCCESS; }
    return STATUS_GRAPHICS_PATH_NOT_IN_TOPOLOGY;
}

static NT_API NT_STATUS topo_acquire_path(D3DKMDT_HVIDPNTOPOLOGY h, D3DDDI_VIDEO_PRESENT_SOURCE_ID s,
                                          D3DDDI_VIDEO_PRESENT_TARGET_ID t, const D3DKMDT_VIDPN_PRESENT_PATH **out)
{
    VidPn *v = h;
    for (int i = 0; i < v->npaths; i++)
        if (v->path[i].VidPnSourceId == s && v->path[i].VidPnTargetId == t) { *out = &v->path[i]; return NT_STATUS_SUCCESS; }
    *out = NULL;
    return STATUS_GRAPHICS_PATH_NOT_IN_TOPOLOGY;
}

static NT_API NT_STATUS topo_first_path(D3DKMDT_HVIDPNTOPOLOGY h, const D3DKMDT_VIDPN_PRESENT_PATH **out)
{
    VidPn *v = h;
    *out = v->npaths ? &v->path[0] : NULL;
    return v->npaths ? NT_STATUS_SUCCESS : STATUS_GRAPHICS_DATASET_IS_EMPTY;
}

static NT_API NT_STATUS topo_next_path(D3DKMDT_HVIDPNTOPOLOGY h, const D3DKMDT_VIDPN_PRESENT_PATH *cur,
                                       const D3DKMDT_VIDPN_PRESENT_PATH **next)
{
    VidPn *v = h;
    int i = (int)(cur - v->path) + 1;
    if (cur < v->path || i <= 0 || i > v->npaths) return NT_STATUS_INVALID_PARAMETER;
    *next = i < v->npaths ? &v->path[i] : NULL;
    return i < v->npaths ? NT_STATUS_SUCCESS : STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET;
}

/* The driver says which scalings and rotations the path can do */
static NT_API NT_STATUS topo_update_support(D3DKMDT_HVIDPNTOPOLOGY h, const D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    VidPn *v = h;
    for (int i = 0; i < v->npaths; i++)
        if (v->path[i].VidPnSourceId == p->VidPnSourceId && v->path[i].VidPnTargetId == p->VidPnTargetId) {
            v->path[i].ContentTransformation.ScalingSupport = p->ContentTransformation.ScalingSupport;
            v->path[i].ContentTransformation.RotationSupport = p->ContentTransformation.RotationSupport;
            return NT_STATUS_SUCCESS;
        }
    return STATUS_GRAPHICS_PATH_NOT_IN_TOPOLOGY;
}

static NT_API NT_STATUS topo_release_path(D3DKMDT_HVIDPNTOPOLOGY h, const D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    VidPn *v = h;
    if (p && (p < v->path || p >= v->path + MAX_PATHS)) kfree((void *)p);   /* (a new one never added) */
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS topo_new_path(D3DKMDT_HVIDPNTOPOLOGY h, D3DKMDT_VIDPN_PRESENT_PATH **out)
{
    (void)h;
    *out = kzalloc(sizeof(**out));
    return *out ? NT_STATUS_SUCCESS : NT_STATUS_NO_MEMORY;
}

static NT_API NT_STATUS topo_add_path(D3DKMDT_HVIDPNTOPOLOGY h, D3DKMDT_VIDPN_PRESENT_PATH *p)
{
    VidPn *v = h;
    if (v->npaths >= MAX_PATHS || p->VidPnSourceId >= MAX_IDS || p->VidPnTargetId == UINT32_MAX)
        return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    v->path[v->npaths++] = *p;
    kfree(p);                                         /* (the topology owns it now) */
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS topo_remove_path(D3DKMDT_HVIDPNTOPOLOGY h, D3DDDI_VIDEO_PRESENT_SOURCE_ID s,
                                         D3DDDI_VIDEO_PRESENT_TARGET_ID t)
{
    VidPn *v = h;
    for (int i = 0; i < v->npaths; i++)
        if (v->path[i].VidPnSourceId == s && v->path[i].VidPnTargetId == t) {
            memmove(&v->path[i], &v->path[i + 1], (size_t)(v->npaths - i - 1) * sizeof(v->path[0]));
            v->npaths--;
            return NT_STATUS_SUCCESS;
        }
    return STATUS_GRAPHICS_PATH_NOT_IN_TOPOLOGY;
}

static const DXGK_VIDPNTOPOLOGY_INTERFACE g_topology_if = {
    topo_num_paths, topo_num_from_source, topo_enum_targets, topo_source_from_target, topo_acquire_path,
    topo_first_path, topo_next_path, topo_update_support, topo_release_path, topo_new_path, topo_add_path,
    topo_remove_path,
};

/* ---- mode sets (one set of functions for both kinds: the modes differ in size) ---- */
static void *mode_at(ModeSet *m, int i) { return m->target ? (void *)&m->t[i] : (void *)&m->s[i]; }
static UINT32 mode_id(ModeSet *m, const void *p)
{
    return m->target ? ((const D3DKMDT_VIDPN_TARGET_MODE *)p)->Id : ((const D3DKMDT_VIDPN_SOURCE_MODE *)p)->Id;
}

static NT_API NT_STATUS ms_num(void *h, unsigned long long *n) { *n = (unsigned long long)((ModeSet *)h)->n; return 0; }

static NT_API NT_STATUS ms_first(void *h, const void **out)
{
    ModeSet *m = h;
    *out = m->n ? mode_at(m, 0) : NULL;
    return m->n ? NT_STATUS_SUCCESS : STATUS_GRAPHICS_DATASET_IS_EMPTY;
}

static NT_API NT_STATUS ms_next(void *h, const void *cur, const void **next)
{
    ModeSet *m = h;
    if (!in_set(m, cur)) return NT_STATUS_INVALID_PARAMETER;
    int i = (int)(((const UINT8 *)cur - (const UINT8 *)mode_at(m, 0)) /
                  (m->target ? sizeof(m->t[0]) : sizeof(m->s[0]))) + 1;
    *next = i < m->n ? mode_at(m, i) : NULL;
    return i < m->n ? NT_STATUS_SUCCESS : STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET;
}

/* (no mode pinned: success and NULL, as KMDOD expects) */
static NT_API NT_STATUS ms_pinned(void *h, const void **out)
{
    ModeSet *m = h;
    *out = m->pinned >= 0 ? mode_at(m, m->pinned) : NULL;
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS ms_release(void *h, const void *p)
{
    if (p && !in_set(h, p)) kfree((void *)p);         /* (a new one never added) */
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS ms_new(void *h, void **out)
{
    ModeSet *m = h;
    *out = kzalloc(m->target ? sizeof(m->t[0]) : sizeof(m->s[0]));
    if (!*out) return NT_STATUS_NO_MEMORY;
    /* (numbered by dxgkrnl, as Windows' is: a driver does not set Id) */
    UINT32 id = 0x100 + m->next_id++;
    if (m->target) ((D3DKMDT_VIDPN_TARGET_MODE *)*out)->Id = id;
    else ((D3DKMDT_VIDPN_SOURCE_MODE *)*out)->Id = id;
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS ms_add(void *h, const void *p)
{
    ModeSet *m = h;
    if (m->n >= MAX_MODES) return NT_STATUS_INSUFFICIENT_RESOURCES;
    for (int i = 0; i < m->n; i++)
        if (mode_id(m, mode_at(m, i)) == mode_id(m, p)) return STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET;
    memcpy(mode_at(m, m->n++), p, m->target ? sizeof(m->t[0]) : sizeof(m->s[0]));
    kfree((void *)p);                                 /* (the set owns it now) */
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS ms_pin(void *h, UINT32 id)
{
    ModeSet *m = h;
    for (int i = 0; i < m->n; i++) if (mode_id(m, mode_at(m, i)) == id) { m->pinned = i; return NT_STATUS_SUCCESS; }
    return NT_STATUS_INVALID_PARAMETER;
}

static const DXGK_VIDPNSOURCEMODESET_INTERFACE g_source_if = {
    (void *)ms_num, (void *)ms_first, (void *)ms_next, (void *)ms_pinned, (void *)ms_release, (void *)ms_new,
    (void *)ms_add, (void *)ms_pin,
};
static const DXGK_VIDPNTARGETMODESET_INTERFACE g_target_if = {
    (void *)ms_num, (void *)ms_first, (void *)ms_next, (void *)ms_pinned, (void *)ms_release, (void *)ms_new,
    (void *)ms_add, (void *)ms_pin,
};

/* ---- the VidPN ---- */
static NT_API NT_STATUS vp_topology(D3DKMDT_HVIDPN h, D3DKMDT_HVIDPNTOPOLOGY *t, const DXGK_VIDPNTOPOLOGY_INTERFACE **i)
{
    *t = h;
    *i = &g_topology_if;
    return NT_STATUS_SUCCESS;
}

/* Target identifiers are supplied by the miniport. Use them as keys, not indices. */
static ModeSet **target_slot(VidPn *v, UINT32 id, bool create)
{
    for (unsigned int i = 0; i < v->ntargets; i++)
        if (v->tgt[i].id == id) return &v->tgt[i].modes;
    if (!create || id == UINT32_MAX || v->ntargets == MAX_IDS) return NULL;
    unsigned int i = v->ntargets++;
    v->tgt[i].id = id;
    return &v->tgt[i].modes;
}

static ModeSet **slot(VidPn *v, bool target, UINT32 id)
{
    if (target) return target_slot(v, id, true);
    return id < MAX_IDS ? &v->src[id] : NULL;
}

static NT_STATUS acquire_set(VidPn *v, bool target, UINT32 id, void **h)
{
    ModeSet **s = slot(v, target, id);
    if (!s) return target ? STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET : STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    if (!*s) {                                        /* (an empty set until the driver assigns one) */
        *s = modeset_new(target);
        if (!*s) return NT_STATUS_NO_MEMORY;
        (*s)->assigned = true;
    }
    *h = *s;
    return NT_STATUS_SUCCESS;
}

static NT_STATUS new_set(bool target, UINT32 id, void **h)
{
    if (target && id == UINT32_MAX) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    if (!target && id >= MAX_IDS) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    *h = modeset_new(target);
    return *h ? NT_STATUS_SUCCESS : NT_STATUS_NO_MEMORY;
}

static NT_STATUS assign_set(VidPn *v, bool target, UINT32 id, ModeSet *m)
{
    ModeSet **s = slot(v, target, id);
    if (!s || !m || m->target != target) return NT_STATUS_INVALID_PARAMETER;
    if (*s && *s != m) {                              /* (KMDOD releases the old set after assigning) */
        int i = 0;
        while (i < 2 * MAX_IDS && v->retired[i]) i++;
        if (i < 2 * MAX_IDS) { (*s)->assigned = false; (*s)->retired = true; v->retired[i] = *s; }
        else kfree(*s);
    }
    m->assigned = true;
    *s = m;
    return NT_STATUS_SUCCESS;
}

static NT_STATUS release_set(ModeSet *m)
{
    if (m && !m->assigned && !m->retired) kfree(m);
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS vp_acq_src(D3DKMDT_HVIDPN h, UINT32 id, void **ms, const DXGK_VIDPNSOURCEMODESET_INTERFACE **i)
{
    *i = &g_source_if;
    return acquire_set(h, false, id, ms);
}
static NT_API NT_STATUS vp_rel_src(D3DKMDT_HVIDPN h, void *ms) { (void)h; return release_set(ms); }
static NT_API NT_STATUS vp_new_src(D3DKMDT_HVIDPN h, UINT32 id, void **ms, const DXGK_VIDPNSOURCEMODESET_INTERFACE **i)
{
    (void)h;
    *i = &g_source_if;
    return new_set(false, id, ms);
}
static NT_API NT_STATUS vp_asg_src(D3DKMDT_HVIDPN h, UINT32 id, void *ms) { return assign_set(h, false, id, ms); }
static NT_API NT_STATUS vp_msaa(D3DKMDT_HVIDPN h, UINT32 id, unsigned long long n, const void *m)
{
    (void)h; (void)id; (void)n; (void)m;
    return NT_STATUS_SUCCESS;                         /* (display-only: no multisampling) */
}
static NT_API NT_STATUS vp_acq_tgt(D3DKMDT_HVIDPN h, UINT32 id, void **ms, const DXGK_VIDPNTARGETMODESET_INTERFACE **i)
{
    *i = &g_target_if;
    return acquire_set(h, true, id, ms);
}
static NT_API NT_STATUS vp_rel_tgt(D3DKMDT_HVIDPN h, void *ms) { (void)h; return release_set(ms); }
static NT_API NT_STATUS vp_new_tgt(D3DKMDT_HVIDPN h, UINT32 id, void **ms, const DXGK_VIDPNTARGETMODESET_INTERFACE **i)
{
    (void)h;
    *i = &g_target_if;
    return new_set(true, id, ms);
}
static NT_API NT_STATUS vp_asg_tgt(D3DKMDT_HVIDPN h, UINT32 id, void *ms) { return assign_set(h, true, id, ms); }

static const DXGK_VIDPN_INTERFACE g_vidpn_if = {
    DXGK_VIDPN_INTERFACE_VERSION_V1, vp_topology, (void *)vp_acq_src, (void *)vp_rel_src, (void *)vp_new_src,
    (void *)vp_asg_src, vp_msaa, (void *)vp_acq_tgt, (void *)vp_rel_tgt, (void *)vp_new_tgt, (void *)vp_asg_tgt,
};

/* A VidPN with one path, source 0 to @target; with @w x @h, that mode
 * pinned on both ends (a VidPN to commit), else no modes (one for the
 * driver to fill with what it can do) */
static VidPn *vidpn_one(D3DDDI_VIDEO_PRESENT_TARGET_ID target, int w, int h, const D3DKMDT_VIDPN_SOURCE_MODE *src,
                        const D3DKMDT_VIDPN_TARGET_MODE *tgt)
{
    VidPn *v = vidpn_new();
    if (!v || target == UINT32_MAX) { kfree(v); return NULL; }
    ModeSet **target_modes = target_slot(v, target, true);
    D3DKMDT_VIDPN_PRESENT_PATH *p = &v->path[v->npaths++];
    p->VidPnSourceId = 0;
    p->VidPnTargetId = target;
    p->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
    p->ContentTransformation.Scaling = D3DKMDT_VPPS_IDENTITY;
    p->ContentTransformation.ScalingSupport = 1;     /* identity */
    p->ContentTransformation.Rotation = D3DKMDT_VPPR_IDENTITY;
    p->ContentTransformation.RotationSupport = 1;
    p->VidPnTargetColorBasis = D3DKMDT_CB_SCRGB;   /* (what Windows' dxgkrnl gives a display-only driver: */
    p->GammaRamp.Type = 1;                          /* KMDOD-derived ones such as viogpudo check both) D3DDDI_GAMMARAMP_DEFAULT */
    p->Content = D3DKMDT_VPPC_GRAPHICS;
    if (w <= 0) return v;
    ModeSet *s = modeset_new(false), *t = modeset_new(true);
    if (!s || !t) { kfree(s); kfree(t); vidpn_free(v); return NULL; }
    D3DKMDT_VIDPN_SOURCE_MODE *sm = &s->s[s->n++];
    sm->Id = 0;
    sm->Type = D3DKMDT_RMT_GRAPHICS;
    sm->Format.Graphics.PrimSurfSize = (D3DKMDT_2DREGION){ (UINT32)w, (UINT32)h };
    sm->Format.Graphics.VisibleRegionSize = sm->Format.Graphics.PrimSurfSize;
    sm->Format.Graphics.Stride = (UINT32)w * 4;
    sm->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
    sm->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
    sm->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
    s->pinned = 0;
    D3DKMDT_VIDPN_TARGET_MODE *tm = &t->t[t->n++];
    tm->Id = 0;
    tm->VideoSignalInfo.VideoStandard = D3DKMDT_VSS_OTHER;
    tm->VideoSignalInfo.TotalSize = tm->VideoSignalInfo.ActiveSize = (D3DKMDT_2DREGION){ (UINT32)w, (UINT32)h };
    tm->VideoSignalInfo.VSyncFreq = (D3DDDI_RATIONAL){ 60000, 1000 };
    tm->VideoSignalInfo.HSyncFreq = (D3DDDI_RATIONAL){ 60000u * (UINT32)h, 1000 };
    tm->VideoSignalInfo.PixelRate = (UINT64)w * h * 60;
    tm->VideoSignalInfo.ScanLineOrdering = 1;       /* progressive */
    tm->Preference = D3DKMDT_MP_PREFERRED;
    if (src) { *sm = *src; sm->Id = 0; }             /* (the driver's own, as it offered them) */
    if (tgt) { *tm = *tgt; tm->Id = 0; }
    s->next_id = t->next_id = 1;
    t->pinned = 0;
    s->assigned = t->assigned = true;
    v->src[0] = s;
    *target_modes = t;
    return v;
}

/* -----------------------------------------------------------------------
 * The callbacks (DXGKRNL_INTERFACE)
 * ----------------------------------------------------------------------- */
static DxgkAdapter *adapter_of(void *h)
{
    for (DxgkAdapter *a = g_adapters; a; a = a->next) if (a == h) return a;
    return NULL;
}

static NtDriverTrace trace_callback(DxgkAdapter *a, enum DxgkCallbackTrace kind, const char *name)
{
    if (!a || !NtDriverTraceEnabled()) return (NtDriverTrace){0};
    UINT32 *count = &a->callback_traces[kind];
    if (__atomic_load_n(count, __ATOMIC_RELAXED) >= 4 ||
        __atomic_fetch_add(count, 1, __ATOMIC_RELAXED) >= 4)
        return (NtDriverTrace){0};
    return NtDriverTraceBegin("wddm", a->drv->service, name);
}

static NT_API NT_STATUS cb_get_device_info(void *h, DXGK_DEVICE_INFO *info)
{
    DxgkAdapter *a = adapter_of(h);
    if (!a || !info) return NT_STATUS_INVALID_PARAMETER;
    NtDriverTrace trace = trace_callback(a, TRACE_DEVICE_INFO, "DxgkCbGetDeviceInformation");
    memset(info, 0, sizeof(*info));
    uint64_t total = 0;
    pmm_stats(&total, NULL, NULL);
    info->MiniportDeviceContext = a->ctx;
    info->PhysicalDeviceObject = a->pdo;
    info->DeviceRegistryPath = a->device_regpath;
    info->TranslatedResourceList = a->xlat;
    info->SystemMemorySize = (long long)(pmm_ram_pages() * PAGE_SIZE);
    info->HighestPhysicalAddress = total ? total * PAGE_SIZE - 1 : 0;
    NtDriverTracePoint(trace, "resource-lists", a->xlat ? a->xlat->Count : 0);
    NtDriverTracePoint(trace, "highest-physical-address", info->HighestPhysicalAddress);
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
    return NT_STATUS_SUCCESS;
}

static NT_STATUS config_space(void *h, unsigned int space, void *buf, unsigned int off,
                             unsigned int len, unsigned int *done, bool write)
{
    DxgkAdapter *a = adapter_of(h);
    if (done) *done = 0;
    NtDriverTrace trace = trace_callback(a, write ? TRACE_WRITE_PCI : TRACE_READ_PCI,
                                       write ? "DxgkCbWriteDeviceSpace" : "DxgkCbReadDeviceSpace");
    NtDriverTracePoint(trace, "space", space);
    NtDriverTracePoint(trace, "offset", off);
    NtDriverTracePoint(trace, "bytes", len);
    NT_STATUS status = NT_STATUS_NOT_SUPPORTED;
    if (a && space == DXGK_WHICHSPACE_CONFIG) {
        UINT32 n = NtPnpConfig(a->pdo, write, buf, off, len);
        if (done) *done = n;
        NtDriverTracePoint(trace, "transferred", n);
        status = n == len ? NT_STATUS_SUCCESS : NT_STATUS_UNSUCCESSFUL;
    }
    NtDriverTraceEnd(trace, status);
    return status;
}

static NT_API NT_STATUS cb_read_space(void *h, unsigned int space, void *buf, unsigned int off, unsigned int len,
                                      unsigned int *done)
{
    return config_space(h, space, buf, off, len, done, false);
}

static NT_API NT_STATUS cb_write_space(void *h, unsigned int space, void *buf, unsigned int off, unsigned int len,
                                       unsigned int *done)
{
    return config_space(h, space, buf, off, len, done, true);
}

static NT_STATUS map_memory(DxgkAdapter *a, DXGK_PHYSICAL_ADDRESS pa, unsigned int len, unsigned char io,
                            unsigned char user, int cache, void **va)
{
    if (!a || !va || user) return NT_STATUS_NOT_SUPPORTED;   /* (no mappings into a process yet) */
    if (io) { *va = (void *)pa; return NT_STATUS_SUCCESS; }   /* (x86 port I/O: the port number) */
    int i = 0;
    while (i < MAX_MAPS && a->map[i].va) i++;
    if (i == MAX_MAPS) return NT_STATUS_INSUFFICIENT_RESOURCES;
    *va = nt_MmMapIoSpace((INT64)pa, len, cache);
    if (!*va) return NT_STATUS_INSUFFICIENT_RESOURCES;
    a->map[i].va = *va;
    a->map[i].len = len;
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS cb_map_memory(void *h, DXGK_PHYSICAL_ADDRESS pa, unsigned int len, unsigned char io,
                                      unsigned char user, int cache, void **va)
{
    DxgkAdapter *a = adapter_of(h);
    NtDriverTrace trace = trace_callback(a, TRACE_MAP, "DxgkCbMapMemory");
    NtDriverTracePoint(trace, "physical-address", pa);
    NtDriverTracePoint(trace, "bytes", len);
    NtDriverTracePoint(trace, "io-space", io);
    NtDriverTracePoint(trace, "user-mode", user);
    NtDriverTracePoint(trace, "cache-type", cache);
    NT_STATUS status = map_memory(a, pa, len, io, user, cache, va);
    if (NT_SUCCESS_(status)) NtDriverTracePoint(trace, "virtual-address", (UINT64)(uintptr_t)*va);
    NtDriverTraceEnd(trace, status);
    return status;
}

static NT_API NT_STATUS cb_unmap_memory(void *h, void *va)
{
    DxgkAdapter *a = adapter_of(h);
    NtDriverTrace trace = trace_callback(a, TRACE_UNMAP, "DxgkCbUnmapMemory");
    NtDriverTracePoint(trace, "virtual-address", (UINT64)(uintptr_t)va);
    for (int i = 0; a && i < MAX_MAPS; i++)
        if (a->map[i].va == va) {
            nt_MmUnmapIoSpace(va, a->map[i].len);
            a->map[i].va = NULL;
            NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
            return NT_STATUS_SUCCESS;
        }
    NtDriverTraceEnd(trace, NT_STATUS_INVALID_PARAMETER);
    return NT_STATUS_INVALID_PARAMETER;
}

static NT_API void dpc_routine(NT_KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)a1; (void)a2;
    DxgkAdapter *a = ctx;
    if (a->drv->ddi.DxgkDdiDpcRoutine) {
        NtDriverTrace trace = trace_callback(a, TRACE_DPC, "DxgkDdiDpcRoutine");
        a->drv->ddi.DxgkDdiDpcRoutine(a->ctx);
        NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
    }
}

static NT_API unsigned char cb_queue_dpc(void *h)
{
    DxgkAdapter *a = adapter_of(h);
    if (!a) return 0;
    NtDriverTrace trace = trace_callback(a, TRACE_QUEUE_DPC, "DxgkCbQueueDpc");
    unsigned char queued = nt_KeInsertQueueDpc(&a->dpc, NULL, NULL);
    NtDriverTracePoint(trace, "queued", queued);
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
    return queued;
}

/* Under its interrupt's lock, at its IRQL (a driver without one: as it is) */
static NT_API NT_STATUS cb_synchronize(void *h, PKSYNCHRONIZE_ROUTINE fn, void *ctx, unsigned int msg, unsigned char *ret)
{
    DxgkAdapter *a = adapter_of(h);
    NtDriverTrace trace = trace_callback(a, TRACE_SYNC, "DxgkCbSynchronizeExecution");
    NtDriverTracePoint(trace, "message", msg);
    NtDriverTracePoint(trace, "line-interrupt", a && a->intr);
    unsigned char r = a && a->intr ? nt_KeSynchronizeExecution(a->intr, (NT_KSYNCHRONIZE_ROUTINE)fn, ctx) : fn(ctx);
    if (ret) *ret = r;
    NtDriverTracePoint(trace, "callback-result", r);
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
    return NT_STATUS_SUCCESS;
}

static void advance_dma_fence(DxgkAdapter *a, UINT32 node, UINT32 fence)
{
    UINT32 last = __atomic_load_n(&a->node[node].last_submit, __ATOMIC_ACQUIRE);
    if (!last || !fence || (INT32)(last - fence) < 0) return;
    UINT32 old = __atomic_load_n(&a->node[node].done, __ATOMIC_RELAXED);
    while ((INT32)(fence - old) > 0 &&
           !__atomic_compare_exchange_n(&a->node[node].done, &old, fence, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
}

/* The driver's interrupt routine says what its GPU did (at the interrupt's
 * IRQL: only noted here; the scheduler's thread acts on it after the DPC) */
static NT_API void cb_notify_interrupt(void *h, const void *data)
{
    DxgkAdapter *a = h;
    const DXGKARGCB_NOTIFY_INTERRUPT_DATA *d = data;
    if (!a || !d) return;
    NtDriverTrace trace = trace_callback(a, TRACE_NOTIFY_IRQ, "DxgkCbNotifyInterrupt");
    NtDriverTracePoint(trace, "interrupt-type", d->InterruptType);
    switch (d->InterruptType) {
    case DXGK_INTERRUPT_DMA_COMPLETED:              /* (WDDM 2.0: monitored fences are looked at on each) */
        if (d->DmaCompleted.NodeOrdinal < MAX_NODES)
            advance_dma_fence(a, d->DmaCompleted.NodeOrdinal, d->DmaCompleted.SubmissionFenceId);
        a->moved = 1;
        break;
    case DXGK_INTERRUPT_MONITORED_FENCE_SIGNALED:
        a->moved = 1;
        break;
    case DXGK_INTERRUPT_DMA_PREEMPTED:              /* (what it finished first, then the preemption's own ID) */
        if (d->DmaPreempted.NodeOrdinal < MAX_NODES) {
            unsigned int n = d->DmaPreempted.NodeOrdinal;
            advance_dma_fence(a, n, d->DmaPreempted.LastCompletedFenceId);
            __atomic_store_n(&a->node[n].preempted, d->DmaPreempted.PreemptionFenceId, __ATOMIC_RELEASE);
        }
        break;
    case DXGK_INTERRUPT_DMA_FAULTED:                /* (the scheduler resets the engine: its context is lost) */
        if (d->DmaFaulted.NodeOrdinal < MAX_NODES) {
            a->node[d->DmaFaulted.NodeOrdinal].fault_status = d->DmaFaulted.Status;
            __atomic_store_n(&a->node[d->DmaFaulted.NodeOrdinal].fault, d->DmaFaulted.FaultedFenceId, __ATOMIC_RELEASE);
        }
        a->moved = 1;
        break;
    }
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
}

/* The driver's DPC routine is done with what its interrupts reported */
static NT_API void cb_notify_dpc(void *h)
{
    DxgkAdapter *a = h;
    NtDriverTrace trace = trace_callback(a, TRACE_NOTIFY_DPC, "DxgkCbNotifyDpc");
    if (a && a->sched) nt_KeSetEvent(&a->sch_ev, 0, 0);
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
}

static NT_API unsigned char isr(void *intr, void *ctx)
{
    (void)intr;
    DxgkAdapter *a = ctx;
    NtDriverTrace trace = trace_callback(a, TRACE_IRQ, "DxgkDdiInterruptRoutine");
    unsigned char claimed = a->drv->ddi.DxgkDdiInterruptRoutine(a->ctx, 0);
    NtDriverTracePoint(trace, "claimed", claimed);
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
    return claimed;
}

static NT_API NT_STATUS cb_indicate_child(void *h, DXGK_CHILD_STATUS *st)
{
    DxgkAdapter *a = adapter_of(h);
    if (a && st && st->Type == StatusConnection)
        kprintf("[DXGK] %s: output %u %s\n", a->drv->service, st->ChildUid, st->HotPlug.Connected ? "connected" : "disconnected");
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS cb_present(void *h, void *params, unsigned char *present)
{
    (void)h; (void)params;
    if (present) *present = 1;
    return NT_STATUS_SUCCESS;
}

/* The driver's object behind one of dxgkrnl's handles (called from inside
 * a DDI the host made, g_render held) */
static NT_API void *cb_get_handle_data(const DXGKARGCB_GETHANDLEDATA *q)
{
    if (!q || q->Type != DXGK_HANDLE_ALLOCATION) return NULL;
    for (DxgkAdapter *a = g_adapters; a; a = a->next)
        for (DxgkAlloc *al = a->allocs; al; al = al->next)
            if (al->handle == q->hObject) return q->Flags & 1 ? al->devspec : al->g->kmd;
    return NULL;
}

static NT_STATUS unsupported_callback(DxgkAdapter *a, UINT32 bit, const char *name, UINT32 arg)
{
    if (a && NtDriverTraceEnabled() &&
        !(__atomic_fetch_or(&a->traced_unsupported, bit, __ATOMIC_RELAXED) & bit)) {
        NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, name);
        NtDriverTracePoint(trace, "request", arg);
        NtDriverTraceEnd(trace, NT_STATUS_NOT_SUPPORTED);
    }
    return NT_STATUS_NOT_SUPPORTED;
}

static NT_API NT_STATUS cb_eval_acpi(void *h, unsigned int uid, void *in, unsigned int in_len,
                                    void *out, unsigned int out_len)
{
    (void)in; (void)in_len; (void)out; (void)out_len;
    return unsupported_callback(h, 1u << 0, "DxgkCbEvalAcpiMethod", uid);
}

enum {
    DXGK_SERVICES_DEBUG_REPORT = 1,
    DXGK_SERVICES_TIMED_OPERATION = 2,
    DXGK_SERVICE_INTERFACE_VERSION_1 = 1,
    DXGK_DEBUG_REPORT_MAX_SIZE = 0xf800,
    DXGK_TIMED_OPERATION_MAX_100NS = 5 * 10000000,
};

typedef struct {
    UINT16 Size;
    UINT64 OwnerTag;
    UINT8 OsHandled, TimeoutTriggered;
    INT64 Timeout, StartTick;
} DXGK_TIMED_OPERATION;

typedef struct {
    NT_INTERFACE header;
    NT_STATUS (NT_API *start)(DXGK_TIMED_OPERATION *, const INT64 *, UINT8);
    NT_STATUS (NT_API *delay)(DXGK_TIMED_OPERATION *, char, UINT8, const INT64 *);
    NT_STATUS (NT_API *wait)(DXGK_TIMED_OPERATION *, void *, int, char, UINT8, const INT64 *);
} DXGK_TIMED_OPERATION_INTERFACE;

_Static_assert(sizeof(DXGK_TIMED_OPERATION) == 40, "WDDM timed operation ABI");
_Static_assert(sizeof(DXGK_TIMED_OPERATION_INTERFACE) == 56, "WDDM timed operation interface ABI");

/* The timed operation DDI uses relative intervals with either sign. */
static UINT64 timed_magnitude(INT64 value)
{
    return value < 0 ? 0 - (UINT64)value : (UINT64)value;
}

static NT_API NT_STATUS timed_start(DXGK_TIMED_OPERATION *op, const INT64 *timeout, UINT8 os_handled)
{
    if (!op || op->Size != sizeof(*op) || !timeout) return NT_STATUS_INVALID_PARAMETER;
    UINT64 duration = timed_magnitude(*timeout);
    if (duration > DXGK_TIMED_OPERATION_MAX_100NS) duration = DXGK_TIMED_OPERATION_MAX_100NS;
    op->OwnerTag = (UINT64)(uintptr_t)__builtin_return_address(0);
    op->OsHandled = os_handled;
    op->TimeoutTriggered = 0;
    op->Timeout = (INT64)duration;
    op->StartTick = (INT64)nt_KeQueryInterruptTimePrecise(NULL);
    NtDriverTrace trace = NtDriverTraceBlockingCall(op->OwnerTag, "TimedOperationStart", true);
    NtDriverTracePoint(trace, "operation", (UINT64)(uintptr_t)op);
    NtDriverTracePoint(trace, "budget-100ns", duration);
    NtDriverTracePoint(trace, "os-handled", os_handled);
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
    return NT_STATUS_SUCCESS;
}

static UINT64 timed_remaining(DXGK_TIMED_OPERATION *op)
{
    if (op->TimeoutTriggered) return 0;
    UINT64 now = nt_KeQueryInterruptTimePrecise(NULL);
    UINT64 elapsed = now >= (UINT64)op->StartTick ? now - (UINT64)op->StartTick : 0;
    if (elapsed < (UINT64)op->Timeout) return (UINT64)op->Timeout - elapsed;
    op->TimeoutTriggered = 1;
    if (NtDriverTraceEnabled())
        kprintf("[DXGK] timed operation expired (caller 0x%llx, OS handled %u)\n",
                (unsigned long long)op->OwnerTag, (unsigned)op->OsHandled);
    return 0;
}

static NT_API NT_STATUS timed_delay(DXGK_TIMED_OPERATION *op, char mode, UINT8 alertable, const INT64 *interval)
{
    if (!op || op->Size != sizeof(*op)) return NT_STATUS_INVALID_PARAMETER;
    UINT64 remaining = timed_remaining(op);
    if (!remaining) return NT_STATUS_TIMEOUT;
    UINT64 requested = interval ? timed_magnitude(*interval) : remaining;
    INT64 delay = -(INT64)(requested < remaining ? requested : remaining);
    NtDriverTrace trace = NtDriverTraceBlockingCall((UINT64)(uintptr_t)__builtin_return_address(0),
                                                   "TimedOperationDelay", true);
    NtDriverTracePoint(trace, "operation", (UINT64)(uintptr_t)op);
    NtDriverTracePoint(trace, "delay-100ns", (UINT64)-delay);
    NtDriverTracePoint(trace, "remaining-100ns", remaining);
    NT_STATUS status = nt_KeDelayExecutionThread(mode, alertable, &delay);
    if (status == NT_STATUS_SUCCESS && !timed_remaining(op)) status = NT_STATUS_TIMEOUT;
    NtDriverTraceEnd(trace, status);
    return status;
}

static NT_API NT_STATUS timed_wait(DXGK_TIMED_OPERATION *op, void *object, int reason, char mode,
                                  UINT8 alertable, const INT64 *timeout)
{
    if (!op || op->Size != sizeof(*op) || !object) return NT_STATUS_INVALID_PARAMETER;
    UINT64 remaining = timed_remaining(op);
    if (!remaining) return NT_STATUS_TIMEOUT;
    UINT64 requested = timeout ? timed_magnitude(*timeout) : remaining;
    INT64 wait = -(INT64)(requested < remaining ? requested : remaining);
    NtDriverTrace trace = NtDriverTraceBlockingCall((UINT64)(uintptr_t)__builtin_return_address(0),
                                                   "TimedOperationWaitForSingleObject", false);
    NtDriverTracePoint(trace, "operation", (UINT64)(uintptr_t)op);
    NtDriverTracePoint(trace, "object", (UINT64)(uintptr_t)object);
    NtDriverTracePoint(trace, "wait-100ns", (UINT64)-wait);
    NtDriverTracePoint(trace, "remaining-100ns", remaining);
    NT_STATUS status = nt_KeWaitForSingleObject(object, reason, mode, alertable, &wait);
    if (status == NT_STATUS_TIMEOUT) timed_remaining(op);
    NtDriverTraceEnd(trace, status);
    return status;
}

typedef struct {
    NT_INTERFACE header;
    void *(NT_API *create)(void *, UINT32, UINT64, UINT64, UINT64, UINT64);
    UINT8 (NT_API *secondary_data)(void *, const void *, UINT32);
    void (NT_API *complete)(void *);
} DXGK_DEBUG_REPORT_INTERFACE;

typedef struct {
    NtDriverTrace trace;
    UINT32 code, bytes;
    UINT64 payload_hash;
} DxgkDebugReport;

_Static_assert(sizeof(DXGK_DEBUG_REPORT_INTERFACE) == 56, "WDDM debug report interface ABI");

static NT_API void *debug_report_create(void *device, UINT32 code, UINT64 arg1, UINT64 arg2,
                                        UINT64 arg3, UINT64 reserved)
{
    (void)reserved;
    DxgkDebugReport *report = kzalloc(sizeof(*report));
    if (!report) return NULL;
    report->code = code;
    report->trace = NtDriverTraceBegin("wddm", "miniport", "DebugReport");
    NtDriverTracePoint(report->trace, "device-context", (UINT64)(uintptr_t)device);
    NtDriverTracePoint(report->trace, "code", code);
    NtDriverTracePoint(report->trace, "arg1", arg1);
    NtDriverTracePoint(report->trace, "arg2", arg2);
    NtDriverTracePoint(report->trace, "arg3", arg3);
    return report;
}

static NT_API UINT8 debug_report_data(void *handle, const void *data, UINT32 size)
{
    DxgkDebugReport *report = handle;
    if (!report || (size && !data) || size > DXGK_DEBUG_REPORT_MAX_SIZE) return 0;
    /* Boot diagnostics identify the replacement payload by length and digest. */
    const UINT8 *bytes = data;
    UINT64 hash = 14695981039346656037ull;
    for (UINT32 i = 0; i < size; i++) hash = (hash ^ bytes[i]) * 1099511628211ull;
    report->bytes = size;
    report->payload_hash = size ? hash : 0;
    NtDriverTracePoint(report->trace, "secondary-bytes", size);
    NtDriverTracePoint(report->trace, "secondary-fnv1a", report->payload_hash);
    return 1;
}

static NT_API void debug_report_complete(void *handle)
{
    DxgkDebugReport *report = handle;
    if (!report) return;
    kprintf("[DXGK] debug report 0x%08x complete: %u secondary bytes, digest 0x%llx\n",
            report->code, report->bytes, (unsigned long long)report->payload_hash);
    NtDriverTraceEnd(report->trace, NT_STATUS_SUCCESS);
    kfree(report);
}

static NT_API void service_interface_ref(void *context)
{
    /* No per-adapter state is retained by this interface. */
    (void)context;
}

static NT_API NT_STATUS cb_query_services(void *h, int type, NT_INTERFACE *iface)
{
    if (type != DXGK_SERVICES_TIMED_OPERATION && type != DXGK_SERVICES_DEBUG_REPORT)
        return unsupported_callback(h, 1u << 1, "DxgkCbQueryServices", (UINT32)type);

    DxgkAdapter *a = h;
    if (!a || !iface) return NT_STATUS_INVALID_PARAMETER;
    NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "DxgkCbQueryServices");
    NtDriverTracePoint(trace, "request", (UINT32)type);
    NtDriverTracePoint(trace, "interface-size", iface->Size);
    NtDriverTracePoint(trace, "interface-version", iface->Version);
    size_t size = type == DXGK_SERVICES_DEBUG_REPORT ? sizeof(DXGK_DEBUG_REPORT_INTERFACE)
                                                    : sizeof(DXGK_TIMED_OPERATION_INTERFACE);
    NT_STATUS status = NT_STATUS_SUCCESS;
    if (iface->Size < size) {
        status = NT_STATUS_BUFFER_TOO_SMALL;
    } else if (iface->Version != DXGK_SERVICE_INTERFACE_VERSION_1) {
        status = NT_STATUS_NOT_SUPPORTED;
    } else {
        iface->Context = NULL;
        iface->InterfaceReference = service_interface_ref;
        iface->InterfaceDereference = service_interface_ref;
        if (type == DXGK_SERVICES_DEBUG_REPORT) {
            DXGK_DEBUG_REPORT_INTERFACE *report = (DXGK_DEBUG_REPORT_INTERFACE *)iface;
            report->create = debug_report_create;
            report->secondary_data = debug_report_data;
            report->complete = debug_report_complete;
        } else {
            DXGK_TIMED_OPERATION_INTERFACE *timed = (DXGK_TIMED_OPERATION_INTERFACE *)iface;
            timed->start = timed_start;
            timed->delay = timed_delay;
            timed->wait = timed_wait;
        }
    }
    NtDriverTraceEnd(trace, status);
    return status;
}

static NT_API NT_STATUS cb_query_monitor(void *h, int version, const void **iface)
{
    (void)iface;
    return unsupported_callback(h, 1u << 2, "DxgkCbQueryMonitorInterface", (UINT32)version);
}

static NT_API NT_STATUS cb_query_vidpn(D3DKMDT_HVIDPN v, int version, const DXGK_VIDPN_INTERFACE **out)
{
    if (!v || !out) return NT_STATUS_INVALID_PARAMETER;
    if (version != DXGK_VIDPN_INTERFACE_VERSION_V1) return NT_STATUS_NOT_SUPPORTED;
    *out = &g_vidpn_if;
    return NT_STATUS_SUCCESS;
}

/* A native miniport may take over only its own boot scanout. Check the
 * translated memory resources rather than the PCI class or vendor ID. */
static bool owns_post_scanout(const DxgkAdapter *a, UINT64 phys, UINT64 bytes)
{
    if (!a->xlat || a->xlat->Count != 1 || !bytes) return false;
    const NT_CM_PARTIAL_RESOURCE_LIST *list = &a->xlat->List[0].PartialResourceList;
    for (UINT32 i = 0; i < list->Count; i++) {
        const NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r = &list->PartialDescriptors[i];
        if (r->Type != NT_CmResourceTypeMemory && r->Type != 7 /* MemoryLarge */) continue;
        UINT64 start;
        UINT64 length = nt_RtlCmDecodeMemIoResource(r, &start);
        if (phys >= start && bytes <= length && phys - start <= length - bytes) return true;
    }
    return false;
}

/* What the built-in driver shows: the screen the driver takes over */
static NT_API NT_STATUS cb_post_display(void *h, DXGK_DISPLAY_INFORMATION *info)
{
    DxgkAdapter *a = adapter_of(h);
    if (!a || !info) return NT_STATUS_INVALID_PARAMETER;
    UINT64 phys;
    int w, ht, pitch;
    bool bgr;
    NtDriverTrace t = NtDriverTraceBegin("wddm", a->drv->service, "AcquirePostDisplayOwnership");
    memset(info, 0, sizeof(*info));
    info->TargetId = UINT32_MAX;                     /* D3DDDI_ID_UNINITIALIZED */
    if (DisplayPostInfo(&phys, &w, &ht, &pitch, &bgr) &&
        (!a->drv->render || owns_post_scanout(a, phys, (UINT64)ht * pitch))) {
        info->Width = (UINT32)w;
        info->Height = (UINT32)ht;
        info->Pitch = (UINT32)pitch;
        info->ColorFormat = bgr ? D3DDDIFMT_X8R8G8B8 : D3DDDIFMT_X8B8G8R8;
        info->PhysicAddress = phys;
        info->TargetId = a->target;
    }
    NtDriverTracePoint(t, "width", info->Width);
    NtDriverTracePoint(t, "target", info->TargetId);
    NtDriverTraceEnd(t, NT_STATUS_SUCCESS);
    return NT_STATUS_SUCCESS;                         /* zero width: no boot scanout for this adapter */
}

/* -----------------------------------------------------------------------
 * Modes and presentation, for the display layer
 * ----------------------------------------------------------------------- */
static bool source_visible(DxgkAdapter *a, bool visible)
{
    const KMDDOD_INITIALIZATION_DATA *ddi = &a->drv->ddi;
    if (!ddi->DxgkDdiSetVidPnSourceVisibility) return !a->drv->render;
    DXGKARG_SETVIDPNSOURCEVISIBILITY request = {0, visible};
    NtDriverTrace t = NtDriverTraceBegin("wddm", a->drv->service, "SetVidPnSourceVisibility");
    NtDriverTracePoint(t, "visible", visible);
    NT_STATUS st = ddi->DxgkDdiSetVidPnSourceVisibility(a->ctx, &request);
    NtDriverTraceEnd(t, (UINT32)st);
    return st == NT_STATUS_SUCCESS;
}

static VidPn *mode_vidpn(DxgkAdapter *a, int w, int h)
{
    const D3DKMDT_VIDPN_SOURCE_MODE *src = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *tgt = NULL;
    for (int i = 0; i < a->nmodes && !src; i++)
        if (a->modes[i].w == w && a->modes[i].h == h) src = &a->smode[i];
    for (int i = 0; i < a->ntmodes; i++) {
        const D3DKMDT_2DREGION *r = &a->tmode[i].VideoSignalInfo.ActiveSize;
        if (r->cx == (UINT32)w && r->cy == (UINT32)h) { tgt = &a->tmode[i]; break; }
        if (!tgt && a->tmode[i].Preference == D3DKMDT_MP_PREFERRED) tgt = &a->tmode[i];
    }
    if (!tgt && a->ntmodes) tgt = &a->tmode[0];
    if (a->drv->render && (!src || !tgt)) return NULL;
    return vidpn_one(a->target, w, h, src, tgt);
}

static bool commit_vidpn(DxgkAdapter *a, VidPn *v, DxgkLegacyPrimary *primary)
{
    const KMDDOD_INITIALIZATION_DATA *ddi = &a->drv->ddi;
    const char *service = a->drv->service;
    DXGKARG_ISSUPPORTEDVIDPN is = { v, 0 };
    NtDriverTrace trace = NtDriverTraceBegin("wddm", service, "IsSupportedVidPn");
    NT_STATUS st = ddi->DxgkDdiIsSupportedVidPn(a->ctx, &is);
    NtDriverTracePoint(trace, "supported", is.IsVidPnSupported);
    NtDriverTraceEnd(trace, (UINT32)st);
    if (st != NT_STATUS_SUCCESS || !is.IsVidPnSupported) {
        kprintf("[DXGK] %s: VidPN not supported (0x%08x)\n", service, (UINT32)st);
        return false;
    }
    DXGKARG_COMMITVIDPN c = {
        .hFunctionalVidPn = v,
        .AffectedVidPnSourceId = 0,
        .MonitorConnectivityChecks = D3DKMDT_MCC_IGNORE,
        .hPrimaryAllocation = primary ? DxgkLegacyPrimaryHandle(primary) : NULL
    };
    trace = NtDriverTraceBegin("wddm", service, "CommitVidPn");
    st = ddi->DxgkDdiCommitVidPn(a->ctx, &c);
    NtDriverTraceEnd(trace, (UINT32)st);
    if (st != NT_STATUS_SUCCESS) kprintf("[DXGK] %s: committing VidPN failed (0x%08x)\n", service, (UINT32)st);
    return st == NT_STATUS_SUCCESS;
}

/* Once committed, a primary cannot be destroyed until it was replaced or
 * the output stopped. Retain the candidate if rolling back also failed. */
static bool commit_legacy(DxgkAdapter *a, VidPn *v)
{
    if (a->failed_primary) return false;
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    const char *service = a->drv->service;
    ModeSet **target = target_slot(v, a->target, false);
    if (!target || !*target) return false;
    DxgkLegacyPrimary *p = DxgkLegacyPrimaryCreate(ddi, a->ctx, service, &a->legacy_mem,
                                                   &v->src[0]->s[0], &(*target)->t[0]);
    if (!p) return false;
    DxgkLegacyPrimary *old = a->primary;
    if (ddi->DxgkDdiDescribeAllocation &&
        !NT_SUCCESS_(DxgkLegacyPrimaryDescribe(ddi, a->ctx, service, p))) {
        DxgkLegacyPrimaryDestroy(ddi, a->ctx, service, &a->legacy_mem, p);
        return false;
    }
    NT_STATUS st = DxgkLegacyPrimaryMap(ddi, a->ctx, service, &a->legacy_mem, a->xlat, p);
    bool remap_old = st == NT_STATUS_DEVICE_BUSY && old;
    if (remap_old) {
        /* A miniport with one window must reuse it across mode changes. */
        st = DxgkLegacyPrimaryUnmap(ddi, a->ctx, service, &a->legacy_mem, old);
        if (st == NT_STATUS_SUCCESS)
            st = DxgkLegacyPrimaryMap(ddi, a->ctx, service, &a->legacy_mem, a->xlat, p);
    }
    if (st != NT_STATUS_SUCCESS || !commit_vidpn(a, v, p)) {
        if (st != NT_STATUS_SUCCESS)
            kprintf("[DXGK] %s: mapping the new primary failed (0x%08x)\n", service, (UINT32)st);
        DxgkLegacyPrimaryDestroy(ddi, a->ctx, service, &a->legacy_mem, p);
        if (remap_old && DxgkLegacyPrimaryMap(ddi, a->ctx, service, &a->legacy_mem, a->xlat, old) != NT_STATUS_SUCCESS)
            kprintf("[DXGK] %s: could not remap the previous primary\n", service);
        return false;
    }
    if (DxgkLegacyPrimarySelect(ddi, a->ctx, service, p) != NT_STATUS_SUCCESS || !source_visible(a, true)) {
        if (remap_old) DxgkLegacyPrimaryUnmap(ddi, a->ctx, service, &a->legacy_mem, p);
        VidPn *old_mode = old ? mode_vidpn(a, a->cur.w, a->cur.h) : NULL;
        bool restored = old_mode &&
                        DxgkLegacyPrimaryMap(ddi, a->ctx, service, &a->legacy_mem, a->xlat, old) == NT_STATUS_SUCCESS &&
                        commit_vidpn(a, old_mode, old) &&
                        DxgkLegacyPrimarySelect(ddi, a->ctx, service, old) == NT_STATUS_SUCCESS &&
                        source_visible(a, true);
        vidpn_free(old_mode);
        if (restored) DxgkLegacyPrimaryDestroy(ddi, a->ctx, service, &a->legacy_mem, p);
        else a->failed_primary = p;
        kprintf("[DXGK] %s: selecting the primary failed, previous mode %s\n",
                service, restored ? "restored" : "not restored");
        return false;
    }
    a->primary = p;
    a->display_committed = true;
    DxgkLegacyPrimaryDestroy(ddi, a->ctx, service, &a->legacy_mem, old);
    return true;
}

static bool commit(DxgkAdapter *a, int w, int h)
{
    VidPn *v = mode_vidpn(a, w, h);
    if (!v) return false;
    bool ok = a->drv->render ? commit_legacy(a, v) : commit_vidpn(a, v, NULL);
    vidpn_free(v);
    if (!ok) return false;
    if (!a->drv->render) source_visible(a, true);
    a->cur = (DisplayMode){w, h};
    kprintf("[DXGK] %s: VidPN committed, source 0 at %dx%d on output %u\n", a->drv->service, w, h, a->target);
    return true;
}

static bool disp_set_mode(void *ctx, int w, int h)
{
    DxgkAdapter *a = ctx;
    lock(a);
    bool ok = a->started && commit(a, w, h);
    unlock(a);
    return ok;
}

static bool disp_present(void *ctx, const UINT32 *px, int stride, int x, int y, int w, int h)
{
    DxgkAdapter *a = ctx;
    bool completed = false;
    lock(a);
    if (a->started && a->shown && a->drv->render) {
        completed = !a->failed_primary && DxgkLegacyPrimaryCopy(a->primary, px, stride, x, y, w, h);
    } else if (a->started && a->shown) {
        DXGK_RECT r = { x, y, x + w, y + h };
        DXGKARG_PRESENT_DISPLAYONLY p;
        memset(&p, 0, sizeof(p));
        p.VidPnSourceId = 0;
        p.pSource = (void *)px;
        p.BytesPerPixel = 4;
        p.Pitch = stride * 4;
        p.NumDirtyRects = 1;
        p.pDirtyRect = &r;
        NT_STATUS st = a->drv->ddi.DxgkDdiPresentDisplayOnly(a->ctx, &p);
        completed = st == NT_STATUS_SUCCESS;
        if (!completed)
            kprintf("[DXGK] %s: DxgkDdiPresentDisplayOnly did not complete (0x%08x)\n",
                    a->drv->service, (UINT32)st);
    }
    unlock(a);
    return completed;
}

/* The driver's modes: what it puts in source 0's mode set for a VidPN
 * that pins nothing */
static void read_modes(DxgkAdapter *a)
{
    a->nmodes = 0;
    a->ntmodes = 0;
    VidPn *v = vidpn_one(a->target, 0, 0, NULL, NULL);
    if (!v) return;
    DXGKARG_ENUMVIDPNCOFUNCMODALITY e;
    memset(&e, 0, sizeof(e));
    e.hConstrainingVidPn = v;
    e.EnumPivotType = D3DKMDT_EPT_NOPIVOT;
    NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "EnumVidPnCofuncModality");
    NT_STATUS st = a->drv->ddi.DxgkDdiEnumVidPnCofuncModality(a->ctx, &e);
    NtDriverTraceEnd(trace, (UINT32)st);
    if (!NT_SUCCESS_(st)) {
        kprintf("[DXGK] %s: DxgkDdiEnumVidPnCofuncModality failed (0x%08x)\n", a->drv->service, (UINT32)st);
        vidpn_free(v);
        return;
    }
    for (int i = 0; v->src[0] && i < v->src[0]->n && a->nmodes < MAX_MODES; i++) {
        const D3DKMDT_VIDPN_SOURCE_MODE *m = &v->src[0]->s[i];
        int f = m->Format.Graphics.PixelFormat;
        if (m->Type != D3DKMDT_RMT_GRAPHICS || (f != D3DDDIFMT_A8R8G8B8 && f != D3DDDIFMT_X8R8G8B8)) continue;
        const D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &m->Format.Graphics;
        if (!g->PrimSurfSize.cx || !g->PrimSurfSize.cy ||
            g->PrimSurfSize.cx > 16384 || g->PrimSurfSize.cy > 16384) continue;
        a->smode[a->nmodes] = *m;
        a->modes[a->nmodes++] = (DisplayMode){ (int)m->Format.Graphics.PrimSurfSize.cx, (int)m->Format.Graphics.PrimSurfSize.cy };
    }
    ModeSet **target_modes = target_slot(v, a->target, false);
    const ModeSet *target = target_modes ? *target_modes : NULL;
    int targets = target ? target->n : 0;
    for (int i = 0; i < targets && a->ntmodes < MAX_MODES; i++)
        a->tmode[a->ntmodes++] = target->t[i];
    if (!a->nmodes && v->src[0] && v->src[0]->n)            /* (what it offered instead) */
        kprintf("[DXGK] %s: source 0's first mode is type %d, format %d\n", a->drv->service, v->src[0]->s[0].Type,
                v->src[0]->s[0].Format.Graphics.PixelFormat);
    vidpn_free(v);
    kprintf("[DXGK] %s: %d source mode(s), %d target mode(s) on output %u\n", a->drv->service, a->nmodes, targets, a->target);
    if (a->drv->render && !a->ntmodes && a->edid_mode.VideoSignalInfo.PixelRate) {
        const D3DKMDT_2DREGION *size = &a->edid_mode.VideoSignalInfo.ActiveSize;
        for (int i = 0; i < a->nmodes; i++) {
            if (a->modes[i].w != (int)size->cx || a->modes[i].h != (int)size->cy) continue;
            a->tmode[a->ntmodes++] = a->edid_mode;
            kprintf("[DXGK] %s: proposing EDID timing %ux%u for VidPN validation\n",
                    a->drv->service, size->cx, size->cy);
            break;
        }
    }
}

/* -----------------------------------------------------------------------
 * Plug and Play
 * ----------------------------------------------------------------------- */
static NT_API NT_STATUS sync_done(NT_DEVICE_OBJECT *dev, NT_IRP *irp, void *ctx)
{
    (void)dev; (void)irp;
    nt_KeSetEvent(ctx, 0, 0);
    return NT_STATUS_MORE_PROCESSING_REQUIRED;
}

static NT_STATUS forward_and_wait(DxgkAdapter *a, NT_IRP *irp)
{
    NT_KEVENT ev;
    nt_KeInitializeEvent(&ev, NT_NotificationEvent, 0);
    NT_IO_STACK_LOCATION *cur = NtIrpCurrentStack(irp), *next = NtIrpNextStack(irp);
    memcpy(next, cur, __builtin_offsetof(NT_IO_STACK_LOCATION, CompletionRoutine));
    next->CompletionRoutine = sync_done;
    next->Context = &ev;
    next->Control = NT_SL_INVOKE_ON_SUCCESS | NT_SL_INVOKE_ON_ERROR | NT_SL_INVOKE_ON_CANCEL;
    if (nt_IofCallDriver(a->lower, irp) == NT_STATUS_PENDING) nt_KeWaitForSingleObject(&ev, 0, 0, 0, NULL);
    return irp->IoStatus.Status;
}

static NT_STATUS forward(DxgkAdapter *a, NT_IRP *irp)
{
    irp->CurrentLocation++;                                  /* IoSkipCurrentIrpStackLocation */
    irp->Tail.Overlay.CurrentStackLocation++;
    return nt_IofCallDriver(a->lower, irp);
}

static NT_STATUS complete(NT_IRP *irp, NT_STATUS st)
{
    irp->IoStatus.Status = st;
    nt_IofCompleteRequest(irp, 0);
    return st;
}

static NT_CM_RESOURCE_LIST *copy_resources(const NT_CM_RESOURCE_LIST *r)
{
    if (!r || !r->Count) return NULL;
    size_t n = __builtin_offsetof(NT_CM_RESOURCE_LIST, List) +
               __builtin_offsetof(NT_CM_FULL_RESOURCE_DESCRIPTOR, PartialResourceList.PartialDescriptors) +
               (size_t)r->List[0].PartialResourceList.Count * sizeof(NT_CM_PARTIAL_RESOURCE_DESCRIPTOR);
    NT_CM_RESOURCE_LIST *c = kmalloc(n);
    if (c) { memcpy(c, r, n); c->Count = 1; }
    return c;
}

static void fill_interface(DxgkAdapter *a)
{
    DXGKRNL_INTERFACE *cb = &a->cb;
    memset(cb, 0, sizeof(*cb));
    cb->Size = sizeof(*cb);
    cb->Version = DXGKDDI_INTERFACE_VERSION_WIN8;
    cb->DeviceHandle = a;
    cb->DxgkCbEvalAcpiMethod = cb_eval_acpi;
    cb->DxgkCbGetDeviceInformation = cb_get_device_info;
    cb->DxgkCbIndicateChildStatus = cb_indicate_child;
    cb->DxgkCbMapMemory = cb_map_memory;
    cb->DxgkCbQueueDpc = cb_queue_dpc;
    cb->DxgkCbQueryServices = cb_query_services;
    cb->DxgkCbReadDeviceSpace = cb_read_space;
    cb->DxgkCbSynchronizeExecution = cb_synchronize;
    cb->DxgkCbUnmapMemory = cb_unmap_memory;
    cb->DxgkCbWriteDeviceSpace = cb_write_space;
    cb->DxgkCbIsDevicePresent = cb_present;
    cb->DxgkCbGetHandleData = cb_get_handle_data;
    cb->DxgkCbNotifyInterrupt = cb_notify_interrupt;
    cb->DxgkCbNotifyDpc = cb_notify_dpc;
    cb->DxgkCbQueryVidPnInterface = cb_query_vidpn;
    cb->DxgkCbQueryMonitorInterface = cb_query_monitor;
    cb->DxgkCbAcquirePostDisplayOwnership = cb_post_display;
}

/* A GpuMmu driver's page tables (DXGKQAITYPE_GPUMMUCAPS, then each level's
 * DXGKQAITYPE_PAGETABLELEVELDESC): what VidMm can make of them, or false */
static bool gpummu_start(DxgkAdapter *a)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    const char *svc = a->drv->service;
    DXGK_GPUMMUCAPS mmu;
    memset(&mmu, 0, sizeof(mmu));
    DXGKARG_QUERYADAPTERINFO q = { DXGKQAITYPE_GPUMMUCAPS, NULL, 0, &mmu, sizeof(mmu), 0, NULL };
    NT_STATUS st = ddi->DxgkDdiQueryAdapterInfo(a->ctx, &q);
    if (!NT_SUCCESS_(st) || mmu.PageTableLevelCount < 2 || mmu.PageTableLevelCount > MAX_LEVELS ||
        mmu.VirtualAddressBitCount < 24 || mmu.VirtualAddressBitCount > 48) {
        kprintf("[DXGK] %s: no usable GPU MMU caps (0x%08x)\n", svc, (UINT32)st);
        return false;
    }
    if (mmu.PageTableUpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL || !ddi->DxgkDdiBuildPagingBuffer) {
        kprintf("[DXGK] %s: page tables updated by the GPU (mode %d): not yet\n", svc, mmu.PageTableUpdateMode);
        return false;
    }
    int n = (int)mmu.PageTableLevelCount;
    UINT32 used = 12;                                     /* (VidMm's entries cover 4 KiB) */
    for (int l = n - 1; l >= 0; l--) {
        DXGK_PAGE_TABLE_LEVEL_DESC d;
        memset(&d, 0, sizeof(d));
        UINT32 level = (UINT32)l;
        DXGKARG_QUERYADAPTERINFO ql = { DXGKQAITYPE_PAGETABLELEVELDESC, &level, sizeof(level), &d, sizeof(d), 0, NULL };
        st = ddi->DxgkDdiQueryAdapterInfo(a->ctx, &ql);
        UINT32 bits = l == 0 && n == 2 ? mmu.VirtualAddressBitCount - used : d.PageTableIndexBitCount;
        bool fixed = l || n > 2;                          /* (a resizable root is sized below) */
        if (!NT_SUCCESS_(st) || d.PageTableSegmentId || !bits || bits > 12 || used + bits > mmu.VirtualAddressBitCount ||
            (fixed && d.PageTableSizeInBytes > PAGE_SIZE)) {
            kprintf("[DXGK] %s: page table level %d not in system memory or over a page (0x%08x)\n", svc, l, (UINT32)st);
            return false;
        }
        a->lvl[l].bits = bits;
        a->lvl[l].shift = used;
        a->lvl[l].entries = 1u << bits;
        used += bits;
    }
    if (n == 2) {                                         /* (a resizable root: its size from the driver) */
        DXGKARG_GETROOTPAGETABLESIZE r = { a->lvl[0].entries, 0 };
        UINT64 bytes = ddi->DxgkDdiGetRootPageTableSize ? ddi->DxgkDdiGetRootPageTableSize(a->ctx, &r) : 0;
        if (!bytes || bytes > PAGE_SIZE || r.NumberOfPte < a->lvl[0].entries) {
            kprintf("[DXGK] %s: a root page table of %llu bytes: not yet\n", svc, (unsigned long long)bytes);
            return false;
        }
    }
    a->levels = n;
    a->vabits = used;
    kprintf("[DXGK] %s: GPU MMU, %d page table levels, %u-bit GPU virtual addresses\n", svc, n, used);
    return true;
}

static void sch_start(DxgkAdapter *a, unsigned int nodes);

/* Keep the physical segment table separate from the WDDM 2.x render
 * adapter inventory. Legacy scanout can use its visible ranges while the
 * user-mode path still needs legacy allocations, residency and commands. */
static bool legacy_segments(DxgkAdapter *a)
{
    DXGK_QUERYSEGMENTOUT3 out = {0};
    DXGKARG_QUERYADAPTERINFO q = { DXGKQAITYPE_QUERYSEGMENT3, NULL, 0, &out, sizeof(out), 0, NULL };
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "QuerySegment3");
    if (!a->legacy_mem.ranges) memset(&a->legacy_mem, 0, sizeof(a->legacy_mem));
    NtDriverTracePoint(trace, "query-count", 0);
    NT_STATUS st = ddi->DxgkDdiQueryAdapterInfo(a->ctx, &q);
    if (NT_SUCCESS_(st)) {
        const UINT32 count = out.NbSegment;
        if (!count || count > DXGK_LEGACY_MAX_SEGMENTS)
            st = NT_STATUS_INVALID_PARAMETER;
        else {
            DXGK_SEGMENTDESCRIPTOR3 desc[DXGK_LEGACY_MAX_SEGMENTS] = {0};
            out.pSegmentDescriptor = desc;
            NtDriverTracePoint(trace, "query-descriptors", count);
            st = ddi->DxgkDdiQueryAdapterInfo(a->ctx, &q);
            if (NT_SUCCESS_(st) && count == out.NbSegment)
                for (UINT32 i = 0; i < count; i++) {
                    NtDriverTracePoint(trace, "segment", i + 1);
                    NtDriverTracePoint(trace, "reported-cpu-base", desc[i].CpuTranslatedAddress);
                }
            if (NT_SUCCESS_(st))
                st = count == out.NbSegment ?
                    DxgkLegacyReadMemory(&a->legacy_mem, &out, desc, a->xlat, a->firmware_uma) :
                    NT_STATUS_INVALID_PARAMETER;
        }
    }

    if (NT_SUCCESS_(st)) {
        UINT64 phys;
        int w, h, pitch;
        if (DisplayPostInfo(&phys, &w, &h, &pitch, NULL) && phys && w > 0 && h > 0 && pitch > 0) {
            a->legacy_mem.post_base = phys;
            a->legacy_mem.post_size = (UINT64)h * (UINT64)pitch;
        }
        for (UINT32 i = 0; i < a->legacy_mem.count; i++) {
            const DxgkLegacySegment *seg = &a->legacy_mem.segments[i];
            kprintf("[DXGK] %s: legacy segment %u, %llu MiB (flags 0x%x, GPU base 0x%llx, CPU base 0x%llx)\n",
                    a->drv->service, i + 1, (unsigned long long)(seg->size >> 20), seg->flags,
                    (unsigned long long)seg->gpu_base, (unsigned long long)seg->cpu_base);
        }
        NtDriverTracePoint(trace, "paging-segment", a->legacy_mem.paging_segment);
        NtDriverTracePoint(trace, "paging-size", a->legacy_mem.paging_size);
        NtDriverTracePoint(trace, "paging-private-size", a->legacy_mem.paging_private_size);
    } else {
        kprintf("[DXGK] %s: QUERYSEGMENT3 returned status 0x%08x and %u segments\n",
                a->drv->service, (UINT32)st, out.NbSegment);
    }
    NtDriverTraceEnd(trace, (UINT32)st);
    return NT_SUCCESS_(st);
}

/* A render adapter's segments (DXGKQAITYPE_QUERYSEGMENT4: asked for the
 * count, then for the descriptors), its GPU virtual addresses and its
 * scheduler */
static void render_start(DxgkAdapter *a, UINT32 mmcaps, unsigned int nodes)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    const char *svc = a->drv->service;
    DXGK_QUERYSEGMENTOUT4 out;
    memset(&out, 0, sizeof(out));
    DXGKARG_QUERYADAPTERINFO q = { DXGKQAITYPE_QUERYSEGMENT4, NULL, 0, &out, sizeof(out), 0, NULL };
    a->nseg = 0;
    NT_STATUS st = ddi->DxgkDdiQueryAdapterInfo(a->ctx, &q);
    unsigned int n = out.NbSegment;
    if (!NT_SUCCESS_(st) || !n) {
        kprintf("[DXGK] %s: no memory segments (0x%08x): not a render adapter\n", svc, (UINT32)st);
        return;
    }
    if (n > MAX_SEGS) n = MAX_SEGS;
    DXGK_SEGMENTDESCRIPTOR4 desc[MAX_SEGS];
    memset(desc, 0, sizeof(desc));
    out.NbSegment = n;
    out.pSegmentDescriptor = (unsigned char *)desc;
    out.SegmentDescriptorStride = sizeof(desc[0]);
    st = ddi->DxgkDdiQueryAdapterInfo(a->ctx, &q);
    if (!NT_SUCCESS_(st)) {
        kprintf("[DXGK] %s: DXGKQAITYPE_QUERYSEGMENT4 failed (0x%08x)\n", svc, (UINT32)st);
        return;
    }
    UINT64 total = 0;
    bool sys = true;
    for (unsigned int i = 0; i < n; i++) {
        a->seg[i].size = desc[i].Size & ~(UINT64)(PAGE_SIZE - 1);
        a->seg[i].used = 0;
        a->seg[i].flags = desc[i].Flags;
        total += a->seg[i].size;
        sys &= (desc[i].Flags & (DXGK_SEGMENT_POPULATED_FROM_SYSMEM | DXGK_SEGMENT_APERTURE)) != 0;
    }
    a->nseg = (int)n;
    kprintf("[DXGK] %s: render adapter, LUID 0x%x, %d segment(s), %llu MB (%s)\n", svc, a->luid, a->nseg,
            (unsigned long long)(total >> 20), sys ? "system memory" : "video memory");
    a->gpummu = false;
    if (!(mmcaps & DXGK_VIDMMCAPS_GPUMMU)) return;
    a->pbuf_size = out.PagingBufferSize < PAGE_SIZE ? PAGE_SIZE : out.PagingBufferSize > 0x10000 ? 0x10000 : out.PagingBufferSize;
    if (!a->pbuf) a->pbuf = kzalloc(0x10000);
    a->gpummu = a->pbuf && gpummu_start(a);
    sch_start(a, nodes);
}

/* -----------------------------------------------------------------------
 * GPU virtual addresses: a process's page tables, written by the driver
 * (each call with the adapter's lock held)
 * ----------------------------------------------------------------------- */
static void *table_ptr(const DxgkTable *t) { return (void *)(uintptr_t)(PHYSMAP_BASE + t->pa); }
static UINT32 va_index(const DxgkAdapter *a, int l, UINT64 va) { return (UINT32)(va >> a->lvl[l].shift) & (a->lvl[l].entries - 1); }

/* DXGK_OPERATION_UPDATE_PAGE_TABLE: @n of table @t's entries from @start,
 * from @e (one entry repeated with DXGK_UPDATEPT_REPEAT); the driver
 * writes them with the CPU, so its paging buffer must stay empty */
static NT_STATUS pt_write(DxgkAdapter *a, DxgkProc *p, int l, DxgkTable *t, UINT32 start, UINT32 n, DXGK_PTE *e,
                          UINT32 flags, void *alloc, UINT64 offset, UINT64 va)
{
    DXGKARG_BUILDPAGINGBUFFER b;
    memset(&b, 0, sizeof(b));
    b.pDmaBuffer = a->pbuf;
    b.DmaSize = a->pbuf_size;
    b.Operation = DXGK_OPERATION_UPDATE_PAGE_TABLE;
    DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u = &b.UpdatePageTable;
    u->PageTableLevel = (unsigned int)l;
    u->hAllocation = alloc;
    u->PageTableAddress.CpuVirtual = table_ptr(t);
    u->pPageTableEntries = e;
    u->StartIndex = start;
    u->NumPageTableEntries = n;
    u->Flags = flags;
    u->AllocationOffsetInBytes = offset;
    u->hProcess = p->kmd;
    u->UpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
    u->FirstPteVirtualAddress = va;
    NT_STATUS st = a->drv->full.DxgkDdiBuildPagingBuffer(a->ctx, &b);
    if (NT_SUCCESS_(st) && b.pDmaBuffer != a->pbuf) {
        kprintf("[DXGK] %s: its page table updates need the GPU to run them: not yet\n", a->drv->service);
        st = NT_STATUS_NOT_SUPPORTED;
    }
    return st;
}

static void tlb_flush(DxgkAdapter *a, DxgkProc *p, UINT64 start, UINT64 end)
{
    DXGKARG_BUILDPAGINGBUFFER b;
    memset(&b, 0, sizeof(b));
    b.pDmaBuffer = a->pbuf;
    b.DmaSize = a->pbuf_size;
    b.Operation = DXGK_OPERATION_FLUSH_TLB;
    b.FlushTlb = (DXGK_BUILDPAGINGBUFFER_FLUSHTLB){ p->root->pa, p->kmd, start, end };
    a->drv->full.DxgkDdiBuildPagingBuffer(a->ctx, &b);
}

static void table_free(DxgkAdapter *a, DxgkTable *t, int l)
{
    if (!t) return;
    if (t->child)
        for (UINT32 i = 0; i < a->lvl[l].entries; i++) table_free(a, t->child[i], l + 1);
    kfree(t->child);
    pmm_free_page(t->pa);
    kfree(t);
}

/* A new level-@l table, every entry made invalid by the driver (InitialUpdate) */
static DxgkTable *table_new(DxgkAdapter *a, DxgkProc *p, int l, UINT64 va)
{
    DxgkTable *t = kzalloc(sizeof(*t));
    if (!t) return NULL;
    t->pa = pmm_alloc_page();
    bool leaf = l == a->levels - 1;
    if (t->pa && !leaf) t->child = kzalloc(sizeof(DxgkTable *) * a->lvl[l].entries);
    if (!t->pa || (!leaf && !t->child)) {
        if (t->pa) pmm_free_page(t->pa);
        kfree(t);
        return NULL;
    }
    memset(table_ptr(t), 0, PAGE_SIZE);
    DXGK_PTE none = { 0, 0 };
    if (!NT_SUCCESS_(pt_write(a, p, l, t, 0, a->lvl[l].entries, &none, DXGK_UPDATEPT_REPEAT | DXGK_UPDATEPT_INITIAL_UPDATE,
                              NULL, 0, va))) {
        kfree(t->child);
        t->child = NULL;
        table_free(a, t, l);
        return NULL;
    }
    return t;
}

/* The leaf table holding @va's entry, made (with the tables above it) if @make */
static DxgkTable *leaf_of(DxgkAdapter *a, DxgkProc *p, UINT64 va, bool make)
{
    DxgkTable *t = p->root;
    for (int l = 0; t && l < a->levels - 1; l++) {
        UINT32 i = va_index(a, l, va);
        if (!t->child[i] && make) {
            UINT64 cover = va >> a->lvl[l].shift << a->lvl[l].shift;
            DxgkTable *c = table_new(a, p, l + 1, cover);
            DXGK_PTE e = { DXGK_PTE_VALID, c ? c->pa >> 12 : 0 };
            if (c && !NT_SUCCESS_(pt_write(a, p, l, t, i, 1, &e, 0, NULL, 0, cover))) { table_free(a, c, l + 1); c = NULL; }
            t->child[i] = c;
        }
        t = t->child[i];
    }
    return t;
}

/* Point @pages entries from @va at @frames (NULL: make them invalid) */
static NT_STATUS va_write(DxgkAdapter *a, DxgkProc *p, UINT64 va, UINT64 pages, const PADDR *frames, UINT64 prot,
                          DxgkAlloc *al, UINT64 first)
{
    UINT32 per = a->lvl[a->levels - 1].entries;
    DXGK_PTE *e = kmalloc(sizeof(DXGK_PTE) * per);
    if (!e) return NT_STATUS_NO_MEMORY;
    NT_STATUS st = NT_STATUS_SUCCESS;
    UINT64 flags = DXGK_PTE_VALID | (prot & 1 ? 0 : DXGK_PTE_READ_ONLY) | (prot & 2 ? 0 : DXGK_PTE_NO_EXECUTE);
    for (UINT64 done = 0; done < pages && NT_SUCCESS_(st);) {
        UINT64 at = va + done * PAGE_SIZE;
        UINT32 start = va_index(a, a->levels - 1, at);
        UINT32 n = (UINT32)(pages - done < per - start ? pages - done : per - start);
        DxgkTable *t = leaf_of(a, p, at, frames != NULL);
        if (!t) {
            if (frames) st = NT_STATUS_NO_MEMORY;
            done += n;
            continue;
        }
        for (UINT32 i = 0; i < n; i++)
            e[i] = frames ? (DXGK_PTE){ flags, frames[first + done + i] >> 12 } : (DXGK_PTE){ 0, 0 };
        st = pt_write(a, p, a->levels - 1, t, start, n, e, 0, frames && al ? al->g->kmd : NULL,
                      (first + done) * PAGE_SIZE, at);
        done += n;
    }
    kfree(e);
    tlb_flush(a, p, va, va + pages * PAGE_SIZE);
    return st;
}

static void range_unmap(DxgkAdapter *a, DxgkProc *p, DxgkRange *r)
{
    if (!r->alloc) return;
    va_write(a, p, r->base, r->size / PAGE_SIZE, NULL, 0, NULL, 0);
    r->alloc = 0;
}

/* A free range of @size in [@min, @max), VA_ALIGN aligned; 0 if none */
static UINT64 va_find(DxgkAdapter *a, DxgkProc *p, UINT64 min, UINT64 max, UINT64 size)
{
    UINT64 top = 1ull << a->vabits;
    if (!max || max > top) max = top;
    UINT64 at = min < VA_ALIGN ? VA_ALIGN : (min + VA_ALIGN - 1) & ~(VA_ALIGN - 1);
    for (DxgkRange *r = p->ranges;; r = r->next) {
        UINT64 end = r ? r->base : max;
        if (at + size <= end && at + size <= max && at + size > at) return at;
        if (!r) return 0;
        if (r->base + r->size > at) at = (r->base + r->size + VA_ALIGN - 1) & ~(VA_ALIGN - 1);
    }
}

/* A new range record [@base, +@size), in order */
static DxgkRange *range_add(DxgkProc *p, UINT64 base, UINT64 size)
{
    DxgkRange *r = kzalloc(sizeof(*r));
    if (!r) return NULL;
    r->base = base;
    r->size = size;
    DxgkRange **pp = &p->ranges;
    while (*pp && (*pp)->base < base) pp = &(*pp)->next;
    r->next = *pp;
    *pp = r;
    return r;
}

/* The record exactly [@base, +@size), split out of the one reservation
 * holding it; NULL if no one range holds it */
static DxgkRange *range_carve(DxgkAdapter *a, DxgkProc *p, UINT64 base, UINT64 size)
{
    DxgkRange *r = p->ranges;
    while (r && !(base >= r->base && base + size <= r->base + r->size)) r = r->next;
    if (!r || (r->alloc && (r->base != base || r->size != size))) return NULL;   /* (part of a mapped one: no) */
    range_unmap(a, p, r);
    if (r->base + r->size > base + size && !range_add(p, base + size, r->base + r->size - base - size)) return NULL;
    if (r->base < base) {
        r->size = base - r->base;
        return range_add(p, base, size);
    }
    r->size = size;
    return r;
}

static void proc_release(DxgkAdapter *a, DxgkProc *p)
{
    if (--p->devices) return;
    while (p->ranges) {                                   /* (no unmapping: the tables go too) */
        DxgkRange *r = p->ranges;
        p->ranges = r->next;
        kfree(r);
    }
    table_free(a, p->root, 0);
    if (a->drv->full.DxgkDdiCreateProcess && a->drv->full.DxgkDdiDestroyProcess)
        a->drv->full.DxgkDdiDestroyProcess(a->ctx, p->kmd);
    for (DxgkProc **pp = &a->procs; *pp; pp = &(*pp)->next)
        if (*pp == p) { *pp = p->next; break; }
    kfree(p);
}

/* @owner's process on @a, made (DxgkDdiCreateProcess, its root page table)
 * on its first device */
static DxgkProc *proc_get(DxgkAdapter *a, void *owner)
{
    for (DxgkProc *p = a->procs; p; p = p->next)
        if (p->owner == owner) { p->devices++; return p; }
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    DxgkProc *p = kzalloc(sizeof(*p));
    if (!p) return NULL;
    p->owner = owner;
    if (ddi->DxgkDdiCreateProcess) {
        DXGKARG_CREATEPROCESS cp;
        memset(&cp, 0, sizeof(cp));
        cp.hDxgkProcess = p;
        NT_STATUS st = ddi->DxgkDdiCreateProcess(a->ctx, &cp);
        if (!NT_SUCCESS_(st)) {
            kprintf("[DXGK] %s: DxgkDdiCreateProcess failed (0x%08x)\n", a->drv->service, (UINT32)st);
            kfree(p);
            return NULL;
        }
        p->kmd = cp.hKmdProcess;
    }
    p->devices = 1;
    p->next = a->procs;
    a->procs = p;
    if (a->gpummu && !(p->root = table_new(a, p, 0, 0))) {
        proc_release(a, p);
        return NULL;
    }
    return p;
}

/* -----------------------------------------------------------------------
 * The scheduler (VidSch): each context's work in order, DMA buffers to the
 * driver (DxgkDdiSubmitCommandVirtual) with a fence ID per node, finished
 * when its interrupt reports that ID (DxgkCbNotifyInterrupt, then
 * DxgkCbNotifyDpc), fences signalled once the work before them is done,
 * and waits from the GPU holding a context until their fences are reached.
 * One thread per adapter runs it; it takes no lock but sch_lock, and the
 * fences' calls (g_fops) none of the callers' either.
 * ----------------------------------------------------------------------- */
/* Packets done with: SIG_VALUES raises their signals' fences to the values
 * queued, SIG_MAX (a lost context's) to the maximum, so that every waiter wakes */
enum { SIG_NONE, SIG_VALUES, SIG_MAX };
static void packets_free(DxgkPacket *p, int signal)
{
    while (p) {
        DxgkPacket *next = p->next;
        for (int i = 0; i < p->n; i++) {
            if (signal != SIG_NONE && p->kind == PK_SIGNAL) g_fops->signal(p->fence[i], signal == SIG_MAX ? ~0ull : p->value[i]);
            g_fops->release(p->fence[i]);
        }
        if (p->physical) {
            NT_STATUS status = p->dma_error ? p->dma_error : signal == SIG_VALUES ? NT_STATUS_SUCCESS : ST_DEVICE_REMOVED;
            p->physical->release(p->physical->owner, status, !p->may_dma);
        }
        kfree(p);
        p = next;
    }
}

static bool waits_reached(const DxgkPacket *p)
{
    for (int i = 0; i < p->n; i++)
        if (!g_fops->reached(p->fence[i], p->value[i])) return false;
    return true;
}

/* What one pass of the scheduler collects, freed after sch_lock: retired
 * packets (signalled), and a lost context's (signalled to the maximum) */
typedef struct { DxgkPacket *done, **dtail, *lost, **ltail; } SchOut;

static void out_add(DxgkPacket ***tail, DxgkPacket *p)
{
    p->next = NULL;
    **tail = p;
    *tail = &p->next;
}

/* Node @n's buffers the driver reported finished (fence ID <= done) */
static void node_retire(DxgkAdapter *a, int n, SchOut *o)
{
    UINT32 id = __atomic_load_n(&a->node[n].done, __ATOMIC_ACQUIRE);
    if (a->physical_dma && a->node[n].tail && (INT32)(id - a->node[n].tail->fence_id) > 0)
        return;                            /* never reclaim physical backing on an unissued fence */
    DxgkPacket *p;
    while ((p = a->node[n].head) && (INT32)(id - p->fence_id) >= 0) {
        a->node[n].head = p->next;
        if (!p->next) a->node[n].tail = NULL;
        a->node[n].n--;
        if (p->ctx) p->ctx->inflight--;
        p->may_dma = false;
        a->node[n].since = sched_ticks();
        out_add(&o->dtail, p);
    }
}

static bool recover_missed_fence(DxgkAdapter *a, int n, SchOut *o)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    if (!a->physical_dma || !ddi->DxgkDdiQueryCurrentFence || !a->node[n].head) return false;
    UINT32 before = a->node[n].head->fence_id;
    DXGKARG_QUERYCURRENTFENCE q = { .NodeOrdinal = (UINT32)n };
    NtDriverTrace t = NtDriverTraceBegin("wddm", a->drv->service, "DxgkDdiQueryCurrentFence");
    NT_STATUS st = ddi->DxgkDdiQueryCurrentFence(a->ctx, &q);
    NtDriverTracePoint(t, "completed-fence", q.CurrentFence);
    NtDriverTraceEnd(t, (UINT32)st);
    if (NT_SUCCESS_(st) && (INT32)(q.CurrentFence - before) >= 0 &&
        (INT32)(a->node[n].tail->fence_id - q.CurrentFence) >= 0)
        advance_dma_fence(a, (UINT32)n, q.CurrentFence);
    node_retire(a, n, o);
    return !a->node[n].head || a->node[n].head->fence_id != before;
}

/* Node @n's unfinished buffers taken back from the driver: each to the
 * front of its context's queue, in order, to be submitted again (a lost or
 * closing context's: dropped); how many went back */
static int node_take_back(DxgkAdapter *a, int n, bool safe, SchOut *o)
{
    DxgkPacket *list[MAX_INFLIGHT];
    int k = 0, back = 0;
    for (DxgkPacket *p = a->node[n].head, *next; p; p = next) {
        next = p->next;
        if (p->ctx) p->ctx->inflight--;
        if (safe) p->may_dma = false;
        if (!p->ctx || p->ctx->lost || p->ctx->closing || k == MAX_INFLIGHT || (p->physical && !safe))
            out_add(&o->ltail, p);
        else list[k++] = p;
    }
    a->node[n].head = a->node[n].tail = NULL;
    a->node[n].n = 0;
    a->node[n].since = sched_ticks();
    while (k--) {                                   /* (pushed in reverse: each context keeps its order) */
        DxgkPacket *p = list[k];
        DxgkCtx *c = p->ctx;
        p->next = c->head;
        c->head = p;
        if (!c->tail) c->tail = p;
        back++;
    }
    return back;
}

/* Context @c last in the adapter's list: the others' work is submitted first */
static void ctx_last(DxgkAdapter *a, DxgkCtx *c)
{
    DxgkCtx **pp = &a->ctxs;
    while (*pp && *pp != c) pp = &(*pp)->next;
    if (!*pp) return;
    *pp = c->next;
    c->next = NULL;
    while (*pp) pp = &(*pp)->next;
    *pp = c;
}

/* @c is lost: what it still has queued is dropped, its signals raised to the maximum */
static void ctx_lose(DxgkAdapter *a, DxgkCtx *c, const char *why, SchOut *o)
{
    if (!c || c->lost) return;
    c->lost = true;
    int n = 0;
    for (DxgkPacket *p = c->head, *next; p; p = next, n++) {
        next = p->next;
        out_add(&o->ltail, p);
    }
    c->head = c->tail = NULL;
    kprintf("[DXGK] %s: a context on node %u is lost (%s): %d queued packet(s) dropped, its fences raised to the maximum\n",
            a->drv->service, c->node, why, n);
}

/* TDR: node @n reset (DxgkDdiResetEngine, or the adapter: ResetFromTimeout,
 * RestartFromTimeout), context @guilty lost, the other contexts' unfinished
 * buffers given back to their queues */
static void node_reset(DxgkAdapter *a, int n, DxgkCtx *guilty, const char *why, SchOut *o)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    const char *svc = a->drv->service;
    UINT32 lo = 0, hi = 0;
    bool safe = false;
    if (ddi->DxgkDdiResetEngine && a->engine_tdr) {
        DXGKARG_RESETENGINE r = { (unsigned int)n, 0, 0 };
        NT_STATUS st = ddi->DxgkDdiResetEngine(a->ctx, &r);
        kprintf("[DXGK] %s: node %d reset (%s; DxgkDdiResetEngine 0x%08x, the driver aborted up to fence %u)\n", svc, n, why,
                (UINT32)st, r.LastAbortedFenceId);
        lo = hi = (UINT32)n;
        safe = NT_SUCCESS_(st);
    } else if (ddi->DxgkDdiResetFromTimeout) {
        NT_STATUS st = ddi->DxgkDdiResetFromTimeout(a->ctx);
        NT_STATUS st2 = ddi->DxgkDdiRestartFromTimeout ? ddi->DxgkDdiRestartFromTimeout(a->ctx) : NT_STATUS_NOT_SUPPORTED;
        kprintf("[DXGK] %s: the adapter reset (%s on node %d; DxgkDdiResetFromTimeout 0x%08x, RestartFromTimeout 0x%08x)\n",
                svc, why, n, (UINT32)st, (UINT32)st2);
        lo = 0;
        hi = (UINT32)a->nodes - 1;
        safe = NT_SUCCESS_(st);
    } else {
        kprintf("[DXGK] %s: node %d %s, and the driver cannot reset it: its buffers are dropped\n", svc, n, why);
        lo = hi = (UINT32)n;
    }
    ctx_lose(a, guilty, why, o);
    for (UINT32 i = lo; i <= hi; i++) {
        node_retire(a, (int)i, o);                  /* (what it finished before the reset counts) */
        if (a->physical_dma && !safe) {
            a->node[i].unsafe = true;
            for (DxgkCtx *c = a->ctxs; c; c = c->next)
                if (c->node == i) ctx_lose(a, c, "reset did not stop DMA", o);
        }
        int back = node_take_back(a, (int)i, safe, o);
        a->node[i].preempt_id = 0;
        __atomic_store_n(&a->node[i].preempted, 0, __ATOMIC_RELEASE);
        if (back) kprintf("[DXGK] %s: node %u: %d buffer(s) of other contexts submitted again\n", svc, i, back);
    }
}

/* Whether another context than @c waits for node @n */
static bool others_wait(DxgkAdapter *a, int n, DxgkCtx *c)
{
    for (DxgkPacket *p = a->node[n].head; p; p = p->next)
        if (p->ctx && p->ctx != c) return true;
    for (DxgkCtx *x = a->ctxs; x; x = x->next)
        if (x != c && (int)x->node == n && x->head && !x->lost) return true;
    return false;
}

/* Node @n's faults, preemption and clock: the context at fault lost, a
 * preempted node's buffers back in their queues, a node that ran too long
 * asked to stop, one that did not stop in TDR_TICKS reset */
static void node_check(DxgkAdapter *a, int n, SchOut *o)
{
    const char *svc = a->drv->service;
    UINT32 fault = __atomic_exchange_n(&a->node[n].fault, 0, __ATOMIC_ACQ_REL);
    if (fault) {
        DxgkCtx *guilty = NULL;
        for (DxgkPacket *p = a->node[n].head; p; p = p->next)
            if (p->fence_id == fault) guilty = p->ctx;
        kprintf("[DXGK] %s: the GPU faulted at fence %u on node %d (0x%08x)\n", svc, fault, n, (UINT32)a->node[n].fault_status);
        if (guilty) for (DxgkPacket *p = a->node[n].head; p; p = p->next) {
            if (p->fence_id != fault) continue;
            p->dma_error = a->node[n].fault_status ? a->node[n].fault_status : ST_DEVICE_REMOVED;
            p->ctx = NULL;
            guilty->inflight--;
        }
        node_reset(a, n, guilty, "a GPU fault", o);
        return;
    }
    node_retire(a, n, o);
    UINT32 pre = __atomic_exchange_n(&a->node[n].preempted, 0, __ATOMIC_ACQ_REL);
    if (pre && pre == a->node[n].preempt_id) {
        DxgkCtx *was = a->node[n].head ? a->node[n].head->ctx : NULL;
        int back = node_take_back(a, n, true, o);
        a->node[n].preempt_id = 0;
        if (was) ctx_last(a, was);
        kprintf("[DXGK] %s: node %d preempted (fence %u): %d buffer(s) back in their contexts' queues\n", svc, n, pre, back);
        return;
    }
    if (!a->node[n].n) { a->node[n].preempt_id = 0; return; }
    UINT64 now = sched_ticks();
    DxgkCtx *c = a->node[n].head->ctx;
    if (a->node[n].preempt_id) {
        if (now - a->node[n].preempt_at >= TDR_TICKS) {
            if (recover_missed_fence(a, n, o) && !a->node[n].n) {
                a->node[n].preempt_id = 0;
                return;
            }
            c = a->node[n].head->ctx;
            kprintf("[DXGK] %s: node %d timed out: no preemption in %d s (fence %u)\n", svc, n, TDR_TICKS / 100,
                    a->node[n].preempt_id);
            node_reset(a, n, c, "a timeout", o);
        }
        return;
    }
    UINT64 ran = now - a->node[n].since;
    bool want = (c && c->closing) || ran >= TDR_TICKS || (ran >= QUANTUM_TICKS && others_wait(a, n, c));
    if (!want) return;
    if (ran >= TDR_TICKS && recover_missed_fence(a, n, o)) return;
    if (a->preempt == D3DKMDT_GRAPHICS_PREEMPTION_NONE || !a->drv->full.DxgkDdiPreemptCommand) {
        if (ran >= TDR_TICKS) {                     /* (no preemption: only the timeout) */
            kprintf("[DXGK] %s: node %d timed out: a buffer ran %d s (fence %u)\n", svc, n, TDR_TICKS / 100,
                    a->node[n].head->fence_id);
            node_reset(a, n, c, "a timeout", o);
        }
        return;
    }
    if (!++a->node[n].next_id) a->node[n].next_id = 1;
    DXGKARG_PREEMPTCOMMAND pc = { a->node[n].next_id, __atomic_load_n(&a->node[n].done, __ATOMIC_ACQUIRE), (unsigned int)n, 0 };
    a->node[n].preempt_id = pc.PreemptionFenceId;
    a->node[n].preempt_at = now;
    UINT8 irql = nt_KfRaiseIrql(DISPATCH_LEVEL);
    NT_STATUS st = a->drv->full.DxgkDdiPreemptCommand(a->ctx, &pc);
    nt_KeLowerIrql(irql);
    if (!NT_SUCCESS_(st)) {
        kprintf("[DXGK] %s: DxgkDdiPreemptCommand failed (0x%08x)\n", svc, (UINT32)st);
        a->node[n].preempt_at = now - TDR_TICKS;    /* (reset on the next pass) */
    }
}

/* Physical submissions are patched at PASSIVE_LEVEL and sent to the
 * miniport at DISPATCH_LEVEL. Both DDIs receive the same fence ID. */
static NT_STATUS submit_packet(DxgkAdapter *a, DxgkCtx *c, DxgkPacket *p)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    if (p->physical) {
        DXGKARG_PATCH patch = p->physical->patch;
        bool paging = (patch.Flags & DXGK_SUBMIT_PAGING) != 0;
        if (!paging) patch.hContext = c->kmd;
        patch.SubmissionFenceId = p->fence_id;
        NT_STATUS st = ddi->DxgkDdiPatch(a->ctx, &patch);
        if (!NT_SUCCESS_(st)) return st;
        DXGKARG_SUBMITCOMMAND submit = {
            .hContext = patch.hContext,
            .DmaBufferSegmentId = patch.DmaBufferSegmentId,
            .DmaBufferPhysicalAddress = patch.DmaBufferPhysicalAddress,
            .DmaBufferSize = patch.DmaBufferSize,
            .DmaBufferSubmissionStartOffset = patch.DmaBufferSubmissionStartOffset,
            .DmaBufferSubmissionEndOffset = patch.DmaBufferSubmissionEndOffset,
            .pDmaBufferPrivateData = patch.pDmaBufferPrivateData,
            .DmaBufferPrivateDataSize = patch.DmaBufferPrivateDataSize,
            .DmaBufferPrivateDataSubmissionStartOffset = patch.DmaBufferPrivateDataSubmissionStartOffset,
            .DmaBufferPrivateDataSubmissionEndOffset = patch.DmaBufferPrivateDataSubmissionEndOffset,
            .SubmissionFenceId = patch.SubmissionFenceId,
            .Flags = paging ? DXGK_SUBMIT_PAGING : 0,
            .NodeOrdinal = c->node,
        };
        p->may_dma = true;
        UINT8 irql = nt_KfRaiseIrql(DISPATCH_LEVEL);
        st = ddi->DxgkDdiSubmitCommand(a->ctx, &submit);
        nt_KeLowerIrql(irql);
        return st;
    }

    DXGKARG_SUBMITCOMMANDVIRTUAL submit = {
        .hContext = c->kmd,
        .DmaBufferVirtualAddress = p->va,
        .DmaBufferSize = p->size,
        .pDmaBufferPrivateData = p->priv,
        .DmaBufferPrivateDataSize = p->priv_size,
        .SubmissionFenceId = p->fence_id,
        .NodeOrdinal = c->node,
    };
    return ddi->DxgkDdiSubmitCommandVirtual(a->ctx, &submit);
}

/* Retire completed buffers and service each context as far as it can go.
 * Another pass may unblock a waiter when fences rise. */
static bool sch_run(DxgkAdapter *a)
{
    SchOut o = { NULL, &o.done, NULL, &o.lost };
    bool moved = __atomic_exchange_n(&a->moved, 0, __ATOMIC_ACQ_REL) != 0;
    sch_lock(a);
    for (int i = 0; i < a->nodes; i++) node_check(a, i, &o);
    for (DxgkCtx *c = a->ctxs; c; c = c->next) {
        DxgkPacket *p;
        while ((p = c->head)) {
            if (p->kind == PK_SIGNAL && c->inflight) break;          /* (after the work before it) */
            if (p->kind == PK_WAIT && !c->closing && !waits_reached(p)) break;
            if (p->kind == PK_DMA && (a->node[c->node].n >= MAX_INFLIGHT || a->node[c->node].preempt_id)) break;
            c->head = p->next;
            if (!c->head) c->tail = NULL;
            p->next = NULL;
            if (p->kind == PK_DMA) {
                if (!++a->node[c->node].next_id) a->node[c->node].next_id = 1;
                p->fence_id = a->node[c->node].next_id;
                __atomic_store_n(&a->node[c->node].last_submit, p->fence_id, __ATOMIC_RELEASE);
                NT_STATUS st = submit_packet(a, c, p);
                if (NT_SUCCESS_(st) || p->may_dma) {
                    if (!a->node[c->node].n) a->node[c->node].since = sched_ticks();
                    if (a->node[c->node].tail) a->node[c->node].tail->next = p;
                    else a->node[c->node].head = p;
                    a->node[c->node].tail = p;
                    a->node[c->node].n++;
                    c->inflight++;
                    if (!NT_SUCCESS_(st)) {
                        p->dma_error = st;
                        node_reset(a, c->node, c, "physical DMA submission failed", &o);
                        break;
                    }
                    continue;
                }
                kprintf("[DXGK] %s: %s DMA submission failed (0x%08x)\n",
                        a->drv->service, p->physical ? "physical" : "virtual", (UINT32)st);
                if (p->physical) {
                    p->dma_error = st;
                    ctx_lose(a, c, "DMA patch failed", &o);
                    out_add(&o.ltail, p);
                    break;
                }
            }
            out_add(&o.dtail, p);
        }
    }
    bool busy = false;
    for (int i = 0; i < a->nodes; i++) busy |= a->node[i].n != 0;
    a->busy = busy;
    sch_unlock(a);
    bool signalled = o.lost != NULL;
    for (DxgkPacket *p = o.done; p; p = p->next) signalled |= p->kind == PK_SIGNAL;
    if (moved) g_fops->moved();
    packets_free(o.done, SIG_VALUES);
    packets_free(o.lost, SIG_MAX);
    return signalled || moved;
}

static void sch_worker(void *arg)
{
    DxgkAdapter *a = arg;
    while (!a->sch_stop) {
        INT64 t = -10000LL * 50;                    /* (with buffers at the driver: its clock looked at each 50 ms) */
        nt_KeWaitForSingleObject(&a->sch_ev, 0, 0, 0, a->busy ? &t : NULL);
        while (!a->sch_stop && sch_run(a)) {}
        nt_KeSetEvent(&a->sch_progress, 0, 0);
    }
    nt_KeSetEvent(&a->sch_dead, 0, 0);
}

/* A render adapter whose driver takes submissions: its nodes and its thread */
static void sch_start(DxgkAdapter *a, unsigned int nodes)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    a->sched = false;
    a->physical_dma = ddi->Version < DXGKDDI_INTERFACE_VERSION_WDDM2_0;
    bool submit = a->physical_dma ? ddi->DxgkDdiSubmitCommand && ddi->DxgkDdiPatch && a->intr
                                  : a->gpummu && ddi->DxgkDdiSubmitCommandVirtual;
    if (!g_fops || !submit || !ddi->DxgkDdiCreateContext || !ddi->DxgkDdiDestroyContext)
        return;
    a->nodes = nodes < 1 ? 1 : nodes > MAX_NODES ? MAX_NODES : (int)nodes;
    memset(a->node, 0, sizeof(a->node));
    a->moved = 0;
    a->busy = false;
    a->sch_stop = false;
    nt_KeInitializeEvent(&a->sch_lock, NT_SynchronizationEvent, 1);
    nt_KeInitializeEvent(&a->sch_ev, NT_SynchronizationEvent, 0);
    nt_KeInitializeEvent(&a->sch_progress, NT_SynchronizationEvent, 0);
    nt_KeInitializeEvent(&a->sch_dead, NT_NotificationEvent, 0);
    if (!sched_create_thread_ex("dxgk-vidsch", sch_worker, a, PRIO_DEVICE, 16 * 1024)) {
        kprintf("[DXGK] %s: no scheduler thread\n", a->drv->service);
        return;
    }
    a->sched = true;
    bool pre = a->preempt != D3DKMDT_GRAPHICS_PREEMPTION_NONE && ddi->DxgkDdiPreemptCommand;
    kprintf("[DXGK] %s: scheduler running, %d node(s)%s; preemption %s, TDR %s\n", a->drv->service, a->nodes,
            a->intr ? ", interrupt connected" : "",
            !pre ? "none" : a->preempt == D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY ? "at DMA buffer boundaries"
                                                                                           : "inside DMA buffers",
            ddi->DxgkDdiResetEngine && a->engine_tdr ? "per engine" : ddi->DxgkDdiResetFromTimeout ? "per adapter" : "none");
}

static void sch_stop(DxgkAdapter *a)
{
    if (!a->sched) return;
    a->sched = false;
    a->sch_stop = true;
    nt_KeSetEvent(&a->sch_ev, 0, 0);
    nt_KeWaitForSingleObject(&a->sch_dead, 0, 0, 0, NULL);
    for (int i = 0; i < a->nodes; i++) {            /* (what the driver never finished: its contexts are gone) */
        packets_free(a->node[i].head, SIG_NONE);
        a->node[i].head = a->node[i].tail = NULL;
        a->node[i].n = 0;
    }
    if (a->paging_ctx) {
        DxgkCtx **p = &a->ctxs;
        while (*p && *p != a->paging_ctx) p = &(*p)->next;
        if (*p) *p = a->paging_ctx->next;
        packets_free(a->paging_ctx->head, SIG_NONE);
        kfree(a->paging_ctx);
        a->paging_ctx = NULL;
    }
}

static DxgkCtx *ctx_of(DxgkAdapter *a, UINT32 h)
{
    for (DxgkCtx *c = a ? a->ctxs : NULL; c; c = c->next) if (c->handle == h) return c;
    return NULL;
}

static NT_STATUS ctx_queue(DxgkAdapter *a, DxgkCtx *c, DxgkPacket *p)
{
    sch_lock(a);
    NT_STATUS st = c->lost || a->node[c->node].unsafe ? ST_DEVICE_REMOVED :
                   c->closing ? NT_STATUS_INVALID_PARAMETER : NT_STATUS_SUCCESS;
    if (NT_SUCCESS_(st)) {
        p->ctx = c;
        if (c->tail) c->tail->next = p;
        else c->head = p;
        c->tail = p;
    }
    sch_unlock(a);
    if (NT_SUCCESS_(st)) nt_KeSetEvent(&a->sch_ev, 0, 0);
    return st;
}

/* Its queued work run (waits from the GPU let go; a buffer still running is
 * preempted, or reset after TDR_TICKS), for 2 TDRs at most, then
 * DxgkDdiDestroyContext */
static void ctx_destroy(DxgkAdapter *a, DxgkCtx *c)
{
    sch_lock(a);
    c->closing = true;
    sch_unlock(a);
    nt_KeSetEvent(&a->sch_ev, 0, 0);
    for (int i = 0; i < 2 * TDR_TICKS + 100; i++) {
        sch_lock(a);
        bool idle = !c->head && !c->inflight;
        sch_unlock(a);
        if (idle) break;
        INT64 t = -10000LL * 10;
        nt_KeWaitForSingleObject(&a->sch_progress, 0, 0, 0, &t);
    }
    sch_lock(a);
    DxgkPacket *drop = c->head;
    c->head = c->tail = NULL;
    bool unsafe = a->physical_dma && (c->inflight || a->node[c->node].unsafe);
    if (c->inflight) {
        kprintf("[DXGK] %s: a context destroyed with %d DMA buffer(s) still at the GPU\n", a->drv->service, c->inflight);
        for (int i = 0; i < a->nodes; i++)
            for (DxgkPacket *p = a->node[i].head; p; p = p->next)
                if (p->ctx == c) p->ctx = NULL;
    }
    for (DxgkCtx **pp = &a->ctxs; *pp; pp = &(*pp)->next)
        if (*pp == c) { *pp = c->next; break; }
    sch_unlock(a);
    packets_free(drop, SIG_NONE);
    if (unsafe) {
        c->next = a->unsafe_contexts;
        a->unsafe_contexts = c;
        kprintf("[DXGK] %s: deferred native context destruction until PCI stops DMA\n", a->drv->service);
        return;
    }
    a->drv->full.DxgkDdiDestroyContext(c->kmd);
    kfree(c);
}

/* (the last open or share gone: the driver destroys it) */
static void global_free(DxgkAdapter *a, DxgkGlobal *g, bool call_driver)
{
    DxgkLegacyResource *batch = g->batch_resource;
    void *native_resource = batch ? batch->kmd : g->kmd_resource;
    bool last = !batch || --batch->refs == 0;
    if (call_driver) {
        DXGKARG_DESTROYALLOCATION d = {1, &g->kmd, native_resource, native_resource && last ? 1u : 0};
        a->drv->full.DxgkDdiDestroyAllocation(a->ctx, &d);
    }
    if (last) kfree(batch);
    if (g->legacy_range.segment) DxgkLegacyRelease(&a->legacy_mem, &g->legacy_range);
    else a->seg[g->seg].used -= g->size;
    for (DxgkGlobal **pp = &a->globals; *pp; pp = &(*pp)->next)
        if (*pp == g) { *pp = g->next; break; }
    kfree(g->priv);
    kfree(g->resource_priv);
    kfree(g);
}

static void global_unref(DxgkAdapter *a, DxgkGlobal *g)
{
    if (!--g->refs) global_free(a, g, true);
}

static NT_STATUS legacy_release_swizzle(DxgkAdapter *a, DxgkAlloc *al)
{
    if (!al->swizzle_acquired) return NT_STATUS_SUCCESS;
    DXGKARG_RELEASESWIZZLINGRANGE req = {
        .hAllocation = al->g->kmd, .RangeId = al->swizzle_id, .PrivateDriverData = al->swizzle_private,
    };
    NtDriverTrace t = NtDriverTraceBegin("wddm", a->drv->service, "Allocation.ReleaseSwizzlingRange");
    NtDriverTracePoint(t, "range", req.RangeId);
    NT_STATUS st = a->drv->full.DxgkDdiReleaseSwizzlingRange(a->ctx, &req);
    NtDriverTraceEnd(t, (UINT32)st);
    if (st == NT_STATUS_SUCCESS) {
        a->legacy_mem.swizzling_ids &= ~(UINT64_C(1) << req.RangeId);
        al->swizzle_acquired = false;
    } else {
        __atomic_store_n(&al->quarantined, true, __ATOMIC_RELEASE);
    }
    return NT_SUCCESS_(st) && st != NT_STATUS_SUCCESS ? NT_STATUS_INVALID_DEVICE_REQUEST : st;
}

static void alloc_close(DxgkAdapter *a, DxgkAlloc *al, bool call_driver)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    DXGKARG_CLOSEALLOCATION c = { 1, &al->devspec };
    if (call_driver) {
        if (legacy_release_swizzle(a, al) != NT_STATUS_SUCCESS) return;
        for (DxgkRange *r = al->dev->proc ? al->dev->proc->ranges : NULL; r; r = r->next)
            if (r->alloc == al->handle) range_unmap(a, al->dev->proc, r);
        if (al->devspec) ddi->DxgkDdiCloseAllocation(al->dev->kmd, &c);
    }
    if (!--al->g->refs) global_free(a, al->g, call_driver);
    for (DxgkAlloc **pp = &a->allocs; *pp; pp = &(*pp)->next)
        if (*pp == al) { *pp = al->next; break; }
    kfree(al);
}

static void alloc_free(DxgkAdapter *a, DxgkAlloc *al)
{
    al->closing = true;
    if (!__atomic_load_n(&al->pins, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&al->quarantined, __ATOMIC_ACQUIRE)) alloc_close(a, al, true);
}

static void dev_close(DxgkAdapter *a, DxgkDev *d, bool call_driver)
{
    if (call_driver) a->drv->full.DxgkDdiDestroyDevice(d->kmd);
    if (d->proc) proc_release(a, d->proc);
    for (DxgkDev **pp = &a->devs; *pp; pp = &(*pp)->next)
        if (*pp == d) { *pp = d->next; break; }
    kfree(d);
}

static bool dev_has_native_refs(const DxgkAdapter *a, const DxgkDev *d)
{
    for (const DxgkAlloc *al = a->allocs; al; al = al->next)
        if (al->dev == d) return true;
    for (const DxgkCtx *c = a->unsafe_contexts; c; c = c->next)
        if (c->dev == d) return true;
    return false;
}

/* Reap deferred closes after packet retirement. The render and adapter
 * locks are held. Uncertain DMA ownership keeps the allocation and VRAM
 * reserved until the adapter has stopped. */
static void reap_legacy_closes(DxgkAdapter *a)
{
    for (DxgkAlloc *al = a->allocs, *next; al; al = next) {
        next = al->next;
        if (al->closing) alloc_free(a, al);
    }
    for (DxgkDev *d = a->devs, *next; d; d = next) {
        next = d->next;
        if (d->closing && !dev_has_native_refs(a, d)) dev_close(a, d, true);
    }
}

static void dev_free(DxgkAdapter *a, DxgkDev *d)
{
    d->closing = true;
    for (DxgkCtx *c = a->ctxs, *next; c; c = next) {
        next = c->next;
        if (c->dev == d) ctx_destroy(a, c);
    }
    for (DxgkAlloc *al = a->allocs, *next; al; al = next) {
        next = al->next;
        if (al->dev == d) alloc_free(a, al);
    }
    if (!dev_has_native_refs(a, d)) dev_close(a, d, true);
}

/* (a stopping adapter: what processes still have of it goes first) */
static void render_teardown(DxgkAdapter *a)
{
    lock(a);
    int n = 0;
    for (DxgkDev *d = a->devs, *next; d; d = next) {
        next = d->next;
        dev_free(a, d);
        n++;
    }
    if (!a->physical_dma) {
        /* (shares still held: they find nothing) */
        while (a->globals) { a->globals->refs = 1; global_unref(a, a->globals); }
    }
    a->nseg = 0;
    unlock(a);
    sch_stop(a);
    if (n) kprintf("[DXGK] %s: %d render device(s) closed for adapter stop\n", a->drv->service, n);
}

/* VidSch has stopped and the PDO has disabled PCI bus mastering. Pending
 * legacy objects that were unsafe to close have no live kernel handles. */
static void release_stopped_legacy(DxgkAdapter *a)
{
    if (!a->physical_dma) return;
    while (a->unsafe_contexts) {
        DxgkCtx *c = a->unsafe_contexts;
        a->unsafe_contexts = c->next;
        kfree(c);
    }
    while (a->unsafe_render_dma) {
        LegacyRenderDma *dma = a->unsafe_render_dma;
        a->unsafe_render_dma = dma->next;
        release_legacy_dma_backing(dma);
    }
    while (a->allocs) alloc_close(a, a->allocs, false);
    while (a->devs) dev_close(a, a->devs, false);
    while (a->globals) global_free(a, a->globals, false);
}

static void intr_disconnect(DxgkAdapter *a)
{
    if (!a->intr) return;
    NT_IO_DISCONNECT_INTERRUPT_PARAMETERS p = { NT_CONNECT_LINE_BASED, a->intr };
    nt_IoDisconnectInterruptEx(&p);
    a->intr = NULL;
}

/* Query the whole child list: a miniport can reject a shorter buffer even
 * when the host only needs the first connected output. */
/* The boot panel's detailed timing includes the blanking intervals required
 * by a native miniport. An EDID without that timing supplies no fallback. */
static void boot_panel_timing(DxgkAdapter *a, const UINT8 edid[128])
{
    static const UINT8 header[] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    UINT8 sum = 0;
    for (unsigned i = 0; i < 128; i++) sum += edid[i];
    if (sum || memcmp(edid, header, sizeof(header)) || edid[18] != 1) return;
    UINT64 phys;
    int w, h, pitch;
    if (!DisplayPostInfo(&phys, &w, &h, &pitch, NULL)) return;
    for (unsigned i = 54; i < 126; i += 18) {
        const UINT8 *d = &edid[i];
        UINT32 rate = ((UINT32)d[0] | (UINT32)d[1] << 8) * 10000;
        UINT32 x = d[2] | ((UINT32)d[4] & 0xf0) << 4;
        UINT32 y = d[5] | ((UINT32)d[7] & 0xf0) << 4;
        UINT32 hblank = d[3] | ((UINT32)d[4] & 0x0f) << 8;
        UINT32 vblank = d[6] | ((UINT32)d[7] & 0x0f) << 8;
        if (!rate || !hblank || !vblank || (d[17] & 0x80) || x != (UINT32)w || y != (UINT32)h)
            continue;
        D3DKMDT_VIDEO_SIGNAL_INFO *s = &a->edid_mode.VideoSignalInfo;
        s->VideoStandard = D3DKMDT_VSS_OTHER;
        s->ActiveSize = (D3DKMDT_2DREGION){x, y};
        s->TotalSize = (D3DKMDT_2DREGION){x + hblank, y + vblank};
        s->HSyncFreq = (D3DDDI_RATIONAL){rate, s->TotalSize.cx};
        s->VSyncFreq = (D3DDDI_RATIONAL){rate, s->TotalSize.cx * s->TotalSize.cy};
        s->PixelRate = rate;
        s->ScanLineOrdering = 1;
        kprintf("[DXGK] %s: EDID %ux%u, totals %ux%u, pixel clock %u Hz, refresh %u/%u Hz\n",
                a->drv->service, x, y, s->TotalSize.cx, s->TotalSize.cy, rate,
                s->VSyncFreq.Numerator, s->VSyncFreq.Denominator);
        a->edid_mode.ColorBasis = D3DKMDT_CB_SCRGB;
        a->edid_mode.ColorCoeffDynamicRanges[0] = 8;
        a->edid_mode.ColorCoeffDynamicRanges[1] = 8;
        a->edid_mode.ColorCoeffDynamicRanges[2] = 8;
        a->edid_mode.Preference = D3DKMDT_MP_PREFERRED;
        return;
    }
}

static bool probe_display_outputs(DxgkAdapter *a, UINT32 children)
{
    const KMDDOD_INITIALIZATION_DATA *ddi = &a->drv->ddi;
    const char *service = a->drv->service;
    if (!children || !ddi->DxgkDdiQueryChildRelations) return false;
    if (children > MAX_CHILDREN) {
        kprintf("[DXGK] %s: invalid child count %u\n", service, children);
        return false;
    }

    UINT32 bytes = (children + 1) * sizeof(DXGK_CHILD_DESCRIPTOR);
    DXGK_CHILD_DESCRIPTOR *relations = kzalloc(bytes);
    if (!relations) return false;
    NtDriverTrace trace = NtDriverTraceBegin("wddm", service, "QueryChildRelations");
    NtDriverTracePoint(trace, "declared-children", children);
    NT_STATUS status = ddi->DxgkDdiQueryChildRelations(a->ctx, relations, bytes);
    NtDriverTraceEnd(trace, (UINT32)status);
    if (!NT_SUCCESS_(status)) {
        kprintf("[DXGK] %s: DxgkDdiQueryChildRelations failed (0x%08x)\n", service, (UINT32)status);
        kfree(relations);
        return false;
    }

    bool found = false;
    for (UINT32 i = 0; i < children && relations[i].ChildDeviceType != TypeUninitialized; i++) {
        const DXGK_CHILD_DESCRIPTOR *child = &relations[i];
        if (child->ChildDeviceType != TypeVideoOutput || child->ChildUid == UINT32_MAX) continue;
        DXGK_CHILD_STATUS state = { .Type = StatusConnection, .ChildUid = child->ChildUid };
        bool connected = child->ChildCapabilities.HpdAwareness == HpdAwarenessAlwaysConnected;
        if (!connected && ddi->DxgkDdiQueryChildStatus) {
            trace = NtDriverTraceBegin("wddm", service, "QueryChildStatus");
            NtDriverTracePoint(trace, "child-uid", child->ChildUid);
            status = ddi->DxgkDdiQueryChildStatus(a->ctx, &state, 1);
            NtDriverTraceEnd(trace, (UINT32)status);
            if (!NT_SUCCESS_(status)) {
                kprintf("[DXGK] %s: output %u connection query failed (0x%08x)\n",
                        service, child->ChildUid, (UINT32)status);
                continue;
            }
            connected = state.HotPlug.Connected;
        }
        kprintf("[DXGK] %s: output %u %s\n", service, child->ChildUid, connected ? "connected" : "disconnected");
        if (connected && !found) {
            a->target = child->ChildUid;
            found = true;
        }
    }
    kfree(relations);
    if (!found) {
        kprintf("[DXGK] %s: no connected display output\n", service);
        return false;
    }

    if (ddi->DxgkDdiQueryDeviceDescriptor) {
        UINT8 edid[128] = {0};
        DXGK_DEVICE_DESCRIPTOR desc = { 0, sizeof(edid), edid };
        status = ddi->DxgkDdiQueryDeviceDescriptor(a->ctx, a->target, &desc);
        if (status == NT_STATUS_SUCCESS) {
            kprintf("[DXGK] %s: output %u's EDID read\n", service, a->target);
            boot_panel_timing(a, edid);
        }
        else if (status == STATUS_MONITOR_NO_DESCRIPTOR)
            kprintf("[DXGK] %s: output %u has no EDID\n", service, a->target);
        else kprintf("[DXGK] %s: output %u EDID query failed (0x%08x)\n", service, a->target, (UINT32)status);
    }
    return true;
}

static bool legacy_scanout_ready(const DxgkAdapter *a)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    if (!ddi->DxgkDdiGetStandardAllocationDriverData || !ddi->DxgkDdiSetVidPnSourceAddress ||
        !ddi->DxgkDdiSetVidPnSourceVisibility || !a->ntmodes) return false;
    for (UINT32 i = 0; i < a->legacy_mem.count; i++)
        if (a->legacy_mem.segments[i].cpu_base) return true;
    return false;
}

static void free_legacy_primaries(DxgkAdapter *a);

static NT_STATUS release_post_display(DxgkAdapter *a, DXGK_DISPLAY_INFORMATION *info)
{
    const KMDDOD_INITIALIZATION_DATA *ddi = &a->drv->ddi;
    if (a->target == UINT32_MAX || !ddi->DxgkDdiStopDeviceAndReleasePostDisplayOwnership ||
        (a->drv->render && !a->display_committed))
        return NT_STATUS_NOT_SUPPORTED;
    NtDriverTrace t = NtDriverTraceBegin("wddm", a->drv->service, "StopAndReleasePostDisplayOwnership");
    NT_STATUS st = ddi->DxgkDdiStopDeviceAndReleasePostDisplayOwnership(a->ctx, a->target, info);
    NtDriverTracePoint(t, "framebuffer", info->PhysicAddress);
    NtDriverTracePoint(t, "width", info->Width);
    NtDriverTracePoint(t, "height", info->Height);
    NtDriverTracePoint(t, "pitch", info->Pitch);
    NtDriverTraceEnd(t, (UINT32)st);
    return st;
}

static NT_STATUS reject_boot_scanout(DxgkAdapter *a, const char *reason)
{
    /* This miniport's release DDI requires an initialized display mode.
     * Leave the adapter running without a WDDM desktop until it has one. */
    if (a->firmware_uma && !a->display_committed) {
        a->shown = false;
        kprintf("[DXGK] %s: POST handoff failed (%s); leaving the adapter started without a WDDM desktop\n",
                a->drv->service, reason);
        return NT_STATUS_SUCCESS;
    }
    kprintf("[DXGK] %s: POST handoff failed (%s), restoring the basic display\n", a->drv->service, reason);
    render_teardown(a);
    DesktopLockAlone();
    lock(a);
    DXGK_DISPLAY_INFORMATION info = {0};
    NT_STATUS st = release_post_display(a, &info);
    if (st != NT_STATUS_SUCCESS) a->drv->ddi.DxgkDdiStopDevice(a->ctx);
    bool restored = st == NT_STATUS_SUCCESS &&
                    (info.ColorFormat == D3DDDIFMT_X8R8G8B8 || info.ColorFormat == D3DDDIFMT_A8R8G8B8 ||
                     info.ColorFormat == D3DDDIFMT_X8B8G8R8 || info.ColorFormat == D3DDDIFMT_A8B8G8R8) &&
                    owns_post_scanout(a, info.PhysicAddress, (UINT64)info.Height * info.Pitch) &&
                    DisplayRestoreFirmwareScanout(info.PhysicAddress, info.Width, info.Height, info.Pitch,
                                                  info.ColorFormat == D3DDDIFMT_X8R8G8B8 ||
                                                  info.ColorFormat == D3DDDIFMT_A8R8G8B8);
    if (!restored)
        kprintf("[DXGK] %s: no usable framebuffer returned after POST release (0x%08x)\n",
                a->drv->service, (UINT32)st);
    /* PnP removes the failed function driver. Keep CPU access for the
     * basic framebuffer while the PDO still disables interrupts and DMA. */
    NtPnpKeepPostMemoryDecode(a->pdo);
    a->shown = a->started = false;
    free_legacy_primaries(a);
    intr_disconnect(a);
    unlock(a);
    DesktopUnlockAlone();
    return NT_STATUS_DEVICE_NOT_READY;
}

static bool uses_firmware_uma(DxgkAdapter *a)
{
    UINT32 device, subsystem;
    /* Apple MCP79 GeForce 9400M in MacBook6,1, as identified by its PCI IDs. */
    return NtPnpConfig(a->pdo, false, &device, 0, sizeof(device)) == sizeof(device) &&
           device == 0x086310de &&
           NtPnpConfig(a->pdo, false, &subsystem, 0x2c, sizeof(subsystem)) == sizeof(subsystem) &&
           subsystem == 0x00bd106b;
}

static NT_STATUS adapter_start(DxgkAdapter *a, NT_CM_RESOURCE_LIST *xlat)
{
    const KMDDOD_INITIALIZATION_DATA *ddi = &a->drv->ddi;
    const char *svc = a->drv->service;
    kfree(a->xlat);
    a->xlat = copy_resources(xlat);
    if (xlat && xlat->Count && !a->xlat) return NT_STATUS_INSUFFICIENT_RESOURCES;
    UINT64 boot_phys, boot_size;
    int boot_w, boot_h, boot_pitch;
    bool boot_owner = a->drv->render &&
                      DisplayBootFramebuffer(&boot_phys, &boot_size, &boot_w, &boot_h) &&
                      DisplayPostInfo(&boot_phys, &boot_w, &boot_h, &boot_pitch, NULL) &&
                      owns_post_scanout(a, boot_phys, (UINT64)boot_h * boot_pitch);
    a->firmware_uma = boot_owner && uses_firmware_uma(a);
    a->display_committed = false;
    memset(&a->edid_mode, 0, sizeof(a->edid_mode));

    char key[sizeof(a->device_regbuf) / sizeof(a->device_regbuf[0])];
    a->device_regpath = a->drv->regpath;                 /* also supports adapters without an installed class entry */
    if (NtPnpDriverKeyPath(a->pdo, key, sizeof(key))) {
        size_t length = strlen(key);
        for (size_t i = 0; i <= length; i++) a->device_regbuf[i] = (UINT8)key[i];
        a->device_regpath = (NT_UNICODE_STRING){length * 2, (length + 1) * 2, a->device_regbuf};
    }
    fill_interface(a);
    if (ddi->DxgkDdiInterruptRoutine && !a->intr) {      /* (its line, if the PnP manager gave it one) */
        NT_IO_CONNECT_INTERRUPT_PARAMETERS p;
        memset(&p, 0, sizeof(p));
        p.Version = NT_CONNECT_LINE_BASED;
        p.LineBased.PhysicalDeviceObject = a->pdo;
        p.LineBased.InterruptObject = &a->intr;
        p.LineBased.ServiceRoutine = isr;
        p.LineBased.ServiceContext = a;
        NtDriverTrace trace = NtDriverTraceBegin("wddm", svc, "IoConnectInterruptEx");
        NT_STATUS status = nt_IoConnectInterruptEx(&p);
        NtDriverTraceEnd(trace, status);
        if (!NT_SUCCESS_(status)) a->intr = NULL;
    }
    DXGK_START_INFO si = {
        .RequiredDmaQueueEntry = a->drv->render ? MAX_INFLIGHT : 0,
        .AdapterGuid = a->guid,
        .AdapterLuid.LowPart = a->luid,
    };
    unsigned int sources = 0, children = 0;
    a->target = UINT32_MAX;                           /* a boot target is unknown until enumerated */
    kprintf("[DXGK] %s: entering DxgkDdiStartDevice (host DDI 0x%x, line interrupt %s)\n",
            svc, a->cb.Version, a->intr ? "connected" : "unavailable");
    NtDriverTrace trace = NtDriverTraceBegin("wddm", svc, "DxgkDdiStartDevice");
    NtDriverTracePoint(trace, "host-ddi-version", a->cb.Version);
    NtDriverTracePoint(trace, "line-interrupt", a->intr != NULL);
    NT_STATUS st = ddi->DxgkDdiStartDevice(a->ctx, &si, &a->cb, &sources, &children);
    NtDriverTracePoint(trace, "sources", sources);
    NtDriverTracePoint(trace, "children", children);
    NtDriverTraceEnd(trace, (UINT32)st);
    if (!NT_SUCCESS_(st)) {
        kprintf("[DXGK] %s: DxgkDdiStartDevice failed (0x%08x)\n", svc, (UINT32)st);
        intr_disconnect(a);
        return st;
    }
    a->started = true;
    a->sources = sources;
    DXGK_DRIVERCAPS caps;
    memset(&caps, 0, sizeof(caps));
    bool legacy = a->drv->render && a->drv->full.Version < DXGKDDI_INTERFACE_VERSION_WDDM2_0;
    unsigned int caps_size = legacy ? __builtin_offsetof(DXGK_DRIVERCAPS, InternalGpuVirtualAddressRangeStart)
                                    : sizeof(caps);
    DXGKARG_QUERYADAPTERINFO q = { DXGKQAITYPE_DRIVERCAPS, NULL, 0, &caps, caps_size, 0, NULL };
    trace = NtDriverTraceBegin("wddm", svc, "QueryAdapterInfo.DriverCaps");
    NT_STATUS caps_status = ddi->DxgkDdiQueryAdapterInfo ?
        ddi->DxgkDdiQueryAdapterInfo(a->ctx, &q) : NT_STATUS_NOT_SUPPORTED;
    if (NT_SUCCESS_(caps_status)) NtDriverTracePoint(trace, "swizzling-ranges", caps.NumberOfSwizzlingRanges);
    NtDriverTraceEnd(trace, (UINT32)caps_status);
    if (NT_SUCCESS_(caps_status))
        kprintf("[DXGK] %s: started, %u source(s), %u output(s), WDDM %u.%u\n", svc, sources, children,
                (UINT32)caps.WDDMVersion >> 12, (UINT32)caps.WDDMVersion >> 8 & 0xF);
    else
        kprintf("[DXGK] %s: started, %u source(s), %u output(s)\n", svc, sources, children);
    a->wddm = caps.WDDMVersion;
    a->preempt = caps.PreemptionCaps.Graphics;
    a->engine_tdr = caps.SupportPerEngineTDR != 0;
    if (a->drv->render) {
        if (legacy) {
            a->paging_node = caps.MemoryManagementCaps.PagingNode;
            a->legacy_dma_limit = 1ull << 32;
            if (caps.HighestAcceptableAddress && caps.HighestAcceptableAddress < a->legacy_dma_limit)
                a->legacy_dma_limit = caps.HighestAcceptableAddress + 1;
            if (legacy_segments(a)) {
                if (NT_SUCCESS_(caps_status)) a->legacy_mem.swizzling_count = caps.NumberOfSwizzlingRanges;
                sch_start(a, caps.GpuEngineTopology.NbAsymetricProcessingNodes ?
                          caps.GpuEngineTopology.NbAsymetricProcessingNodes : 1);
                if (a->sched && a->drv->full.DxgkDdiRender && a->legacy_mem.count &&
                    DxgkTestPhysicalFixture(svc, a->pdo)) {
                    a->nseg = 1;
                    a->seg[0].size = a->legacy_mem.segments[0].size;
                    a->seg[0].flags = a->legacy_mem.segments[0].flags;
                    kprintf("[DXGK] %s: confined QEMU EDU physical render fixture available\n", svc);
                }
            }
        } else render_start(a, caps.MemoryManagementCaps.Value, caps.GpuEngineTopology.NbAsymetricProcessingNodes);
    }

    if (!sources || !probe_display_outputs(a, children))
        return boot_owner ? reject_boot_scanout(a, "no connected target") : NT_STATUS_SUCCESS;
    if (ddi->DxgkDdiEnumVidPnCofuncModality) read_modes(a);
    UINT64 phys;
    int w, h, pitch;
    if (!a->nmodes || !ddi->DxgkDdiIsSupportedVidPn || !ddi->DxgkDdiCommitVidPn ||
        !DisplayPostInfo(&phys, &w, &h, &pitch, NULL)) {
        kprintf("[DXGK] %s: no usable VidPN to offer the desktop\n", svc);
        return boot_owner ? reject_boot_scanout(a, "no usable VidPN") : NT_STATUS_SUCCESS;
    }
    if (a->drv->render && (!legacy || !legacy_scanout_ready(a) ||
                           !owns_post_scanout(a, phys, (UINT64)h * pitch))) {
        kprintf("[DXGK] %s: output %u probed, no eligible legacy boot scanout\n", svc, a->target);
        return boot_owner ? reject_boot_scanout(a, !a->ntmodes ? "no target timing" :
                                                "no supported linear primary") : NT_STATUS_SUCCESS;
    }
    a->cur = a->modes[0];
    bool boot_mode = false;
    for (int i = 0; i < a->nmodes; i++) {
        if (a->modes[i].w == w && a->modes[i].h == h) {
            a->cur = a->modes[i];
            boot_mode = true;
            break;
        }
    }
    if (a->drv->render && !boot_mode) {
        kprintf("[DXGK] %s: boot mode %dx%d unavailable; keeping the firmware scanout\n", svc, w, h);
        return boot_owner ? reject_boot_scanout(a, "boot mode unavailable") : NT_STATUS_SUCCESS;
    }
    a->disp = (DisplayWddm){
        .name = svc, .ctx = a, .display_only = !a->drv->render,
        .set_mode = disp_set_mode, .present = disp_present,
    };
    a->shown = true;
    if (boot_owner) {
        DesktopLockAlone();
        bool attached = DisplayWddmAttachNow(&a->disp, a->modes, a->nmodes, a->cur);
        DesktopUnlockAlone();
        if (!attached) return reject_boot_scanout(a, "initial mode commit failed");
    } else DisplayWddmOffer(&a->disp, a->modes, a->nmodes, a->cur);
    return NT_STATUS_SUCCESS;
}

/* What the driver left mapped (DxgkCbMapMemory), once it is removed: a
 * driver may keep its registers mapped from StopDevice to RemoveDevice
 * (viogpudo.sys resets its virtio device there) */
static void unmap_leftovers(DxgkAdapter *a)
{
    for (int i = 0; i < MAX_MAPS; i++)
        if (a->map[i].va) { nt_MmUnmapIoSpace(a->map[i].va, a->map[i].len); a->map[i].va = NULL; }
}

/* SURPRISE_REMOVAL or REMOVE_DEVICE: the driver stops (on REMOVE_DEVICE,
 * @remove, it is removed too, while its device still decodes), @irp goes
 * down (the PCI bus turns the function's decoding off), and the display
 * layer's built-in driver gets the screen back as the driver left it */
static void free_legacy_primaries(DxgkAdapter *a)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    DxgkLegacyPrimaryDestroy(ddi, a->ctx, a->drv->service, &a->legacy_mem, a->failed_primary);
    DxgkLegacyPrimaryDestroy(ddi, a->ctx, a->drv->service, &a->legacy_mem, a->primary);
    a->primary = a->failed_primary = NULL;
}

static NT_STATUS adapter_stop(DxgkAdapter *a, NT_IRP *irp, bool remove)
{
    const KMDDOD_INITIALIZATION_DATA *ddi = &a->drv->ddi;
    if (!a->started) {
        if (remove) { ddi->DxgkDdiRemoveDevice(a->ctx); unmap_leftovers(a); }
        NT_STATUS st = forward(a, irp);
        if (remove) release_stopped_legacy(a);
        return st;
    }
    if (a->drv->render) render_teardown(a);
    DesktopLockAlone();                               /* (no frame half presented; the desktop's order: it, then us) */
    lock(a);
    DXGK_DISPLAY_INFORMATION info;
    memset(&info, 0, sizeof(info));
    if ((a->primary || a->failed_primary) && source_visible(a, false)) free_legacy_primaries(a);
    NT_STATUS st = release_post_display(a, &info);
    if (NT_SUCCESS_(st))
        kprintf("[DXGK] %s: stopped; it left %ux%u (pitch %u) at %llx\n", a->drv->service, info.Width, info.Height,
                info.Pitch, (unsigned long long)info.PhysicAddress);
    else {
        ddi->DxgkDdiStopDevice(a->ctx);
        info.Width = (UINT32)a->cur.w;
        info.Height = (UINT32)a->cur.h;
        kprintf("[DXGK] %s: stopped\n", a->drv->service);
    }
    a->started = false;
    if (a->primary || a->failed_primary) free_legacy_primaries(a);
    intr_disconnect(a);
    if (remove) { ddi->DxgkDdiRemoveDevice(a->ctx); unmap_leftovers(a); }
    st = forward(a, irp);
    release_stopped_legacy(a);
    if (a->shown) DisplayWddmWithdraw(&a->disp, (DisplayMode){ (int)info.Width, (int)info.Height });
    a->shown = false;
    unlock(a);
    DesktopUnlockAlone();
    return st;
}

static void adapter_free(DxgkAdapter *a)
{
    for (DxgkAdapter **pp = &g_adapters; *pp; pp = &(*pp)->next)
        if (*pp == a) { *pp = a->next; break; }
    a->drv->adapters--;
    kfree(a->xlat);
    kfree(a->pbuf);
    kfree(a);
}

static NT_STATUS adapter_pnp(DxgkAdapter *a, NT_IRP *irp, NT_IO_STACK_LOCATION *sl)
{
    switch (sl->MinorFunction) {
    case NT_IRP_MN_START_DEVICE: {
        NT_STATUS st = forward_and_wait(a, irp);
        render_lock();
        if (NT_SUCCESS_(st)) st = adapter_start(a, sl->Parameters.StartDevice.AllocatedResourcesTranslated);
        render_unlock();
        return complete(irp, st);
    }
    case NT_IRP_MN_QUERY_REMOVE_DEVICE:
    case NT_IRP_MN_QUERY_STOP_DEVICE:
    case NT_IRP_MN_CANCEL_REMOVE_DEVICE:
        irp->IoStatus.Status = NT_STATUS_SUCCESS;
        return forward(a, irp);
    case NT_IRP_MN_SURPRISE_REMOVAL: {
        irp->IoStatus.Status = NT_STATUS_SUCCESS;
        render_lock();
        NT_STATUS st = adapter_stop(a, irp, false);
        render_unlock();
        return st;
    }
    case NT_IRP_MN_REMOVE_DEVICE: {
        irp->IoStatus.Status = NT_STATUS_SUCCESS;
        render_lock();
        NT_STATUS st = adapter_stop(a, irp, true);
        nt_IoDetachDevice(a->lower);
        nt_IoDeleteDevice(a->fdo);
        kprintf("[DXGK] %s: adapter removed\n", a->drv->service);
        adapter_free(a);
        render_unlock();
        return st;
    }
    default:
        return forward(a, irp);
    }
}

static NT_API NT_STATUS dispatch(NT_DEVICE_OBJECT *dev, NT_IRP *irp)
{
    NT_IO_STACK_LOCATION *sl = NtIrpCurrentStack(irp);
    DxgkAdapter *a = dev->DeviceExtension ? *(DxgkAdapter **)dev->DeviceExtension : NULL;
    if (!a) return complete(irp, NT_STATUS_INVALID_DEVICE_REQUEST);
    switch (sl->MajorFunction) {
    case NT_IRP_MJ_PNP:            return adapter_pnp(a, irp, sl);
    case NT_IRP_MJ_POWER:
    case NT_IRP_MJ_SYSTEM_CONTROL: return forward(a, irp);
    case NT_IRP_MJ_CREATE:
    case NT_IRP_MJ_CLOSE:
    case NT_IRP_MJ_CLEANUP:        return complete(irp, NT_STATUS_SUCCESS);
    default:                       return complete(irp, NT_STATUS_INVALID_DEVICE_REQUEST);
    }
}

static NT_API NT_STATUS add_device(NT_DRIVER_OBJECT *obj, NT_DEVICE_OBJECT *pdo)
{
    NtPnpLineOnly(pdo);                                   /* (its interrupt is connected line-based: no MSI yet) */
    DxgkDriver *d = driver_of(obj);
    if (!d) return NT_STATUS_INVALID_DEVICE_REQUEST;
    DxgkAdapter *a = kzalloc(sizeof(*a));
    if (!a) return NT_STATUS_INSUFFICIENT_RESOURCES;
    NT_DEVICE_OBJECT *fdo;
    NT_STATUS st = nt_IoCreateDevice(obj, sizeof(DxgkAdapter *), NULL, 0x23 /* FILE_DEVICE_VIDEO */, 0, 0, &fdo);
    if (!NT_SUCCESS_(st)) { kfree(a); return st; }
    *(DxgkAdapter **)fdo->DeviceExtension = a;
    a->drv = d;
    a->fdo = fdo;
    a->pdo = pdo;
    nt_KeInitializeEvent(&a->lock, NT_SynchronizationEvent, 1);
    nt_KeInitializeDpc(&a->dpc, dpc_routine, a);
    kprintf("[DXGK] %s: entering DxgkDdiAddDevice\n", d->service);
    NtDriverTrace trace = NtDriverTraceBegin("wddm", d->service, "DxgkDdiAddDevice");
    st = d->ddi.DxgkDdiAddDevice(pdo, &a->ctx);
    NtDriverTraceEnd(trace, (UINT32)st);
    if (!NT_SUCCESS_(st)) {
        kprintf("[DXGK] %s: DxgkDdiAddDevice failed (0x%08x)\n", d->service, (UINT32)st);
        nt_IoDeleteDevice(fdo);
        kfree(a);
        return st;
    }
    a->lower = nt_IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!a->lower) {
        d->ddi.DxgkDdiRemoveDevice(a->ctx);
        nt_IoDeleteDevice(fdo);
        kfree(a);
        return NT_STATUS_UNSUCCESSFUL;
    }
    NtExUuid((UINT8 *)&a->guid);
    render_lock();
    a->luid = g_luids++;
    a->next = g_adapters;
    g_adapters = a;
    render_unlock();
    d->adapters++;
    fdo->Flags &= ~NT_DO_DEVICE_INITIALIZING;
    return NT_STATUS_SUCCESS;
}

static DxgkDriver *detach_driver(NT_DRIVER_OBJECT *obj)
{
    IrqState irq = spin_lock_irqsave(&g_drivers_lock);
    DxgkDriver **link = &g_drivers;
    while (*link && (*link)->obj != obj) link = &(*link)->next;
    DxgkDriver *driver = *link;
    if (driver) *link = driver->next;
    spin_unlock_irqrestore(&g_drivers_lock, irq);
    return driver;
}

/* DriverEntry can fail after DxgkInitialize registered its miniport. */
void NtDxgkForgetDriver(NT_DRIVER_OBJECT *obj)
{
    kfree(detach_driver(obj));
}

static NT_API void driver_unload(NT_DRIVER_OBJECT *obj)
{
    DxgkDriver *d = detach_driver(obj);
    if (!d) return;
    if (d->ddi.DxgkDdiUnload) d->ddi.DxgkDdiUnload();
    kfree(d);
}

/* -----------------------------------------------------------------------
 * \Device\DxgKrnl and the initialisation function
 * ----------------------------------------------------------------------- */
/* The driver object @obj registers @svc's table: dxgkrnl takes its AddDevice,
 * IRPs and unload */
static DxgkDriver *driver_register(NT_DRIVER_OBJECT *obj, NT_UNICODE_STRING *reg, const char *svc)
{
    DxgkDriver *d = driver_of(obj);
    if (!d) {
        d = kzalloc(sizeof(*d));
        if (!d) return NULL;
        d->obj = obj;
        IrqState irq = spin_lock_irqsave(&g_drivers_lock);
        d->next = g_drivers;
        g_drivers = d;
        spin_unlock_irqrestore(&g_drivers_lock, irq);
    }
    strncpy(d->service, svc, sizeof(d->service) - 1);
    UINT16 n = reg && reg->Buffer ? reg->Length / 2 : 0;
    if (n > 159) n = 159;
    for (UINT16 i = 0; i < n; i++) d->regbuf[i] = reg->Buffer[i];
    d->regpath.Buffer = d->regbuf;
    d->regpath.Length = (UINT16)(n * 2);
    d->regpath.MaximumLength = sizeof(d->regbuf);
    obj->DriverExtension->AddDevice = add_device;
    for (int i = 0; i <= NT_IRP_MJ_MAXIMUM_FUNCTION; i++) obj->MajorFunction[i] = dispatch;
    obj->DriverUnload = driver_unload;
    return d;
}

static const char *service_of(NT_DRIVER_OBJECT *obj)
{
    NtDriver *nd = NtIoDriverOf(obj);
    return nd ? nd->service : "display";
}

/* DxgkInitializeDisplayOnlyDriver's: a KMDDOD_INITIALIZATION_DATA, from
 * Windows 8's interface on */
static NT_API NT_STATUS dpi_initialize_dod(NT_DRIVER_OBJECT *obj, NT_UNICODE_STRING *reg, void *init)
{
    const KMDDOD_INITIALIZATION_DATA *dod = init;
    if (!obj || !dod) return NT_STATUS_INVALID_PARAMETER;
    const char *svc = service_of(obj);
    if (dod->Version < DXGKDDI_INTERFACE_VERSION_WIN8) {
        kprintf("[DXGK] %s: DDI version 0x%x is older than Windows 8's display-only interface\n", svc, dod->Version);
        return NT_STATUS_NOT_SUPPORTED;
    }
    if (!dod->DxgkDdiAddDevice || !dod->DxgkDdiStartDevice || !dod->DxgkDdiStopDevice || !dod->DxgkDdiRemoveDevice ||
        !dod->DxgkDdiQueryChildRelations || !dod->DxgkDdiQueryChildStatus || !dod->DxgkDdiIsSupportedVidPn ||
        !dod->DxgkDdiEnumVidPnCofuncModality || !dod->DxgkDdiCommitVidPn || !dod->DxgkDdiPresentDisplayOnly) {
        kprintf("[DXGK] %s: the driver's DDI table lacks a function a display-only driver must have\n", svc);
        return NT_STATUS_INVALID_PARAMETER;
    }
    DxgkDriver *d = driver_register(obj, reg, svc);
    if (!d) return NT_STATUS_INSUFFICIENT_RESOURCES;
    d->ddi = *dod;
    d->render = false;
    kprintf("[DXGK] %s: display-only miniport registered (DDI version 0x%x)\n", d->service, dod->Version);
    return NT_STATUS_SUCCESS;
}

/* DxgkInitialize's full driver table, read as far as its DDI version has it. */
static NT_API NT_STATUS dpi_initialize(NT_DRIVER_OBJECT *obj, NT_UNICODE_STRING *reg, void *init)
{
    const DRIVER_INITIALIZATION_DATA *in = init;
    if (!obj || !in) return NT_STATUS_INVALID_PARAMETER;
    const char *svc = service_of(obj);
    if (in->Version < DXGKDDI_INTERFACE_VERSION_WDDM1_3) {
        kprintf("[DXGK] %s: DDI version 0x%x is older than WDDM 1.3's\n", svc, in->Version);
        return NT_STATUS_NOT_SUPPORTED;
    }
    DRIVER_INITIALIZATION_DATA full;
    memset(&full, 0, sizeof(full));
    memcpy(&full, in, sizeof(void *) * DxgkInitEntries(in->Version));
    if (!full.DxgkDdiAddDevice || !full.DxgkDdiStartDevice || !full.DxgkDdiStopDevice || !full.DxgkDdiRemoveDevice ||
        !full.DxgkDdiQueryAdapterInfo || !full.DxgkDdiCreateDevice || !full.DxgkDdiDestroyDevice ||
        !full.DxgkDdiCreateAllocation || !full.DxgkDdiDestroyAllocation || !full.DxgkDdiOpenAllocation ||
        !full.DxgkDdiCloseAllocation) {
        kprintf("[DXGK] %s: the driver's DDI table lacks a function a render driver must have\n", svc);
        return NT_STATUS_INVALID_PARAMETER;
    }
    DxgkDriver *d = driver_register(obj, reg, svc);
    if (!d) return NT_STATUS_INSUFFICIENT_RESOURCES;
    d->full = full;
    d->render = true;
    /* (the entries the display-only paths share, under the same names) */
    memset(&d->ddi, 0, sizeof(d->ddi));
    memcpy(&d->ddi, &full, __builtin_offsetof(KMDDOD_INITIALIZATION_DATA, DxgkDdiSetPalette));
    d->ddi.DxgkDdiIsSupportedVidPn = full.DxgkDdiIsSupportedVidPn;
    d->ddi.DxgkDdiEnumVidPnCofuncModality = full.DxgkDdiEnumVidPnCofuncModality;
    d->ddi.DxgkDdiCommitVidPn = full.DxgkDdiCommitVidPn;
    d->ddi.DxgkDdiSetVidPnSourceVisibility = full.DxgkDdiSetVidPnSourceVisibility;
    d->ddi.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = full.DxgkDdiStopDeviceAndReleasePostDisplayOwnership;
    kprintf("[DXGK] %s: render miniport registered (DDI version 0x%x)\n", d->service, full.Version);
    return NT_STATUS_SUCCESS;
}

static NT_API NT_STATUS dxgk_dispatch(NT_DEVICE_OBJECT *dev, NT_IRP *irp)
{
    (void)dev;
    NT_IO_STACK_LOCATION *sl = NtIrpCurrentStack(irp);
    NT_STATUS st = NT_STATUS_INVALID_DEVICE_REQUEST;
    switch (sl->MajorFunction) {
    case NT_IRP_MJ_CREATE:
    case NT_IRP_MJ_CLOSE:
    case NT_IRP_MJ_CLEANUP:
        st = NT_STATUS_SUCCESS;
        break;
    case 0x0F:                                        /* IRP_MJ_INTERNAL_DEVICE_CONTROL */
        if ((sl->Parameters.DeviceIoControl.IoControlCode == IOCTL_VIDEO_DDI_FUNC_REGISTER ||
             sl->Parameters.DeviceIoControl.IoControlCode == IOCTL_VIDEO_DDI_FUNC_REGISTER_DOD) && irp->UserBuffer &&
            sl->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(DXGKRNL_DPIINITIALIZE)) {
            *(DXGKRNL_DPIINITIALIZE *)irp->UserBuffer =
                sl->Parameters.DeviceIoControl.IoControlCode == IOCTL_VIDEO_DDI_FUNC_REGISTER ? dpi_initialize
                                                                                               : dpi_initialize_dod;
            irp->IoStatus.Information = sizeof(DXGKRNL_DPIINITIALIZE);
            st = NT_STATUS_SUCCESS;
        }
        break;
    }
    return complete(irp, st);
}

void NtDxgkInit(void)
{
    nt_KeInitializeEvent(&g_render, NT_SynchronizationEvent, 1);
    g_dxgk.Type = 4;
    g_dxgk.Size = (short)sizeof(g_dxgk);
    for (int i = 0; i <= NT_IRP_MJ_MAXIMUM_FUNCTION; i++) g_dxgk.MajorFunction[i] = dxgk_dispatch;
    static NT_WCHAR name[] = { '\\', 'D', 'e', 'v', 'i', 'c', 'e', '\\', 'D', 'x', 'g', 'K', 'r', 'n', 'l' };
    NT_UNICODE_STRING u = { sizeof(name), sizeof(name), name };
    NT_DEVICE_OBJECT *dev;
    if (!NT_SUCCESS_(nt_IoCreateDevice(&g_dxgk, 0, &u, 0x23 /* FILE_DEVICE_VIDEO */, 0, 0, &dev))) {
        kprintf("[DXGK] \\Device\\DxgKrnl could not be made\n");
        return;
    }
    dev->Flags &= ~NT_DO_DEVICE_INITIALIZING;
}

/* -----------------------------------------------------------------------
 * Render adapters, for the D3DKMT* calls (dxgkrender.h)
 * ----------------------------------------------------------------------- */
static DxgkAdapter *render_adapter(UINT64 luid)
{
    for (DxgkAdapter *a = g_adapters; a; a = a->next)
        if (a->drv->render && a->started && a->nseg && a->luid == luid) return a;
    return NULL;
}

bool DxgkRenderPrimary(UINT64 *luid, UINT32 *source)
{
    bool found = false;
    render_lock();
    const DisplayWddm *primary = DisplayWddmPrimary();
    for (DxgkAdapter *a = g_adapters; primary && a; a = a->next) {
        if (primary != &a->disp || !a->drv->render || !a->started || !a->nseg || !a->sources) continue;
        *luid = a->luid;
        *source = 0;                  /* only the primary WDDM VidPN source is owned */
        found = true;
        break;
    }
    render_unlock();
    return found;
}

UINT32 DxgkRenderUmdName(UINT64 luid, bool wow, UINT32 version, UINT16 name[260])
{
    if (version >= 6) return NT_STATUS_INVALID_PARAMETER;
    char key[260];
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    bool has_key = a && NtPnpDriverKeyPath(a->pdo, key, sizeof(key));
    render_unlock();
    if (!has_key) return NT_STATUS_NOT_SUPPORTED;

    UINT16 list[6 * 260 + 1];
    UINT32 type;
    /* NtPnpDriverKeyPath returns an NT object name. The registry helper
     * starts at the registry root, where its first component is Machine. */
    static const char prefix[] = "\\Registry\\";
    if (strncmp(key, prefix, sizeof(prefix) - 1)) return NT_STATUS_NOT_SUPPORTED;
    int bytes = um_registry_get_value(key + sizeof(prefix) - 1,
                                      wow ? "UserModeDriverNameWoW" : "UserModeDriverName",
                                      &type, list, sizeof(list));
    if (bytes < (int)sizeof(UINT16) || bytes > (int)sizeof(list) || bytes % sizeof(UINT16) ||
        (type != 7 /* REG_MULTI_SZ */ && (type != 1 /* REG_SZ */ || version != 0)))
        return NT_STATUS_NOT_SUPPORTED;
    unsigned int pos = 0, count = (unsigned int)bytes / sizeof(UINT16);
    for (UINT32 i = 0; i <= version && pos < count; i++) {
        unsigned int end = pos;
        while (end < count && list[end]) end++;
        if (end == pos || end == count) break;
        if (i == version) {
            if (end - pos >= 260) return NT_STATUS_INVALID_PARAMETER;
            memcpy(name, list + pos, (end - pos + 1) * sizeof(*name));
            return NT_STATUS_SUCCESS;
        }
        pos = end + 1;
    }
    return NT_STATUS_NOT_SUPPORTED;
}

UINT32 DxgkRenderQueryPrivate(UINT64 luid, void *owner, void *input, void *output, UINT32 size)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    if (!a) {
        render_unlock();
        return NT_STATUS_NOT_SUPPORTED;
    }
    lock(a);
    void *kmd_process = NULL;
    for (DxgkProc *p = a->procs; p; p = p->next)
        if (p->owner == owner) {
            kmd_process = p->kmd;
            break;
        }
    DXGKARG_QUERYADAPTERINFO req = {0 /* DXGKQAITYPE_UMDRIVERPRIVATE */, input, size, output, size, 0,
                                    kmd_process};
    NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "QueryAdapterInfo.UmdPrivate");
    NtDriverTracePoint(trace, "bytes", size);
    NT_STATUS st = a->drv->full.DxgkDdiQueryAdapterInfo(a->ctx, &req);
    NtDriverTraceEnd(trace, (UINT32)st);
    unlock(a);
    render_unlock();
    return (UINT32)st;
}

static void render_info(const DxgkAdapter *a, DxgkRenderInfo *out)
{
    memset(out, 0, sizeof(*out));
    out->luid = a->luid;
    strncpy(out->service, a->drv->service, sizeof(out->service) - 1);
    out->wddm = (UINT32)a->wddm;
    out->va_bits = a->gpummu ? a->vabits : 0;
    out->nodes = a->sched ? (UINT32)a->nodes : 0;
    out->sources = a->sources && DisplayWddmPrimary() == &a->disp ? 1u : 0u;
    out->system = true;
    for (int i = 0; i < a->nseg; i++) {
        out->memory += a->seg[i].size;
        out->system &= (a->seg[i].flags & (DXGK_SEGMENT_POPULATED_FROM_SYSMEM | DXGK_SEGMENT_APERTURE)) != 0;
    }
}

int DxgkRenderList(DxgkRenderInfo *out, int max)
{
    int n = 0;
    render_lock();
    for (DxgkAdapter *a = g_adapters; a && n < max; a = a->next)
        if (render_adapter(a->luid) == a) render_info(a, &out[n++]);
    render_unlock();
    return n;
}

bool DxgkRenderFind(UINT64 luid, DxgkRenderInfo *out)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    if (a && out) render_info(a, out);
    render_unlock();
    return a != NULL;
}

static DxgkDev *dev_of(DxgkAdapter *a, UINT32 h)
{
    for (DxgkDev *d = a ? a->devs : NULL; d; d = d->next) if (d->handle == h && !d->closing) return d;
    return NULL;
}

UINT32 DxgkRenderEscape(UINT64 luid, void *owner, UINT32 dev, UINT32 ctx,
                        UINT32 flags, void *data, UINT32 *size)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    NT_STATUS st = NT_STATUS_NOT_SUPPORTED;
    if (!a || !a->drv->full.DxgkDdiEscape || (flags & ~DXGK_ESCAPE_HARDWARE_ACCESS))
        goto exit;
    DxgkDev *d = dev_of(a, dev);
    if ((dev && (!d || !d->proc || d->proc->owner != owner)) || (ctx && (!d || !a->sched))) {
        st = NT_STATUS_INVALID_PARAMETER;
        goto exit;
    }

    lock(a);
    bool hardware = (flags & DXGK_ESCAPE_HARDWARE_ACCESS) != 0;
    bool scheduler_locked = a->sched && (hardware || d);
    if (scheduler_locked) sch_lock(a);
    DxgkCtx *c = ctx ? ctx_of(a, ctx) : NULL;
    if (ctx && (!c || c->dev != d || c->closing)) {
        st = NT_STATUS_INVALID_PARAMETER;
        goto unlock;
    }
    if (c && c->lost) {
        st = ST_DEVICE_REMOVED;
        goto unlock;
    }
    if (scheduler_locked && !hardware) {
        sch_unlock(a);
        scheduler_locked = false;
    }
    DxgkProc *p = d ? d->proc : NULL;
    if (!p)
        for (p = a->procs; p && p->owner != owner; p = p->next) {}

    DXGKARG_ESCAPE request = {
        .hDevice = d ? d->kmd : NULL,
        .Flags = flags,
        .pPrivateDriverData = data,
        .PrivateDriverDataSize = *size,
        .hContext = c ? c->kmd : NULL,
        .hKmdProcessHandle = p ? p->kmd : NULL,
    };
    NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "Escape.DriverPrivate");
    NtDriverTracePoint(trace, "flags", flags);
    NtDriverTracePoint(trace, "bytes", *size);
    NtDriverTracePoint(trace, "device", dev);
    NtDriverTracePoint(trace, "context", ctx);
    st = a->drv->full.DxgkDdiEscape(a->ctx, &request);
    NtDriverTraceEnd(trace, (UINT32)st);
    *size = request.PrivateDriverDataSize;
unlock:
    if (scheduler_locked) sch_unlock(a);
    unlock(a);
exit:
    render_unlock();
    return (UINT32)st;
}

static UINT32 handle_new(void)
{
    if (!++g_handles || g_handles == RANGE_PAGES) g_handles = 0x40000000u;
    return g_handles;
}

UINT32 DxgkRenderCreateDevice(UINT64 luid, void *owner)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkDev *d = a ? kzalloc(sizeof(*d)) : NULL;
    UINT32 h = 0;
    if (d) {
        lock(a);
        d->proc = proc_get(a, owner);
        DXGKARG_CREATEDEVICE cd;
        memset(&cd, 0, sizeof(cd));
        cd.hDevice = d;                                   /* (dxgkrnl's handle: the driver passes it back) */
        cd.hKmdProcess = d->proc ? d->proc->kmd : NULL;
        NT_STATUS st = d->proc ? a->drv->full.DxgkDdiCreateDevice(a->ctx, &cd) : NT_STATUS_NO_MEMORY;
        if (NT_SUCCESS_(st)) {
            d->handle = h = handle_new();
            d->kmd = cd.hDevice;
            d->next = a->devs;
            a->devs = d;
        } else {
            kprintf("[DXGK] %s: DxgkDdiCreateDevice failed (0x%08x)\n", a->drv->service, (UINT32)st);
            if (d->proc) proc_release(a, d->proc);
            kfree(d);
        }
        unlock(a);
    }
    render_unlock();
    return h;
}

void DxgkRenderDestroyDevice(UINT64 luid, UINT32 dev)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkDev *d = dev_of(a, dev);
    if (d) { lock(a); dev_free(a, d); unlock(a); }
    if (a && a->physical_dma) {
        lock(a);
        reap_legacy_closes(a);
        unlock(a);
    }
    render_unlock();
}

/* The segment of @a, among @set's (bit n: segment n + 1) and @pref's first,
 * with room for @size; -1 if none */
static int place(DxgkAdapter *a, UINT32 set, UINT32 pref, UINT64 size)
{
    int first = (int)(pref & 0x1F) - 1;
    if (first >= 0 && first < a->nseg && (set >> first & 1) && a->seg[first].used + size <= a->seg[first].size)
        return first;
    for (int i = 0; i < a->nseg; i++)
        if ((set >> i & 1) && a->seg[i].used + size <= a->seg[i].size) return i;
    return -1;
}

/* @g opened on device @d (DxgkDdiOpenAllocation with the private driver
 * data it was made with; @create: by its creator); adapter locked */
static NT_STATUS alloc_open(DxgkAdapter *a, DxgkDev *d, DxgkGlobal *g, bool create, DxgkAlloc **out)
{
    DxgkAlloc *al = kzalloc(sizeof(*al));
    if (!al) return NT_STATUS_NO_MEMORY;
    al->handle = handle_new();
    al->dev = d;
    al->g = g;
    g->refs++;
    al->next = a->allocs;
    a->allocs = al;
    DXGK_OPENALLOCATIONINFO oi = { al->handle, g->priv, g->priv_size, NULL };
    DXGKARG_OPENALLOCATION oa;
    memset(&oa, 0, sizeof(oa));
    oa.NumAllocations = 1;
    oa.pOpenAllocation = &oi;
    oa.pPrivateDriverData = g->resource_priv;
    oa.PrivateDriverSize = g->resource_priv_size;
    oa.Flags = create ? 1 : 0;                            /* Create: opened by its creator */
    NT_STATUS st = a->drv->full.DxgkDdiOpenAllocation(d->kmd, &oa);
    if (!NT_SUCCESS_(st)) { alloc_free(a, al); return st; }
    al->devspec = oi.hDeviceSpecificAllocation;
    *out = al;
    return NT_STATUS_SUCCESS;
}

/* CPU-visible linear placement for legacy allocations. The mapped range
 * is zeroed before any driver/user access to avoid exposing old VRAM. */
static NT_STATUS place_legacy(DxgkAdapter *a, DxgkGlobal *g, const DXGK_ALLOCATIONINFO *ai, UINT64 bytes)
{
    const UINT32 unsupported = 0x00000002u /* PermanentSysMem */ |
                               0x00000010u /* ExistingSysMem */ | 0x00000020u /* ExistingKernelSysMem */ |
                               0x00000400u /* UseAlternateVA */;
    if (!bytes || bytes > (1ull << 30) || (ai->Flags & unsupported)) return NT_STATUS_NOT_SUPPORTED;

    UINT32 set = ai->SupportedWriteSegmentSet ? ai->SupportedWriteSegmentSet : ai->SupportedReadSegmentSet;
    if (ai->SupportedReadSegmentSet) set &= ai->SupportedReadSegmentSet;
    for (UINT32 i = 0; i < a->legacy_mem.count; i++)
        if (a->legacy_mem.segments[i].flags & DXGK_SEGMENT_PITCH_ALIGNMENT) set &= ~(1u << i);
    if (!DxgkLegacyReserveVisibleEx(&a->legacy_mem, set, ai->PreferredSegment, bytes, ai->Alignment,
                                    ai->Flags, false, &g->legacy_range))
        return ST_NO_VIDEO_MEMORY;
    const UINT32 segment_bit = 1u << (g->legacy_range.segment - 1);
    g->legacy_writable = (ai->SupportedWriteSegmentSet & segment_bit) != 0;
    g->legacy_cpu_visible = (ai->Flags & 1u /* CpuVisible */) != 0;
    g->legacy_protected = (ai->Flags & 0x8u /* Protected */) != 0;
    g->legacy_swizzled = (ai->Flags & 0x80u /* Swizzled */) != 0;
    void *base = nt_MmMapIoSpace((INT64)g->legacy_range.cpu_phys, g->legacy_range.size, 0 /* MmNonCached */);
    if (!base) {
        DxgkLegacyRelease(&a->legacy_mem, &g->legacy_range);
        return NT_STATUS_NO_MEMORY;
    }
    memset(base, 0, (size_t)g->legacy_range.size);
    nt_MmUnmapIoSpace(base, g->legacy_range.size);
    return NT_STATUS_SUCCESS;
}

static UINT32 create_native_allocation(UINT64 luid, UINT32 dev, const void *priv, UINT32 priv_size, void *returned,
                                       const void *resource_priv, UINT32 resource_size, bool resource,
                                       UINT64 *size, UINT32 *alloc)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkDev *d = dev_of(a, dev);
    if (!d) { render_unlock(); return (UINT32)NT_STATUS_INVALID_PARAMETER; }
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    DxgkGlobal *g = kzalloc(sizeof(*g));
    void *copy = g && priv_size ? kmalloc(priv_size) : NULL;
    void *resource_copy = g && resource_size ? kmalloc(resource_size) : NULL;
    if (!g || (priv_size && !copy) || (resource_size && !resource_copy)) {
        kfree(resource_copy);
        kfree(copy);
        kfree(g);
        render_unlock();
        return (UINT32)NT_STATUS_NO_MEMORY;
    }
    if (priv_size) memcpy(copy, priv, priv_size);
    if (resource_size) memcpy(resource_copy, resource_priv, resource_size);
    lock(a);
    if (a->physical_dma) reap_legacy_closes(a);
    DXGK_ALLOCATIONINFO ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = copy;
    ai.PrivateDriverDataSize = priv_size;
    DXGKARG_CREATEALLOCATION ca = { resource_copy, resource_size, 1, &ai, NULL, resource ? 1u : 0 };
    NT_STATUS st = ddi->DxgkDdiCreateAllocation(a->ctx, &ca);
    UINT64 bytes = ai.Size <= UINT64_MAX - (PAGE_SIZE - 1) ?
                   (ai.Size + PAGE_SIZE - 1) & ~(UINT64)(PAGE_SIZE - 1) : 0;
    int seg = -1;
    if (NT_SUCCESS_(st)) {
        if (returned && (ai.pPrivateDriverData != copy || ai.PrivateDriverDataSize > priv_size))
            st = NT_STATUS_INVALID_PARAMETER;
        else if (a->physical_dma) st = place_legacy(a, g, &ai, bytes);
        else {
            UINT32 set = ai.SupportedWriteSegmentSet ? ai.SupportedWriteSegmentSet : ai.SupportedReadSegmentSet;
            seg = bytes ? place(a, set, ai.PreferredSegment, bytes) : -1;
            if (seg < 0) st = bytes ? ST_NO_VIDEO_MEMORY : NT_STATUS_INVALID_PARAMETER;
        }
        if (!NT_SUCCESS_(st)) {
            DXGKARG_DESTROYALLOCATION da = { 1, &ai.hAllocation, ca.hResource, ca.hResource ? 1u : 0 };
            ddi->DxgkDdiDestroyAllocation(a->ctx, &da);
        }
    }
    DxgkAlloc *al = NULL;
    if (NT_SUCCESS_(st)) {
        g->handle = handle_new();
        g->kmd = ai.hAllocation;
        g->kmd_resource = ca.hResource;
        g->resource_priv = resource_copy;
        g->resource_priv_size = resource_size;
        g->size = bytes;
        g->seg = seg;
        g->priv = copy;
        g->priv_size = priv_size;
        g->refs = 1;                                      /* (until it is open: alloc_open takes its own) */
        if (!g->legacy_range.segment) a->seg[seg].used += bytes;
        g->next = a->globals;
        a->globals = g;
        st = alloc_open(a, d, g, true, &al);
        global_unref(a, g);                               /* (failed: that destroys it) */
    } else {
        kfree(resource_copy);
        kfree(copy);
        kfree(g);
    }
    unlock(a);
    if (NT_SUCCESS_(st)) {
        *size = bytes;
        *alloc = al->handle;
        if (returned && priv_size) memcpy(returned, copy, priv_size);
    }
    render_unlock();
    return (UINT32)st;
}

UINT32 DxgkRenderCreateAllocation(UINT64 luid, UINT32 dev, const void *priv, UINT32 priv_size, UINT64 *size, UINT32 *alloc)
{
    return create_native_allocation(luid, dev, priv, priv_size, NULL, NULL, 0, false, size, alloc);
}

UINT32 DxgkRenderCreateLegacyAllocation(UINT64 luid, UINT32 dev, void *priv, UINT32 priv_size,
                                       const void *resource_priv, UINT32 resource_size, bool resource,
                                       UINT64 *size, UINT32 *alloc)
{
    return create_native_allocation(luid, dev, priv, priv_size, priv, resource_priv, resource_size, resource, size, alloc);
}

#define MAX_LEGACY_RESOURCE_ALLOCS 64
typedef struct {
    DXGK_ALLOCATIONINFO create[MAX_LEGACY_RESOURCE_ALLOCS];
    DXGK_OPENALLOCATIONINFO open[MAX_LEGACY_RESOURCE_ALLOCS];
    DxgkAlloc *leaves[MAX_LEGACY_RESOURCE_ALLOCS];
    void *handles[MAX_LEGACY_RESOURCE_ALLOCS];
} DxgkLegacyBatch;

/* The saved addresses are host pointers. A driver may update the contents
 * and sizes of private data, but cannot redirect a kernel copyout. */
static bool batch_infos_valid(const DxgkLegacyBatch *b, const DxgkLegacyResourceAllocation *allocations, UINT32 count)
{
    for (UINT32 i = 0; i < count; i++) {
        const DXGK_ALLOCATIONINFO *ai = &b->create[i];
        if (!ai->hAllocation || ai->pPrivateDriverData != b->leaves[i]->g->priv ||
            ai->PrivateDriverDataSize > allocations[i].private_size ||
            !ai->Size || ai->Size > (1ull << 30))
            return false;
        for (UINT32 j = 0; j < i; j++)
            if (b->create[j].hAllocation == ai->hAllocation) return false;
    }
    return true;
}

static void batch_drop_native(DxgkAdapter *a, DxgkLegacyBatch *b, void *resource, UINT32 count)
{
    UINT32 handles = 0;
    for (UINT32 i = 0; i < count; i++) {
        void *h = b->create[i].hAllocation;
        if (!h) continue;
        UINT32 j = 0;
        while (j < handles && b->handles[j] != h) j++;
        if (j == handles) b->handles[handles++] = h;
    }
    if (handles || resource) {
        DXGKARG_DESTROYALLOCATION da = {handles, b->handles, resource, resource ? 1u : 0};
        a->drv->full.DxgkDdiDestroyAllocation(a->ctx, &da);
    }
}

NT_STATUS DxgkRenderCreateLegacyResource(UINT64 luid, UINT32 device, const void *resource_priv, UINT32 resource_size,
                                        DxgkLegacyResourceAllocation *allocations, UINT32 count)
{
    if (count < 2 || count > MAX_LEGACY_RESOURCE_ALLOCS || (resource_size && !resource_priv))
        return NT_STATUS_INVALID_PARAMETER;
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkDev *d = dev_of(a, device);
    if (!d || !a->physical_dma) { render_unlock(); return NT_STATUS_NOT_SUPPORTED; }

    DxgkLegacyBatch *b = kzalloc(sizeof(*b));
    DxgkLegacyResource *owner = kzalloc(sizeof(*owner));
    void *priv = resource_size ? kmalloc(resource_size) : NULL;
    NT_STATUS st = NT_STATUS_NO_MEMORY;
    if (!b || !owner || (resource_size && !priv)) goto out;
    if (resource_size) memcpy(priv, resource_priv, resource_size);

    lock(a);
    reap_legacy_closes(a);
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "CreateLegacyResource");
    UINT32 prepared = 0;
    bool created = false, linked = false, handed_off = false;
    for (; prepared < count; prepared++) {
        const DxgkLegacyResourceAllocation *src = &allocations[prepared];
        DxgkAlloc *al = kzalloc(sizeof(*al));
        DxgkGlobal *g = kzalloc(sizeof(*g));
        void *copy = src->private_size ? kmalloc(src->private_size) : NULL;
        if (!al || !g || (src->private_size && !copy)) {
            kfree(al);
            kfree(g);
            kfree(copy);
            goto done;
        }
        if (src->private_size) memcpy(copy, src->private_data, src->private_size);
        b->leaves[prepared] = al;
        al->dev = d;
        al->g = g;
        g->priv = copy;
        g->priv_size = src->private_size;
        b->create[prepared].pPrivateDriverData = copy;
        b->create[prepared].PrivateDriverDataSize = src->private_size;
    }
    DXGKARG_CREATEALLOCATION ca = {priv, resource_size, count, b->create, NULL, 1u /* Resource */};
    NtDriverTracePoint(trace, "create-allocations", count);
    st = ddi->DxgkDdiCreateAllocation(a->ctx, &ca);
    if (!NT_SUCCESS_(st)) goto done;
    created = true;
    owner->kmd = ca.hResource;
    if (!owner->kmd || ca.NumAllocations != count || ca.pAllocationInfo != b->create ||
        !batch_infos_valid(b, allocations, count)) {
        st = NT_STATUS_INVALID_PARAMETER;
        goto done;
    }

    for (UINT32 i = 0; i < count; i++) {
        DxgkGlobal *g = b->leaves[i]->g;
        DXGK_ALLOCATIONINFO *ai = &b->create[i];
        g->size = (ai->Size + PAGE_SIZE - 1) & ~(UINT64)(PAGE_SIZE - 1);
        st = place_legacy(a, g, ai, g->size);
        if (!NT_SUCCESS_(st)) goto done;
        g->kmd = ai->hAllocation;
        g->priv_size = ai->PrivateDriverDataSize;
    }
    owner->refs = count;
    for (UINT32 i = 0; i < count; i++) {
        DxgkAlloc *al = b->leaves[i];
        DxgkGlobal *g = al->g;
        al->handle = handle_new();
        g->handle = handle_new();
        g->batch_resource = owner;
        g->refs = 1;
        g->next = a->globals;
        a->globals = g;
        al->next = a->allocs;
        a->allocs = al;
        b->open[i] = (DXGK_OPENALLOCATIONINFO){al->handle, g->priv, g->priv_size, NULL};
    }
    linked = true;                       /* the DDI can look up all handles now */
    DXGKARG_OPENALLOCATION oa = {.NumAllocations = count, .pOpenAllocation = b->open,
                                  .pPrivateDriverData = priv, .PrivateDriverSize = resource_size,
                                  .Flags = 1 /* Create */};
    NtDriverTracePoint(trace, "open-allocations", count);
    st = ddi->DxgkDdiOpenAllocation(d->kmd, &oa);
    if (!NT_SUCCESS_(st)) goto done;

    for (UINT32 i = 0; i < count; i++) {
        const DXGK_OPENALLOCATIONINFO *oi = &b->open[i];
        if (!oi->hDeviceSpecificAllocation || oi->pPrivateDriverData != b->leaves[i]->g->priv ||
            oi->PrivateDriverDataSize > b->leaves[i]->g->priv_size)
            st = NT_STATUS_INVALID_PARAMETER;
        for (UINT32 j = 0; j < i; j++)
            if (oi->hDeviceSpecificAllocation == b->open[j].hDeviceSpecificAllocation)
                st = NT_STATUS_INVALID_PARAMETER;
    }
    if (!NT_SUCCESS_(st)) {
        UINT32 handles = 0;
        for (UINT32 i = 0; i < count; i++) {
            void *h = b->open[i].hDeviceSpecificAllocation;
            if (!h) continue;
            UINT32 j = 0;
            while (j < handles && b->handles[j] != h) j++;
            if (j == handles) b->handles[handles++] = h;
        }
        if (handles) {
            DXGKARG_CLOSEALLOCATION close = {handles, b->handles};
            ddi->DxgkDdiCloseAllocation(d->kmd, &close);
        }
        goto done;
    }
    for (UINT32 i = 0; i < count; i++) {
        DxgkAlloc *al = b->leaves[i];
        al->devspec = b->open[i].hDeviceSpecificAllocation;
        allocations[i].handle = al->handle;
        allocations[i].size = al->g->size;
        if (b->open[i].PrivateDriverDataSize)
            memcpy(allocations[i].private_data, al->g->priv, b->open[i].PrivateDriverDataSize);
    }
    handed_off = true;
done:
    if (!handed_off) {
        if (created) batch_drop_native(a, b, owner->kmd, count);
        if (linked) {
            for (UINT32 i = 0; i < count; i++) alloc_close(a, b->leaves[i], false);
            owner = NULL;                /* the last global released it */
        } else {
            for (UINT32 i = 0; i < prepared; i++) {
                DxgkAlloc *al = b->leaves[i];
                DxgkLegacyRelease(&a->legacy_mem, &al->g->legacy_range);
                kfree(al->g->priv);
                kfree(al->g);
                kfree(al);
            }
        }
    } else {
        owner = NULL;                    /* owned by the published globals */
    }
    NtDriverTraceEnd(trace, (UINT32)st);
    unlock(a);
out:
    kfree(priv);
    kfree(owner);
    kfree(b);
    render_unlock();
    return st;
}

/* render_lock and the adapter lock are held through this lookup. */
static NT_STATUS pin_legacy_allocation(DxgkAdapter *a, DxgkCtx *c, UINT32 allocation, bool write,
                                       DXGK_ALLOCATIONLIST *entry, DxgkLegacyPin **pin)
{
    DxgkAlloc *al = a->allocs;
    while (al && al->handle != allocation) al = al->next;
    if (!al || al->dev != c->dev || !al->devspec || al->closing || al->cpu_access || al->swizzle_acquired || !al->g->legacy_range.segment ||
        (write && !al->g->legacy_writable) || __atomic_load_n(&al->quarantined, __ATOMIC_ACQUIRE))
        return NT_STATUS_INVALID_PARAMETER;
    const DxgkLegacyRange *r = &al->g->legacy_range;
    const DxgkLegacySegment *seg = &a->legacy_mem.segments[r->segment - 1];
    *entry = (DXGK_ALLOCATIONLIST){al->devspec, (r->segment << 1) | (write ? 1u : 0u),
                                  seg->gpu_base + r->offset};
    __atomic_add_fetch(&al->pins, 1, __ATOMIC_RELAXED);
    *pin = al;
    return NT_STATUS_SUCCESS;
}

void DxgkRenderUnpinLegacyAllocation(DxgkLegacyPin *pin, bool safe)
{
    if (!safe) __atomic_store_n(&pin->quarantined, true, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&pin->pins, 1, __ATOMIC_RELEASE);
}

static NT_STATUS legacy_acquire_swizzle(DxgkAdapter *a, DxgkAlloc *al, DxgkLegacyCpuLock *request)
{
    const DRIVER_INITIALIZATION_DATA *ddi = &a->drv->full;
    const DxgkLegacyRange *r = &al->g->legacy_range;
    const bool alternate = (request->flags & DXGK_LEGACY_LOCK_ALTERNATE_VA) != 0;
    if (!(request->flags & DXGK_LEGACY_LOCK_ACQUIRE_APERTURE) ||
        !ddi->DxgkDdiAcquireSwizzlingRange || !ddi->DxgkDdiReleaseSwizzlingRange)
        return NT_STATUS_NOT_SUPPORTED;

    UINT32 count = a->legacy_mem.swizzling_count < 64 ? a->legacy_mem.swizzling_count : 64;
    UINT32 id = 0;
    while (id < count && (a->legacy_mem.swizzling_ids & (UINT64_C(1) << id))) id++;
    if (id == count) return NT_STATUS_DEVICE_BUSY;

    DXGKARG_ACQUIRESWIZZLINGRANGE req = {
        .hAllocation = al->g->kmd, .PrivateDriverData = request->private_data,
        .RangeId = id, .SegmentId = r->segment, .RangeSize = al->g->size, .CPUTranslatedAddress = r->cpu_phys,
    };
    NtDriverTrace t = NtDriverTraceBegin("wddm", a->drv->service, "Allocation.AcquireSwizzlingRange");
    NtDriverTracePoint(t, "flags", request->flags);
    NtDriverTracePoint(t, "private-data", req.PrivateDriverData);
    NtDriverTracePoint(t, "range", id);
    NtDriverTracePoint(t, "segment", req.SegmentId);
    NtDriverTracePoint(t, "requested-bytes", req.RangeSize);
    NT_STATUS st = ddi->DxgkDdiAcquireSwizzlingRange(a->ctx, &req);
    NtDriverTracePoint(t, "returned-address", req.CPUTranslatedAddress);
    NtDriverTracePoint(t, "returned-bytes", req.RangeSize);
    NtDriverTraceEnd(t, (UINT32)st);
    if (st != NT_STATUS_SUCCESS) return NT_SUCCESS_(st) ? NT_STATUS_INVALID_DEVICE_REQUEST : st;

    a->legacy_mem.swizzling_ids |= UINT64_C(1) << id;
    al->swizzle_acquired = true;
    al->swizzle_id = id;
    al->swizzle_private = request->private_data;
    const UINT64 phys = req.CPUTranslatedAddress, bytes = req.RangeSize;
    const bool allocation_memory = bytes <= r->size &&
        r->cpu_phys && phys == r->cpu_phys;
    if (!phys || !bytes || bytes > (1ull << 30) || phys >= PHYSMAP_SIZE || bytes > PHYSMAP_SIZE - phys ||
        (!alternate && (phys != r->cpu_phys || bytes != al->g->size)) ||
        (!allocation_memory && !DxgkLegacyResourceContains(a->xlat, phys, bytes))) {
        legacy_release_swizzle(a, al);
        return NT_STATUS_INVALID_PARAMETER;
    }
    al->swizzle_phys = phys;
    al->swizzle_bytes = bytes;
    request->bytes = bytes;
    return NT_STATUS_SUCCESS;
}

NT_STATUS DxgkRenderLegacyCpuAccess(UINT64 luid, UINT32 allocation, const PADDR *frames,
                                    UINT64 count, DxgkLegacyCpuOp op, DxgkLegacyCpuLock *request)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    if (!a || !a->physical_dma) {
        render_unlock();
        return !a ? ST_DEVICE_REMOVED : op == DXGK_LEGACY_CPU_PREPARE ? NT_STATUS_NOT_SUPPORTED : NT_STATUS_SUCCESS;
    }
    lock(a);
    DxgkAlloc *al = a->allocs;
    while (al && al->handle != allocation) al = al->next;
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    const bool read = op == DXGK_LEGACY_CPU_READBACK;
    if (al && !al->closing && al->g->legacy_cpu_visible && !al->g->legacy_protected &&
        (read || op == DXGK_LEGACY_CPU_PREPARE) && (!request || !(request->flags & 4u /* DoNotWait */))) {
        /* Retire already queued GPU work before mapping a CPU view. Holding
         * the adapter lock keeps new render packets from pinning it. */
        for (UINT32 i = 0, limit = 2 * TDR_TICKS + 100;
             i < limit && __atomic_load_n(&al->pins, __ATOMIC_ACQUIRE); i++) {
            INT64 delay = -10000LL * 10;
            nt_KeWaitForSingleObject(&a->sch_progress, 0, 0, 0, &delay);
        }
    }
    if (al && !al->closing && al->g->legacy_protected) {
        st = (NT_STATUS)0xC0000022u;                          /* STATUS_ACCESS_DENIED */
    } else if (al && !al->closing && al->g->legacy_range.segment && al->g->legacy_cpu_visible) {
        if (op == DXGK_LEGACY_CPU_CANCEL) {
            al->cpu_access = false;
            st = legacy_release_swizzle(a, al);
        } else if (__atomic_load_n(&al->quarantined, __ATOMIC_ACQUIRE)) {
            st = ST_DEVICE_REMOVED;
        } else if (__atomic_load_n(&al->pins, __ATOMIC_ACQUIRE) || (read && al->cpu_access)) {
            st = (NT_STATUS)0xC01E0102u;                       /* STATUS_GRAPHICS_ALLOCATION_BUSY */
        } else if (op == DXGK_LEGACY_CPU_PREPARE) {
            if (request && !al->cpu_access && !al->swizzle_acquired) st = legacy_acquire_swizzle(a, al, request);
        } else if (read && al->g->legacy_swizzled && !al->swizzle_acquired) {
            st = NT_STATUS_NOT_SUPPORTED;
        } else if ((read || al->cpu_access) && frames) {
            const UINT64 size = al->swizzle_acquired ? al->swizzle_bytes : al->g->size;
            const PADDR phys = al->swizzle_acquired ? al->swizzle_phys :
                al->g->legacy_range.cpu_phys;
            UINT8 *video = NULL;
            if (count == (size + PAGE_SIZE - 1) / PAGE_SIZE)
                video = nt_MmMapIoSpace((INT64)phys, size, 0 /* MmNonCached */);
            if (video) {
                for (UINT64 i = 0, left = size; left; i++) {
                    const UINT64 bytes = left < PAGE_SIZE ? left : PAGE_SIZE;
                    void *system = (void *)(uintptr_t)(PHYSMAP_BASE + frames[i]);
                    UINT8 *page = video + i * PAGE_SIZE;
                    if (read) memcpy(system, page, bytes);
                    else memcpy(page, system, bytes);
                    left -= bytes;
                }
                nt_MmUnmapIoSpace(video, size);
                st = NT_STATUS_SUCCESS;
            } else {
                st = NT_STATUS_NO_MEMORY;
            }
        }
        if (read && NT_SUCCESS_(st)) al->cpu_access = true;
        if (op == DXGK_LEGACY_CPU_WRITEBACK) {
            al->cpu_access = false;
            NT_STATUS release = legacy_release_swizzle(a, al);
            if (st == NT_STATUS_SUCCESS) st = release;
        }
    }
    unlock(a);
    render_unlock();
    return st;
}

void DxgkRenderDestroyAllocation(UINT64 luid, UINT32 alloc)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    for (DxgkAlloc *al = a ? a->allocs : NULL; al; al = al->next)
        if (al->handle == alloc) { lock(a); alloc_free(a, al); unlock(a); break; }
    if (a && a->physical_dma) {
        lock(a);
        reap_legacy_closes(a);
        unlock(a);
    }
    render_unlock();
}

UINT32 DxgkRenderShareAllocation(UINT64 luid, UINT32 alloc)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    UINT32 h = 0;
    for (DxgkAlloc *al = a ? a->allocs : NULL; al; al = al->next)
        if (al->handle == alloc && !al->closing && !al->g->legacy_range.segment) {
            lock(a);
            al->g->refs++;
            h = al->g->handle;
            unlock(a);
            break;
        }
    render_unlock();
    return h;
}

static DxgkGlobal *global_of(DxgkAdapter *a, UINT32 h)
{
    for (DxgkGlobal *g = a ? a->globals : NULL; g; g = g->next) if (g->handle == h) return g;
    return NULL;
}

UINT32 DxgkRenderOpenAllocation(UINT64 luid, UINT32 dev, UINT32 shared, UINT64 *size, UINT32 *alloc)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkDev *d = dev_of(a, dev);
    DxgkGlobal *g = d ? global_of(a, shared) : NULL;
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (g) {
        DxgkAlloc *al = NULL;
        lock(a);
        st = alloc_open(a, d, g, false, &al);
        unlock(a);
        if (NT_SUCCESS_(st)) { *size = g->size; *alloc = al->handle; }
    }
    render_unlock();
    return (UINT32)st;
}

void DxgkRenderReleaseShared(UINT64 luid, UINT32 shared)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkGlobal *g = global_of(a, shared);
    if (g) { lock(a); global_unref(a, g); unlock(a); }
    render_unlock();
}

/* @owner's address space on adapter @luid (render_lock held, then the
 * adapter's lock taken): NULL if it has none */
static DxgkProc *va_space(UINT64 luid, void *owner, DxgkAdapter **out)
{
    DxgkAdapter *a = render_adapter(luid);
    if (!a || !a->gpummu) return NULL;
    for (DxgkProc *p = a->procs; p; p = p->next)
        if (p->owner == owner && p->root) { *out = a; lock(a); return p; }
    return NULL;
}

UINT32 DxgkRenderReserveVa(UINT64 luid, void *owner, UINT64 base, UINT64 min, UINT64 max, UINT64 size, UINT64 *va)
{
    if (!size || (size | base) & (PAGE_SIZE - 1)) return (UINT32)NT_STATUS_INVALID_PARAMETER;
    render_lock();
    DxgkAdapter *a;
    DxgkProc *p = va_space(luid, owner, &a);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (p) {
        UINT64 at = base ? base : va_find(a, p, min, max, size);
        if (base && va_find(a, p, base, base + size, size) != base) at = 0;   /* (taken, or past the top) */
        if (!at) st = ST_NO_VIDEO_MEMORY;
        else if (range_add(p, at, size)) { *va = at; st = NT_STATUS_SUCCESS; }
        else st = NT_STATUS_NO_MEMORY;
        unlock(a);
    }
    render_unlock();
    return (UINT32)st;
}

UINT32 DxgkRenderMapVa(UINT64 luid, void *owner, UINT32 alloc, const PADDR *frames, UINT64 first, UINT64 pages,
                       UINT64 base, UINT64 min, UINT64 max, UINT64 prot, UINT64 *va)
{
    if (!pages || base & (PAGE_SIZE - 1)) return (UINT32)NT_STATUS_INVALID_PARAMETER;
    render_lock();
    DxgkAdapter *a;
    DxgkProc *p = va_space(luid, owner, &a);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    DxgkAlloc *al = NULL;
    for (DxgkAlloc *x = p ? a->allocs : NULL; x; x = x->next)
        if (x->handle == alloc && x->dev->proc == p) al = x;
    if (al) {
        UINT64 size = pages * PAGE_SIZE;
        DxgkRange *r = base ? range_carve(a, p, base, size) : NULL;   /* (in a range it reserved) */
        bool fresh = !r;
        if (!r && base && va_find(a, p, base, base + size, size) != base) base = 0;   /* (taken) */
        else if (!r && !base) base = va_find(a, p, min, max, size);
        if (!r && base) r = range_add(p, base, size);
        if (!r) st = ST_NO_VIDEO_MEMORY;
        else if (NT_SUCCESS_(st = va_write(a, p, base, pages, frames, prot, al, first))) {
            r->alloc = alloc;
            *va = base;
        } else {
            va_write(a, p, base, pages, NULL, 0, NULL, 0);
            for (DxgkRange **pp = &p->ranges; fresh && *pp; pp = &(*pp)->next)
                if (*pp == r) { *pp = r->next; kfree(r); break; }
        }
    }
    if (p) unlock(a);
    render_unlock();
    return (UINT32)st;
}

UINT32 DxgkRenderFreeVa(UINT64 luid, void *owner, UINT64 base, UINT64 size)
{
    render_lock();
    DxgkAdapter *a;
    DxgkProc *p = va_space(luid, owner, &a);
    int n = 0;
    for (DxgkRange **pp = p ? &p->ranges : NULL; pp && *pp;) {
        DxgkRange *r = *pp;
        if (r->base < base || r->base + r->size > base + size) { pp = &r->next; continue; }
        range_unmap(a, p, r);
        *pp = r->next;
        kfree(r);
        n++;
    }
    if (p) unlock(a);
    render_unlock();
    return n ? 0 : (UINT32)NT_STATUS_INVALID_PARAMETER;
}

UINT32 DxgkRenderMapPages(UINT64 luid, void *owner, const PADDR *frames, UINT64 pages, UINT64 prot, UINT64 *va)
{
    if (!pages) return (UINT32)NT_STATUS_INVALID_PARAMETER;
    render_lock();
    DxgkAdapter *a;
    DxgkProc *p = va_space(luid, owner, &a);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (p) {
        UINT64 size = pages * PAGE_SIZE, base = va_find(a, p, 0, 0, size);
        DxgkRange *r = base ? range_add(p, base, size) : NULL;
        if (!r) st = ST_NO_VIDEO_MEMORY;
        else if (NT_SUCCESS_(st = va_write(a, p, base, pages, frames, prot, NULL, 0))) {
            r->alloc = RANGE_PAGES;
            *va = base;
        } else {
            va_write(a, p, base, pages, NULL, 0, NULL, 0);
            for (DxgkRange **pp = &p->ranges; *pp; pp = &(*pp)->next)
                if (*pp == r) { *pp = r->next; kfree(r); break; }
        }
        unlock(a);
    }
    render_unlock();
    return (UINT32)st;
}

void DxgkRenderSetFenceOps(const DxgkFenceOps *ops) { g_fops = ops; }

static UINT32 create_render_context(UINT64 luid, UINT32 dev, UINT32 node, UINT32 affinity, const void *priv,
                                    UINT32 priv_size, UINT32 *ctx, DxgkLegacyContextInfo *legacy)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkDev *d = dev_of(a, dev);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (d && a->sched && node < (UINT32)a->nodes && a->physical_dma == (legacy != NULL)) {
        DxgkCtx *c = kzalloc(sizeof(*c));
        st = c ? NT_STATUS_SUCCESS : NT_STATUS_NO_MEMORY;
        lock(a);
        DXGKARG_CREATECONTEXT cc;
        memset(&cc, 0, sizeof(cc));
        cc.NodeOrdinal = node;
        cc.EngineAffinity = affinity;
        cc.Flags = a->physical_dma ? 0 : DXGK_CONTEXT_VIRTUAL_ADDRESSING;
        cc.pPrivateDriverData = (void *)priv;
        cc.PrivateDriverDataSize = priv_size;
        if (c) st = a->drv->full.DxgkDdiCreateContext(d->kmd, &cc);
        if (NT_SUCCESS_(st)) {
            c->kmd = cc.hContext;
            c->dev = d;
            c->node = node;
            c->dma_max = cc.ContextInfo.DmaBufferSize;
            c->dma_segments = cc.ContextInfo.DmaBufferSegmentSet;
            c->allocation_max = cc.ContextInfo.AllocationListSize;
            c->patch_max = cc.ContextInfo.PatchLocationListSize;
            c->priv_max = cc.ContextInfo.DmaBufferPrivateDataSize;
            if (!legacy && c->priv_max > MAX_DMA_PRIV) c->priv_max = MAX_DMA_PRIV;
            if (legacy)
                *legacy = (DxgkLegacyContextInfo){ cc.ContextInfo.DmaBufferSize, cc.ContextInfo.AllocationListSize,
                                                   cc.ContextInfo.PatchLocationListSize };
            c->handle = *ctx = handle_new();
            if (d->proc && d->proc->root && a->drv->full.DxgkDdiSetRootPageTable) {   /* (before its first submission) */
                DXGKARG_SETROOTPAGETABLE r = { c->kmd, { 0, 0, d->proc->root->pa }, a->lvl[0].entries };
                a->drv->full.DxgkDdiSetRootPageTable(a->ctx, &r);
            }
            sch_lock(a);
            c->next = a->ctxs;
            a->ctxs = c;
            sch_unlock(a);
        } else {
            if (c) kprintf("[DXGK] %s: DxgkDdiCreateContext failed (0x%08x)\n", a->drv->service, (UINT32)st);
            kfree(c);
        }
        unlock(a);
    }
    render_unlock();
    return (UINT32)st;
}

UINT32 DxgkRenderCreateContext(UINT64 luid, UINT32 dev, UINT32 node, const void *priv, UINT32 priv_size, UINT32 *ctx)
{
    return create_render_context(luid, dev, node, 1, priv, priv_size, ctx, NULL);
}

UINT32 DxgkRenderCreateLegacyContext(UINT64 luid, UINT32 dev, UINT32 node, UINT32 affinity, const void *priv,
                                    UINT32 priv_size, UINT32 *ctx, DxgkLegacyContextInfo *info)
{
    if (!info) return (UINT32)NT_STATUS_INVALID_PARAMETER;
    return create_render_context(luid, dev, node, affinity, priv, priv_size, ctx, info);
}

void DxgkRenderDestroyContext(UINT64 luid, UINT32 ctx)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkCtx *c = ctx_of(a, ctx);
    if (c) { lock(a); ctx_destroy(a, c); unlock(a); }
    render_unlock();
}

/* A packet for @n fences and @priv bytes, all in one block */
static DxgkPacket *packet_new(int kind, int n, const void *priv, UINT32 priv_size)
{
    DxgkPacket *p = kzalloc(sizeof(*p) + (size_t)n * (sizeof(void *) + sizeof(UINT64)) + priv_size);
    if (!p) return NULL;
    p->kind = kind;
    p->n = n;
    p->fence = (void **)(p + 1);
    p->value = (UINT64 *)(p->fence + n);
    p->priv = priv_size ? (void *)(p->value + n) : NULL;
    p->priv_size = priv_size;
    if (priv_size) memcpy(p->priv, priv, priv_size);
    return p;
}

UINT32 DxgkRenderSubmit(UINT64 luid, UINT32 ctx, UINT64 va, UINT32 size, const void *priv, UINT32 priv_size)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkCtx *c = ctx_of(a, ctx);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (c && !a->physical_dma && va && size && priv_size <= c->priv_max) {
        DxgkPacket *p = packet_new(PK_DMA, 0, priv, priv_size);
        st = NT_STATUS_NO_MEMORY;
        if (p) {
            p->va = va;
            p->size = size;
            if (!NT_SUCCESS_(st = ctx_queue(a, c, p))) kfree(p);
        }
    }
    render_unlock();
    return (UINT32)st;
}

static bool physical_dma_buffer_valid(const DxgkCtx *ctx, const DxgkPhysicalDma *dma)
{
    const DXGKARG_PATCH *p = &dma->patch;
    if (!dma->release || !p->pDmaBuffer || !p->DmaBufferPhysicalAddress || !p->DmaBufferSize ||
        p->DmaBufferSize > ctx->dma_max || p->DmaBufferSegmentId > 32 || p->Flags || p->EngineOrdinal)
        return false;
    UINT32 seg = p->DmaBufferSegmentId;
    if (seg ? !(ctx->dma_segments & (1u << (seg - 1))) : ctx->dma_segments != 0)
        return false;
    return p->DmaBufferPrivateDataSize <= ctx->priv_max &&
           (!p->DmaBufferPrivateDataSize || p->pDmaBufferPrivateData);
}

static bool physical_dma_valid(const DxgkCtx *ctx, const DxgkPhysicalDma *dma)
{
    const DXGKARG_PATCH *p = &dma->patch;
    if (!physical_dma_buffer_valid(ctx, dma) ||
        p->DmaBufferSubmissionStartOffset >= p->DmaBufferSubmissionEndOffset ||
        p->DmaBufferSubmissionEndOffset > p->DmaBufferSize ||
        p->DmaBufferPrivateDataSubmissionStartOffset ||
        p->DmaBufferPrivateDataSubmissionEndOffset > p->DmaBufferPrivateDataSize)
        return false;
    if ((p->AllocationListSize && !p->pAllocationList) || (p->PatchLocationListSize && !p->pPatchLocationList) ||
        p->PatchLocationListSubmissionStart > p->PatchLocationListSize ||
        p->PatchLocationListSubmissionLength > p->PatchLocationListSize - p->PatchLocationListSubmissionStart)
        return false;
    UINT32 end = p->PatchLocationListSubmissionStart + p->PatchLocationListSubmissionLength;
    for (UINT32 i = p->PatchLocationListSubmissionStart; i < end; i++) {
        const D3DDDI_PATCHLOCATIONLIST *entry = &p->pPatchLocationList[i];
        if (entry->AllocationIndex >= p->AllocationListSize || entry->PatchOffset >= p->DmaBufferSize)
            return false;
    }
    return true;
}

static DxgkPacket *physical_packet_new(void)
{
    DxgkPacket *p = kzalloc(sizeof(*p) + sizeof(DxgkPhysicalDma));
    if (!p) return NULL;
    p->kind = PK_DMA;
    p->physical = (DxgkPhysicalDma *)(p + 1);
    return p;
}

static NT_STATUS queue_physical_dma(DxgkAdapter *a, DxgkCtx *c, const DxgkPhysicalDma *dma)
{
    if (!physical_dma_valid(c, dma)) return NT_STATUS_INVALID_PARAMETER;
    DxgkPacket *p = physical_packet_new();
    if (!p) return NT_STATUS_NO_MEMORY;
    *p->physical = *dma;
    NT_STATUS st = ctx_queue(a, c, p);
    if (!NT_SUCCESS_(st)) kfree(p);
    return st;
}

UINT32 DxgkRenderSubmitPhysical(UINT64 luid, UINT32 context, const DxgkPhysicalDma *dma)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkCtx *c = ctx_of(a, context);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (c && a->physical_dma && dma) st = queue_physical_dma(a, c, dma);
    render_unlock();
    return (UINT32)st;
}

UINT32 DxgkRenderSubmitLegacyCommands(UINT64 luid, UINT32 context, const DxgkLegacyCommands *commands)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkCtx *c = ctx_of(a, context);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (c && a->physical_dma && commands && physical_dma_buffer_valid(c, &commands->dma)) {
        DxgkPhysicalDma prepared;
        lock(a);
        NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "DxgkDdiRender");
        st = DxgkBuildLegacyCommands(&a->drv->full, c->kmd, commands, &prepared);
        NtDriverTraceEnd(trace, (UINT32)st);
        unlock(a);
        if (NT_SUCCESS_(st)) st = queue_physical_dma(a, c, &prepared);
    }
    render_unlock();
    return (UINT32)st;
}

static UINT32 context_buffers_in_use(DxgkAdapter *a, DxgkCtx *c)
{
    sch_lock(a);
    UINT32 n = (UINT32)c->inflight;
    for (DxgkPacket *p = c->head; p; p = p->next) if (p->kind == PK_DMA) n++;
    sch_unlock(a);
    return n;
}

static NT_STATUS render_legacy_snapshot(DxgkAdapter *a, DxgkCtx *c, const DxgkLegacyRenderSnapshot *s)
{
    if (!s->command_bytes || !s->command || s->command_bytes > MAX_LEGACY_COMMAND_BYTES ||
        s->allocation_count > c->allocation_max || s->allocation_count > MAX_LEGACY_DMA_LIST ||
        s->patch_count > c->patch_max || s->patch_count > MAX_LEGACY_DMA_LIST ||
        (s->allocation_count && !s->allocations) || (s->patch_count && !s->patches))
        return NT_STATUS_INVALID_PARAMETER;
    if (c->dma_segments || !c->dma_max || c->dma_max > MAX_LEGACY_COMMAND_BYTES ||
        c->patch_max > MAX_LEGACY_DMA_LIST || c->priv_max > MAX_LEGACY_DMA_PRIV)
        return NT_STATUS_NOT_SUPPORTED;          /* first lane uses pinned system-memory command DMA */
    if (context_buffers_in_use(a, c) >= MAX_INFLIGHT) return NT_STATUS_INSUFFICIENT_RESOURCES;

    size_t n = s->allocation_count;
    size_t metadata = n * (sizeof(DxgkLegacyPin *) + 2 * sizeof(DXGK_ALLOCATIONLIST)) +
                      (size_t)c->patch_max * sizeof(D3DDDI_PATCHLOCATIONLIST) + c->priv_max;
    LegacyRenderDma *dma = kzalloc(sizeof(*dma) + metadata);
    if (!dma) return NT_STATUS_NO_MEMORY;
    dma->adapter = a;
    dma->pages = (c->dma_max + PAGE_SIZE - 1) / PAGE_SIZE;
    dma->phys = pmm_alloc_pages_below(dma->pages, a->legacy_dma_limit);
    if (!dma->phys) { kfree(dma); return NT_STATUS_NO_MEMORY; }
    dma->pins = (DxgkLegacyPin **)(dma + 1);
    DXGK_ALLOCATIONLIST *resident = (DXGK_ALLOCATIONLIST *)(dma->pins + n);
    DXGK_ALLOCATIONLIST *work = resident + n;
    D3DDDI_PATCHLOCATIONLIST *patches = (D3DDDI_PATCHLOCATIONLIST *)(work + n);
    void *priv = patches + c->patch_max;
    void *buffer = (void *)(uintptr_t)(PHYSMAP_BASE + dma->phys);
    memset(buffer, 0, (size_t)dma->pages * PAGE_SIZE);

    NT_STATUS st = NT_STATUS_SUCCESS;
    for (UINT32 i = 0; i < n; i++) {
        if (s->allocations[i].flags & ~1u) { st = NT_STATUS_NOT_SUPPORTED; break; }
        if (!s->allocations[i].handle) {
            if (i || s->allocations[i].flags) { st = NT_STATUS_INVALID_PARAMETER; break; }
        } else {
            st = pin_legacy_allocation(a, c, s->allocations[i].handle, s->allocations[i].flags != 0,
                                       &resident[i], &dma->pins[i]);
            if (!NT_SUCCESS_(st)) break;
        }
        dma->pin_count++;
    }

    if (NT_SUCCESS_(st)) {
        DxgkLegacyCommands cmd = {
            .dma = {
                .patch = {
                    .DmaBufferPhysicalAddress = dma->phys,
                    .pDmaBuffer = buffer,
                    .DmaBufferSize = c->dma_max,
                    .pDmaBufferPrivateData = c->priv_max ? priv : NULL,
                    .DmaBufferPrivateDataSize = c->priv_max,
                },
                .release = release_legacy_render_dma,
                .owner = dma,
            },
            .command = s->command, .command_bytes = s->command_bytes,
            .resident = resident, .work_list = work, .allocations = (UINT32)n,
            .input_patches = s->patches, .input_count = s->patch_count,
            .output_patches = patches, .output_capacity = c->patch_max,
        };
        DxgkPhysicalDma prepared;
        st = DxgkBuildLegacyCommands(&a->drv->full, c->kmd, &cmd, &prepared);
        if (NT_SUCCESS_(st)) st = queue_physical_dma(a, c, &prepared);
    }
    if (!NT_SUCCESS_(st)) release_legacy_render_dma(dma, st, true);
    return st;
}

UINT32 DxgkRenderSubmitLegacySnapshot(UINT64 luid, UINT32 context, const DxgkLegacyRenderSnapshot *snapshot,
                                     UINT32 *queued)
{
    if (!snapshot || !queued) return (UINT32)NT_STATUS_INVALID_PARAMETER;
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkCtx *c = ctx_of(a, context);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (c && a->physical_dma) {
        lock(a);
        st = render_legacy_snapshot(a, c, snapshot);
        unlock(a);
        *queued = context_buffers_in_use(a, c);
    }
    render_unlock();
    return (UINT32)st;
}

static DxgkCtx *paging_context(DxgkAdapter *a)
{
    if (a->paging_ctx) return a->paging_ctx;
    DxgkCtx *c = kzalloc(sizeof(*c));
    if (!c) return NULL;
    c->node = a->paging_node;
    sch_lock(a);
    c->next = a->ctxs;
    a->ctxs = a->paging_ctx = c;
    sch_unlock(a);
    return c;
}

NT_STATUS DxgkRenderSubmitPaging(UINT64 luid, const DXGKARG_BUILDPAGINGBUFFER *op,
                                const DxgkPhysicalDma *dma, UINT32 *next, bool *queued, bool *more)
{
    if (!op || !dma || !dma->release || !next || !queued || !more) return NT_STATUS_INVALID_PARAMETER;
    *queued = *more = false;
    *next = op->MultipassOffset;
    const DXGKARG_PATCH *p = &dma->patch;
    if (p->pDmaBuffer != op->pDmaBuffer || p->DmaBufferSize != op->DmaSize ||
        p->pDmaBufferPrivateData != op->pDmaBufferPrivateData || p->DmaBufferPrivateDataSize != op->DmaBufferPrivateDataSize)
        return NT_STATUS_INVALID_PARAMETER;

    render_lock();
    DxgkAdapter *a = g_adapters;
    while (a && a->luid != luid) a = a->next;
    NT_STATUS st = NT_STATUS_NOT_SUPPORTED;
    if (!a || !a->started || !a->sched || !a->physical_dma || a->paging_node >= (UINT32)a->nodes)
        goto out;
    if (op->DmaSize != a->legacy_mem.paging_size ||
        op->DmaBufferPrivateDataSize != a->legacy_mem.paging_private_size ||
        p->DmaBufferSegmentId != a->legacy_mem.paging_segment ||
        (!p->DmaBufferSegmentId && (!p->DmaBufferPhysicalAddress ||
                                  (p->DmaBufferPhysicalAddress & (PAGE_SIZE - 1))))) {
        st = NT_STATUS_INVALID_PARAMETER;
        goto out;
    }

    DxgkCtx *c = paging_context(a);
    DxgkPacket *pkt = c ? physical_packet_new() : NULL;
    if (!pkt) { st = NT_STATUS_NO_MEMORY; goto out; }
    sch_lock(a);
    bool lost = c->lost || a->node[c->node].unsafe;
    sch_unlock(a);
    if (lost) { kfree(pkt); st = ST_DEVICE_REMOVED; goto out; }

    lock(a);
    UINT32 written, priv_written, cursor;
    NtDriverTrace trace = NtDriverTraceBegin("wddm", a->drv->service, "BuildLegacyPaging");
    st = DxgkBuildLegacyPaging(&a->legacy_mem, a->drv->full.DxgkDdiBuildPagingBuffer,
                              a->ctx, op, &written, &priv_written, &cursor);
    NtDriverTracePoint(trace, "dma-bytes", written);
    NtDriverTraceEnd(trace, (UINT32)st);
    unlock(a);
    bool resume = st == DXGK_STATUS_PAGING_BUFFER_FULL;
    if (NT_SUCCESS_(st) || resume) {
        if (written) {
            *pkt->physical = *dma;
            pkt->physical->patch = (DXGKARG_PATCH){
                .hContext = op->hSystemContext,
                .DmaBufferSegmentId = p->DmaBufferSegmentId,
                .DmaBufferPhysicalAddress = p->DmaBufferPhysicalAddress,
                .pDmaBuffer = p->pDmaBuffer,
                .DmaBufferSize = p->DmaBufferSize,
                .DmaBufferSubmissionEndOffset = written,
                .pDmaBufferPrivateData = p->pDmaBufferPrivateData,
                .DmaBufferPrivateDataSize = p->DmaBufferPrivateDataSize,
                .DmaBufferPrivateDataSubmissionEndOffset = priv_written,
                .Flags = DXGK_SUBMIT_PAGING,
            };
            st = ctx_queue(a, c, pkt);
            *queued = NT_SUCCESS_(st);
        }
        if (NT_SUCCESS_(st)) {
            *more = resume;
            *next = cursor;
        }
    }
    if (!*queued) kfree(pkt);
out:
    render_unlock();
    return st;
}

static UINT32 fences_queue(UINT64 luid, UINT32 ctx, int kind, int n, void *const *fences, const UINT64 *values)
{
    render_lock();
    DxgkAdapter *a = render_adapter(luid);
    DxgkCtx *c = ctx_of(a, ctx);
    NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
    if (c && n > 0) {
        DxgkPacket *p = packet_new(kind, n, NULL, 0);
        st = NT_STATUS_NO_MEMORY;
        if (p) {
            memcpy(p->fence, fences, sizeof(void *) * (size_t)n);
            memcpy(p->value, values, sizeof(UINT64) * (size_t)n);
            if (!NT_SUCCESS_(st = ctx_queue(a, c, p))) kfree(p);   /* (the references stay the caller's) */
        }
    }
    render_unlock();
    return (UINT32)st;
}

UINT32 DxgkRenderSignal(UINT64 luid, UINT32 ctx, int n, void *const *fences, const UINT64 *values)
{
    return fences_queue(luid, ctx, PK_SIGNAL, n, fences, values);
}

UINT32 DxgkRenderWait(UINT64 luid, UINT32 ctx, int n, void *const *fences, const UINT64 *values)
{
    return fences_queue(luid, ctx, PK_WAIT, n, fences, values);
}

void DxgkRenderFencesMoved(void)
{
    render_lock();
    for (DxgkAdapter *a = g_adapters; a; a = a->next)
        if (a->sched) nt_KeSetEvent(&a->sch_ev, 0, 0);
    render_unlock();
}
