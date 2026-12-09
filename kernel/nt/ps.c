/*
 * ps.c — threads and object references for drivers
 *
 * A driver's system thread (PsCreateSystemThread) is a real NovaOS kernel
 * thread.  Its handle is an NtSysThread the driver can wait on
 * (KeWaitForSingleObject), reference (ObReferenceObjectByHandle) and let
 * go of (ObDereferenceObject): it carries a notification event signalled
 * when the thread returns, and a reference count so the object outlives
 * both the thread and the handle until the driver is done with it.  The
 * start routine runs with the Microsoft x64 calling convention, like every
 * driver callback.
 *
 * At this step the only handle a driver can reference by value is such a
 * system-thread handle; referencing the Zw layer's file and key handles
 * (zw.c) by value arrives with the object manager in a later driver step,
 * so ObReferenceObjectByHandle returns STATUS_INVALID_HANDLE for anything
 * else.  ObfReferenceObject/ObfDereferenceObject count references on an
 * NtSysThread, registered processes and I/O objects.
 */
#include "nt.h"
#include "native_ob.h"
#include "ntapi.h"
#include "driver_trace.h"
#include "../ke/printf.h"
#include "../ke/spinlock.h"
#include "../ke/scheduler.h"
#include "../ke/irql.h"
#include "../arch/x86_64/paging.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../ps/ps.h"
#include "../um/um_internal.h"

#define NT_SYSTHREAD_MAGIC  0x53795468u   /* 'SyTh' */
#define NT_DRIVER_STACK     (24 * 1024)   /* driver threads run deeper than tests */

typedef void (NT_API *NtDriverThreadRoutine)(void *);

typedef struct NtSysThread {
    NT_KEVENT              done;      /* FIRST: the dispatcher object a driver waits on */
    struct NtSysThread    *next;
    UINT64                 tid;
    Thread                *thread;    /* cleared under g_sys_lock before the scheduler thread exits */
    UINT32                 magic;
    UINT32                 refs;
    bool                   exited;
    NtDriverThreadRoutine  routine;
    void                  *ctx;
    char                   trace_service[64];
    UINT64                 routine_rva;
    NtDriverTrace          trace;
} NtSysThread;

static NtSysThread *g_sys;            /* live system-thread objects */
static KSpinLock    g_sys_lock = KSPINLOCK_INIT;

static NtSysThread *find_locked(UINT64 tid)
{
    for (NtSysThread *t = g_sys; t; t = t->next)
        if (t->tid == tid) return t;
    return NULL;
}

/* Drop @st's last reference once the thread has exited and no driver still
 * holds the object (called with the lock held; it may unlink and free) */
static void maybe_free_locked(NtSysThread *st)
{
    if (st->refs || !st->exited) return;
    for (NtSysThread **p = &g_sys; *p; p = &(*p)->next)
        if (*p == st) { *p = st->next; break; }
    kfree(st);
}

bool NtPsQueueThreadApc(void *object, void *entry)
{
    IrqState irq = spin_lock_irqsave(&g_sys_lock);
    bool queued = false;
    for (NtSysThread *st = g_sys; st; st = st->next) {
        if (st->thread && (object == st || object == st->thread)) {
            queued = NtApcQueueThread(st->thread, entry);
            break;
        }
    }
    spin_unlock_irqrestore(&g_sys_lock, irq);
    return queued;
}

/* The thread has run its course: signal the object and let it go */
static void finish(NtSysThread *st, NTSTATUS status)
{
    NtDriverTraceEnd(st->trace, status);
    if (PsInitialSystemProcess) NtPsNotifyThread(PsInitialSystemProcess->UniqueProcessId, st->tid, false);
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    st->exited = true;
    st->tid = 0;
    st->thread = NULL;
    nt_KeSetEvent(&st->done, 0, 0);
    maybe_free_locked(st);
    spin_unlock_irqrestore(&g_sys_lock, s);
}

/* SysV entry the scheduler calls; it runs the driver's routine with the
 * Microsoft calling convention and ends the thread when it returns */
static void systhread_entry(void *arg)
{
    NtSysThread *st = arg;
    if (st->trace_service[0]) {
        st->trace = NtDriverTraceBegin("nt", st->trace_service, "DriverThread");
        NtDriverTracePoint(st->trace, "routine-rva", st->routine_rva);
    }
    st->routine(st->ctx);
    finish(st, STATUS_SUCCESS);
    sched_exit_current();
}

NT_API NTSTATUS nt_PsCreateSystemThread(void *ThreadHandle, UINT32 DesiredAccess, void *ObjectAttributes,
                                        void *ProcessHandle, void *ClientId, void *StartRoutine, void *StartContext)
{
    (void)DesiredAccess; (void)ObjectAttributes; (void)ProcessHandle; (void)ClientId;
    if (!ThreadHandle || !StartRoutine) return STATUS_INVALID_PARAMETER;

    NtSysThread *st = kzalloc(sizeof(*st));
    if (!st) return STATUS_INSUFFICIENT_RESOURCES;
    NtKeInitializeThreadDispatcher(&st->done);
    st->magic   = NT_SYSTHREAD_MAGIC;
    st->refs    = 1;                  /* the handle itself holds one */
    st->routine = (NtDriverThreadRoutine)StartRoutine;
    st->ctx     = StartContext;
    if (NtDriverTraceEnabled()) {
        UINT64 addr = (UINT64)(uintptr_t)StartRoutine;
        NtDriver *drv = NtDrvByAddress(addr);
        if (drv) {
            memcpy(st->trace_service, drv->service, sizeof(st->trace_service));
            st->routine_rva = addr - drv->base;
        }
    }

    IrqState s = spin_lock_irqsave(&g_sys_lock);
    st->next = g_sys;
    g_sys = st;
    spin_unlock_irqrestore(&g_sys_lock, s);

    Thread *t = sched_new_thread("nt-driver", systhread_entry, st, 9, NT_DRIVER_STACK);
    if (!t) {
        s = spin_lock_irqsave(&g_sys_lock);
        st->exited = true; st->refs = 0; maybe_free_locked(st);
        spin_unlock_irqrestore(&g_sys_lock, s);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    s = spin_lock_irqsave(&g_sys_lock);
    st->tid = t->tid;
    st->thread = t;
    spin_unlock_irqrestore(&g_sys_lock, s);
    if (PsInitialSystemProcess) NtPsNotifyThread(PsInitialSystemProcess->UniqueProcessId, st->tid, true);
    if (st->trace_service[0]) {
        NtDriverTrace trace = NtDriverTraceBegin("nt", st->trace_service, "PsCreateSystemThread");
        NtDriverTracePoint(trace, "child-tid", st->tid);
        NtDriverTracePoint(trace, "routine-rva", st->routine_rva);
        NtDriverTraceEnd(trace, STATUS_SUCCESS);
    }
    sched_start_thread(t);

    *(void **)ThreadHandle = st;
    return STATUS_SUCCESS;
}

NT_API NTSTATUS nt_PsTerminateSystemThread(NTSTATUS ExitStatus)
{
    Thread *cur = sched_current();
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    NtSysThread *st = cur ? find_locked(cur->tid) : NULL;
    spin_unlock_irqrestore(&g_sys_lock, s);
    if (st) finish(st, ExitStatus);
    sched_exit_current();
    return STATUS_SUCCESS;            /* not reached */
}

/* -----------------------------------------------------------------------
 * Object references (see the file comment for what a driver may reference)
 * ----------------------------------------------------------------------- */
static NtSysThread *as_systhread(void *p)
{
    NtSysThread *st = p;
    return st && st->magic == NT_SYSTHREAD_MAGIC ? st : NULL;
}

typedef struct NtProcessRef {
    struct NtProcessRef *next;
    UmProcess *process;
    UINT32 refs;
} NtProcessRef;

static KSpinLock g_process_ref_lock = KSPINLOCK_INIT;
static NtProcessRef *g_process_refs;

static bool process_ref(void *process, bool add)
{
    if (process && process == PsInitialSystemProcess) return true;
    IrqState s = spin_lock_irqsave(&g_process_ref_lock);
    NtProcessRef **link = &g_process_refs;
    while (*link && (*link)->process != process) link = &(*link)->next;
    NtProcessRef *ref = *link, *last = NULL;
    if (ref) {
        if (add) ref->refs++;
        else if (--ref->refs == 0) { *link = ref->next; last = ref; }
    }
    spin_unlock_irqrestore(&g_process_ref_lock, s);
    if (last) {
        um_kernel_dereference_process(last->process);
        kfree(last);
    }
    return ref != NULL;
}

NT_API NT_STATUS nt_PsLookupProcessByProcessId(void *pid, void **out)
{
    UINT64 id = (UINT64)(uintptr_t)pid;
    if (!out || !id || id > 0xffffffffu) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (PsInitialSystemProcess && id == PsInitialSystemProcess->UniqueProcessId) {
        *out = PsInitialSystemProcess;
        return NT_STATUS_SUCCESS;
    }
    UmObject *obj = um_open_process((UINT32)id);
    UmProcess *p = um_kernel_reference_process(obj);
    um_ob_unref(obj);
    if (!p) return (NT_STATUS)0xc000000b;        /* STATUS_INVALID_CID */
    NtProcessRef *entry = kzalloc(sizeof(*entry));
    if (!entry) { um_kernel_dereference_process(p); return NT_STATUS_INSUFFICIENT_RESOURCES; }
    IrqState s = spin_lock_irqsave(&g_process_ref_lock);
    NtProcessRef *old = g_process_refs;
    while (old && old->process != p) old = old->next;
    if (old) old->refs++;
    else {
        entry->process = p;
        entry->refs = 1;
        entry->next = g_process_refs;
        g_process_refs = entry;
    }
    spin_unlock_irqrestore(&g_process_ref_lock, s);
    if (old) { kfree(entry); um_kernel_dereference_process(p); }
    *out = p;
    return NT_STATUS_SUCCESS;
}

NT_API void *nt_IoGetCurrentProcess(void)
{
    UmProcess *p = UmCurrent();
    return p ? (void *)p : PsInitialSystemProcess;
}

NT_API void *nt_PsGetCurrentProcessId(void)
{
    UmThread *thread = UmCurrentThread();
    UmProcess *p = thread ? thread->proc : NULL;
    UINT64 id = p ? p->pid : PsInitialSystemProcess ? PsInitialSystemProcess->UniqueProcessId : 0;
    return (void *)(uintptr_t)id;
}

typedef struct NtAttachState {
    struct NtAttachState *previous;
    UmProcess *previous_process, *pinned;
    Thread *thread;
    UINT64 previous_cr3;
} NtAttachState;

_Static_assert(sizeof(NtAttachState) <= 48, "KAPC_STATE storage");

NT_API void nt_KeStackAttachProcess(void *process, NtAttachState *state)
{
    Thread *thread = sched_current();
    if (!process || !state || !thread || KeIrql() >= DISPATCH_LEVEL)
        KPANIC("KeStackAttachProcess: invalid process, state or IRQL");
    UmProcess *pinned = NULL;
    if (process != PsInitialSystemProcess) {
        UmObject *obj = um_open_process(((UmProcess *)process)->pid);
        pinned = um_kernel_pin_process(obj);
        um_ob_unref(obj);
        if (pinned != process) {
            if (pinned) um_kernel_unpin_process(pinned);
            KPANIC("KeStackAttachProcess: process has no live address space");
        }
    }
    IrqState s = irq_save();
    *state = (NtAttachState){ thread->nt_attach, thread->nt_attached_proc, pinned, thread, thread->cr3 };
    thread->nt_attach = state;
    thread->nt_attached_proc = pinned;
    thread->cr3 = pinned ? pinned->pml4 : 0;
    paging_load_cr3(thread->cr3 ? thread->cr3 : paging_get_kernel_cr3());
    irq_restore(s);
}

NT_API void nt_KeUnstackDetachProcess(NtAttachState *state)
{
    Thread *thread = sched_current();
    if (!state || !thread || thread->nt_attach != state || state->thread != thread)
        KPANIC("KeUnstackDetachProcess: mismatched attachment");
    IrqState s = irq_save();
    thread->nt_attach = state->previous;
    thread->nt_attached_proc = state->previous_process;
    thread->cr3 = state->previous_cr3;
    paging_load_cr3(thread->cr3 ? thread->cr3 : paging_get_kernel_cr3());
    irq_restore(s);
    if (state->pinned) um_kernel_unpin_process(state->pinned);
    state->thread = NULL;
    NtApcDeliver();
}

NT_API INT64 nt_PsGetProcessCreateTimeQuadPart(void *process)
{
    if (!process || process == PsInitialSystemProcess) return 0;
    return (INT64)((UmProcess *)process)->create_time;
}

NT_API UmObject *nt_PsReferencePrimaryToken(void *process)
{
    if (!process) return NULL;
    if (process == PsInitialSystemProcess) return um_kernel_system_token();
    return um_token_for_process(process);
}

NT_API void nt_PsDereferencePrimaryToken(UmObject *token) { um_ob_unref(token); }

NT_API UmObject *nt_PsReferenceImpersonationToken(void *thread, UINT8 *copy, UINT8 *effective, UINT32 *level)
{
    /* A driver can get the running thread through KPRCB.CurrentThread. */
    if (thread != sched_current()) return NULL;
    UmObject *token = um_impersonation_token(UmCurrentThread(), level);
    if (token) {
        if (copy) *copy = 0;
        if (effective) *effective = 0;
    }
    return token;
}

NT_API void nt_PsDereferenceImpersonationToken(UmObject *token) { um_ob_unref(token); }

NT_API UINT8 nt_SeTokenIsAdmin(UmObject *token) { return um_token_is_admin(token); }

NT_API char nt_ExGetPreviousMode(void) { return UmCurrentThread() != NULL; }

NT_API NTSTATUS nt_ObReferenceObjectByHandle(void *Handle, UINT32 DesiredAccess, void *ObjectType, char AccessMode,
                                             void **Object, void *HandleInformation)
{
    (void)HandleInformation;
    if (!Object) return NT_STATUS_INVALID_PARAMETER;
    *Object = NULL;
    NT_STATUS native = NtNativeObReferenceHandle(Handle, DesiredAccess, ObjectType, AccessMode, Object);
    if (native != NT_STATUS_INVALID_HANDLE) return native;
    NtSysThread *st = as_systhread(Handle);
    if (!st) return STATUS_INVALID_HANDLE;
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    st->refs++;
    spin_unlock_irqrestore(&g_sys_lock, s);
    if (Object) *Object = st;
    return STATUS_SUCCESS;
}

/* zw.c calls this first in ZwClose: a driver closes a system-thread handle
 * (PsCreateSystemThread) with ZwClose like any other.  It drops the
 * handle's own reference; true means the handle was one of ours. */
bool NtObHandleClose(void *handle);

bool NtPsHandleClose(void *Handle)
{
    if (NtObHandleClose(Handle)) return true;                /* (ObOpenObjectByPointer's) */
    NtSysThread *st = as_systhread(Handle);
    if (!st) return false;
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    if (st->refs) st->refs--;
    maybe_free_locked(st);
    spin_unlock_irqrestore(&g_sys_lock, s);
    return true;
}

NT_API void nt_ObfReferenceObject(void *Object)
{
    if (NtNativeObReference(Object, true) || process_ref(Object, true) || NtIoReferenceObject(Object)) return;
    NtSysThread *st = as_systhread(Object);
    if (!st) return;
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    st->refs++;
    spin_unlock_irqrestore(&g_sys_lock, s);
}

NT_API void nt_ObfDereferenceObject(void *Object)
{
    if (NtNativeObReference(Object, false) || process_ref(Object, false) || NtIoDereferenceObject(Object)) return;
    NtSysThread *st = as_systhread(Object);
    if (!st) return;
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    if (st->refs) st->refs--;
    maybe_free_locked(st);
    spin_unlock_irqrestore(&g_sys_lock, s);
}

/* -----------------------------------------------------------------------
 * Step 30.8: what FTDI's USB serial drivers add
 * ----------------------------------------------------------------------- */

/* KeSetPriorityThread: the old priority.  A driver raises its own worker
 * thread (a system thread it referenced, or the calling thread); NovaOS
 * applies it when that thread is the caller and the scheduler's range
 * (0-31) allows it, and otherwise only reports the old one. */
NT_API int nt_KeSetPriorityThread(void *thread, int priority)
{
    Thread *cur = sched_current();
    NtSysThread *st = as_systhread(thread);
    int old = cur ? cur->base_priority : 8;
    if (!cur || priority < 0 || priority > 31) return old;
    if (!st || st->tid == cur->tid) sched_set_base_priority(cur, (uint8_t)priority);
    return old;
}

/* A kernel handle to an object a driver has by pointer (a device object,
 * to set its security with ZwSetSecurityObject): it holds a reference
 * until ZwClose (NtPsHandleClose) */
#define NT_OBHANDLE_MAGIC 0x6E486F62u     /* 'boHn' */
typedef struct { UINT32 magic; void *object; } NtObHandle;

bool NtObHandleClose(void *handle)
{
    NtObHandle *h = handle;
    if (!h || h->magic != NT_OBHANDLE_MAGIC) return false;
    nt_ObfDereferenceObject(h->object);
    h->magic = 0;
    kfree(h);
    return true;
}

NT_API NTSTATUS nt_ObOpenObjectByPointer(void *object, UINT32 attributes, void *access_state, UINT32 access,
                                         void *type, char mode, void **handle)
{
    NT_STATUS status = NtNativeObOpenPointer(object, attributes, access_state, access, type, mode, handle);
    if (status != NT_STATUS_INVALID_HANDLE) return status;
    if (!object || !handle) return STATUS_INVALID_PARAMETER;
    NtObHandle *h = kzalloc(sizeof(*h));
    if (!h) return STATUS_INSUFFICIENT_RESOURCES;
    h->magic = NT_OBHANDLE_MAGIC;
    h->object = object;
    nt_ObfReferenceObject(object);
    *handle = h;
    return STATUS_SUCCESS;
}

/* IoCreateNotificationEvent: the notification event named @name (made
 * signalled the first time, as Windows makes it), and a kernel handle to it
 * that ZwClose closes.  NovaOS's kernel-mode named events are the drivers'
 * own: a program does not open them (viogpudo.sys names one,
 * \BaseNamedObjects\VioGpuResolutionEvent, for its resolution helper) */
#define NAMED_EVENTS 16
static struct { NT_WCHAR name[64]; UINT16 len; NT_KEVENT *ev; } g_named[NAMED_EVENTS];

NT_API NT_KEVENT *nt_IoCreateNotificationEvent(NT_UNICODE_STRING *name, void **handle)
{
    if (!name || !name->Buffer || !handle || name->Length / 2 > 64) return NULL;
    UINT16 n = name->Length / 2;
    NT_KEVENT *ev = NULL;
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    int free_ = -1;
    for (int i = 0; i < NAMED_EVENTS && !ev; i++) {
        if (!g_named[i].ev) { if (free_ < 0) free_ = i; continue; }
        if (g_named[i].len == n && !memcmp(g_named[i].name, name->Buffer, n * 2u)) ev = g_named[i].ev;
    }
    spin_unlock_irqrestore(&g_sys_lock, s);
    if (!ev) {
        if (free_ < 0 || !(ev = kzalloc(sizeof(*ev)))) return NULL;
        nt_KeInitializeEvent(ev, NT_NotificationEvent, 1);
        s = spin_lock_irqsave(&g_sys_lock);
        if (g_named[free_].ev) { spin_unlock_irqrestore(&g_sys_lock, s); kfree(ev); return NULL; }
        memcpy(g_named[free_].name, name->Buffer, n * 2u);
        g_named[free_].len = n;
        g_named[free_].ev = ev;
        spin_unlock_irqrestore(&g_sys_lock, s);
    }
    return NT_SUCCESS(nt_ObOpenObjectByPointer(ev, 0, NULL, 0, NULL, 0, handle)) ? ev : NULL;
}

NT_API NTSTATUS nt_ObReferenceObjectByPointer(void *object, UINT32 access, void *type, char mode)
{
    NT_STATUS status = NtNativeObReferencePointer(object, access, type, mode);
    if (status != NT_STATUS_INVALID_HANDLE) return status;
    if (!object) return STATUS_INVALID_PARAMETER;
    nt_ObfReferenceObject(object);
    return STATUS_SUCCESS;
}

/* ExEventObjectType: a data export drivers pass to
 * ObReferenceObjectByHandle for an event handle */
static struct { short Type; } g_event_object_type = { 1 };
void *nt_ExEventObjectType = &g_event_object_type;
/* Process, thread and image callbacks share registration and rundown. A
 * running callback holds its driver image until it returns. */
typedef void (NT_API *NtIdNotify)(void *, void *, UINT8);

typedef struct {
    UINT32 properties;
    void *base;
    UINT32 selector;
    UINT64 size;
    UINT32 section;
} NtImageInfo;

_Static_assert(sizeof(NtImageInfo) == 40 && __builtin_offsetof(NtImageInfo, size) == 24, "IMAGE_INFO ABI");
typedef void (NT_API *NtImageNotify)(NT_UNICODE_STRING *, void *, NtImageInfo *);

enum NtNotifyType { PS_NOTIFY_PROCESS, PS_NOTIFY_THREAD, PS_NOTIFY_IMAGE, PS_NOTIFY_TYPES };
#define PS_NOTIFY_SLOTS 64
typedef struct {
    void *routine;
    NtDriver *driver;
    UINT64 generation;
    bool removing;
} NtNotifyEntry;
typedef struct NtNotifyInvocation {
    struct NtNotifyInvocation *next;
    NtNotifyEntry *entry;
    Thread *thread;
} NtNotifyInvocation;
static NtNotifyEntry g_notify[PS_NOTIFY_TYPES][PS_NOTIFY_SLOTS];
static NtNotifyInvocation *g_notify_running;
static KSpinLock g_notify_lock = KSPINLOCK_INIT;
static UINT64 g_notify_sequence;
static UINT32 g_notify_counts[PS_NOTIFY_TYPES];

static NT_STATUS notify_change(enum NtNotifyType type, void *routine, bool remove)
{
    if (!routine || KeIrql() != PASSIVE_LEVEL) return NT_STATUS_INVALID_PARAMETER;
    NtDriver *driver = remove ? NULL : NtDrvByAddress((UINT64)(uintptr_t)routine);
    IrqState s = spin_lock_irqsave(&g_notify_lock);
    NtNotifyEntry *entry = NULL, *available = NULL;
    for (unsigned int i = 0; i < PS_NOTIFY_SLOTS; i++) {
        NtNotifyEntry *item = &g_notify[type][i];
        if (item->routine == routine) entry = item;
        if (!item->routine && !available) available = item;
    }
    if (!remove) {
        NT_STATUS st = NT_STATUS_INVALID_PARAMETER;
        if (!entry && !available) st = NT_STATUS_INSUFFICIENT_RESOURCES;
        if (!entry && available) {
            *available = (NtNotifyEntry){routine, driver, ++g_notify_sequence, false};
            __atomic_add_fetch(&g_notify_counts[type], 1, __ATOMIC_RELAXED);
            st = NT_STATUS_SUCCESS;
        }
        spin_unlock_irqrestore(&g_notify_lock, s);
        return st;
    }
    if (!entry || entry->removing) {
        spin_unlock_irqrestore(&g_notify_lock, s);
        return NT_STATUS_INVALID_PARAMETER;
    }
    for (NtNotifyInvocation *run = g_notify_running; run; run = run->next)
        if (run->entry == entry && run->thread == sched_current()) {
            spin_unlock_irqrestore(&g_notify_lock, s);
            return NT_STATUS_INVALID_PARAMETER;
        }
    entry->removing = true;
    __atomic_sub_fetch(&g_notify_counts[type], 1, __ATOMIC_RELAXED);
    for (;;) {
        NtNotifyInvocation *run = g_notify_running;
        while (run && run->entry != entry) run = run->next;
        if (!run) break;
        spin_unlock_irqrestore(&g_notify_lock, s);
        sched_sleep_until(NULL, sched_ticks() + 1);
        s = spin_lock_irqsave(&g_notify_lock);
    }
    memset(entry, 0, sizeof(*entry));
    spin_unlock_irqrestore(&g_notify_lock, s);
    return NT_STATUS_SUCCESS;
}

NT_API NT_STATUS nt_PsSetCreateProcessNotifyRoutine(NtIdNotify callback, UINT8 remove)
{
    return notify_change(PS_NOTIFY_PROCESS, (void *)callback, remove != 0);
}

NT_API NT_STATUS nt_PsSetCreateThreadNotifyRoutine(NtIdNotify callback)
{
    return notify_change(PS_NOTIFY_THREAD, (void *)callback, false);
}

NT_API NT_STATUS nt_PsRemoveCreateThreadNotifyRoutine(NtIdNotify callback)
{
    return notify_change(PS_NOTIFY_THREAD, (void *)callback, true);
}

NT_API NT_STATUS nt_PsSetLoadImageNotifyRoutine(NtImageNotify callback)
{
    return notify_change(PS_NOTIFY_IMAGE, (void *)callback, false);
}

NT_API NT_STATUS nt_PsRemoveLoadImageNotifyRoutine(NtImageNotify callback)
{
    return notify_change(PS_NOTIFY_IMAGE, (void *)callback, true);
}

void NtPsForgetDriver(NtDriver *driver)
{
    IrqState s = spin_lock_irqsave(&g_notify_lock);
    for (unsigned int type = 0; type < PS_NOTIFY_TYPES; type++) {
        for (unsigned int i = 0; i < PS_NOTIFY_SLOTS; i++) {
            NtNotifyEntry *entry = &g_notify[type][i];
            if (entry->driver != driver) continue;
            if (!entry->removing) __atomic_sub_fetch(&g_notify_counts[type], 1, __ATOMIC_RELAXED);
            /* An entry being removed belongs to its waiting caller.
             * The driver can be freed once the running callback is done. */
            if (entry->removing) entry->driver = NULL;
            else memset(entry, 0, sizeof(*entry));
        }
    }
    spin_unlock_irqrestore(&g_notify_lock, s);
}

static void notify(enum NtNotifyType type, UINT64 first, UINT64 second, bool create,
                   NT_UNICODE_STRING *name, NtImageInfo *image)
{
    if (!__atomic_load_n(&g_notify_counts[type], __ATOMIC_RELAXED)) return;
    IrqState s = spin_lock_irqsave(&g_notify_lock);
    UINT64 sequence = g_notify_sequence;
    for (unsigned int i = 0; i < PS_NOTIFY_SLOTS; i++) {
        NtNotifyEntry *entry = &g_notify[type][i];
        if (!entry->routine || entry->removing || entry->generation > sequence ||
            (entry->driver && !NtIoHoldDriver(entry->driver))) continue;
        NtDriver *owner = entry->driver;
        void *routine = entry->routine;
        NtNotifyInvocation invocation = {g_notify_running, entry, sched_current()};
        g_notify_running = &invocation;
        spin_unlock_irqrestore(&g_notify_lock, s);
        if (type == PS_NOTIFY_IMAGE) ((NtImageNotify)routine)(name, (void *)(uintptr_t)first, image);
        else ((NtIdNotify)routine)((void *)(uintptr_t)first, (void *)(uintptr_t)second, create);
        s = spin_lock_irqsave(&g_notify_lock);
        for (NtNotifyInvocation **link = &g_notify_running; *link; link = &(*link)->next)
            if (*link == &invocation) { *link = invocation.next; break; }
        spin_unlock_irqrestore(&g_notify_lock, s);
        if (owner) NtIoReleaseDriver(owner);
        s = spin_lock_irqsave(&g_notify_lock);
    }
    spin_unlock_irqrestore(&g_notify_lock, s);
}

void NtPsNotifyProcess(UINT64 parent, UINT64 process, bool create)
{
    notify(PS_NOTIFY_PROCESS, parent, process, create, NULL, NULL);
}

void NtPsNotifyThread(UINT64 process, UINT64 thread, bool create)
{
    notify(PS_NOTIFY_THREAD, process, thread, create, NULL, NULL);
}

void NtPsNotifyImage(const char *path, UINT64 process, UINT64 base, UINT64 size, bool system)
{
    if (!__atomic_load_n(&g_notify_counts[PS_NOTIFY_IMAGE], __ATOMIC_RELAXED)) return;
    NT_WCHAR text[260];
    unsigned int n = 0;
    for (; path && path[n] && n < 259; n++) text[n] = (UINT8)path[n];
    text[n] = 0;
    NT_UNICODE_STRING name = { n * 2, (n + 1) * 2, text };
    NtImageInfo image = { .properties = system ? 1u << 8 : 0, .base = (void *)(uintptr_t)base, .size = size };
    notify(PS_NOTIFY_IMAGE, process, 0, false, n ? &name : NULL, &image);
}
