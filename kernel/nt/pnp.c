/*
 * pnp.c — the Plug and Play manager for Windows drivers, and the PCI bus
 * driver under them
 *
 * A Windows function driver never finds its device itself: the PnP
 * manager hands it one.  When a PCI function that no NovaOS driver runs
 * (problem 28 in the device tree, io/pnp.c) has a driver installed on it
 * (its HKLM\SYSTEM\CurrentControlSet\Enum\<instance> key names a Service,
 * as setupapi's device install writes it), NtPnpStart does what Windows
 * does:
 *
 *   - the bus driver's physical device object (PDO) for the function,
 *     named \Device\NTPNP_PCInnnn, which answers the bus's PnP requests
 *     (IRP_MN_QUERY_ID, QUERY_CAPABILITIES, QUERY_INTERFACE for
 *     BUS_INTERFACE_STANDARD, READ_CONFIG / WRITE_CONFIG, ...);
 *   - the service's driver loaded (ldr.c) and its AddDevice called with
 *     the PDO: it creates its functional device object and attaches it;
 *   - IRP_MN_QUERY_CAPABILITIES, then IRP_MN_START_DEVICE down the stack
 *     with the function's resources from its configuration space: each
 *     memory and I/O BAR, and its interrupt line (a GSI from ACPI's _PRT, or
 *     swizzled through the bridges above a function with none,
 *     routed to a vector of its own, intr.c), raw and translated.
 *
 * NtPnpStop takes a started device away again the way Windows disables
 * one: IRP_MN_QUERY_REMOVE_DEVICE (a driver may veto it), then
 * IRP_MN_REMOVE_DEVICE; the device's interfaces are turned off, and a
 * driver left with no device is unloaded.
 *
 * A USB device no NovaOS driver took gets a PDO from the USB bus
 * interface (usbd.c), with no resources (its driver reaches the device
 * through URBs), and starts the same way; so does each function of a
 * composite device (its USB\VID_v&PID_p&MI_nn node), as usbccgp.sys
 * gives each its own PDO; unplugged, it gets
 * IRP_MN_SURPRISE_REMOVAL and IRP_MN_REMOVE_DEVICE, its children first
 * (NtPnpSurpriseRemoval).
 *
 * A root-enumerated device (ROOT\<class>\NNNN), a virtual one no bus
 * finds, exists because a program registered it, as devcon or devgen do on
 * Windows (setupapi's SetupDiCreateDeviceInfo, then DIF_REGISTERDEVICE:
 * NtPnpRootAdd); it is kept under Enum\ROOT and comes back at every boot.
 * The PnP manager's own PDO stands for it (no resources) and its driver
 * starts as a PCI function's does.  Removing it (DIF_REMOVE, pnputil
 * /remove-device: NtPnpRootRemove) takes its driver away and leaves no node.
 *
 * Filter drivers: before the function driver's AddDevice, each lower filter
 * the device's Enum key (LowerFilters) and then its setup class's key
 * (Control\Class\{GUID}) name gets its AddDevice with the PDO, and after
 * it the upper filters (UpperFilters), so each attaches above the last, as
 * Windows builds a device stack.  A KMDF HID driver is such a filter, under
 * mshidkmdf (mshidkmdf.c).
 *
 * Child devices: a bus driver (vioser.sys's ports, KMDF child lists) calls
 * IoInvalidateDeviceRelations(BusRelations) on its PDO; the PnP thread
 * then asks the stack for its IRP_MN_QUERY_DEVICE_RELATIONS BusRelations
 * (as it also does right after a start), gives each new PDO in the answer
 * a device node under the parent's (its IDs from IRP_MN_QUERY_ID, its
 * text and capabilities) and starts it: with the function driver its
 * Enum key names, or, with none and the PDO RawDeviceOK, raw (the PDO is
 * its own function driver, IRP_MN_START_DEVICE with no resources).  A
 * PDO no longer in the answer is removed (IRP_MN_SURPRISE_REMOVAL if it
 * was started, then IRP_MN_REMOVE_DEVICE) and its node left as a
 * phantom; taking the parent away removes its children first.
 *
 * Device interfaces: IoRegisterDeviceInterface names one
 * \??\<instance with '#' for '\'>#{class GUID}, and IoSetDeviceInterfaceState
 * makes that name a link to the PDO, so a program opens the device by the
 * path SetupDiGetDeviceInterfaceDetail or CM_Get_Device_Interface_List
 * gives it (they learn a node's interfaces through NtPnpInterfaces).
 *
 * Requests here run at PASSIVE_LEVEL in a thread that may wait: the boot
 * thread, or a program's system call (pnputil, newdev).
 */
#include "driver_trace.h"
#include "ntapi.h"
#include "../io/pnp.h"
#include "../fs/bootlog.h"
#include "../fs/recovery.h"
#include "../hal/pci.h"
#include "../hal/aml.h"
#include "../drivers/usb.h"
#include "../hal/ioapic.h"
#include "../ke/printf.h"
#include "../ke/spinlock.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../ke/scheduler.h"
#include "../ke/irql.h"
#include "../um/um.h"

#define ENUM_KEY "Machine\\SYSTEM\\CurrentControlSet\\Enum"
#define MAX_PDOS 128

/* CM_PROB_* (problem codes Device Manager shows) */
#define PROB_NO_DRIVER       28
#define PROB_FAILED_START    10
#define PROB_FAILED_ADD      31
#define PROB_DRIVER_FAILED_LOAD 39
#define PROB_UNSIGNED_DRIVER 52
#define PROB_DISABLED        22

#define ST_INVALID_IMAGE_HASH ((NTSTATUS)0xC0000428)
#define ST_INVALID_PARAMETER_2 ((NT_STATUS)0xC00000F0)
#define ST_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184)

typedef struct NtIface {
    struct NtIface *next;
    NT_GUID         guid;
    char            link[200];          /* the link's name in \?? (no reference string) */
    bool            on;
} NtIface;

typedef struct NtPdo {
    NT_DEVICE_OBJECT    *pdo;
    UINT32               node;
    PciDevice            pci;
    char                 instance[128];
    char                 service[64];   /* the driver running it ("" when none) */
    char                 devname[48];   /* the PDO's name in \Device */
    NT_CM_RESOURCE_LIST *raw, *xlat;
    UINT32               vector;        /* translated line-based interrupt (0: none) */
    UINT8                irql;
    UINT32               gsi;           /* (its raw GSI) */
    bool                 level;
    unsigned             nbase;         /* descriptors before the interrupt's */
    UINT8                msi_kind;      /* 5: MSI, 0x11: MSI-X (the capability granted) */
    UINT8                msi_cap;       /* its capability's offset in configuration space */
    UINT8                msi_first;     /* the block of message vectors reserved for it */
    UINT8                msi_n;         /* (0: none; messages not granted) */
    bool                 msi_on;
    bool                 line_only;     /* its driver takes no messages */
    bool                 post_memory_decode; /* the basic display uses its MMIO after driver rollback */
    volatile UINT32     *msix_tab;      /* MSI-X's table, mapped */
    bool                 started;
    NtIface             *ifaces;
    struct NtPdo        *parent;        /* a bus driver's child: its parent (NULL: a PCI function) */
    bool                 seen;          /* (in the parent's last BusRelations) */
    bool                 rawpdo;        /* (started with no function driver) */
    unsigned int         caps;          /* DEVICE_CAPABILITIES.Flags (children) */
    UINT32               address;       /* DEVICE_CAPABILITIES.Address (children) */
    bool                 usb;           /* a USB device's PDO (usbd.c's) */
    bool                 root;          /* a root-enumerated device's PDO (ours, no resources) */
    char                 filters[128];  /* the filter drivers on its stack (REG_MULTI_SZ) */
    UINT8                dstate;        /* its device power state (PowerDeviceD0 1 .. D3 4; 0: D0, never set) */
    UINT32               saved_cfg[15]; /* configuration space 0x04-0x3F before D3hot */
} NtPdo;

/* DEVICE_CAPABILITIES.Flags */
#define CAP_UNIQUE_ID        0x40
#define CAP_RAW_DEVICE_OK    0x100

/* DEVICE_RELATIONS */
typedef struct { unsigned int Count; NT_DEVICE_OBJECT *Objects[1]; } NtRelations;

static NT_DRIVER_OBJECT g_pci;          /* the PCI bus driver: owns the PCI PDOs */
static NtPdo           *g_pdo[MAX_PDOS];
static int              g_npdo;
static KSpinLock        g_lock = KSPINLOCK_INIT;

static NT_KMUTEX       g_mutex;          /* (starting, stopping and enumerating: one at a time) */
static NT_KEVENT       g_enum_event;     /* (a bus asked for enumeration) */
static NT_DEVICE_OBJECT *g_enum_pending[8];
static UINT32          g_route_wait[MAX_PDOS];
static int             g_nroute_wait;
static bool            g_route_starting;  /* a popped boot request is still in progress */
static bool            g_ready;
static bool            g_worker;

static NtPdo *pdo_of(NT_DEVICE_OBJECT *d)
{
    if (!d) return NULL;
    if (d->DriverObject == &g_pci) return (NtPdo *)d->DeviceExtension;
    for (int i = 0; i < g_npdo; i++) if (g_pdo[i]->pdo == d) return g_pdo[i];
    return NULL;
}

/* @d's record without touching @d (which may be gone) */
static NtPdo *pdo_find(NT_DEVICE_OBJECT *d)
{
    for (int i = 0; i < g_npdo; i++) if (g_pdo[i]->pdo == d) return g_pdo[i];
    return NULL;
}

static void pnp_init(void);
static void pnp_lock(void) { nt_KeWaitForSingleObject(&g_mutex, 0, 0, 0, NULL); }
static void pnp_unlock(void) { nt_KeReleaseMutex(&g_mutex, 0); }

bool NtPnpInterruptOf(NT_DEVICE_OBJECT *pdo, UINT32 *vector, UINT8 *irql)
{
    NtPdo *p = pdo_of(pdo);
    if (!p || !p->vector) return false;
    *vector = p->vector;
    *irql = p->irql;
    return true;
}

const char *NtPnpInstanceOf(NT_DEVICE_OBJECT *pdo)
{
    NtPdo *p = pdo_of(pdo);
    return p ? p->instance : NULL;
}

UINT32 NtPnpNodeOf(NT_DEVICE_OBJECT *pdo)
{
    NtPdo *p = pdo_of(pdo);
    return p ? p->node : 0;
}

/* ---- strings for the driver: wide, in pool it frees with ExFreePool ---- */

static NT_WCHAR *pool_wide(const char *s, size_t n)
{
    NT_WCHAR *w = nt_ExAllocatePoolWithTag(0, 2 * (n + 1), 0x20706E50 /* 'Pnp ' */);
    if (!w) return NULL;
    for (size_t i = 0; i < n; i++) w[i] = (UINT8)s[i];
    w[n] = 0;
    return w;
}

/* A REG_MULTI_SZ list's length with its final NUL */
static size_t multi_len(const char *m)
{
    size_t n = 0;
    while (m[n]) n += strlen(m + n) + 1;
    return n + 1;
}

/* ---- the function's resources ---- */

static NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *desc_add(NT_CM_RESOURCE_LIST *l)
{
    return &l->List[0].PartialResourceList.PartialDescriptors[l->List[0].PartialResourceList.Count++];
}

static void set_interrupt(NtPdo *p, bool msg);

/* A PDO survives a failed start. Pick up routes that AML found after its
 * first start without probing its BARs again. */
static void resolve_line_interrupt(NtPdo *p)
{
    const PciDevice *d = &p->pci;
    UINT32 r3c = PciRead32(d->bus, d->dev, d->func, 0x3C);
    UINT8 pin = (UINT8)(r3c >> 8), line = (UINT8)r3c;
    if (pin < 1 || pin > 4) return;
    UINT32 gsi;
    bool level, low;
    if (AmlPciRoutingPending() || !AmlPciIrq(d->bus, d->dev, pin - 1, &gsi, &level, &low)) {
        if (p->vector || !line || line == 0xFF) return;
        gsi = line;
        level = low = true;
    }
    if (p->vector && p->gsi == gsi) return;
    UINT8 vector = NtIntrVector(gsi, level, low);
    if (!vector) return;
    p->vector = vector;
    p->irql = (UINT8)(vector >> 4);
    p->gsi = gsi;
    p->level = level;
}

/* The raw and translated lists of @p's BARs and interrupt */
static bool build_resources(NtPdo *p)
{
    size_t size = sizeof(NT_CM_RESOURCE_LIST) + 8 * sizeof(NT_CM_PARTIAL_RESOURCE_DESCRIPTOR);
    p->raw = kzalloc(size);
    p->xlat = kzalloc(size);
    if (!p->raw || !p->xlat) return false;
    NT_CM_RESOURCE_LIST *l[2] = { p->raw, p->xlat };
    for (int k = 0; k < 2; k++) {
        l[k]->Count = 1;
        l[k]->List[0].InterfaceType = NT_PCIBus;
        l[k]->List[0].BusNumber = p->pci.bus;
        l[k]->List[0].PartialResourceList.Version = 1;
        l[k]->List[0].PartialResourceList.Revision = 1;
    }
    const PciDevice *d = &p->pci;
    UINT16 cmd = PciRead16(d->bus, d->dev, d->func, 0x04);
    PciWrite16(d->bus, d->dev, d->func, 0x04, (UINT16)(cmd & ~3u));   /* (decoding off while sizing) */
    for (int bar = 0; bar < 6; bar++) {
        UINT8 off = (UINT8)(0x10 + 4 * bar);
        UINT32 lo = PciRead32(d->bus, d->dev, d->func, off);
        bool io = lo & 1, is64 = !io && ((lo >> 1) & 3) == 2;
        PciWrite32(d->bus, d->dev, d->func, off, 0xFFFFFFFFu);
        UINT64 mask = PciRead32(d->bus, d->dev, d->func, off) & (io ? ~3ull : ~0xFull);
        PciWrite32(d->bus, d->dev, d->func, off, lo);
        UINT64 base = lo & (io ? ~3u : ~0xFu);
        if (is64) {
            UINT8 off2 = (UINT8)(off + 4);
            UINT32 hi = PciRead32(d->bus, d->dev, d->func, off2);
            PciWrite32(d->bus, d->dev, d->func, off2, 0xFFFFFFFFu);
            mask |= (UINT64)PciRead32(d->bus, d->dev, d->func, off2) << 32;
            PciWrite32(d->bus, d->dev, d->func, off2, hi);
            base |= (UINT64)hi << 32;
        } else {
            mask |= io ? 0xFFFFFFFFFFFF0000ull : 0xFFFFFFFF00000000ull;
        }
        UINT64 len = mask ? ~mask + 1 : 0;
        if (len && (mask & 0xFFFFFFFFull) && base) {
            for (int k = 0; k < 2; k++) {
                NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r = desc_add(l[k]);
                r->Type = io ? NT_CmResourceTypePort : NT_CmResourceTypeMemory;
                r->ShareDisposition = NT_CmResourceShareDeviceExclusive;
                r->Flags = io ? NT_CM_RESOURCE_PORT_IO : (UINT16)(NT_CM_RESOURCE_MEMORY_READ_WRITE | (lo & 8 ? 4 : 0));
                r->u.Memory.Start = (long long)base;
                r->u.Memory.Length = (unsigned int)len;
            }
        }
        if (is64) bar++;
    }
    PciWrite16(d->bus, d->dev, d->func, 0x04, cmd);

    p->nbase = l[0]->List[0].PartialResourceList.Count;
    resolve_line_interrupt(p);
    set_interrupt(p, false);
    return true;
}

/* The function's interrupt descriptor in both lists (after its BARs): the
 * line-based one, or, with @msg, the message one for the block reserved */
static void set_interrupt(NtPdo *p, bool msg)
{
    NT_CM_RESOURCE_LIST *l[2] = { p->raw, p->xlat };
    for (int k = 0; k < 2; k++) l[k]->List[0].PartialResourceList.Count = p->nbase;
    if (!msg && !p->vector) return;
    for (int k = 0; k < 2; k++) {
        NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r = desc_add(l[k]);
        r->Type = NT_CmResourceTypeInterrupt;
        if (msg) {
            r->ShareDisposition = NT_CmResourceShareDeviceExclusive;
            r->Flags = NT_CM_RESOURCE_INTERRUPT_MESSAGE;
            if (!k) {
                r->u.MessageInterrupt.Raw.MessageCount = p->msi_n;
                r->u.MessageInterrupt.Raw.Affinity = ~0ull;
            } else {
                r->u.MessageInterrupt.Translated.Level = (unsigned short)(p->msi_first >> 4);
                r->u.MessageInterrupt.Translated.Vector = p->msi_first;
                r->u.MessageInterrupt.Translated.Affinity = 1;      /* (the boot CPU) */
            }
        } else {
            r->ShareDisposition = p->level ? NT_CmResourceShareShared : NT_CmResourceShareDeviceExclusive;
            r->Flags = p->level ? NT_CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE : NT_CM_RESOURCE_INTERRUPT_LATCHED;
            r->u.Interrupt.Level = (unsigned short)(k ? p->irql : p->gsi);
            r->u.Interrupt.Vector = k ? p->vector : p->gsi;
            r->u.Interrupt.Affinity = k ? 1 : ~0ull;          /* (routed to the boot CPU) */
        }
    }
}

/* ---- the PCI bus driver's PDOs ---- */

static const NT_GUID g_bus_std = { 0x496B8280, 0x6F25, 0x11D0, { 0xBE, 0xAF, 0x08, 0x00, 0x2B, 0xE2, 0x09, 0x2F } };
/* The PCI bus publishes BUS_INTERFACE_STANDARD under its own interface
 * GUID as well.  The ABI is the same BUS_INTERFACE_STANDARD structure. */
static const NT_GUID g_pci_bus_std = { 0x496B8281, 0x6F25, 0x11D0, { 0xBE, 0xAF, 0x08, 0x00, 0x2B, 0xE2, 0x09, 0x2F } };
static const NT_GUID g_bus_pci = { 0xC8EBDFB0, 0xB510, 0x11D0, { 0x80, 0xE5, 0x00, 0xA0, 0xC9, 0x25, 0x42, 0xE3 } };

/* Configuration space, as BUS_INTERFACE_STANDARD and IRP_MN_READ_CONFIG
 * reach it: bytes that exist (256) */
static UINT32 config(NtPdo *p, bool write, UINT8 *buf, UINT32 off, UINT32 len)
{
    const PciDevice *d = &p->pci;
    return PciConfigTransfer(d->bus, d->dev, d->func, write, buf, off, len);
}

UINT32 NtPnpConfig(NT_DEVICE_OBJECT *pdo, bool write, void *buf, UINT32 off, UINT32 len)
{
    NtPdo *p = pdo_of(pdo);
    return p ? config(p, write, buf, off, len) : 0;
}

void NtPnpKeepPostMemoryDecode(NT_DEVICE_OBJECT *pdo)
{
    NtPdo *p = pdo_of(pdo);
    if (p && !p->root && !p->usb) p->post_memory_decode = true;
}

NT_API UINT64 nt_RtlCmDecodeMemIoResource(const NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r, UINT64 *start)
{
    UINT32 shift = 0;
    switch (r->Type) {
    case NT_CmResourceTypeMemory:
    case NT_CmResourceTypePort:
        break;
    case 7:                                     /* CmResourceTypeMemoryLarge */
        switch (r->Flags & 0x0e00) {
        case 0x0200: shift = 8; break;           /* CM_RESOURCE_MEMORY_LARGE_40 */
        case 0x0400: shift = 16; break;          /* CM_RESOURCE_MEMORY_LARGE_48 */
        case 0x0800: shift = 32; break;          /* CM_RESOURCE_MEMORY_LARGE_64 */
        default: return 0;
        }
        break;
    default:
        return 0;
    }
    if (start) *start = (UINT64)r->u.Generic.Start;
    return (UINT64)r->u.Generic.Length << shift;
}

static NT_API void bus_ref(void *ctx) { (void)ctx; }
static NT_API UINT8 bus_translate(void *ctx, long long addr, unsigned int len, unsigned int *space, long long *out)
{
    (void)ctx; (void)len;
    *out = addr;                                       /* (CPU and bus addresses are the same on a PC) */
    if (space) *space = *space & 1;
    return 1;
}
static NT_API NT_DMA_ADAPTER *bus_dma(void *ctx, NT_DEVICE_DESCRIPTION *d, unsigned int *regs)
{
    return nt_IoGetDmaAdapter(((NtPdo *)ctx)->pdo, d, regs);
}
/* (drivers pass PCI_WHICHSPACE_CONFIG, 0, as the type, as virtio-win's
 * do, or the bus data type PCIConfiguration, 4: both are config space) */
static NT_API unsigned int bus_get(void *ctx, unsigned int type, void *buf, unsigned int off, unsigned int len)
{
    return type == NT_PCI_WHICHSPACE_CONFIG || type == NT_PCI_CONFIG_DATA ? config(ctx, false, buf, off, len) : 0;
}
static NT_API unsigned int bus_set(void *ctx, unsigned int type, void *buf, unsigned int off, unsigned int len)
{
    return type == NT_PCI_WHICHSPACE_CONFIG || type == NT_PCI_CONFIG_DATA ? config(ctx, true, buf, off, len) : 0;
}

/* A root-enumerated device's PDO: no bus behind it, so no resources,
 * configuration space or bus interface */
static NT_STATUS root_pnp(NtPdo *p, NT_IRP *irp, NT_IO_STACK_LOCATION *sl)
{
    NT_STATUS st = irp->IoStatus.Status;
    switch (sl->MinorFunction) {
    case NT_IRP_MN_START_DEVICE:
    case NT_IRP_MN_REMOVE_DEVICE:
    case NT_IRP_MN_SURPRISE_REMOVAL:
    case NT_IRP_MN_QUERY_REMOVE_DEVICE:
    case NT_IRP_MN_CANCEL_REMOVE_DEVICE:
    case NT_IRP_MN_QUERY_STOP_DEVICE:
    case NT_IRP_MN_CANCEL_STOP_DEVICE:
    case NT_IRP_MN_STOP_DEVICE:
    case NT_IRP_MN_QUERY_PNP_DEVICE_STATE:
        return NT_STATUS_SUCCESS;
    case NT_IRP_MN_QUERY_CAPABILITIES: {
        NT_DEVICE_CAPABILITIES *c = sl->Parameters.Others.Argument1;
        if (!c || c->Size < sizeof(*c)) return NT_STATUS_INVALID_PARAMETER;
        c->Address = c->UINumber = 0xFFFFFFFFu;
        c->DeviceState[1] = 1;                          /* PowerSystemWorking: D0 */
        for (int i = 2; i < 7; i++) c->DeviceState[i] = 4;
        c->SystemWake = c->DeviceWake = 0;
        return NT_STATUS_SUCCESS;
    }
    case NT_IRP_MN_QUERY_ID:
    case NT_IRP_MN_QUERY_DEVICE_TEXT: {
        PnpNode n;
        int type = (int)(UINT64)sl->Parameters.Others.Argument1;
        if (!PnpGet(p->node, &n)) break;
        const char *s = NULL;
        size_t len = 0;
        if (sl->MinorFunction == NT_IRP_MN_QUERY_DEVICE_TEXT) { if (type == 0) s = n.desc; else if (type == 1) s = n.location; }
        else if (type == 0) s = n.instance, len = (size_t)(strrchr(n.instance, '\\') - n.instance);   /* ROOT\<class> */
        else if (type == 1) s = n.hwids, len = multi_len(n.hwids);
        else if (type == 2) s = n.compat, len = multi_len(n.compat);
        else if (type == 3) s = strrchr(n.instance, '\\') + 1;
        if (!s) break;
        if (!len) len = strlen(s);
        NT_WCHAR *w = pool_wide(s, len);
        if (!w) return NT_STATUS_INSUFFICIENT_RESOURCES;
        irp->IoStatus.Information = (NT_ULONG_PTR)w;
        return NT_STATUS_SUCCESS;
    }
    case NT_IRP_MN_QUERY_DEVICE_RELATIONS:
        if ((int)(UINT64)sl->Parameters.Others.Argument1 == 4) {       /* TargetDeviceRelation */
            struct { unsigned int Count; NT_DEVICE_OBJECT *Objects[1]; } *r = nt_ExAllocatePoolWithTag(0, sizeof(*r), 0x20706E50);
            if (!r) return NT_STATUS_INSUFFICIENT_RESOURCES;
            r->Count = 1;
            r->Objects[0] = p->pdo;
            irp->IoStatus.Information = (NT_ULONG_PTR)r;
            return NT_STATUS_SUCCESS;
        }
        break;
    }
    return st;
}

static NT_STATUS pdo_pnp(NtPdo *p, NT_IRP *irp, NT_IO_STACK_LOCATION *sl)
{
    if (p->root) return root_pnp(p, irp, sl);
    const PciDevice *d = &p->pci;
    NT_STATUS st = irp->IoStatus.Status;
    switch (sl->MinorFunction) {
    case NT_IRP_MN_START_DEVICE: {
        p->post_memory_decode = false;
        UINT16 cmd = PciRead16(d->bus, d->dev, d->func, 0x04);
        cmd |= 7;                                       /* I/O and memory decoding, bus mastering */
        if (p->vector) cmd &= (UINT16)~(1u << 10);      /* its interrupt line on */
        PciWrite16(d->bus, d->dev, d->func, 0x04, cmd);
        NtPnpMsiEnable(p->pdo, true);                   /* (its messages, if it was given them) */
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_REMOVE_DEVICE:
    case NT_IRP_MN_SURPRISE_REMOVAL: {
        NtPnpMsiEnable(p->pdo, false);
        UINT16 cmd = PciRead16(d->bus, d->dev, d->func, 0x04);
        UINT16 keep = p->post_memory_decode && sl->MinorFunction == NT_IRP_MN_REMOVE_DEVICE ? 2 : 0;
        p->post_memory_decode = false;
        PciWrite16(d->bus, d->dev, d->func, 0x04, (UINT16)((cmd & ~7u) | (1u << 10) | keep));
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_QUERY_REMOVE_DEVICE:
    case NT_IRP_MN_CANCEL_REMOVE_DEVICE:
    case NT_IRP_MN_QUERY_STOP_DEVICE:
    case NT_IRP_MN_CANCEL_STOP_DEVICE:
    case NT_IRP_MN_STOP_DEVICE:
        st = NT_STATUS_SUCCESS;
        break;
    case NT_IRP_MN_QUERY_RESOURCES: {
        /* The caller owns the returned list. Keep the PDO's copy for START_DEVICE. */
        if (!p->raw) break;
        size_t bytes = __builtin_offsetof(NT_CM_RESOURCE_LIST, List[0].PartialResourceList.PartialDescriptors) +
                       p->raw->List[0].PartialResourceList.Count * sizeof(NT_CM_PARTIAL_RESOURCE_DESCRIPTOR);
        NT_CM_RESOURCE_LIST *resources = nt_ExAllocatePoolWithTag(1, bytes, 0x20706E50);
        if (!resources) {
            st = NT_STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        memcpy(resources, p->raw, bytes);
        irp->IoStatus.Information = (NT_ULONG_PTR)resources;
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_QUERY_CAPABILITIES: {
        NT_DEVICE_CAPABILITIES *c = sl->Parameters.Others.Argument1;
        if (!c || c->Size < sizeof(*c)) { st = NT_STATUS_INVALID_PARAMETER; break; }
        c->Address = (unsigned int)d->dev << 16 | d->func;
        c->UINumber = 0xFFFFFFFFu;
        c->DeviceState[1] = 1;                          /* PowerSystemWorking: D0 */
        for (int i = 2; i < 7; i++) c->DeviceState[i] = 4;   /* sleeping, off: D3 */
        c->SystemWake = c->DeviceWake = 0;
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_QUERY_ID: {
        PnpNode n;
        if (!PnpGet(p->node, &n)) break;
        int type = (int)(UINT64)sl->Parameters.Others.Argument1;
        const char *s = NULL;
        size_t len = 0;
        if (type == 0) { s = n.hwids; len = strlen(n.hwids); }                  /* BusQueryDeviceID */
        else if (type == 1) { s = n.hwids; len = multi_len(n.hwids); }         /* BusQueryHardwareIDs */
        else if (type == 2) { s = n.compat; len = multi_len(n.compat); }       /* BusQueryCompatibleIDs */
        else if (type == 3) {                                                   /* BusQueryInstanceID */
            s = n.instance;
            for (const char *c = n.instance; *c; c++) if (*c == '\\') s = c + 1;
            len = strlen(s);
        }
        if (!s) break;
        NT_WCHAR *w = pool_wide(s, len);
        if (!w) { st = NT_STATUS_INSUFFICIENT_RESOURCES; break; }
        irp->IoStatus.Information = (NT_ULONG_PTR)w;
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_QUERY_DEVICE_TEXT: {
        PnpNode n;
        int type = (int)(UINT64)sl->Parameters.Others.Argument1;
        if (!PnpGet(p->node, &n) || type > 1) break;
        const char *s = type ? n.location : n.desc;
        NT_WCHAR *w = pool_wide(s, strlen(s));
        if (!w) { st = NT_STATUS_INSUFFICIENT_RESOURCES; break; }
        irp->IoStatus.Information = (NT_ULONG_PTR)w;
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_QUERY_INTERFACE: {
        const NT_GUID *g = sl->Parameters.QueryInterface.InterfaceType;
        NT_BUS_INTERFACE_STANDARD *b = (NT_BUS_INTERFACE_STANDARD *)sl->Parameters.QueryInterface.Interface;
        if (!g || (memcmp(g, &g_bus_std, sizeof(*g)) && memcmp(g, &g_pci_bus_std, sizeof(*g))) ||
            !b || sl->Parameters.QueryInterface.Size < sizeof(*b)) break;
        b->Header.Size = sizeof(*b);
        b->Header.Version = 1;
        b->Header.Context = p;
        b->Header.InterfaceReference = bus_ref;
        b->Header.InterfaceDereference = bus_ref;
        b->TranslateBusAddress = bus_translate;
        b->GetDmaAdapter = bus_dma;
        b->SetBusData = bus_set;
        b->GetBusData = bus_get;
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_READ_CONFIG:
    case NT_IRP_MN_WRITE_CONFIG:
        if (sl->Parameters.ReadWriteConfig.WhichSpace != NT_PCI_WHICHSPACE_CONFIG) { st = NT_STATUS_NOT_SUPPORTED; break; }
        irp->IoStatus.Information = config(p, sl->MinorFunction == NT_IRP_MN_WRITE_CONFIG, sl->Parameters.ReadWriteConfig.Buffer,
                                           sl->Parameters.ReadWriteConfig.Offset, sl->Parameters.ReadWriteConfig.Length);
        st = NT_STATUS_SUCCESS;
        break;
    case NT_IRP_MN_QUERY_BUS_INFORMATION: {
        struct { NT_GUID BusTypeGuid; int LegacyBusType; unsigned int BusNumber; } *b =
            nt_ExAllocatePoolWithTag(0, sizeof(*b), 0x20706E50);
        if (!b) { st = NT_STATUS_INSUFFICIENT_RESOURCES; break; }
        b->BusTypeGuid = g_bus_pci;
        b->LegacyBusType = NT_PCIBus;
        b->BusNumber = d->bus;
        irp->IoStatus.Information = (NT_ULONG_PTR)b;
        st = NT_STATUS_SUCCESS;
        break;
    }
    case NT_IRP_MN_QUERY_DEVICE_RELATIONS:
        if ((int)(UINT64)sl->Parameters.Others.Argument1 == 4) {       /* TargetDeviceRelation: the PDO itself */
            struct { unsigned int Count; NT_DEVICE_OBJECT *Objects[1]; } *r = nt_ExAllocatePoolWithTag(0, sizeof(*r), 0x20706E50);
            if (!r) { st = NT_STATUS_INSUFFICIENT_RESOURCES; break; }
            r->Count = 1;
            r->Objects[0] = p->pdo;
            irp->IoStatus.Information = (NT_ULONG_PTR)r;
            st = NT_STATUS_SUCCESS;
        }
        break;
    case NT_IRP_MN_QUERY_PNP_DEVICE_STATE:
        st = NT_STATUS_SUCCESS;
        break;
    }
    return st;
}

/* ---- device power ---- */

static UINT8 pci_cap(const PciDevice *d, UINT8 id);

static void power_delay(UINT32 ms)
{
    if (KeIrql() < DISPATCH_LEVEL) sched_sleep_until_tsc(NULL, sched_tsc_after((UINT64)ms * 10000));
    else nt_KeStallExecutionProcessor(ms * 1000);
}

/* IRP_MN_SET_POWER for a device power state at a PCI function's PDO: what
 * pci.sys does on Windows.  A function with the PCI power management
 * capability is moved there through its PMCSR (D0 and D3hot; D1 and D2
 * where it lists them), with the 10 ms the specification allows it after
 * D3hot either way; one that loses its configuration in D3hot (No_Soft_-
 * Reset clear) gets its command register, BARs and interrupt line back on
 * the way to D0.  A function without the capability only has its state
 * recorded: its driver's D0Exit and D0Entry did what powering it needs. */
static void pdo_set_dstate(NtPdo *p, UINT32 state)
{
    if (state < 1 || state > 4 || state == p->dstate || p->usb || p->root || p->parent) {
        if (state >= 1 && state <= 4) p->dstate = (UINT8)state;
        return;
    }
    const PciDevice *d = &p->pci;
    UINT8 pm = pci_cap(d, 0x01);
    UINT32 was = p->dstate ? p->dstate : 1;
    if (pm) {
        UINT16 pmc = PciRead16(d->bus, d->dev, d->func, pm + 2);
        UINT32 want = state;
        if ((want == 2 && !(pmc & 0x0200)) || (want == 3 && !(pmc & 0x0400))) want = 4;   /* (D1/D2 not supported: D3hot) */
        UINT16 csr = PciRead16(d->bus, d->dev, d->func, pm + 4);
        if (want == 4 && was == 1)
            for (int i = 0; i < 15; i++) p->saved_cfg[i] = PciRead32(d->bus, d->dev, d->func, (UINT8)(0x04 + 4 * i));
        PciWrite16(d->bus, d->dev, d->func, pm + 4, (UINT16)((csr & ~0x8003u) | (want - 1)));
        if (want == 4 || was == 4) power_delay(10);
        if (want == 1 && was == 4 && !(csr & 0x0008)) {             /* (No_Soft_Reset clear: it was reset) */
            for (int i = 1; i < 15; i++) PciWrite32(d->bus, d->dev, d->func, (UINT8)(0x04 + 4 * i), p->saved_cfg[i]);
            PciWrite16(d->bus, d->dev, d->func, 0x04, (UINT16)p->saved_cfg[0]);
        }
        UINT32 now = (PciRead16(d->bus, d->dev, d->func, pm + 4) & 3) + 1u;
        kprintf("[PNP] %s: D%u (PCI power management, D%u before)\n", p->instance, now - 1, was - 1);
        p->dstate = (UINT8)now;
        return;
    }
    kprintf("[PNP] %s: D%u (no PCI power management, D%u before)\n", p->instance, state - 1, was - 1);
    p->dstate = (UINT8)state;
}

/* IRP_MJ_POWER at a PDO: device power states move the hardware (above),
 * system power states and queries succeed, IRP_MN_WAIT_WAKE succeeds (the
 * wake arming the sleep code does: ke/sleep.c) */
static NT_STATUS pdo_power(NtPdo *p, NT_IO_STACK_LOCATION *sl)
{
    if (sl->MinorFunction == 0x02 && (UINT64)sl->Parameters.Others.Argument2 == 1)    /* SET_POWER, DevicePowerState */
        pdo_set_dstate(p, (UINT32)(UINT64)sl->Parameters.Others.Argument3);
    return NT_STATUS_SUCCESS;
}

#define IOCTL_ACPI_EVAL_METHOD_EX 0x0032c018u

static NT_STATUS pdo_acpi_eval_adr(NtPdo *p, NT_IRP *irp, const NT_IO_STACK_LOCATION *sl)
{
    UINT32 in = sl->Parameters.DeviceIoControl.InputBufferLength;
    UINT32 out = sl->Parameters.DeviceIoControl.OutputBufferLength;
    UINT32 *buffer = irp->AssociatedIrp.SystemBuffer;
    irp->IoStatus.Information = 0;
    if (KeIrql() >= DISPATCH_LEVEL || !buffer || in < 260) return NT_STATUS_INVALID_PARAMETER;
    const char *path = (const char *)(buffer + 1);
    size_t length = strnlen(path, 256);
    /* DXGKrnl may express the zero-argument _ADR request in either form. */
    if (buffer[0] == 0x46696541u) {
        if (in < 268 || buffer[66] != 0) return NT_STATUS_NOT_SUPPORTED;
    } else if (buffer[0] != 0x41696541u) return NT_STATUS_NOT_SUPPORTED;
    if (length == 256 || length < 5 || strcmp(path + length - 5, "._ADR"))
        return NT_STATUS_NOT_SUPPORTED;
    if (out < 20) return NT_STATUS_BUFFER_TOO_SMALL;

    UINT64 adr;
    if (!AmlPciEvalInteger(p->pci.bus, p->pci.dev, p->pci.func, path, &adr))
        return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    if (adr > UINT32_MAX) return NT_STATUS_NOT_SUPPORTED;
    buffer[0] = 0x426f6541u; /* ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE */
    buffer[1] = 20;
    buffer[2] = 1;
    buffer[3] = 4u << 16;  /* ACPI_METHOD_ARGUMENT_INTEGER, four bytes */
    buffer[4] = (UINT32)adr;
    irp->IoStatus.Information = 20;
    return NT_STATUS_SUCCESS;
}

#define NT_IOCTL_ACPI_ENUM_CHILDREN 0x0032c020u
#define ACPI_ENUM_INPUT_SIGNATURE 0x48696541u
#define ACPI_ENUM_OUTPUT_SIGNATURE 0x47696541u

static NT_STATUS pdo_device_control(NtPdo *p, NT_IRP *irp, const NT_IO_STACK_LOCATION *sl)
{
    if (!p || p->usb || p->root || p->parent) return NT_STATUS_INVALID_DEVICE_REQUEST;
    UINT32 code = sl->Parameters.DeviceIoControl.IoControlCode;
    if (code == IOCTL_ACPI_EVAL_METHOD_EX) return pdo_acpi_eval_adr(p, irp, sl);
    if (code != NT_IOCTL_ACPI_ENUM_CHILDREN) return NT_STATUS_INVALID_DEVICE_REQUEST;

    UINT32 in = sl->Parameters.DeviceIoControl.InputBufferLength;
    UINT32 out = sl->Parameters.DeviceIoControl.OutputBufferLength;
    UINT32 *buffer = irp->AssociatedIrp.SystemBuffer;
    irp->IoStatus.Information = 0;
    if (KeIrql() >= DISPATCH_LEVEL || !buffer || in < 3 * sizeof(UINT32) ||
        buffer[0] != ACPI_ENUM_INPUT_SIGNATURE)
        return NT_STATUS_INVALID_PARAMETER;
    const UINT32 header = 2 * sizeof(UINT32);
    if (out < header) return NT_STATUS_BUFFER_TOO_SMALL;

    UINT32 flags = buffer[1];
    if ((flags & 3) != 1 && (flags & 3) != 2) return NT_STATUS_INVALID_PARAMETER;
    if (flags & ~7u) return NT_STATUS_INVALID_PARAMETER;
    char name[5];
    if (flags & 4) {
        if (in < 3 * sizeof(UINT32) + sizeof(name) || buffer[2] != sizeof(name))
            return NT_STATUS_INVALID_PARAMETER;
        memcpy(name, buffer + 3, sizeof(name));
        if (name[4] || strlen(name) != 4) return NT_STATUS_INVALID_PARAMETER;
    }
    UINT32 count = 0;
    UINT32 bytes = AmlPciEnumChildren(p->pci.bus, p->pci.dev, p->pci.func, (flags & 3) == 2,
                                     flags & 4 ? name : NULL, buffer + 2, out - header, &count);
    if (!bytes) {
        kprintf("[PNP ACPI] %s: no namespace data for ENUM_CHILDREN\n", p->instance);
        return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    bool short_buffer = out < bytes;
    buffer[0] = ACPI_ENUM_OUTPUT_SIGNATURE;
    buffer[1] = short_buffer ? bytes : count;
    irp->IoStatus.Information = short_buffer ? header : bytes;
    kprintf("[PNP ACPI] %s: ENUM_CHILDREN flags=0x%x entries=%u bytes=%u capacity=%u\n",
            p->instance, flags, count, bytes, out);
    return short_buffer ? NT_STATUS_BUFFER_OVERFLOW : NT_STATUS_SUCCESS;
}

/* The PDOs' dispatch routine (every major function) */
static NT_API NT_STATUS pdo_dispatch(NT_DEVICE_OBJECT *dev, NT_IRP *irp)
{
    NtPdo *p = pdo_of(dev);
    NT_IO_STACK_LOCATION *sl = NtIrpCurrentStack(irp);
    NT_STATUS st;
    switch (sl->MajorFunction) {
    case NT_IRP_MJ_PNP:            st = pdo_pnp(p, irp, sl); break;
    case NT_IRP_MJ_POWER:          st = pdo_power(p, sl); break;
    case NT_IRP_MJ_SYSTEM_CONTROL: st = irp->IoStatus.Status; break;
    case NT_IRP_MJ_DEVICE_CONTROL: st = pdo_device_control(p, irp, sl); break;
    default:                       st = NT_STATUS_INVALID_DEVICE_REQUEST; break;
    }
    irp->IoStatus.Status = st;
    nt_IofCompleteRequest(irp, 0);
    return st;
}

static NtPdo *pdo_new(UINT32 node, const PciDevice *pci, const char *instance)
{
    if (g_npdo >= MAX_PDOS) return NULL;
    if (!g_pci.Type) {
        g_pci.Type = 4;
        g_pci.Size = (short)sizeof(g_pci);
        for (int i = 0; i <= NT_IRP_MJ_MAXIMUM_FUNCTION; i++) g_pci.MajorFunction[i] = pdo_dispatch;
    }
    char name[48];
    ksnprintf(name, sizeof(name), "\\Device\\NTPNP_PCI%04u", (unsigned)g_npdo + 1);
    NT_WCHAR w[48];
    size_t n = strlen(name);
    for (size_t i = 0; i <= n; i++) w[i] = (UINT8)name[i];
    NT_UNICODE_STRING u = { (unsigned short)(2 * n), (unsigned short)(2 * n + 2), w };
    NT_DEVICE_OBJECT *d;
    if (!NT_SUCCESS(nt_IoCreateDevice(&g_pci, sizeof(NtPdo), &u, NT_FILE_DEVICE_UNKNOWN, 0, 0, &d))) return NULL;
    d->Flags = (d->Flags & ~NT_DO_DEVICE_INITIALIZING) | NT_DO_BUS_ENUMERATED_DEVICE | NT_DO_POWER_PAGABLE;
    NtPdo *p = d->DeviceExtension;
    p->pdo = d;
    p->node = node;
    p->pci = *pci;
    strncpy(p->instance, instance, sizeof(p->instance) - 1);
    strcpy(p->devname, name);
    if (!build_resources(p)) return NULL;
    g_pdo[g_npdo++] = p;
    return p;
}

static NtPdo *pdo_by_node(UINT32 node)
{
    for (int i = 0; i < g_npdo; i++) if (g_pdo[i]->node == node) return g_pdo[i];
    return NULL;
}

/* A record for USB device @node's PDO (usbd.c's) */
static NtPdo *usb_record(UINT32 node, const char *instance)
{
    NT_DEVICE_OBJECT *d = NtUsbPdo(node);
    if (!d || g_npdo >= MAX_PDOS) return NULL;
    NtPdo *p = kzalloc(sizeof(*p));
    if (!p) return NULL;
    p->pdo = d;
    p->node = node;
    p->usb = true;
    strncpy(p->instance, instance, sizeof(p->instance) - 1);
    NtIoDeviceName(d, p->devname, sizeof(p->devname));
    g_pdo[g_npdo++] = p;
    return p;
}

/* A PDO for root-enumerated device @node: the PnP manager's own, as for a
 * PCI function, with no resources */
static NtPdo *root_new(UINT32 node, const char *instance)
{
    static PciDevice none;
    if (g_npdo >= MAX_PDOS) return NULL;
    if (!g_pci.Type) {
        g_pci.Type = 4;
        g_pci.Size = (short)sizeof(g_pci);
        for (int i = 0; i <= NT_IRP_MJ_MAXIMUM_FUNCTION; i++) g_pci.MajorFunction[i] = pdo_dispatch;
    }
    static unsigned seq;
    char name[48];
    ksnprintf(name, sizeof(name), "\\Device\\NTPNP_ROOT%04u", ++seq);
    NT_WCHAR w[48];
    size_t n = strlen(name);
    for (size_t i = 0; i <= n; i++) w[i] = (UINT8)name[i];
    NT_UNICODE_STRING u = { (unsigned short)(2 * n), (unsigned short)(2 * n + 2), w };
    NT_DEVICE_OBJECT *d;
    if (!NT_SUCCESS(nt_IoCreateDevice(&g_pci, sizeof(NtPdo), &u, NT_FILE_DEVICE_UNKNOWN, 0, 0, &d))) return NULL;
    d->Flags = (d->Flags & ~NT_DO_DEVICE_INITIALIZING) | NT_DO_BUS_ENUMERATED_DEVICE | NT_DO_POWER_PAGABLE;
    NtPdo *p = d->DeviceExtension;
    memset(p, 0, sizeof(*p));
    p->pdo = d;
    p->node = node;
    p->pci = none;
    p->root = true;
    strncpy(p->instance, instance, sizeof(p->instance) - 1);
    strcpy(p->devname, name);
    g_pdo[g_npdo++] = p;
    return p;
}

/* ---- PnP requests to a device's stack ---- */

/* Send IRP_MJ_PNP @minor (@a1, @a2 its parameters) to the top of @pdo's
 * stack and wait for it: its status, *@info its Information */
static NT_STATUS send_pnp(NT_DEVICE_OBJECT *pdo, UINT8 minor, void *a1, void *a2, NT_ULONG_PTR *info)
{
    NT_DEVICE_OBJECT *top = nt_IoGetAttachedDevice(pdo);
    int n = top->StackSize > 0 ? top->StackSize : 1;
    NT_IRP *irp = kzalloc(sizeof(NT_IRP) + (size_t)n * sizeof(NT_IO_STACK_LOCATION));
    if (!irp) return NT_STATUS_INSUFFICIENT_RESOURCES;
    NT_KEVENT done;
    NT_IO_STATUS_BLOCK iosb = { { 0 }, 0 };
    nt_KeInitializeEvent(&done, NT_NotificationEvent, 0);
    irp->Type = 6;
    irp->Size = (unsigned short)(sizeof(NT_IRP) + (size_t)n * sizeof(NT_IO_STACK_LOCATION));
    irp->StackCount = (char)n;
    irp->CurrentLocation = (char)(n + 1);
    irp->Tail.Overlay.CurrentStackLocation = (NT_IO_STACK_LOCATION *)(irp + 1) + n;
    irp->RequestorMode = 0;                                  /* KernelMode */
    irp->UserIosb = &iosb;
    irp->UserEvent = &done;
    irp->IoStatus.Status = NT_STATUS_NOT_SUPPORTED;         /* (what a PnP IRP starts as) */
    irp->ThreadListEntry.Flink = irp->ThreadListEntry.Blink = &irp->ThreadListEntry;
    NT_IO_STACK_LOCATION *sl = NtIrpNextStack(irp);
    sl->MajorFunction = NT_IRP_MJ_PNP;
    sl->MinorFunction = minor;
    sl->Parameters.Others.Argument1 = a1;
    sl->Parameters.Others.Argument2 = a2;
    NT_STATUS st = nt_IofCallDriver(top, irp);
    if (st != NT_STATUS_PENDING && !nt_KeReadStateEvent(&done)) {
        kprintf("[PNP] IRP_MJ_PNP 0x%02x: dispatch returned 0x%08x without completing its IRP\n", minor, (UINT32)st);
        return st;                                           /* (the driver may still hold it) */
    }
    nt_KeWaitForSingleObject(&done, 0, 0, 0, NULL);
    if (info) *info = iosb.Information;
    kfree(irp);
    return iosb.Status;
}

/* A device SET_POWER request is sent through the whole stack.  Waiting for
 * completion here keeps the suspend sequence transactional: callers can
 * restore already-transitioned stacks if one driver refuses the request. */
static NT_STATUS send_device_power(NT_DEVICE_OBJECT *pdo, UINT32 state)
{
    NT_DEVICE_OBJECT *top = nt_IoGetAttachedDevice(pdo);
    int n = top->StackSize > 0 ? top->StackSize : 1;
    NT_IRP *irp = kzalloc(sizeof(NT_IRP) + (size_t)n * sizeof(NT_IO_STACK_LOCATION));
    if (!irp) return NT_STATUS_INSUFFICIENT_RESOURCES;
    NT_KEVENT done;
    NT_IO_STATUS_BLOCK iosb = { { 0 }, 0 };
    nt_KeInitializeEvent(&done, NT_NotificationEvent, 0);
    irp->Type = 6;
    irp->Size = (unsigned short)(sizeof(NT_IRP) + (size_t)n * sizeof(NT_IO_STACK_LOCATION));
    irp->StackCount = (char)n;
    irp->CurrentLocation = (char)(n + 1);
    irp->Tail.Overlay.CurrentStackLocation = (NT_IO_STACK_LOCATION *)(irp + 1) + n;
    irp->RequestorMode = 0;
    irp->UserIosb = &iosb;
    irp->UserEvent = &done;
    irp->IoStatus.Status = NT_STATUS_NOT_SUPPORTED;
    irp->ThreadListEntry.Flink = irp->ThreadListEntry.Blink = &irp->ThreadListEntry;
    NT_IO_STACK_LOCATION *sl = NtIrpNextStack(irp);
    sl->MajorFunction = NT_IRP_MJ_POWER;
    sl->MinorFunction = 0x02;                         /* IRP_MN_SET_POWER */
    sl->Parameters.Others.Argument1 = NULL;
    sl->Parameters.Others.Argument2 = (void *)(UINT64)1; /* DevicePowerState */
    sl->Parameters.Others.Argument3 = (void *)(UINT64)state;
    sl->Parameters.Others.Argument4 = NULL;
    NT_STATUS st = nt_IofCallDriver(top, irp);
    if (st != NT_STATUS_PENDING && !nt_KeReadStateEvent(&done)) {
        kprintf("[PNP] power IRP returned 0x%08x without completion\n", (UINT32)st);
        return st;
    }
    nt_KeWaitForSingleObject(&done, 0, 0, 0, NULL);
    st = iosb.Status;
    kfree(irp);
    return st;
}

/* D3 before sleep (children before parents); D0 on wake (parents first).
 * If a stack rejects suspend, every stack already moved is brought back. */
bool NtPnpSetDevicePowerState(UINT32 state)
{
    if (state != 1 && state != 4) return false;         /* D0 or D3 */
    pnp_lock();
    NtPdo *devices[MAX_PDOS];
    int count = 0;
    IrqState s = spin_lock_irqsave(&g_lock);
    for (int i = 0; i < g_npdo; i++)
        if (g_pdo[i]->started) devices[count++] = g_pdo[i];
    spin_unlock_irqrestore(&g_lock, s);

    bool ok = true;
    int moved = 0;
    for (int k = 0; k < count; k++) {
        int i = state == 4 ? count - 1 - k : k;
        NT_STATUS st = send_device_power(devices[i]->pdo, state);
        if (!NT_SUCCESS(st)) {
            kprintf("[PNP] %s: D%u transition failed (0x%08x)\n",
                    devices[i]->instance, state - 1, (UINT32)st);
            ok = false;
            break;
        }
        moved++;
    }
    if (!ok && state == 4) {
        for (int k = 0; k < moved; k++) {
            int i = count - moved + k;
            send_device_power(devices[i]->pdo, 1);
        }
    }
    pnp_unlock();
    return ok;
}

/* ---- starting and stopping a device ---- */

static void ascii_guid(const NT_GUID *g, char *out)
{
    ksnprintf(out, 40, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g->Data1, g->Data2, g->Data3, g->Data4[0],
              g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

/* ---- message-signalled interrupts ---- */

/* The offset of PCI capability @id in @d's configuration space, 0 if none */
static UINT8 pci_cap(const PciDevice *d, UINT8 id)
{
    if (!(PciRead16(d->bus, d->dev, d->func, 0x06) & 0x10)) return 0;       /* (no capability list) */
    UINT8 off = (UINT8)(PciRead32(d->bus, d->dev, d->func, 0x34) & 0xFC);
    for (int i = 0; off && i < 48; i++) {
        UINT32 hdr = PciRead32(d->bus, d->dev, d->func, off);
        if ((UINT8)hdr == id) return off;
        off = (UINT8)((hdr >> 8) & 0xFC);
    }
    return 0;
}

#define MSI_KEY "\\Device Parameters\\Interrupt Management\\MessageSignaledInterruptProperties"

/* As Windows does: a device gets message-signalled interrupts when it has an MSI or MSI-X
 * capability and its driver's INF opted in (HKR, "Interrupt Management\MessageSignaledInterruptProperties",
 * MSISupported, 0x00010001, 1; MessageNumberLimit, if there, caps the count).  MSI-X is
 * preferred; the count is a power of two (at most 16) of the vectors NtIntrMsiAlloc has.
 * Sets the descriptor in p's lists either way. */
static void msi_prepare(NtPdo *p)
{
    resolve_line_interrupt(p);
    const PciDevice *d = &p->pci;
    char key[240];
    UINT32 on = 0, limit = 16;
    ksnprintf(key, sizeof(key), ENUM_KEY "\\%s" MSI_KEY, p->instance);
    if (p->line_only || !um_registry_get_dword(key, "MSISupported", &on) || on != 1) { set_interrupt(p, false); return; }
    if (um_registry_get_dword(key, "MessageNumberLimit", &limit) && limit > 16) limit = 16;
    UINT8 x = pci_cap(d, 0x11), m = x ? 0 : pci_cap(d, 0x05);
    UINT32 n = 0;
    if (x) n = (PciRead16(d->bus, d->dev, d->func, (UINT8)(x + 2)) & 0x7FF) + 1u;
    else if (m) n = 1u << ((PciRead16(d->bus, d->dev, d->func, (UINT8)(m + 2)) >> 1) & 7);
    if (n > limit) n = limit;
    while (n & (n - 1)) n &= n - 1;                      /* (down to a power of two) */
    UINT8 first = 0;
    for (; n && !(first = NtIntrMsiAlloc(n)); n >>= 1) { }
    if (!first) { set_interrupt(p, false); return; }
    p->msi_kind = x ? 0x11 : 5;
    p->msi_cap = x ? x : m;
    p->msi_first = first;
    p->msi_n = (UINT8)n;
    set_interrupt(p, true);
    kprintf("[PNP] %s: %s, %u message(s) from vector 0x%x at IRQL %u\n", p->instance, x ? "MSI-X" : "MSI", n, first,
            first >> 4);
}

/* Give the vectors back (the device stopped) and fall back to the line */
static void msi_release(NtPdo *p)
{
    if (!p->msi_n) return;
    if (p->msi_on) NtPnpMsiEnable(p->pdo, false);
    NtIntrMsiFree(p->msi_first, p->msi_n);
    p->msi_n = 0;
    set_interrupt(p, false);
}

void NtPnpLineOnly(NT_DEVICE_OBJECT *pdo)
{
    NtPdo *p = pdo_of(pdo);
    if (p) p->line_only = true;
}

bool NtPnpMessagesOf(NT_DEVICE_OBJECT *pdo, UINT8 *first, UINT32 *count, UINT8 *irql)
{
    NtPdo *p = pdo_of(pdo);
    if (!p || !p->msi_n) return false;
    *first = p->msi_first;
    *count = p->msi_n;
    *irql = (UINT8)(p->msi_first >> 4);
    return true;
}

/* Program the function's MSI or MSI-X capability with the block's messages and turn it on
 * (when the device starts, as Windows' PCI driver does when it assigns the resources; a
 * KMDF driver connects each message as a fully specified vector and never asks), or turn it off */
void NtPnpMsiEnable(NT_DEVICE_OBJECT *pdo, bool on)
{
    NtPdo *p = pdo_of(pdo);
    if (!p || !p->msi_n || on == p->msi_on) return;
    const PciDevice *d = &p->pci;
    UINT8 cap = p->msi_cap, ctl_off = (UINT8)(cap + 2);
    UINT16 ctl = PciRead16(d->bus, d->dev, d->func, ctl_off), cmd = PciRead16(d->bus, d->dev, d->func, 0x04);
    UINT64 addr;
    UINT32 data;
    if (!on) {
        PciWrite16(d->bus, d->dev, d->func, ctl_off, (UINT16)(ctl & ~(p->msi_kind == 0x11 ? 0x8000u : 1u)));
        if (p->vector) PciWrite16(d->bus, d->dev, d->func, 0x04, (UINT16)(cmd & ~(1u << 10)));   /* (its line on again) */
        p->msi_on = false;
        return;
    }
    IoApicMsiMessage(p->msi_first, &addr, &data);
    if (p->msi_kind == 0x11) {
        UINT32 tab = PciRead32(d->bus, d->dev, d->func, (UINT8)(cap + 4));
        if (!p->msix_tab) {
            UINT64 bar = PciBarAddress(d, tab & 7);
            p->msix_tab = bar ? (volatile UINT32 *)PciMapPhysical(bar + (tab & ~7u), 16u * 16) : NULL;
        }
        if (!p->msix_tab) return;
        for (unsigned i = 0; i < p->msi_n; i++) {
            volatile UINT32 *e = p->msix_tab + 4 * i;
            e[3] = 1;                                           /* (masked while it changes) */
            e[0] = (UINT32)addr;
            e[1] = (UINT32)(addr >> 32);
            e[2] = data + i;
            e[3] = 0;
        }
        ctl = (UINT16)((ctl | 0x8000u) & ~0x4000u);              /* enabled, function not masked */
    } else {
        bool is64 = ctl & 0x80;
        PciWrite32(d->bus, d->dev, d->func, (UINT8)(cap + 4), (UINT32)addr);
        if (is64) PciWrite32(d->bus, d->dev, d->func, (UINT8)(cap + 8), (UINT32)(addr >> 32));
        PciWrite16(d->bus, d->dev, d->func, (UINT8)(cap + (is64 ? 12 : 8)), (UINT16)data);
        if (ctl & 0x100) PciWrite32(d->bus, d->dev, d->func, (UINT8)(cap + (is64 ? 16 : 12)), 0);   /* (no vector masked) */
        unsigned log2 = 0;
        while ((1u << log2) < p->msi_n) log2++;
        ctl = (UINT16)((ctl & ~0x70u) | (log2 << 4) | 1u);
    }
    PciWrite16(d->bus, d->dev, d->func, 0x04, (UINT16)(cmd | (1u << 10)));      /* (no INTx while messages are on) */
    PciWrite16(d->bus, d->dev, d->func, ctl_off, ctl);
    p->msi_on = true;
}

static void log_resources(NtPdo *p)
{
    NT_CM_PARTIAL_RESOURCE_LIST *l = &p->xlat->List[0].PartialResourceList;
    for (unsigned i = 0; i < l->Count; i++) {
        NT_CM_PARTIAL_RESOURCE_DESCRIPTOR *r = &l->PartialDescriptors[i];
        if (r->Type == NT_CmResourceTypeMemory)
            kprintf("[PNP]   memory 0x%llx, %u bytes\n", (unsigned long long)r->u.Memory.Start, r->u.Memory.Length);
        else if (r->Type == NT_CmResourceTypePort)
            kprintf("[PNP]   I/O ports 0x%llx, %u\n", (unsigned long long)r->u.Port.Start, r->u.Port.Length);
        else if (r->Type == NT_CmResourceTypeInterrupt && (r->Flags & NT_CM_RESOURCE_INTERRUPT_MESSAGE))
            kprintf("[PNP]   interrupt: %u message(s) from vector 0x%x at IRQL %u\n",
                    p->raw->List[0].PartialResourceList.PartialDescriptors[i].u.MessageInterrupt.Raw.MessageCount,
                    r->u.MessageInterrupt.Translated.Vector, r->u.MessageInterrupt.Translated.Level);
        else if (r->Type == NT_CmResourceTypeInterrupt)
            kprintf("[PNP]   interrupt: GSI %u, vector 0x%x at IRQL %u\n",
                    p->raw->List[0].PartialResourceList.PartialDescriptors[i].u.Interrupt.Vector, r->u.Interrupt.Vector,
                    r->u.Interrupt.Level);
    }
}

/* The PCI function that is node @node */
static bool pci_of(UINT32 node, PciDevice *out)
{
    for (int i = 0; PciAt(i, out, NULL); i++)
        if (PnpPciNode(out->bus, out->dev, out->func) == node) return true;
    return false;
}

static void unload_if_idle(NtDriver *drv)
{
    if (!drv || drv->obj->DeviceObject) return;
    char service[64];
    strncpy(service, drv->service, sizeof(service) - 1);
    service[sizeof(service) - 1] = 0;
    if (drv->obj->DriverUnload) NtDrvUnload(service);
}

/* REG_MULTI_SZ value @name of key @key as ASCII into @out (ending in an
 * empty string), appended after the @at bytes already there: the new length */
static int multi_get(const char *key, const char *name, char *out, int at, int cap)
{
    NT_WCHAR w[128];
    UINT32 type = 0;
    int n = um_registry_get_value(key, name, &type, w, sizeof(w) - 4);
    if (n <= 0 || (type != 7 /* REG_MULTI_SZ */ && type != 1)) { out[at] = 0; return at; }
    w[n / 2] = w[n / 2 + 1] = 0;
    for (int i = 0; w[i] && at < cap - 2; i++) {             /* (each string, then its NUL) */
        for (; w[i] && at < cap - 2; i++) out[at++] = w[i] < 0x80 ? (char)w[i] : '?';
        out[at++] = 0;
    }
    out[at] = 0;
    return at;
}

/* The filter drivers of device @instance, lower (@upper false) or upper:
 * the device's own (its Enum key's LowerFilters/UpperFilters), then its
 * setup class's (Control\Class\{GUID}), as REG_MULTI_SZ in @out */
static void filters_of(const char *instance, bool upper, char *out, int cap)
{
    char key[200], guid[48];
    const char *name = upper ? "UpperFilters" : "LowerFilters";
    ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", instance);
    int at = multi_get(key, name, out, 0, cap);
    if (um_registry_get_sz(key, "ClassGUID", guid, sizeof(guid)) && guid[0]) {
        ksnprintf(key, sizeof(key), "Machine\\SYSTEM\\CurrentControlSet\\Control\\Class\\%s", guid);
        multi_get(key, name, out, at, cap);
    }
}

/* Load @service and call its AddDevice with @p's PDO (@function: the
 * function driver, which must attach a device of its own): 0, or the
 * problem code */
static UINT32 add_one(NtPdo *p, const char *service, bool function)
{
    NTSTATUS st;
    NtDriver *drv = NtDrvFind(service);
    if (!drv) {
        st = NtDrvLoad(service);
        drv = NtDrvFind(service);
        if (!drv) {
            kprintf("[PNP] %s: driver %s did not load (0x%08x)\n", p->instance, service, (UINT32)st);
            return st == ST_INVALID_IMAGE_HASH ? PROB_UNSIGNED_DRIVER : PROB_DRIVER_FAILED_LOAD;
        }
    }
    if (!drv->ext.AddDevice) {
        kprintf("[PNP] %s: driver %s has no AddDevice routine\n", p->instance, service);
        unload_if_idle(drv);
        return PROB_FAILED_ADD;
    }
    NT_DEVICE_OBJECT *before = nt_IoGetAttachedDevice(p->pdo);
    NtDriverTrace trace = NtDriverTraceBegin("pnp", service, "AddDevice");
    NtDriverTracePoint(trace, p->instance, 0);
    st = drv->ext.AddDevice(drv->obj, p->pdo);
    NtDriverTraceEnd(trace, (UINT32)st);
    NT_DEVICE_OBJECT *top = nt_IoGetAttachedDevice(p->pdo);
    if (!NT_SUCCESS(st) || (function && top == before)) {
        kprintf("[PNP] %s: %s's AddDevice failed (0x%08x)\n", p->instance, service, (UINT32)st);
        unload_if_idle(drv);
        return PROB_FAILED_ADD;
    }
    if (!function) kprintf("[PNP] %s: filter driver %s added\n", p->instance, service);
    for (NT_DEVICE_OBJECT *d = p->pdo->AttachedDevice; d; d = d->AttachedDevice)
        if (d->Flags & NT_DO_DEVICE_INITIALIZING) {
            kprintf("[PNP] %s: %s's AddDevice left DO_DEVICE_INITIALIZING set\n", p->instance, service);
            d->Flags &= ~NT_DO_DEVICE_INITIALIZING;
        }
    return 0;
}

/* The filter drivers on @p's stack: each one unloaded once it has no
 * device left */
static void filters_gone(NtPdo *p)
{
    for (const char *f = p->filters; *f; f += strlen(f) + 1) unload_if_idle(NtDrvFind(f));
    p->filters[0] = 0;
}

/* Build @p's stack: lower filters, @service's (unless "": a raw PDO, its
 * own function driver), upper filters, each AddDevice with the PDO; then
 * start it with @p's resources: 0, or the problem code */
static UINT32 start_stack(NtPdo *p, const char *service)
{
    NtDriver *drv = NULL;
    NTSTATUS st;
    UINT32 prob = 0;
    char lower[128], upper[128];
    p->filters[0] = 0;
    filters_of(p->instance, false, lower, sizeof(lower));
    filters_of(p->instance, true, upper, sizeof(upper));
    int nf = 0;
    for (int pass = 0; pass < 3 && !prob; pass++) {
        if (pass == 1) {
            if (service[0]) prob = add_one(p, service, true);
            if (!prob && service[0]) drv = NtDrvFind(service);
            continue;
        }
        for (const char *f = pass ? upper : lower; *f && !prob; f += strlen(f) + 1) {
            prob = add_one(p, f, false);
            if (!prob && nf + (int)strlen(f) + 2 < (int)sizeof(p->filters)) {
                strcpy(p->filters + nf, f);
                nf += (int)strlen(f) + 1;
                p->filters[nf] = 0;
            }
        }
    }
    if (prob) {                                         /* (the drivers added so far let their devices go) */
        if (p->pdo->AttachedDevice) {
            send_pnp(p->pdo, NT_IRP_MN_REMOVE_DEVICE, NULL, NULL, NULL);
            if (p->pdo->AttachedDevice) nt_IoDetachDevice(p->pdo);
        }
        unload_if_idle(drv);
        filters_gone(p);
        return prob;
    }

    NT_DEVICE_CAPABILITIES caps;
    memset(&caps, 0, sizeof(caps));
    caps.Size = sizeof(caps);
    caps.Version = 1;
    caps.Address = caps.UINumber = 0xFFFFFFFFu;
    send_pnp(p->pdo, NT_IRP_MN_QUERY_CAPABILITIES, &caps, NULL, NULL);

    if (p->xlat && !p->parent) msi_prepare(p);
    kprintf("[PNP] %s: starting %s%s\n", p->instance, service[0] ? service : "it raw",
            p->xlat ? " with its resources" : "");
    if (p->xlat) log_resources(p);
    NtDriverTrace trace = NtDriverTraceBegin("pnp", service[0] ? service : "raw", "StartDevice");
    NtDriverTracePoint(trace, p->instance, 0);
    st = send_pnp(p->pdo, NT_IRP_MN_START_DEVICE, p->raw, p->xlat, NULL);
    NtDriverTraceEnd(trace, (UINT32)st);
    if (!NT_SUCCESS(st)) {
        kprintf("[PNP] %s: IRP_MN_START_DEVICE failed (0x%08x)\n", p->instance, (UINT32)st);
        send_pnp(p->pdo, NT_IRP_MN_REMOVE_DEVICE, NULL, NULL, NULL);
        msi_release(p);
        if (p->pdo->AttachedDevice) nt_IoDetachDevice(p->pdo);
        unload_if_idle(drv);
        filters_gone(p);
        return PROB_FAILED_START;
    }
    p->started = true;
    return 0;
}

static void enumerate(NtPdo *bus);
static void child_start(NtPdo *c);

UINT32 NtPnpStart(UINT32 node)
{
    PnpNode *n = kmalloc(sizeof(PnpNode));
    if (!n) return PROB_FAILED_START;
    pnp_init();
    pnp_lock();
    UINT32 prob = 0;
    PciDevice pci;
    char key[200], service[64] = "";
    NtPdo *p = NULL;
    if (!PnpGet(node, n) || !(n->flags & PNP_PRESENT)) { prob = PROB_NO_DRIVER; goto out; }
    p = pdo_by_node(node);
    bool is_pci = !strncmp(n->instance, "PCI\\", 4), is_usb = !strncmp(n->instance, "USB\\", 4);
    bool is_root = !strncmp(n->instance, "ROOT\\", 5) && n->parent == PNP_ROOT;
    if (!p && !(is_pci && pci_of(node, &pci)) && !(is_usb && UsbFnByPnp(node, NULL)) && !is_root) {
        prob = PROB_NO_DRIVER;                               /* (no bus here offers it to Windows drivers) */
        goto out;
    }
    if (p && p->started) goto out;                           /* (already running) */
    if (is_pci && RecoveryBasicGraphics() && (p ? p->pci.class_code : pci.class_code) == 0x03) {
        kprintf("[PNP] %s: basic graphics selected; keeping the built-in display path\n", n->instance);
        goto out;
    }
    if (p && p->parent) {                                    /* (a child its driver was installed on since) */
        child_start(p);
        if (!p->started) prob = PROB_FAILED_START;
        kfree(n);
        pnp_unlock();
        return prob;
    }
    bool inbox = (n->flags & PNP_STARTED) && !p;             /* (a NovaOS driver has it) */
    if (inbox && !(is_pci && (n->flags & PNP_INBOX))) { prob = PROB_FAILED_START; goto out; }
    ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", n->instance);
    if (!um_registry_get_sz(key, "Service", service, sizeof(service)) || !service[0]) { prob = PROB_NO_DRIVER; goto out; }

    char cls[32] = "", friendly[96] = "";                    /* (as its install wrote them: Ports, "... (COM3)") */
    um_registry_get_sz(key, "Class", cls, sizeof(cls));
    um_registry_get_sz(key, "FriendlyName", friendly, sizeof(friendly));
    PnpSetNames(node, cls, friendly);

    /* NovaOS's own driver steps aside for the installed one, as Windows
     * replaces an inbox driver with a vendor's (once that one has loaded) */
    if (inbox) {
        if (!NtDrvFind(service)) NtDrvLoad(service);
        if (!NtDrvFind(service)) {
            kprintf("[PNP] %s: driver %s did not load\n", n->instance, service);
            prob = PROB_DRIVER_FAILED_LOAD;
            goto out;
        }
        if (!PciSetAside(&pci)) {
            kprintf("[PNP] %s: its NovaOS driver did not step aside for %s\n", n->instance, service);
            prob = PROB_FAILED_START;
            goto out;
        }
        n->flags &= ~(UINT32)PNP_STARTED;
    }
    /* (made after that: a service that did not load leaves the inbox driver's device as it was) */
    if (!p) p = is_pci ? pdo_new(node, &pci, n->instance) : is_root ? root_new(node, n->instance) : usb_record(node, n->instance);
    if (!p) { prob = PROB_FAILED_START; goto out; }
    prob = start_stack(p, service);
    if (prob) goto out;
    strncpy(p->service, service, sizeof(p->service) - 1);
    if (!p->usb && !p->root) PciClaim(&p->pci, p->service);
    PnpSetWindowsDriver(node, p->service);              /* (after PciClaim's PnpSetDriver) */
    kprintf("[PNP] %s: started (driver %s)\n", n->instance, service);
    enumerate(p);                                        /* (its children, if it is a bus) */
out:
    if (prob && prob != PROB_NO_DRIVER && !(n->flags & PNP_STARTED))   /* (not while a NovaOS driver runs it) */
        PnpSetProblem(node, prob);
    pnp_unlock();
    kfree(n);
    return prob;
}

static void ifaces_off(NtPdo *p);
static void child_remove(NtPdo *c, bool missing);

static NtPdo *child_of(NtPdo *bus)
{
    for (int i = 0; i < g_npdo; i++) if (g_pdo[i]->parent == bus) return g_pdo[i];
    return NULL;
}

/* How long the programs registered for a device's handle get to answer
 * DBT_DEVICEQUERYREMOVE (10 ms ticks): a program that does not answer
 * cannot hold a removal up for longer, and counts as agreeing */
#define QUERY_REMOVE_WAIT 1000

/* Query the started descendants before @p. */
static NT_STATUS query_remove_tree(NtPdo *p, NtPdo **asked, int *n)
{
    for (int i = 0; i < g_npdo; i++) {
        NtPdo *c = g_pdo[i];
        if (c->parent != p || !c->started) continue;
        NT_STATUS st = query_remove_tree(c, asked, n);
        if (!NT_SUCCESS(st)) return st;
    }
    /* (programs first, as Windows asks them before the drivers: a program
     * holding the device open may refuse; its stack then gets no IRP) */
    if (!PnpQueryRemove(p->node, QUERY_REMOVE_WAIT)) {
        PnpNotify(PNP_QUERY_REMOVE_FAILED, p->node);
        kprintf("[PNP] %s: removal vetoed by a program\n", p->instance);
        return NT_STATUS_UNSUCCESSFUL;
    }
    NT_STATUS st = send_pnp(p->pdo, NT_IRP_MN_QUERY_REMOVE_DEVICE, NULL, NULL, NULL);
    if (NT_SUCCESS(st)) {
        asked[(*n)++] = p;
    } else {
        asked[(*n)++] = p;                 /* (its stack gets the cancel too: an upper driver may have agreed) */
        kprintf("[PNP] %s: removal vetoed by its driver (0x%08x)\n", p->instance, (UINT32)st);
    }
    return st;
}

/* IRP_MN_QUERY_REMOVE_DEVICE to @p and its descendants; on a veto, cancel
 * the devices that agreed and tell their registrations the query failed. */
static NT_STATUS query_remove(NtPdo *p)
{
    NtPdo *asked[MAX_PDOS];
    int n = 0;
    NT_STATUS st = query_remove_tree(p, asked, &n);
    if (!NT_SUCCESS(st)) {
        for (int i = 0; i < n; i++) {
            PnpNotify(PNP_QUERY_REMOVE_FAILED, asked[i]->node);
            send_pnp(asked[i]->pdo, NT_IRP_MN_CANCEL_REMOVE_DEVICE, NULL, NULL, NULL);
        }
    } else {
        for (int i = 0; i < n; i++) PnpNotify(PNP_REMOVE_PENDING, asked[i]->node);
    }
    return st;
}

UINT32 NtPnpNodeForFile(NT_FILE_OBJECT *file)
{
    if (!file || !file->DeviceObject) return 0;
    pnp_init();
    pnp_lock();
    UINT32 node = 0;
    for (int i = 0; i < g_npdo && !node; i++) {
        NtPdo *p = g_pdo[i];
        for (NT_DEVICE_OBJECT *d = p->pdo; d; d = d->AttachedDevice)
            if (d == file->DeviceObject) { node = p->node; break; }
    }
    pnp_unlock();
    return node;
}

NTSTATUS NtPnpStop(UINT32 node)
{
    pnp_init();
    pnp_lock();
    NtPdo *p = pdo_by_node(node);
    if (!p || !p->started || p->parent) { pnp_unlock(); return ST_INVALID_DEVICE_STATE; }
    NT_STATUS st = query_remove(p);
    if (!NT_SUCCESS(st)) { pnp_unlock(); return st; }
    for (NtPdo *c; (c = child_of(p));) child_remove(c, false);
    NtDriver *drv = NtDrvFind(p->service);
    send_pnp(p->pdo, NT_IRP_MN_REMOVE_DEVICE, NULL, NULL, NULL);
    if (p->pdo->AttachedDevice) {
        kprintf("[PNP] %s: %s left its device attached after IRP_MN_REMOVE_DEVICE\n", p->instance, p->service);
        nt_IoDetachDevice(p->pdo);
    }
    ifaces_off(p);
    msi_release(p);
    p->started = false;
    if (!p->usb && !p->root) PciClaim(&p->pci, NULL);
    PnpSetProblem(node, PROB_DISABLED);
    kprintf("[PNP] %s: removed (driver %s)\n", p->instance, p->service);
    p->service[0] = 0;
    unload_if_idle(drv);
    filters_gone(p);
    pnp_unlock();
    return STATUS_SUCCESS;
}

/* Remove the installed binding for the next boot. Keep a live stack in
 * place so the current display and input devices can finish the session. */
NTSTATUS NtPnpUnbindDriver(UINT32 node)
{
    PnpNode n;
    char key[200], driver[80], software[160], inf[80];
    static const char *const values[] = { "Service", "Driver", "UpperFilters", "LowerFilters" };
    pnp_init();
    pnp_lock();
    NTSTATUS st = NT_STATUS_OBJECT_NAME_NOT_FOUND;
    if (node > PNP_ROOT && PnpGet(node, &n) && (n.flags & PNP_PRESENT)) {
        ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", n.instance);
        if (um_registry_get_sz(key, "Driver", driver, sizeof(driver)) && driver[0]) {
            ksnprintf(software, sizeof(software), "Machine\\SYSTEM\\CurrentControlSet\\Control\\Class\\%s", driver);
            if (um_registry_get_sz(software, "InfPath", inf, sizeof(inf)) && inf[0] &&
                um_registry_delete_values(key, values, sizeof(values) / sizeof(*values))) {
                kprintf("[PNP] %s: driver binding (%s) removed for the next boot\n", n.instance, inf);
                st = STATUS_SUCCESS;
            }
        }
    }
    pnp_unlock();
    return st;
}

/* ---- USB arrivals and removals (on the PnP thread, after NtPnpBoot) ---- */

enum { WORK_USB_ARRIVED, WORK_SURPRISE, WORK_ROOT_REPORTED };
/* (refs: the queue's, and the usb thread's while it waits for a
 * removal; the last one frees it) */
typedef struct PnpWork {
    struct PnpWork *next;
    int what;
    UINT32 node;
    int refs;
    bool done;
} PnpWork;

static PnpWork *g_usb_work_head, *g_usb_work_tail;

static void work_put(PnpWork *k)
{
    if (!__atomic_sub_fetch(&k->refs, 1, __ATOMIC_ACQ_REL)) kfree(k);
}

/* USB device @p is gone: its children, then its own stack get
 * IRP_MN_SURPRISE_REMOVAL and IRP_MN_REMOVE_DEVICE; its record goes (it
 * comes back with a new PDO) */
static void usb_remove(NtPdo *p)
{
    kprintf("[PNP] %s: the device is gone (surprise removal)\n", p->instance);
    for (NtPdo *c; (c = child_of(p));) child_remove(c, true);
    NtDriver *drv = p->started ? NtDrvFind(p->service) : NULL;
    if (p->started) {
        send_pnp(p->pdo, NT_IRP_MN_SURPRISE_REMOVAL, NULL, NULL, NULL);
        ifaces_off(p);
        send_pnp(p->pdo, NT_IRP_MN_REMOVE_DEVICE, NULL, NULL, NULL);
        if (p->pdo->AttachedDevice) nt_IoDetachDevice(p->pdo);
        kprintf("[PNP] %s: removed (driver %s)\n", p->instance, p->service);
    }
    IrqState s = spin_lock_irqsave(&g_lock);
    for (int i = 0; i < g_npdo; i++)
        if (g_pdo[i] == p) {
            memmove(&g_pdo[i], &g_pdo[i + 1], (size_t)(g_npdo - i - 1) * sizeof(g_pdo[0]));
            g_npdo--;
            break;
        }
    spin_unlock_irqrestore(&g_lock, s);
    for (NtIface *f = p->ifaces, *next; f; f = next) { next = f->next; kfree(f); }
    unload_if_idle(drv);
    filters_gone(p);
    kfree(p);
}

/* A USB HID device no NovaOS driver took and nothing was installed on
 * (a vendor-defined one): NovaOS's own HID minidriver (hidusb.c) as its
 * driver, written in its Enum key @key as Windows' input.inf installs
 * hidusb.sys on USB\Class_03 */
static bool inbox_hid(const PnpNode *n, const char *key)
{
    bool hid = false;
    for (const char *c = n->compat; *c && !hid; c += strlen(c) + 1) hid = !strcmp(c, "USB\\Class_03");
    if (!hid) return false;
    um_registry_set_sz(key, "Service", "HidUsb");
    um_registry_set_sz(key, "Class", "HIDClass");
    um_registry_set_sz(key, "ClassGUID", "{745a17a0-74d3-11d0-b6fe-00a0c90f57da}");
    return true;
}

/* A HID collection nothing was installed on: the class driver Windows'
 * keyboard.inf or msmouse.inf would install, NovaOS's own (kbdhid.c):
 * kbdhid on a keyboard, and on the consumer and system control
 * collections (media and power keys, which Windows reads in win32k),
 * mouhid on a mouse or another pointer, hiddigi on a touch screen, a pen,
 * a precision touchpad's finger collection and a digitizer's
 * configuration collection (Windows' input.inf leaves those raw for
 * win32k to read; they stay in the HIDClass class, as there), gamehid on
 * a game pad or a joystick (raw on Windows too, for DirectInput to read
 * through hid.dll; NovaOS's DirectInput, winmm and XInput read the
 * controller slots gamehid feeds).  Its
 * Service, Class and ClassGUID go in its Enum key @key, its class in @n. */
static bool inbox_input(PnpNode *n, const char *key)
{
    const char *service = NULL, *cls = "HIDClass", *guid = "{745a17a0-74d3-11d0-b6fe-00a0c90f57da}";
    for (const char *c = n->hwids; *c && !service; c += strlen(c) + 1) {   /* (hidclass lists them as hardware IDs) */
        if (!strcmp(c, "HID_DEVICE_SYSTEM_GAME")) {
            service = "gamehid";
        } else if (!strcmp(c, "HID_DEVICE_SYSTEM_KEYBOARD")) {
            service = "kbdhid", cls = "Keyboard", guid = "{4d36e96b-e325-11ce-bfc1-08002be10318}";
        } else if (!strcmp(c, "HID_DEVICE_SYSTEM_MOUSE") || !strcmp(c, "HID_DEVICE_UP:0001_U:0001")) {
            service = "mouhid", cls = "Mouse", guid = "{4d36e96f-e325-11ce-bfc1-08002be10318}";
        } else if (!strcmp(c, "HID_DEVICE_UP:000C_U:0001") || !strcmp(c, "HID_DEVICE_UP:0001_U:0080")) {
            service = "kbdhid";
        } else if (!strcmp(c, "HID_DEVICE_UP:000D_U:0002") || !strcmp(c, "HID_DEVICE_UP:000D_U:0004") ||
                   !strcmp(c, "HID_DEVICE_UP:000D_U:0005") || !strcmp(c, "HID_DEVICE_UP:000D_U:000E")) {
            service = "hiddigi";
        }
    }
    if (!service) return false;
    um_registry_set_sz(key, "Service", service);
    um_registry_set_sz(key, "Class", cls);
    um_registry_set_sz(key, "ClassGUID", guid);
    strcpy(n->cls, cls);
    return true;
}

/* The class drivers above: NovaOS's own drivers, which Device Manager and
 * pnputil show as such (an installed package does not replace them) */
static bool inbox_class_driver(const char *service)
{
    return !strcmp(service, "kbdhid") || !strcmp(service, "mouhid") || !strcmp(service, "hiddigi") ||
           !strcmp(service, "gamehid") || !strcmp(service, "HidBth");
}

/* A service NovaOS no longer runs these devices with: usbhid.c ran USB
 * keyboards and mice before kbdhid/mouhid did, and an Enum key written
 * then still names it */
static bool stale_service(const char *service)
{
    return !strcmp(service, "usbhid");
}

/* A USB camera (video interfaces) no NovaOS driver took and nothing was
 * installed on: NovaOS's own UVC driver (usbvideo.c), as Windows'
 * usbvideo.inf installs usbvideo.sys on USB\Class_0E */
static bool inbox_video(const PnpNode *n, const char *key)
{
    bool video = false;
    for (const char *c = n->compat; *c && !video; c += strlen(c) + 1) video = !strcmp(c, "USB\\Class_0E");
    if (!video) return false;
    um_registry_set_sz(key, "Service", "usbvideo");
    um_registry_set_sz(key, "Class", "Camera");
    um_registry_set_sz(key, "ClassGUID", "{ca3e7ab9-b4c3-4ae6-8251-579ef933890f}");
    return true;
}

/* A USB Bluetooth radio no NovaOS driver took and nothing was installed
 * on: NovaOS's own transport and host stack (bthusb.c, bthport.c), as
 * Windows' bth.inf installs bthusb.sys on USB\Class_E0&SubClass_01&Prot_01 */
static bool inbox_bluetooth(const PnpNode *n, const char *key)
{
    bool radio = false;
    for (const char *c = n->compat; *c && !radio; c += strlen(c) + 1) radio = !strcmp(c, "USB\\Class_E0&SubClass_01&Prot_01");
    if (!radio) return false;
    um_registry_set_sz(key, "Service", "BTHUSB");
    um_registry_set_sz(key, "Class", "Bluetooth");
    um_registry_set_sz(key, "ClassGUID", "{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}");
    return true;
}

static void run_usb_work(PnpWork *k)
{
    if (k->what == WORK_ROOT_REPORTED) {
        char key[200];
        PnpNode *n = kmalloc(sizeof(*n));
        if (n && PnpGet(k->node, n) && (n->flags & PNP_PRESENT)) {
            UINT32 config = 0;
            ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", n->instance);
            if (um_registry_get_dword(key, "ConfigFlags", &config) && (config & 1))
                PnpSetProblem(k->node, PROB_DISABLED);
            else NtPnpStart(k->node);
        }
        kfree(n);
    } else if (k->what == WORK_USB_ARRIVED) {
        char key[200], service[64];
        PnpNode *n = kmalloc(sizeof(PnpNode));
        if (n && PnpGet(k->node, n) && (n->flags & PNP_PRESENT) && !(n->flags & PNP_STARTED)) {
            ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", n->instance);
            UINT32 disabled = 0;
            if (um_registry_get_dword(key, "ConfigFlags", &disabled) && (disabled & 1)) PnpSetProblem(k->node, PROB_DISABLED);
            else if ((um_registry_get_sz(key, "Service", service, sizeof(service)) && service[0] && !stale_service(service)) ||
                     inbox_hid(n, key) || inbox_video(n, key) || inbox_bluetooth(n, key))
                NtPnpStart(k->node);
        }
        kfree(n);
    } else {
        pnp_lock();
        for (int i = 0; i < g_npdo; i++)
            if (g_pdo[i]->usb && g_pdo[i]->node == k->node) { usb_remove(g_pdo[i]); break; }
        pnp_unlock();
    }
    __atomic_store_n(&k->done, true, __ATOMIC_RELEASE);
    work_put(k);
}

/* Keep PnP off the driver work-item thread. A start can wait for driver
 * work with the PnP mutex held. USB work on that queue would wait for
 * the same mutex and keep the driver's completion from running. */
static bool defer(int what, UINT32 node, bool wait)
{
    if (!g_worker) return false;
    PnpWork *k = kzalloc(sizeof(*k));
    if (!k) return false;
    k->what = what;
    k->node = node;
    k->refs = wait ? 2 : 1;
    IrqState s = spin_lock_irqsave(&g_lock);
    if (g_usb_work_tail) g_usb_work_tail->next = k;
    else g_usb_work_head = k;
    g_usb_work_tail = k;
    spin_unlock_irqrestore(&g_lock, s);
    nt_KeSetEvent(&g_enum_event, 0, 0);
    if (!wait) return true;
    UINT64 end = sched_ticks() + 500;                       /* (5 s) */
    while (!__atomic_load_n(&k->done, __ATOMIC_ACQUIRE) && sched_ticks() < end)
        sched_sleep_until(NULL, sched_ticks() + 1);
    bool done = __atomic_load_n(&k->done, __ATOMIC_ACQUIRE);
    if (!done)
        kprintf("[PNP] node %u: its drivers are still coming down after 5 s\n", node);
    work_put(k);
    return done;
}

/* Set once NtPnpBoot ran: the registry is loaded and the PnP thread
 * is up.  A USB device enumerated before that is started by NtPnpBoot. */
static volatile bool g_booted;

void NtPnpUsbArrived(UINT32 node) { if (g_booted) defer(WORK_USB_ARRIVED, node, false); }
void NtPnpSurpriseRemoval(UINT32 node) { if (g_booted) defer(WORK_SURPRISE, node, true); }

/* ---- root-enumerated devices ---- */

UINT32 NtPnpRootAdd(const char *instance, const char *cls, const char *hwids, const char *compat, const char *desc)
{
    if (strncmp(instance, "ROOT\\", 5) || !strchr(instance + 5, '\\') || !hwids[0]) return 0;
    PnpNode *n = kzalloc(sizeof(PnpNode));
    if (!n) return 0;
    strncpy(n->instance, instance, sizeof(n->instance) - 1);
    memcpy(n->hwids, hwids, (size_t)(multi_len(hwids) < sizeof(n->hwids) - 1 ? multi_len(hwids) : sizeof(n->hwids) - 2));
    if (compat) memcpy(n->compat, compat, (size_t)(multi_len(compat) < sizeof(n->compat) - 1 ? multi_len(compat) : sizeof(n->compat) - 2));
    strncpy(n->desc, desc && desc[0] ? desc : instance, sizeof(n->desc) - 1);
    if (cls) strncpy(n->cls, cls, sizeof(n->cls) - 1);
    n->flags = PNP_PRESENT;
    UINT32 id = PnpAdd(PNP_ROOT, n);
    kfree(n);
    return id;
}

static bool same_root_id(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return false;
    }
    return *a == *b;
}

static UINT32 root_node_id(const char *instance, PnpNode *node)
{
    for (UINT32 i = PNP_ROOT + 1, high = PnpCount(); i <= high; i++)
        if (PnpGet(i, node) && (node->flags & PNP_PRESENT) && node->parent == PNP_ROOT &&
            same_root_id(node->instance, instance)) return i;
    return 0;
}

static void report_multi_value(const char *key, const char *name, const char *ascii)
{
    NT_WCHAR text[160];
    size_t chars = multi_len(ascii);
    for (size_t i = 0; i < chars; i++) text[i] = (UINT8)ascii[i];
    text[chars] = 0;
    um_registry_set_value(key, name, 7 /* REG_MULTI_SZ */, text, (UINT32)(chars + 1) * sizeof(*text));
}

static NT_STATUS report_root_key(const char *key, const char *service, const char *hwid)
{
    if (um_registry_key_exists(key)) {
        char owner[64];
        return um_registry_get_sz(key, "Service", owner, sizeof(owner)) && same_root_id(service, owner)
            ? NT_STATUS_SUCCESS : NT_STATUS_OBJECT_NAME_COLLISION;
    }
    if (!um_registry_create_key(key)) return NT_STATUS_INSUFFICIENT_RESOURCES;
    report_multi_value(key, "HardwareID", hwid);
    um_registry_set_sz(key, "Service", service);
    um_registry_set_dword(key, "DeviceReported", 1);
    char owner[64];
    if (um_registry_get_sz(key, "Service", owner, sizeof(owner)) && same_root_id(service, owner) &&
        um_registry_get_value(key, "HardwareID", NULL, NULL, 0) > 0) return NT_STATUS_SUCCESS;
    um_registry_delete_tree(key);
    return NT_STATUS_INSUFFICIENT_RESOURCES;
}

void NtPnpDriverRootReady(NtDriver *driver)
{
    if (g_booted && driver->root_report_node && !defer(WORK_ROOT_REPORTED, driver->root_report_node, false))
        kprintf("[PNP] %s: could not queue its reported root device\n", driver->service);
}

/* A legacy, resource-free device will be discovered by the root enumerator
 * and started through the reporting service's AddDevice. */
NT_API NTSTATUS nt_IoReportRootDevice(NT_DRIVER_OBJECT *object)
{
    if (!object || KeIrql() != PASSIVE_LEVEL) return NT_STATUS_INVALID_PARAMETER;
    NtDriver *driver = NtDrvByObject(object);
    if (!driver || !driver->service[0]) return NT_STATUS_INVALID_PARAMETER;
    char hwids[72] = "", instance[80], key[200];
    ksnprintf(hwids, sizeof(hwids), "ROOT\\%s", driver->service);
    ksnprintf(instance, sizeof(instance), "%s\\0000", hwids);
    ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", instance);
    PnpNode *found = kmalloc(sizeof(*found));
    if (!found) return NT_STATUS_INSUFFICIENT_RESOURCES;
    pnp_init();
    pnp_lock();
    bool existing = um_registry_key_exists(key);
    UINT32 node = 0;
    NT_STATUS status = report_root_key(key, driver->service, hwids);
    if (NT_SUCCESS(status)) {
        node = root_node_id(instance, found);
        if (!node) node = NtPnpRootAdd(instance, NULL, hwids, NULL, driver->service);
        if (!node && !existing) um_registry_delete_tree(key);
    }
    if (node) driver->root_report_node = node;
    pnp_unlock();
    kfree(found);
    if (!node) return NT_SUCCESS(status) ? NT_STATUS_INSUFFICIENT_RESOURCES : status;
    if (driver->started) NtPnpDriverRootReady(driver);
    return NT_STATUS_SUCCESS;
}

NT_API NTSTATUS nt_IoReportDetectedDevice(NT_DRIVER_OBJECT *object, INT32 bus_type, UINT32 bus_number,
                                         UINT32 slot, const NT_CM_RESOURCE_LIST *resources,
                                         const void *requirements, UINT8 assigned, NT_DEVICE_OBJECT **pdo)
{
    (void)assigned;
    if (!object || !pdo || KeIrql() != PASSIVE_LEVEL) return NT_STATUS_INVALID_PARAMETER;
    NtDriver *driver = NtDrvByObject(object);
    if (!driver || !driver->service[0]) return NT_STATUS_INVALID_PARAMETER;
    /* A legacy resource claim needs an arbiter. The root path can publish a
     * resource-free instance and start its own PDO without AddDevice. */
    if (requirements || (resources && resources->Count) || *pdo) return NT_STATUS_NOT_SUPPORTED;

    static const char *const buses[] = { "Internal", "Isa", "Eisa", "MicroChannel", "TurboChannel", "PCI" };
    const char *bus = bus_type >= 0 && (UINT32)bus_type < sizeof(buses) / sizeof(*buses) ? buses[bus_type] : NULL;
    char hardware[80] = "", compatible[160] = "", instance[80], key[200];
    ksnprintf(hardware, sizeof(hardware), "DETECTED\\%s", driver->service);
    if (bus) ksnprintf(compatible, sizeof(compatible), "DETECTED%s\\%s", bus, driver->service);
    size_t end = compatible[0] ? strlen(compatible) + 1 : 0;
    memcpy(compatible + end, hardware, strlen(hardware) + 2);

    PnpNode *found = kmalloc(sizeof(*found));
    if (!found) return NT_STATUS_INSUFFICIENT_RESOURCES;
    pnp_init();
    pnp_lock();
    NT_STATUS status = NT_STATUS_INSUFFICIENT_RESOURCES;
    for (unsigned index = 0; index < 10000; index++) {
        ksnprintf(instance, sizeof(instance), "ROOT\\%s\\%04u", driver->service, index);
        ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", instance);
        bool existing = um_registry_key_exists(key);
        if (existing) {
            UINT32 kind, number, saved_slot;
            if (!um_registry_get_dword(key, "LegacyBusType", &kind) || kind != (UINT32)bus_type ||
                !um_registry_get_dword(key, "LegacyBusNumber", &number) || number != bus_number ||
                !um_registry_get_dword(key, "LegacySlotNumber", &saved_slot) || saved_slot != slot) continue;
        }
        status = report_root_key(key, driver->service, hardware);
        if (!NT_SUCCESS(status)) break;
        if (!existing) {
            report_multi_value(key, "CompatibleIDs", compatible);
            um_registry_set_dword(key, "LegacyBusType", (UINT32)bus_type);
            um_registry_set_dword(key, "LegacyBusNumber", bus_number);
            um_registry_set_dword(key, "LegacySlotNumber", slot);
        }
        UINT32 node = root_node_id(instance, found);
        if (!node) node = NtPnpRootAdd(instance, NULL, hardware, compatible, driver->service);
        NtPdo *record = node ? pdo_by_node(node) : NULL;
        if (node && !record) record = root_new(node, instance);
        if (!record) {
            if (node && !existing) PnpDelete(node);
            if (!existing) um_registry_delete_tree(key);
            status = NT_STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        record->started = true;
        strncpy(record->service, driver->service, sizeof(record->service) - 1);
        PnpSetWindowsDriver(node, record->service);
        *pdo = record->pdo;
        break;
    }
    pnp_unlock();
    kfree(found);
    return status;
}

NTSTATUS NtPnpRootRemove(UINT32 node)
{
    PnpNode n;
    if (!PnpGet(node, &n) || strncmp(n.instance, "ROOT\\", 5) || n.parent != PNP_ROOT) return ST_INVALID_DEVICE_STATE;
    pnp_init();
    pnp_lock();
    NtPdo *p = pdo_by_node(node);
    if (p && p->started) {
        NT_STATUS st = query_remove(p);
        if (!NT_SUCCESS(st)) { pnp_unlock(); return st; }
        for (NtPdo *c; (c = child_of(p));) child_remove(c, false);
        NtDriver *drv = NtDrvFind(p->service);
        send_pnp(p->pdo, NT_IRP_MN_REMOVE_DEVICE, NULL, NULL, NULL);
        if (p->pdo->AttachedDevice) nt_IoDetachDevice(p->pdo);
        ifaces_off(p);
        p->started = false;
        kprintf("[PNP] %s: removed (driver %s)\n", p->instance, p->service);
        unload_if_idle(drv);
        filters_gone(p);
    }
    if (p) {
        IrqState s = spin_lock_irqsave(&g_lock);
        for (int i = 0; i < g_npdo; i++)
            if (g_pdo[i] == p) {
                memmove(&g_pdo[i], &g_pdo[i + 1], (size_t)(g_npdo - i - 1) * sizeof(g_pdo[0]));
                g_npdo--;
                break;
            }
        spin_unlock_irqrestore(&g_lock, s);
        for (NtIface *f = p->ifaces, *next; f; f = next) { next = f->next; kfree(f); }
        nt_IoDeleteDevice(p->pdo);                           /* (p is its extension: last) */
    }
    PnpDelete(node);
    kprintf("[PNP] %s: device removed\n", n.instance);
    pnp_unlock();
    return STATUS_SUCCESS;
}

/* The root-enumerated devices registered before (Enum\ROOT\<class>\<n>
 * with a HardwareID) come back */
static void root_boot(void)
{
    char key[200], cls[64], inst[64], instance[128], desc[96], setup[32];
    char *hw = kmalloc(160), *compat = kmalloc(160);
    NT_WCHAR w[64];
    PnpNode *present = kmalloc(sizeof(*present));
    for (UINT32 i = 0; hw && compat; i++) {
        int len = um_registry_enum_key(ENUM_KEY "\\ROOT", i, w, 63, NULL);
        if (len < 0) break;
        for (int k = 0; k <= len && k < 63; k++) cls[k] = k < len ? (char)w[k] : 0;
        for (UINT32 j = 0;; j++) {
            ksnprintf(key, sizeof(key), ENUM_KEY "\\ROOT\\%s", cls);
            len = um_registry_enum_key(key, j, w, 63, NULL);
            if (len < 0) break;
            for (int k = 0; k <= len && k < 63; k++) inst[k] = k < len ? (char)w[k] : 0;
            ksnprintf(instance, sizeof(instance), "ROOT\\%s\\%s", cls, inst);
            ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", instance);
            multi_get(key, "HardwareID", hw, 0, 160);
            multi_get(key, "CompatibleIDs", compat, 0, 160);
            if (!um_registry_get_sz(key, "DeviceDesc", desc, sizeof(desc))) desc[0] = 0;
            if (!um_registry_get_sz(key, "Class", setup, sizeof(setup))) setup[0] = 0;
            if (hw[0] && (!present || !root_node_id(instance, present))) NtPnpRootAdd(instance, setup, hw, compat, desc);
        }
    }
    kfree(hw);
    kfree(compat);
    kfree(present);
}

/* EFI may leave Interrupt Line unset or set to a legacy PIC IRQ before
 * AML evaluates _PRT for the I/O APIC. The bootstrap calls this before
 * interrupts are enabled, so the PnP worker starts these devices. */
static bool defer_until_pci_routed(UINT32 node, const char *instance)
{
    if (!g_worker || !AmlPciRoutingPending()) return false;
    PciDevice d;
    if (!pci_of(node, &d)) return false;
    UINT32 irq = PciRead32(d.bus, d.dev, d.func, 0x3C);
    UINT8 pin = (UINT8)(irq >> 8);
    if (pin < 1 || pin > 4) return false;

    IrqState s = spin_lock_irqsave(&g_lock);
    bool queued = g_nroute_wait < MAX_PDOS;
    if (queued) g_route_wait[g_nroute_wait++] = node;
    spin_unlock_irqrestore(&g_lock, s);
    if (!queued) return false;
    kprintf("[PNP] %s: waiting for ACPI PCI interrupt routing\n", instance);
    if (!AmlPciRoutingPending()) NtPnpPciRoutingReady();
    return true;
}

void NtPnpBoot(void)
{
    pnp_init();
    root_boot();
    UINT32 count = PnpCount();
    PnpNode *n = kmalloc(sizeof(PnpNode));
    if (!n) return;
    char key[200], service[64];
    g_booted = true;
    for (UINT32 id = 1; id <= count; id++) {
        if (!PnpGet(id, n) || !(n->flags & PNP_PRESENT) || ((n->flags & PNP_STARTED) && !(n->flags & PNP_INBOX))) continue;
        if (!strncmp(n->instance, "USB\\", 4)) {             /* (on the PnP thread, with later arrivals) */
            if (UsbFnByPnp(id, NULL)) defer(WORK_USB_ARRIVED, id, false);
            continue;
        }
        if (strncmp(n->instance, "PCI\\", 4) && (strncmp(n->instance, "ROOT\\", 5) || n->parent != PNP_ROOT)) continue;
        ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", n->instance);
        UINT32 disabled = 0;
        if (um_registry_get_dword(key, "ConfigFlags", &disabled) && (disabled & 1)) {   /* CONFIGFLAG_DISABLED */
            PnpSetProblem(id, PROB_DISABLED);
            continue;
        }
        /* (an inbox driver's own name, as plugplay recorded it, is not an installed service) */
        if (um_registry_get_sz(key, "Service", service, sizeof(service)) && service[0] &&
            !((n->flags & PNP_STARTED) && !strcmp(service, n->service)) &&
            (strncmp(n->instance, "PCI\\", 4) || !defer_until_pci_routed(id, n->instance)))
            NtPnpStart(id);
    }
    kfree(n);
}

/* ---- a bus driver's children ---- */

/* A wide string (a REG_MULTI_SZ list when @multi) as ASCII in @out */
static void from_wide(const NT_WCHAR *w, char *out, size_t cap, bool multi)
{
    size_t k = 0;
    for (size_t i = 0; w && k + 2 < cap; i++) {
        out[k++] = w[i] && w[i] < 0x80 ? (char)w[i] : w[i] ? '?' : 0;
        if (!w[i] && (!multi || !w[i + 1])) { k--; break; }
    }
    out[k] = 0;
    out[k + 1] = 0;
}

/* IRP_MN_QUERY_ID or QUERY_DEVICE_TEXT of type @type: the driver's
 * string (pool, freed with ExFreePool), or NULL */
static NT_WCHAR *query_string(NT_DEVICE_OBJECT *pdo, UINT8 minor, int type)
{
    NT_ULONG_PTR info = 0;
    NT_STATUS st = send_pnp(pdo, minor, (void *)(UINT64)type, (void *)(UINT64)0x409 /* (locale: en-US) */, &info);
    return NT_SUCCESS(st) ? (NT_WCHAR *)info : NULL;
}

static void query_into(NT_DEVICE_OBJECT *pdo, UINT8 minor, int type, char *out, size_t cap, bool multi)
{
    NT_WCHAR *w = query_string(pdo, minor, type);
    from_wide(w, out, cap, multi);
    if (w) nt_ExFreePool(w);
}

/* A record and a device node for @pdo, a child @bus reported */
static NtPdo *child_new(NtPdo *bus, NT_DEVICE_OBJECT *pdo)
{
    if (g_npdo >= MAX_PDOS) return NULL;
    NtPdo *c = kzalloc(sizeof(*c));
    PnpNode *n = kzalloc(sizeof(*n));
    char dev[128], inst[64];
    if (!c || !n) goto fail;
    c->pdo = pdo;
    c->parent = bus;
    pdo->Flags = (pdo->Flags & ~NT_DO_DEVICE_INITIALIZING) | NT_DO_BUS_ENUMERATED_DEVICE;
    NtIoNameDevice(pdo);                                     /* (a bus driver may leave it unnamed) */
    if (!NtIoDeviceName(pdo, c->devname, sizeof(c->devname)))
        kprintf("[PNP] %s: a child device object with no name\n", bus->instance);
    query_into(pdo, NT_IRP_MN_QUERY_ID, 0, dev, sizeof(dev) - 1, false);        /* BusQueryDeviceID */
    query_into(pdo, NT_IRP_MN_QUERY_ID, 1, n->hwids, sizeof(n->hwids), true);  /* BusQueryHardwareIDs */
    query_into(pdo, NT_IRP_MN_QUERY_ID, 2, n->compat, sizeof(n->compat), true);
    query_into(pdo, NT_IRP_MN_QUERY_ID, 3, inst, sizeof(inst) - 1, false);     /* BusQueryInstanceID */
    query_into(pdo, NT_IRP_MN_QUERY_DEVICE_TEXT, 0, n->desc, sizeof(n->desc) - 1, false);
    query_into(pdo, NT_IRP_MN_QUERY_DEVICE_TEXT, 1, n->location, sizeof(n->location) - 1, false);
    if (!dev[0]) {
        kprintf("[PNP] %s: a child with no device ID\n", bus->instance);
        goto fail;
    }
    NT_DEVICE_CAPABILITIES caps;
    memset(&caps, 0, sizeof(caps));
    caps.Size = sizeof(caps);
    caps.Version = 1;
    caps.Address = caps.UINumber = 0xFFFFFFFFu;
    send_pnp(pdo, NT_IRP_MN_QUERY_CAPABILITIES, &caps, NULL, NULL);
    c->caps = caps.Flags;
    c->address = caps.Address;
    /* An instance ID unique only on its bus gets the parent's node in
     * front, as Windows puts a prefix of the parent's there */
    if (caps.Flags & CAP_UNIQUE_ID) ksnprintf(c->instance, sizeof(c->instance), "%s\\%s", dev, inst);
    else ksnprintf(c->instance, sizeof(c->instance), "%s\\%u&%s", dev, (unsigned)bus->node, inst);
    strcpy(n->instance, c->instance);
    if (!n->hwids[0]) strncpy(n->hwids, dev, sizeof(n->hwids) - 2);
    if (!n->desc[0]) strncpy(n->desc, dev, sizeof(n->desc) - 1);
    if (!strncmp(dev, "BTHENUM\\{00001124-", 18)) {         /* (a Bluetooth device's HID service, as hidbth.inf files it) */
        char key[200], service[64] = "";
        ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", c->instance);
        if (!um_registry_get_sz(key, "Service", service, sizeof(service)) || !service[0]) {
            um_registry_set_sz(key, "Service", "HidBth");
            um_registry_set_sz(key, "Class", "HIDClass");
            um_registry_set_sz(key, "ClassGUID", "{745a17a0-74d3-11d0-b6fe-00a0c90f57da}");
        }
        strcpy(n->cls, "HIDClass");
    }
    if (!strncmp(dev, "HID\\", 4)) {                       /* (a HID collection, as input.inf files it) */
        char key[200], service[64] = "";
        strcpy(n->cls, "HIDClass");
        ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", c->instance);
        if (!um_registry_get_sz(key, "Service", service, sizeof(service)) || !service[0] || stale_service(service) ||
            inbox_class_driver(service))                     /* (a collection plugged in before: its key names our own driver) */
            inbox_input(n, key);                             /* (a keyboard, a mouse, a digitizer, a game pad) */
        else {                                               /* (an installed third-party driver: the class its INF gave) */
            char rcls[sizeof(n->cls)] = "";
            if (um_registry_get_sz(key, "Class", rcls, sizeof(rcls)) && rcls[0]) strncpy(n->cls, rcls, sizeof(n->cls) - 1);
        }
    }
    n->flags = PNP_PRESENT;
    c->node = PnpAdd(bus->node, n);
    if (!c->node) goto fail;
    g_pdo[g_npdo++] = c;
    kprintf("[PNP] %s: child %s (%s)\n", bus->instance, c->instance, c->devname);
    kfree(n);
    return c;
fail:
    kfree(c);
    kfree(n);
    return NULL;
}

/* Start child @c: with the function driver its Enum key names, else raw
 * when its bus allows that */
static void child_start(NtPdo *c)
{
    char key[200], service[64] = "";
    ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", c->instance);
    UINT32 flags = 0;
    if (um_registry_get_dword(key, "ConfigFlags", &flags) && (flags & 1)) { PnpSetProblem(c->node, PROB_DISABLED); return; }
    um_registry_get_sz(key, "Service", service, sizeof(service));
    if (stale_service(service)) service[0] = 0;
    char cls[32] = "", friendly[96] = "";
    um_registry_get_sz(key, "Class", cls, sizeof(cls));
    um_registry_get_sz(key, "FriendlyName", friendly, sizeof(friendly));
    PnpSetNames(c->node, cls, friendly);
    if (!service[0] && !(c->caps & CAP_RAW_DEVICE_OK)) { PnpSetProblem(c->node, PROB_NO_DRIVER); return; }
    /* Resource assignment, as Windows asks it before the start: what the
     * child needs and what its bus gave it.  A child of a software bus
     * asks for nothing; KMDF also takes the first question as the sign
     * that PnP knows the PDO, and only then registers its interfaces */
    NT_ULONG_PTR info = 0;
    if (NT_SUCCESS(send_pnp(c->pdo, NT_IRP_MN_QUERY_RESOURCE_REQUIREMENTS, NULL, NULL, &info)) && info)
        nt_ExFreePool((void *)info);
    info = 0;
    if (NT_SUCCESS(send_pnp(c->pdo, NT_IRP_MN_QUERY_RESOURCES, NULL, NULL, &info)) && info)
        nt_ExFreePool((void *)info);
    UINT32 prob = start_stack(c, service);
    if (prob) { PnpSetProblem(c->node, prob); return; }
    c->rawpdo = !service[0];
    strncpy(c->service, c->rawpdo ? c->parent->service : service, sizeof(c->service) - 1);
    if (c->rawpdo) PnpSetRawDriver(c->node, c->service);
    else if (inbox_class_driver(c->service)) PnpSetDriver(c->node, c->service);
    else PnpSetWindowsDriver(c->node, c->service);
    kprintf("[PNP] %s: started (%s %s)\n", c->instance, c->rawpdo ? "raw, bus driver" : "driver", c->service);
    enumerate(c);
}

/* Take child @c (and its own children) away: IRP_MN_SURPRISE_REMOVAL
 * first when its bus no longer reports it (@missing) and it ran, then
 * IRP_MN_REMOVE_DEVICE; its node stays as a phantom */
static void child_remove(NtPdo *c, bool missing)
{
    for (NtPdo *g; (g = child_of(c));) child_remove(g, missing);
    NtDriver *drv = c->started && !c->rawpdo ? NtDrvFind(c->service) : NULL;
    if (missing && c->started) send_pnp(c->pdo, NT_IRP_MN_SURPRISE_REMOVAL, NULL, NULL, NULL);
    ifaces_off(c);
    send_pnp(c->pdo, NT_IRP_MN_REMOVE_DEVICE, NULL, NULL, NULL);
    if (drv && c->pdo->AttachedDevice) nt_IoDetachDevice(c->pdo);
    PnpRemove(c->node);
    kprintf("[PNP] %s: removed\n", c->instance);
    IrqState s = spin_lock_irqsave(&g_lock);
    for (int i = 0; i < g_npdo; i++)
        if (g_pdo[i] == c) {
            memmove(&g_pdo[i], &g_pdo[i + 1], (size_t)(g_npdo - i - 1) * sizeof(g_pdo[0]));
            g_npdo--;
            break;
        }
    spin_unlock_irqrestore(&g_lock, s);
    for (NtIface *f = c->ifaces, *next; f; f = next) { next = f->next; kfree(f); }
    unload_if_idle(drv);
    filters_gone(c);
    kfree(c);
}

/* IRP_MN_QUERY_DEVICE_RELATIONS BusRelations to @bus's stack: new
 * children get nodes and start, missing ones are removed (pnp_lock held) */
static void enumerate(NtPdo *bus)
{
    if (!bus || !bus->started) return;
    NT_ULONG_PTR info = 0;
    NT_STATUS st = send_pnp(bus->pdo, NT_IRP_MN_QUERY_DEVICE_RELATIONS, (void *)0 /* BusRelations */, NULL, &info);
    if (st == NT_STATUS_NOT_SUPPORTED) return;               /* (not a bus: its children stay as they are) */
    NtRelations *r = NT_SUCCESS(st) ? (NtRelations *)info : NULL;
    if (!NT_SUCCESS(st)) kprintf("[PNP] %s: BusRelations failed (0x%08x)\n", bus->instance, (UINT32)st);
    for (int i = 0; i < g_npdo; i++) if (g_pdo[i]->parent == bus) g_pdo[i]->seen = false;
    NtPdo *fresh[16];
    int nfresh = 0;
    for (unsigned k = 0; r && k < r->Count; k++) {
        NtPdo *c = pdo_find(r->Objects[k]);
        if (c) { c->seen = true; continue; }
        c = child_new(bus, r->Objects[k]);
        if (c) {
            c->seen = true;
            if (nfresh < 16) fresh[nfresh++] = c;
        }
    }
    if (r) nt_ExFreePool(r);
    for (;;) {
        NtPdo *gone = NULL;
        for (int i = 0; i < g_npdo && !gone; i++) if (g_pdo[i]->parent == bus && !g_pdo[i]->seen) gone = g_pdo[i];
        if (!gone) break;
        child_remove(gone, true);
    }
    for (int i = 0; i < nfresh; i++) child_start(fresh[i]);
}

void NtPnpPciRoutingReady(void)
{
    if (g_worker) nt_KeSetEvent(&g_enum_event, 0, 0);
}

bool NtPnpBootDriversPending(void)
{
    IrqState s = spin_lock_irqsave(&g_lock);
    bool pending = g_nroute_wait != 0 || g_route_starting;
    spin_unlock_irqrestore(&g_lock, s);
    return pending;
}

static void start_routed_devices(void)
{
    if (AmlPciRoutingPending()) return;
    for (;;) {
        IrqState s = spin_lock_irqsave(&g_lock);
        UINT32 id = g_nroute_wait ? g_route_wait[--g_nroute_wait] : 0;
        g_route_starting = id != 0;
        spin_unlock_irqrestore(&g_lock, s);
        if (!id) break;
        PnpNode n;
        if (!PnpGet(id, &n) || !(n.flags & PNP_PRESENT)) continue;
        char key[200];
        ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", n.instance);
        UINT32 flags = 0;
        if (um_registry_get_dword(key, "ConfigFlags", &flags) && (flags & 1)) continue;
        kprintf("[PNP] %s: resuming deferred PCI start\n", n.instance);
        BootLogRequest();
        UINT32 problem = NtPnpStart(id);
        kprintf("[PNP] %s: deferred PCI start returned %u\n", n.instance, problem);
    }
}

/* The PnP thread serializes USB hotplug, deferred PCI starts and bus scans. */
static void enum_thread(void *arg)
{
    (void)arg;
    for (;;) {
        nt_KeWaitForSingleObject(&g_enum_event, 0, 0, 0, NULL);
        for (;;) {
            IrqState s = spin_lock_irqsave(&g_lock);
            PnpWork *k = g_usb_work_head;
            if (k) {
                g_usb_work_head = k->next;
                if (!g_usb_work_head) g_usb_work_tail = NULL;
            }
            spin_unlock_irqrestore(&g_lock, s);
            if (!k) break;
            run_usb_work(k);
        }
        start_routed_devices();
        for (;;) {
            NT_DEVICE_OBJECT *d = NULL;
            IrqState s = spin_lock_irqsave(&g_lock);
            for (int i = 0; i < 8 && !d; i++) if (g_enum_pending[i]) { d = g_enum_pending[i]; g_enum_pending[i] = NULL; }
            spin_unlock_irqrestore(&g_lock, s);
            if (!d) break;
            pnp_lock();
            enumerate(pdo_find(d));
            pnp_unlock();
        }
    }
}

static void pnp_init(void)
{
    if (g_ready) return;
    nt_KeInitializeMutex(&g_mutex, 0);
    nt_KeInitializeEvent(&g_enum_event, NT_SynchronizationEvent, 0);
    g_ready = true;
    g_worker = sched_create_thread_ex("nt-pnp", enum_thread, NULL, 9, 64 * 1024) != NULL;
    if (!g_worker)
        kprintf("[PNP] no thread for enumerating buses\n");
}

/* ---- device interfaces ---- */

int NtPnpInterfaces(UINT32 node, NT_GUID *out, int max)
{
    NtPdo *p = pdo_by_node(node);
    int k = 0;
    IrqState s = spin_lock_irqsave(&g_lock);
    for (NtIface *i = p ? p->ifaces : NULL; i && k < max; i = i->next)
        if (i->on) out[k++] = i->guid;
    spin_unlock_irqrestore(&g_lock, s);
    return k;
}

static NtIface *iface_by_link(const char *link, NtPdo **owner)
{
    for (int i = 0; i < g_npdo; i++)
        for (NtIface *f = g_pdo[i]->ifaces; f; f = f->next)
            if (!strcmp(f->link, link)) { *owner = g_pdo[i]; return f; }
    return NULL;
}

/* A UNICODE_STRING's ASCII, without the \??\ in front and a reference
 * string after the link's name */
static bool link_from(const NT_UNICODE_STRING *u, char *out, int cap)
{
    if (!u || !u->Buffer || u->Length / 2 >= (unsigned)cap) return false;
    int n = u->Length / 2, at = 0;
    for (int i = 0; i < n; i++) out[i] = u->Buffer[i] < 0x80 ? (char)u->Buffer[i] : '?';
    out[n] = 0;
    if (!strncmp(out, "\\??\\", 4) || !strncmp(out, "\\\\?\\", 4)) at = 4;
    memmove(out, out + at, (size_t)(n - at + 1));
    char *slash = strchr(out, '\\');
    if (slash) *slash = 0;
    return out[0] != 0;
}

static NT_STATUS link_set(NtPdo *p, NtIface *f, bool on)
{
    char a[220], b[48];
    ksnprintf(a, sizeof(a), "\\??\\%s", f->link);
    strcpy(b, p->devname);
    NT_WCHAR wa[220], wb[48];
    size_t na = strlen(a), nb = strlen(b);
    for (size_t i = 0; i <= na; i++) wa[i] = (UINT8)a[i];
    for (size_t i = 0; i <= nb; i++) wb[i] = (UINT8)b[i];
    NT_UNICODE_STRING ua = { (unsigned short)(2 * na), (unsigned short)(2 * na + 2), wa };
    NT_UNICODE_STRING ub = { (unsigned short)(2 * nb), (unsigned short)(2 * nb + 2), wb };
    return on ? nt_IoCreateSymbolicLink(&ua, &ub) : nt_IoDeleteSymbolicLink(&ua);
}

static void ifaces_off(NtPdo *p)
{
    for (NtIface *f = p->ifaces; f; f = f->next)
        if (f->on) {
            link_set(p, f, false);
            f->on = false;
        }
}

NT_API NT_STATUS nt_IoRegisterDeviceInterface(NT_DEVICE_OBJECT *pdo, const NT_GUID *guid, NT_UNICODE_STRING *ref,
                                              NT_UNICODE_STRING *out)
{
    NtPdo *p = pdo_of(pdo);
    if (!p || !guid || !out) return NT_STATUS_INVALID_DEVICE_REQUEST;
    char g[40], link[200];
    ascii_guid(guid, g);
    int k = 0;
    for (const char *c = p->instance; *c && k < 150; c++) link[k++] = *c == '\\' ? '#' : *c;
    link[k] = 0;
    ksnprintf(link + k, sizeof(link) - (size_t)k, "#%s", g);
    NtPdo *owner;
    if (!iface_by_link(link, &owner)) {
        NtIface *f = kzalloc(sizeof(*f));
        if (!f) return NT_STATUS_INSUFFICIENT_RESOURCES;
        f->guid = *guid;
        strcpy(f->link, link);
        IrqState s = spin_lock_irqsave(&g_lock);
        f->next = p->ifaces;
        p->ifaces = f;
        spin_unlock_irqrestore(&g_lock, s);
    }
    char full[260];
    int rl = ref && ref->Buffer ? ref->Length / 2 : 0;
    ksnprintf(full, sizeof(full), "\\??\\%s%s", link, rl ? "\\" : "");
    size_t n = strlen(full);
    NT_WCHAR *w = nt_ExAllocatePoolWithTag(1, 2 * (n + (size_t)rl + 1), 0x20706E50);
    if (!w) return NT_STATUS_INSUFFICIENT_RESOURCES;
    for (size_t i = 0; i < n; i++) w[i] = (UINT8)full[i];
    for (int i = 0; i < rl; i++) w[n + (size_t)i] = ref->Buffer[i];
    w[n + (size_t)rl] = 0;
    out->Buffer = w;
    out->Length = (unsigned short)(2 * (n + (size_t)rl));
    out->MaximumLength = (unsigned short)(out->Length + 2);
    return NT_STATUS_SUCCESS;
}

NT_API NT_STATUS nt_IoSetDeviceInterfaceState(NT_UNICODE_STRING *name, UINT8 enable)
{
    char link[220];
    NtPdo *p;
    NtIface *f = link_from(name, link, sizeof(link)) ? iface_by_link(link, &p) : NULL;
    if (!f) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    if (!!enable == f->on) return NT_STATUS_SUCCESS;
    NT_STATUS st = link_set(p, f, enable);
    if (NT_SUCCESS(st)) {
        f->on = enable;
        kprintf("[PNP] %s: interface %s %s\n", p->instance, strrchr(link, '#') + 1, enable ? "on" : "off");
    }
    return st;
}

/* ---- device properties ---- */

NT_API NT_STATUS nt_IoGetDeviceProperty(NT_DEVICE_OBJECT *pdo, int prop, UINT32 len, void *buf, UINT32 *result)
{
    NtPdo *p = pdo_of(pdo);
    PnpNode *n = p ? kmalloc(sizeof(PnpNode)) : NULL;
    if (!n || !PnpGet(p->node, n)) { kfree(n); return NT_STATUS_INVALID_DEVICE_REQUEST; }
    char key[200], tmp[160];
    ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", n->instance);
    const char *s = NULL;
    size_t slen = 0;
    UINT32 num = 0;
    bool is_num = false;
    switch (prop) {
    case 0: s = n->desc; break;                                  /* DevicePropertyDeviceDescription */
    case 1: s = n->hwids; slen = multi_len(n->hwids); break;     /* HardwareID */
    case 2: s = n->compat; slen = multi_len(n->compat); break;   /* CompatibleIDs */
    case 5: s = n->cls; break;                                   /* ClassName */
    case 6: if (um_registry_get_sz(key, "ClassGUID", tmp, sizeof(tmp))) s = tmp; break;
    case 7: if (um_registry_get_sz(key, "Driver", tmp, sizeof(tmp))) s = tmp; break;
    case 8: s = n->mfg; break;                                   /* Manufacturer */
    case 9: if (um_registry_get_sz(key, "FriendlyName", tmp, sizeof(tmp))) s = tmp; break;
    case 10: s = n->location; break;                             /* LocationInformation */
    case 11: s = p->devname; break;                              /* PhysicalDeviceObjectName */
    case 13: if (!p->parent && !p->usb) { num = NT_PCIBus; is_num = true; } break;     /* LegacyBusType */
    case 14:                                                     /* BusNumber */
        if (p->usb) is_num = NtUsbPdoProperty(pdo, 14, &num);
        else if (!p->parent) { num = p->pci.bus; is_num = true; }
        break;
    case 15: strncpy(tmp, n->instance, sizeof(tmp) - 1);        /* EnumeratorName */
             tmp[sizeof(tmp) - 1] = 0;
             if (strchr(tmp, '\\')) *strchr(tmp, '\\') = 0;
             s = tmp; break;
    case 16:                                                     /* Address */
        if (p->usb) is_num = NtUsbPdoProperty(pdo, 16, &num);
        else if (!p->parent) { num = (UINT32)p->pci.dev << 16 | p->pci.func; is_num = true; }
        else if (p->address != 0xFFFFFFFFu) { num = p->address; is_num = true; }
        break;
    }
    NT_STATUS st;
    if (is_num) {
        *result = 4;
        st = len < 4 ? NT_STATUS_BUFFER_TOO_SMALL : NT_STATUS_SUCCESS;
        if (!st) memcpy(buf, &num, 4);
    } else if (!s) {
        *result = 0;
        st = prop <= 16 ? NT_STATUS_OBJECT_NAME_NOT_FOUND : ST_INVALID_PARAMETER_2;
    } else {
        if (!slen) slen = strlen(s) + 1;
        *result = (UINT32)(2 * slen);
        st = len < *result ? NT_STATUS_BUFFER_TOO_SMALL : NT_STATUS_SUCCESS;
        if (!st) for (size_t i = 0; i < slen; i++) ((NT_WCHAR *)buf)[i] = (UINT8)s[i];
    }
    kfree(n);
    return st;
}

/* ---- the device's registry keys ---- */

typedef struct {
    UINT32 Length, pad;
    void *RootDirectory;
    NT_UNICODE_STRING *ObjectName;
    UINT32 Attributes;
    void *SecurityDescriptor, *SecurityQualityOfService;
} PnpObjectAttributes;

NT_API NTSTATUS nt_ZwCreateKey(void *handle, UINT32 access, PnpObjectAttributes *oa, UINT32 title,
                               NT_UNICODE_STRING *cls, UINT32 options, UINT32 *disposition);

bool NtPnpDriverKeyPath(NT_DEVICE_OBJECT *dev, char *out, size_t cap)
{
    NtPdo *p = pdo_of(dev);
    if (!p || !cap) return false;
    char key[200], driver[80];
    ksnprintf(key, sizeof(key), ENUM_KEY "\\%s", p->instance);
    if (!um_registry_get_sz(key, "Driver", driver, sizeof(driver)) || !driver[0]) return false;
    int length = ksnprintf(out, cap, "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Class\\%s", driver);
    return length >= 0 && (size_t)length < cap;
}

/* PLUGPLAY_REGKEY_DEVICE (1): the instance key's Device Parameters, where
 * an INF's HW AddReg puts a driver's settings; PLUGPLAY_REGKEY_DRIVER
 * (2): its software key under Control\Class */
NT_API NTSTATUS nt_IoOpenDeviceRegistryKey(NT_DEVICE_OBJECT *dev, UINT32 type, UINT32 access, void **handle)
{
    NtPdo *p = pdo_of(dev);
    if (!p || !handle) return NT_STATUS_INVALID_DEVICE_REQUEST;
    char path[260];
    if (type & 1) {
        ksnprintf(path, sizeof(path), "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Enum\\%s\\Device Parameters",
                  p->instance);
    } else if (type & 2) {
        if (!NtPnpDriverKeyPath(dev, path, sizeof(path))) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    } else {
        return ST_INVALID_PARAMETER_2;
    }
    NT_WCHAR w[260];
    size_t n = strlen(path);
    for (size_t i = 0; i <= n; i++) w[i] = (UINT8)path[i];
    NT_UNICODE_STRING u = { (unsigned short)(2 * n), (unsigned short)(2 * n + 2), w };
    PnpObjectAttributes oa = { sizeof(oa), 0, NULL, &u, 0x240 /* OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE */, NULL, NULL };
    return nt_ZwCreateKey(handle, access, &oa, 0, NULL, 0, NULL);
}

/* The symbolic links of the interfaces of class @guid that are on (of
 * @pdo's device only, when given): a MULTI_SZ in pool the caller frees */
NT_API NTSTATUS nt_IoGetDeviceInterfaces(const NT_GUID *guid, NT_DEVICE_OBJECT *pdo, UINT32 flags, NT_WCHAR **out)
{
    (void)flags;                                             /* (DEVICE_INTERFACE_INCLUDE_NONACTIVE: only active ones kept) */
    if (!guid || !out) return NT_STATUS_INVALID_PARAMETER;
    size_t total = 1;
    IrqState s = spin_lock_irqsave(&g_lock);
    for (int i = 0; i < g_npdo; i++)
        for (NtIface *f = g_pdo[i]->ifaces; f; f = f->next)
            if (f->on && !memcmp(&f->guid, guid, sizeof(*guid)) && (!pdo || g_pdo[i]->pdo == pdo))
                total += strlen(f->link) + 5;
    spin_unlock_irqrestore(&g_lock, s);
    NT_WCHAR *w = nt_ExAllocatePoolWithTag(1, 2 * total + 64, 0x20706E50);
    if (!w) return NT_STATUS_INSUFFICIENT_RESOURCES;
    size_t k = 0;
    s = spin_lock_irqsave(&g_lock);
    for (int i = 0; i < g_npdo; i++)
        for (NtIface *f = g_pdo[i]->ifaces; f; f = f->next)
            if (f->on && !memcmp(&f->guid, guid, sizeof(*guid)) && (!pdo || g_pdo[i]->pdo == pdo) &&
                k + strlen(f->link) + 5 < total) {
                const char *pre = "\\??\\";
                for (const char *c = pre; *c; c++) w[k++] = (UINT8)*c;
                for (const char *c = f->link; *c; c++) w[k++] = (UINT8)*c;
                w[k++] = 0;
            }
    spin_unlock_irqrestore(&g_lock, s);
    w[k] = 0;
    *out = w;
    return NT_STATUS_SUCCESS;
}

/* ---- what WDM drivers' PnP code calls besides ---- */

/* A bus's children changed (BusRelations, type 0): the PnP thread asks
 * it which they are.  Any IRQL up to DISPATCH_LEVEL. */
NT_API void nt_IoInvalidateDeviceRelations(NT_DEVICE_OBJECT *pdo, int type)
{
    if (type != 0 || !pdo || !g_ready) return;
    bool queued = false;
    IrqState s = spin_lock_irqsave(&g_lock);
    for (int i = 0; i < 8; i++) if (g_enum_pending[i] == pdo) queued = true;
    for (int i = 0; i < 8 && !queued; i++) if (!g_enum_pending[i]) { g_enum_pending[i] = pdo; queued = true; }
    spin_unlock_irqrestore(&g_lock, s);
    if (!queued) kprintf("[PNP] IoInvalidateDeviceRelations: too many buses waiting\n");
    nt_KeSetEvent(&g_enum_event, 0, 0);
}

NT_API void nt_PoStartNextPowerIrp(NT_IRP *irp) { (void)irp; }

NT_API NT_STATUS nt_PoCallDriver(NT_DEVICE_OBJECT *dev, NT_IRP *irp) { return nt_IofCallDriver(dev, irp); }
