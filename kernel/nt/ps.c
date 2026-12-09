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
NT_API void nt_ObfDereferenceObject(void *object);

typedef struct NtSysThread {
    NT_KEVENT              done;      /* FIRST: the dispatcher object a driver waits on */
    struct NtSysThread    *next;
    UINT64                 tid;
    Thread                *thread;    /* cleared under g_sys_lock before the scheduler thread exits */
    UINT32                 magic;
    UINT32                 refs;
    UINT8                  exit_priority; /* retained while references to a terminated thread survive */
    UINT32                 exit_user_ticks;
    UINT32                 exit_kernel_ticks;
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
    if (st->thread) {
        st->exit_priority = __atomic_load_n(&st->thread->priority, __ATOMIC_RELAXED);
        st->exit_user_ticks = __atomic_load_n(&st->thread->ticks_user, __ATOMIC_RELAXED);
        st->exit_kernel_ticks = __atomic_load_n(&st->thread->ticks_kernel, __ATOMIC_RELAXED);
    }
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

UmProcess *NtPsPinProcessObject(void *object)
{
    if (!object || object == PsInitialSystemProcess) return NULL;
    bool add = object != UmCurrent();
    if (add && !process_ref(object, true)) return NULL;
    UmObject *ref = um_open_process(((UmProcess *)object)->pid);
    UmProcess *p = um_kernel_pin_process(ref);
    um_ob_unref(ref);
    if (add) process_ref(object, false);
    if (p && p != object) {
        um_kernel_unpin_process(p);
        p = NULL;
    }
    return p;
}

static NT_STATUS reference_um_process(UmObject *object, void **out)
{
    UmProcess *p = um_kernel_reference_process(object);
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

NT_API NT_STATUS nt_PsLookupProcessByProcessId(void *pid, void **out)
{
    UINT64 id = (UINT64)(uintptr_t)pid;
    if (!out || !id || id > 0xffffffffu) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (PsInitialSystemProcess && id == PsInitialSystemProcess->UniqueProcessId) {
        *out = PsInitialSystemProcess;
        return NT_STATUS_SUCCESS;
    }
    UmObject *process = um_open_process((UINT32)id);
    NT_STATUS status = reference_um_process(process, out);
    um_ob_unref(process);
    return status;
}

NT_API void *nt_IoGetCurrentProcess(void)
{
    UmProcess *p = UmCurrent();
    return p ? (void *)p : PsInitialSystemProcess;
}

NT_API void *nt_PsGetCurrentProcess(void)
{
    return nt_IoGetCurrentProcess();
}

NT_API void *nt_PsGetProcessId(void *process)
{
    if (!process) return NULL;
    UINT64 id = process == PsInitialSystemProcess ? PsInitialSystemProcess->UniqueProcessId
                                                 : ((UmProcess *)process)->pid;
    return (void *)(uintptr_t)id;
}

NT_API UINT32 nt_PsGetProcessSessionId(void *process)
{
    if (!process) return UINT32_MAX;
    return process == PsInitialSystemProcess ? 0 : ((UmProcess *)process)->session;
}

NT_API UINT32 nt_PsGetCurrentProcessSessionId(void)
{
    return nt_PsGetProcessSessionId(nt_PsGetCurrentProcess());
}

NT_API const char *nt_PsGetProcessImageFileName(void *process)
{
    if (!process) return NULL;
    return process == PsInitialSystemProcess ? PsInitialSystemProcess->ImageFileName
                                            : ((UmProcess *)process)->nt_image_name;
}

NT_API void *nt_PsGetProcessPeb(void *process)
{
    if (!process) return NULL;
    if (process == PsInitialSystemProcess) return PsInitialSystemProcess->Peb;
    UmProcess *p = process;
    /* A WoW64 process uses the WoW64 record for its 32-bit PEB. */
    return p->wow ? NULL : (void *)(uintptr_t)p->lay.peb;
}

NT_API void *nt_PsGetProcessWow64Process(void *process)
{
    if (!process || process == PsInitialSystemProcess) return NULL;
    UmProcess *p = process;
    return p->wow ? &p->wow_process : NULL;
}

static void **win32_process_slot(void *process)
{
    return process == PsInitialSystemProcess ? &PsInitialSystemProcess->Win32Process
                                            : &((UmProcess *)process)->win32_process;
}

NT_API void *nt_PsGetProcessWin32Process(void *process)
{
    return process ? __atomic_load_n(win32_process_slot(process), __ATOMIC_ACQUIRE) : NULL;
}

NT_API NT_STATUS nt_PsSetProcessWin32Process(void *process, void *win32_process, void *previous)
{
    if (!process) return NT_STATUS_INVALID_PARAMETER;
    if (win32_process && process != PsInitialSystemProcess && __atomic_load_n(&((UmProcess *)process)->exited, __ATOMIC_ACQUIRE))
        return (NT_STATUS)0xc000010a;               /* STATUS_PROCESS_IS_TERMINATING */
    if (win32_process) previous = NULL;
    if (__atomic_compare_exchange_n(win32_process_slot(process), &previous, win32_process,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return NT_STATUS_SUCCESS;
    return win32_process ? (NT_STATUS)0xc000010a : STATUS_UNSUCCESSFUL;
}

static UINT8 process_protection_type(const void *process)
{
    if (!process) return 0;
    UINT8 protection = process == PsInitialSystemProcess ? PsInitialSystemProcess->Protection
                                                         : ((const UmProcess *)process)->protection;
    return protection & 7u;
}

NT_API UINT8 nt_PsIsProtectedProcess(const void *process) { return process_protection_type(process) != 0; }
NT_API UINT8 nt_PsIsProtectedProcessLight(const void *process) { return process_protection_type(process) == 1; }

NT_API void *nt_PsGetCurrentThreadTeb(void)
{
    UmThread *thread = UmCurrentThread();
    /* A foreign address space, or a 32-bit-only TEB, cannot provide
     * the caller with a usable native thread environment block. */
    if (!thread || thread->proc->wow || UmCurrent() != thread->proc) return NULL;
    return (void *)(uintptr_t)thread->teb;
}

typedef struct {
    UINT32 session;
    bool system, terminating, hard_errors_disabled;
} NtThreadProperties;

/* Caller holds g_sys_lock, keeping any referenced driver system thread's
 * live scheduler object available until the operation has finished. */
static Thread *driver_thread_locked(const void *object)
{
    if (!object) return NULL;
    Thread *current = sched_current();
    if (current && (object == current || object == &current->nt_dispatcher || object == current->ethread)) return current;
    for (NtSysThread *st = g_sys; st; st = st->next)
        if (object == st || object == st->thread) return st->thread;
    if (((const NT_KEVENT *)object)->Header.Type != NT_ThreadObject) return NULL;
    return (Thread *)((const UINT8 *)object - offsetof(Thread, nt_dispatcher));
}

NT_API void *nt_PsGetThreadWin32Thread(const void *object)
{
    IrqState irq = spin_lock_irqsave(&g_sys_lock);
    Thread *thread = driver_thread_locked(object);
    void *win32_thread = thread ? __atomic_load_n(&thread->win32_thread, __ATOMIC_ACQUIRE) : NULL;
    spin_unlock_irqrestore(&g_sys_lock, irq);
    return win32_thread;
}

NT_API void nt_PsSetThreadWin32Thread(const void *object, void *win32_thread, void *previous)
{
    IrqState irq = spin_lock_irqsave(&g_sys_lock);
    Thread *thread = driver_thread_locked(object);
    if (thread) {
        if (win32_thread) __atomic_store_n(&thread->win32_thread, win32_thread, __ATOMIC_RELEASE);
        else __atomic_compare_exchange_n(&thread->win32_thread, &previous, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    spin_unlock_irqrestore(&g_sys_lock, irq);
}

static NtThreadProperties thread_properties(const Thread *thread)
{
    const UmThread *user = thread->um;
    bool terminating = __atomic_load_n(&thread->state, __ATOMIC_RELAXED) == THREAD_DEAD ||
                       __atomic_load_n(&thread->nt_apc_exiting, __ATOMIC_RELAXED);
    if (user)
        terminating = terminating || __atomic_load_n(&user->terminate, __ATOMIC_RELAXED) ||
                      __atomic_load_n(&user->exited, __ATOMIC_RELAXED);
    return (NtThreadProperties){
        .session = user ? user->proc->session : 0,
        .system = !user,
        .terminating = terminating,
        .hard_errors_disabled = __atomic_load_n(&thread->hard_errors_disabled, __ATOMIC_RELAXED),
    };
}

static NtThreadProperties get_thread_properties(const void *object)
{
    if (!object) return (NtThreadProperties){.session = UINT32_MAX};
    Thread *current = sched_current();
    if (current && (object == current || object == &current->nt_dispatcher || object == current->ethread))
        return thread_properties(current);

    /* ObReferenceObjectByHandle returns the separately reference-counted
     * system-thread object. Its dispatcher can outlive the scheduler thread. */
    IrqState irq = spin_lock_irqsave(&g_sys_lock);
    for (const NtSysThread *st = g_sys; st; st = st->next) {
        if (object == st) {
            NtThreadProperties result = st->thread ? thread_properties(st->thread)
                : (NtThreadProperties){.system = true, .terminating = st->exited, .hard_errors_disabled = true};
            spin_unlock_irqrestore(&g_sys_lock, irq);
            return result;
        }
    }
    spin_unlock_irqrestore(&g_sys_lock, irq);

    /* Driver-visible current-thread pointers come from WinCurrentThread
     * and address the scheduler thread's embedded dispatcher. */
    if (((const NT_KEVENT *)object)->Header.Type != NT_ThreadObject)
        return (NtThreadProperties){.session = UINT32_MAX};
    return thread_properties((const Thread *)((const UINT8 *)object - offsetof(Thread, nt_dispatcher)));
}

NT_API UINT32 nt_PsGetThreadSessionId(const void *thread) { return get_thread_properties(thread).session; }
NT_API UINT8 nt_PsIsSystemThread(const void *thread) { return get_thread_properties(thread).system; }
NT_API UINT8 nt_PsIsThreadTerminating(const void *thread) { return get_thread_properties(thread).terminating; }

bool NtPsHardErrorSession(const void *target, UINT32 *session)
{
    NtThreadProperties props = get_thread_properties(target ? target : sched_current());
    if (props.session == UINT32_MAX || props.terminating || props.hard_errors_disabled) return false;
    *session = props.session;
    return true;
}

NT_API void *nt_PsGetCurrentProcessId(void)
{
    UmThread *thread = UmCurrentThread();
    UmProcess *p = thread ? thread->proc : NULL;
    UINT64 id = p ? p->pid : PsInitialSystemProcess ? PsInitialSystemProcess->UniqueProcessId : 0;
    return (void *)(uintptr_t)id;
}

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

NT_API void nt_KeAttachProcess(void *process)
{
    Thread *thread = sched_current();
    if (!thread || !process || KeIrql() >= DISPATCH_LEVEL)
        KPANIC("KeAttachProcess: invalid process or IRQL");
    if (thread->nt_attach) KPANIC("KeAttachProcess: nested legacy attachment");
    if (process == nt_PsGetCurrentProcess()) return;
    nt_KeStackAttachProcess(process, &thread->nt_legacy_attach);
}

NT_API void nt_KeDetachProcess(void)
{
    Thread *thread = sched_current();
    if (!thread || KeIrql() >= DISPATCH_LEVEL) KPANIC("KeDetachProcess: invalid thread or IRQL");
    if (!thread->nt_attach) return;
    if (thread->nt_attach != &thread->nt_legacy_attach)
        KPANIC("KeDetachProcess: mismatched legacy attachment");
    nt_KeUnstackDetachProcess(&thread->nt_legacy_attach);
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

bool NtPsReferenceThreadHandle(void *handle, void **object)
{
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    NtSysThread *st = g_sys;
    while (st && st != handle) st = st->next;
    if (st) {
        st->refs++;
        *object = st;
    }
    spin_unlock_irqrestore(&g_sys_lock, s);
    return st != NULL;
}

static NT_STATUS reference_process_handle(void *handle, UINT32 access, char mode, bool typed, void **out)
{
    UmProcess *current = UmCurrent();
    if ((UINT64)(uintptr_t)handle == UINT64_MAX) {
        if (!current && mode) return NT_STATUS_INVALID_HANDLE;
        return nt_PsLookupProcessByProcessId(nt_PsGetProcessId(nt_IoGetCurrentProcess()), out);
    }

    UmObject *process = NULL;
    NT_STATUS status = NT_STATUS_INVALID_HANDLE;
    bool system = false;
    if (current && (UINT64)(uintptr_t)handle <= UINT32_MAX)
        status = um_reference_process_handle(current, (UINT64)(uintptr_t)handle, access, mode != 0, &process);
    else if (!mode)
        status = NtZwReferenceProcessHandle(handle, &process, &system);

    if (status == STATUS_OBJECT_TYPE_MISMATCH && !typed) return NT_STATUS_INVALID_HANDLE;
    if (!NT_SUCCESS_(status)) return status;
    if (system) { *out = PsInitialSystemProcess; return NT_STATUS_SUCCESS; }
    status = reference_um_process(process, out);
    um_ob_unref(process);
    return status;
}

NT_API NTSTATUS nt_ObReferenceObjectByHandle(void *Handle, UINT32 DesiredAccess, void *ObjectType, char AccessMode,
                                             void **Object, void *HandleInformation)
{
    (void)HandleInformation;
    if (!Object) return NT_STATUS_INVALID_PARAMETER;
    *Object = NULL;
    NT_STATUS native = NtNativeObReferenceHandle(Handle, DesiredAccess, ObjectType, AccessMode, Object);
    if (native != NT_STATUS_INVALID_HANDLE) return native;
    bool process_type = ObjectType && ObjectType == ObpProcessType;
    if (process_type || !ObjectType) {
        NT_STATUS status = reference_process_handle(Handle, DesiredAccess, AccessMode, process_type, Object);
        if (status != NT_STATUS_INVALID_HANDLE) return status;
    }
    if (AccessMode) return STATUS_INVALID_HANDLE;
    NT_STATUS status = NtZwReferenceEventHandle(Handle, DesiredAccess, ObjectType, Object);
    if (status != NT_STATUS_INVALID_HANDLE) return status;
    status = NtZwReferenceSectionHandle(Handle, DesiredAccess, ObjectType, Object);
    if (status != NT_STATUS_INVALID_HANDLE) return status;
    if (!NtPsReferenceThreadHandle(Handle, Object)) return STATUS_INVALID_HANDLE;
    if (!process_type) return STATUS_SUCCESS;
    nt_ObfDereferenceObject(*Object);
    *Object = NULL;
    return STATUS_OBJECT_TYPE_MISMATCH;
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
    if (NtNativeObReference(Object, true) || process_ref(Object, true) || NtIoReferenceObject(Object) || NtZwEventObjectRef(Object, true) ||
        NtZwSectionObjectRef(Object, true)) return;
    NtSysThread *st = as_systhread(Object);
    if (!st) return;
    IrqState s = spin_lock_irqsave(&g_sys_lock);
    st->refs++;
    spin_unlock_irqrestore(&g_sys_lock, s);
}

NT_API void nt_ObfDereferenceObject(void *Object)
{
    if (NtNativeObReference(Object, false) || process_ref(Object, false) || NtIoDereferenceObject(Object) || NtZwEventObjectRef(Object, false) ||
        NtZwSectionObjectRef(Object, false)) return;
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

NT_API int nt_KeQueryPriorityThread(void *thread)
{
    Thread *current = sched_current();
    if (current && thread == current) return __atomic_load_n(&current->priority, __ATOMIC_RELAXED);
    if (!thread) return 0;
    int priority = 0;
    IrqState irq = spin_lock_irqsave(&g_sys_lock);
    for (NtSysThread *st = g_sys; st; st = st->next) {
        if (thread != st && thread != st->thread) continue;
        priority = st->thread ? __atomic_load_n(&st->thread->priority, __ATOMIC_RELAXED) : st->exit_priority;
        break;
    }
    spin_unlock_irqrestore(&g_sys_lock, irq);
    return priority;
}

NT_API int nt_KeSetActualBasePriorityThread(void *object, int priority)
{
    IrqState irq = spin_lock_irqsave(&g_sys_lock);
    Thread *thread = driver_thread_locked(object);
    int previous = 0;
    if (thread) {
        if (priority >= 1 && priority <= 31) previous = sched_set_actual_base_priority(thread, (UINT8)priority);
        else previous = __atomic_load_n(&thread->base_priority, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&g_sys_lock, irq);
    return previous;
}

NT_API NT_STATUS nt_ZwYieldExecution(void)
{
    if (!sched_current() || KeIrql() >= DISPATCH_LEVEL || !sched_yield_if_ready())
        return (NT_STATUS)0x40000024;                /* STATUS_NO_YIELD_PERFORMED */
    return NT_STATUS_SUCCESS;
}

NT_API UINT32 nt_KeQueryRuntimeThread(void *thread, UINT32 *user_ticks)
{
    Thread *current = sched_current();
    if (current && thread == current) {
        *user_ticks = __atomic_load_n(&current->ticks_user, __ATOMIC_RELAXED);
        return __atomic_load_n(&current->ticks_kernel, __ATOMIC_RELAXED);
    }
    UINT32 kernel_ticks = 0;
    *user_ticks = 0;
    IrqState irq = spin_lock_irqsave(&g_sys_lock);
    for (NtSysThread *st = g_sys; thread && st; st = st->next) {
        if (thread != st && thread != st->thread) continue;
        if (st->thread) {
            *user_ticks = __atomic_load_n(&st->thread->ticks_user, __ATOMIC_RELAXED);
            kernel_ticks = __atomic_load_n(&st->thread->ticks_kernel, __ATOMIC_RELAXED);
        } else {
            *user_ticks = st->exit_user_ticks;
            kernel_ticks = st->exit_kernel_ticks;
        }
        break;
    }
    spin_unlock_irqrestore(&g_sys_lock, irq);
    return kernel_ticks;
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
    if (!object || !handle) return STATUS_INVALID_PARAMETER;
    NT_STATUS status = NtNativeObOpenPointer(object, attributes, access_state, access, type, mode, handle);
    if (status != NT_STATUS_INVALID_HANDLE) return status;
    NtObHandle *h = kzalloc(sizeof(*h));
    if (!h) return STATUS_INSUFFICIENT_RESOURCES;
    h->magic = NT_OBHANDLE_MAGIC;
    h->object = object;
    nt_ObfReferenceObject(object);
    *handle = h;
    return STATUS_SUCCESS;
}

NT_API NTSTATUS nt_ObReferenceObjectByPointer(void *object, UINT32 access, void *type, char mode)
{
    if (!object) return STATUS_INVALID_PARAMETER;
    NT_STATUS status = NtNativeObReferencePointer(object, access, type, mode);
    if (status != NT_STATUS_INVALID_HANDLE) return status;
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
