/*
 * ke.c — the kernel's own API for drivers: IRQL, DPCs, spin locks, the
 * objects drivers wait on (events, semaphores, timers), fast mutexes,
 * time, and KeBugCheckEx
 *
 * The IRQL is CR8, as on Windows x64 (ke/irql.h): drivers' inline
 * KeRaiseIrql and KeLowerIrql write it directly, and the exports here do
 * the same.  A DPC is queued on the CPU that asks for it and runs from the
 * DPC interrupt (VECTOR_DPC), which the local APIC holds back until that
 * CPU's IRQL is below DISPATCH_LEVEL: queued from a dispatch routine at
 * PASSIVE_LEVEL it runs at once; queued at DISPATCH_LEVEL (holding a spin
 * lock) it runs when the lock is let go.  DPCs run at DISPATCH_LEVEL with
 * interrupts on, and the interrupted code's SSE registers are kept (the
 * driver's code may use them; NovaOS's interrupt entry does not save them).
 *
 * Waits sleep the thread (sched_sleep_until_tsc) with a wait block in the
 * object's WaitListHead, under one dispatcher lock, as Windows' dispatcher
 * database lock.  Timers run off the 100 Hz clock tick (KiTimerTick): due,
 * a timer is signalled and its DPC queued.
 */
#include "nt.h"
#include "driver_trace.h"
#include "../ke/irql.h"
#include "../ke/printf.h"
#include "../ke/kpcr.h"
#include "../ke/scheduler.h"
#include "../ke/smp.h"
#include "../ke/spinlock.h"
#include "../ke/waitq.h"
#include "../arch/x86_64/apic.h"
#include "../arch/x86_64/cpu.h"
#include "../lib/string.h"
#include "../um/um_internal.h"

#define SYNCH_LEVEL  12

/* -----------------------------------------------------------------------
 * IRQL
 * ----------------------------------------------------------------------- */
NT_API UINT8 nt_KeGetCurrentIrql(void) { return KeIrql(); }

NT_API UINT8 nt_KfRaiseIrql(UINT8 irql)
{
    UINT8 old = KeIrql();
    if (irql < old) kprintf("[NT] IRQL_NOT_GREATER_OR_EQUAL: KeRaiseIrql to %u from %u\n", irql, old);
    KeIrqlSet(irql);
    return old;
}

NT_API void nt_KeLowerIrql(UINT8 irql)
{
    if (irql > KeIrql()) kprintf("[NT] IRQL_NOT_LESS_OR_EQUAL: KeLowerIrql to %u from %u\n", irql, KeIrql());
    KeIrqlSet(irql);
    if (irql == PASSIVE_LEVEL) NtApcDeliver();
}

NT_API UINT8 nt_KeRaiseIrqlToDpcLevel(void) { return nt_KfRaiseIrql(DISPATCH_LEVEL); }
NT_API UINT8 nt_KeRaiseIrqlToSynchLevel(void) { return nt_KfRaiseIrql(SYNCH_LEVEL); }

/* -----------------------------------------------------------------------
 * DPCs
 * ----------------------------------------------------------------------- */
typedef struct {
    KSpinLock lock;
    NT_KDPC  *head, *tail;
} DpcQueue;

static DpcQueue g_dpcq[MAX_CPUS];

void KiRequestDispatchInterrupt(void)
{
    PKPCR k = KiGetCurrentKpcr();
    /* (from a driver's interrupt routine: sent once the routines are done
     * and the interrupt has ended, intr.c, where the IRQL goes back down
     * with interrupts on and this one is taken) */
    if (k->InIsr) { k->DpcPending = 1; return; }
    apic_send_ipi(k->ApicId, APIC_IPI_FIXED | VECTOR_DPC);
}

NT_API void nt_KeInitializeDpc(NT_KDPC *dpc, NT_KDEFERRED_ROUTINE routine, void *ctx)
{
    memset(dpc, 0, sizeof(*dpc));
    dpc->Type = 19;                                  /* DpcObject */
    dpc->Importance = 1;                             /* MediumImportance */
    dpc->DeferredRoutine = (void *)routine;
    dpc->DeferredContext = ctx;
}

NT_API void nt_KeInitializeThreadedDpc(NT_KDPC *dpc, NT_KDEFERRED_ROUTINE routine, void *ctx)
{
    nt_KeInitializeDpc(dpc, routine, ctx);           /* (runs as a normal DPC, as with threaded DPCs off) */
    dpc->Type = 24;
}

NT_API void nt_KeSetImportanceDpc(NT_KDPC *dpc, int importance) { dpc->Importance = (unsigned char)importance; }
NT_API void nt_KeSetTargetProcessorDpc(NT_KDPC *dpc, char cpu) { (void)dpc; (void)cpu; }   /* (queued where asked from) */

NT_API UINT8 nt_KeInsertQueueDpc(NT_KDPC *dpc, void *a1, void *a2)
{
    IrqState s = irq_save();
    DpcQueue *q = &g_dpcq[KiGetCurrentKpcr()->CpuNumber];
    spin_lock(&q->lock);
    bool queued = dpc->DpcData != NULL;
    if (!queued) {
        dpc->DpcData = q;
        dpc->SystemArgument1 = a1;
        dpc->SystemArgument2 = a2;
        dpc->DpcListEntry = NULL;
        if (dpc->Importance == 2 && q->head) {       /* HighImportance: first */
            dpc->DpcListEntry = q->head;
            q->head = dpc;
        } else {
            if (q->tail) q->tail->DpcListEntry = dpc;
            else q->head = dpc;
            q->tail = dpc;
        }
    }
    spin_unlock(&q->lock);
    if (!queued) KiRequestDispatchInterrupt();
    irq_restore(s);
    return !queued;
}

NT_API UINT8 nt_KeRemoveQueueDpc(NT_KDPC *dpc)
{
    IrqState s = irq_save();
    DpcQueue *q = dpc->DpcData;
    bool removed = false;
    if (q) {
        spin_lock(&q->lock);
        NT_KDPC *prev = NULL;
        for (NT_KDPC *d = q->head; d; prev = d, d = d->DpcListEntry) {
            if (d != dpc) continue;
            if (prev) prev->DpcListEntry = d->DpcListEntry;
            else q->head = d->DpcListEntry;
            if (q->tail == d) q->tail = prev;
            d->DpcData = NULL;
            removed = true;
            break;
        }
        spin_unlock(&q->lock);
    }
    irq_restore(s);
    return removed;
}

/* Wait until the DPCs queued now have run (every CPU's) */
NT_API void nt_KeFlushQueuedDpcs(void)
{
    for (UINT32 c = 0; c < g_cpu_count; c++)
        while (__atomic_load_n(&g_dpcq[c].head, __ATOMIC_ACQUIRE)) sched_yield();
}

void KiDispatchInterrupt(void)
{
    UINT8 old = KeIrql();
    KeIrqlSet(DISPATCH_LEVEL);
    DpcQueue *q = &g_dpcq[KiGetCurrentKpcr()->CpuNumber];
    UINT8 fx[512] __attribute__((aligned(16)));
    bool saved = false;
    for (;;) {
        spin_lock(&q->lock);
        NT_KDPC *d = q->head;
        if (d) {
            q->head = d->DpcListEntry;
            if (!q->head) q->tail = NULL;
            d->DpcData = NULL;
        }
        spin_unlock(&q->lock);
        if (!d) break;
        if (!saved) { __asm__ volatile ("fxsave64 (%0)" : : "r"(fx) : "memory"); saved = true; }
        NT_KDEFERRED_ROUTINE fn = (NT_KDEFERRED_ROUTINE)d->DeferredRoutine;
        void *ctx = d->DeferredContext, *a1 = d->SystemArgument1, *a2 = d->SystemArgument2;
        sti();
        fn(d, ctx, a1, a2);
        cli();
        if (KeIrql() != DISPATCH_LEVEL) {
            kprintf("[NT] IRQL_NOT_LESS_OR_EQUAL: DPC routine %p returned at IRQL %u\n", (void *)fn, KeIrql());
            KeIrqlSet(DISPATCH_LEVEL);
        }
    }
    if (saved) __asm__ volatile ("fxrstor64 (%0)" : : "r"(fx) : "memory");
    KeIrqlSet(old);
    sched_resched_ipi();                             /* (a switch put off at DISPATCH_LEVEL) */
}

/* -----------------------------------------------------------------------
 * Spin locks: KSPIN_LOCK is one pointer-sized word, bit 0 the lock
 * ----------------------------------------------------------------------- */
static void lock_word(NT_KSPIN_LOCK *l)
{
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {
        /* (a driver's lock is not waited for with the big kernel lock held:
         * its holder may be on another CPU taking an interrupt, which wants
         * the big lock, while this one would spin with it for ever) */
        uint32_t bkl = interrupts_enabled() ? bkl_drop() : 0;
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) __builtin_ia32_pause();
        bkl_restore(bkl);
    }
}

static void unlock_word(NT_KSPIN_LOCK *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static UINT8 raise_to_dpc(void)
{
    UINT8 old = KeIrql();
    if (old < DISPATCH_LEVEL) KeIrqlSet(DISPATCH_LEVEL);
    return old;
}

NT_API void nt_KeInitializeSpinLock(NT_KSPIN_LOCK *l) { *l = 0; }
NT_API UINT8 nt_KeTestSpinLock(NT_KSPIN_LOCK *l) { return !__atomic_load_n(l, __ATOMIC_RELAXED); }

NT_API UINT8 nt_KeAcquireSpinLockRaiseToDpc(NT_KSPIN_LOCK *l)
{
    UINT8 old = raise_to_dpc();
    lock_word(l);
    return old;
}

NT_API void nt_KeReleaseSpinLock(NT_KSPIN_LOCK *l, UINT8 old)
{
    unlock_word(l);
    KeIrqlSet(old);
}

NT_API void nt_KeAcquireSpinLockAtDpcLevel(NT_KSPIN_LOCK *l) { lock_word(l); }
NT_API void nt_KeReleaseSpinLockFromDpcLevel(NT_KSPIN_LOCK *l) { unlock_word(l); }

NT_API UINT8 nt_KeTryToAcquireSpinLockAtDpcLevel(NT_KSPIN_LOCK *l)
{
    return !__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE);
}

NT_API UINT8 nt_KeAcquireSpinLockForDpc(NT_KSPIN_LOCK *l) { return nt_KeAcquireSpinLockRaiseToDpc(l); }
NT_API void nt_KeReleaseSpinLockForDpc(NT_KSPIN_LOCK *l, UINT8 old) { nt_KeReleaseSpinLock(l, old); }

/* In-stack queued spin locks: the same lock word, the old IRQL in the handle */
NT_API void nt_KeAcquireInStackQueuedSpinLock(NT_KSPIN_LOCK *l, NT_KLOCK_QUEUE_HANDLE *h)
{
    h->LockQueue.Lock = l;
    h->LockQueue.Next = NULL;
    h->OldIrql = raise_to_dpc();
    lock_word(l);
}

NT_API void nt_KeReleaseInStackQueuedSpinLock(NT_KLOCK_QUEUE_HANDLE *h)
{
    unlock_word(h->LockQueue.Lock);
    KeIrqlSet(h->OldIrql);
}

NT_API void nt_KeAcquireInStackQueuedSpinLockAtDpcLevel(NT_KSPIN_LOCK *l, NT_KLOCK_QUEUE_HANDLE *h)
{
    h->LockQueue.Lock = l;
    h->LockQueue.Next = NULL;
    lock_word(l);
}

NT_API void nt_KeReleaseInStackQueuedSpinLockFromDpcLevel(NT_KLOCK_QUEUE_HANDLE *h) { unlock_word(h->LockQueue.Lock); }

/* The interlocked list helpers (interrupts off while the lock is held) */
static void list_lock(NT_KSPIN_LOCK *l, IrqState *s) { *s = irq_save(); lock_word(l); }
static void list_unlock(NT_KSPIN_LOCK *l, IrqState s) { unlock_word(l); irq_restore(s); }

NT_API INT64 nt_ExInterlockedAddLargeInteger(INT64 *addend, INT64 increment, NT_KSPIN_LOCK *lock)
{
    IrqState s;
    list_lock(lock, &s);
    INT64 previous = *addend;
    *addend = (INT64)((UINT64)previous + (UINT64)increment);
    list_unlock(lock, s);
    return previous;
}

NT_API NT_LIST_ENTRY *nt_ExInterlockedInsertHeadList(NT_LIST_ENTRY *head, NT_LIST_ENTRY *e, NT_KSPIN_LOCK *l)
{
    IrqState s;
    list_lock(l, &s);
    NT_LIST_ENTRY *first = head->Flink;
    e->Flink = first;
    e->Blink = head;
    first->Blink = e;
    head->Flink = e;
    list_unlock(l, s);
    return first == head ? NULL : first;
}

NT_API NT_LIST_ENTRY *nt_ExInterlockedInsertTailList(NT_LIST_ENTRY *head, NT_LIST_ENTRY *e, NT_KSPIN_LOCK *l)
{
    IrqState s;
    list_lock(l, &s);
    NT_LIST_ENTRY *last = head->Blink;
    e->Flink = head;
    e->Blink = last;
    last->Flink = e;
    head->Blink = e;
    list_unlock(l, s);
    return last == head ? NULL : last;
}

NT_API NT_LIST_ENTRY *nt_ExInterlockedRemoveHeadList(NT_LIST_ENTRY *head, NT_KSPIN_LOCK *l)
{
    IrqState s;
    list_lock(l, &s);
    NT_LIST_ENTRY *e = head->Flink;
    if (e == head) e = NULL;
    else {
        head->Flink = e->Flink;
        e->Flink->Blink = head;
    }
    list_unlock(l, s);
    return e;
}

/* -----------------------------------------------------------------------
 * Waiting: events, semaphores, timers
 * ----------------------------------------------------------------------- */
typedef struct Waiter Waiter;

typedef struct {
    NT_LIST_ENTRY link;
    Waiter *waiter;
} WaitLink;

struct Waiter {
    Thread *thread;
    void **objects;
    WaitLink *links;
    UINT32 count;
    bool wait_all;
    NTSTATUS status;
    volatile UINT32 done;
};

static KSpinLock g_disp = KSPINLOCK_INIT;

static void list_init(NT_LIST_ENTRY *h) { h->Flink = h->Blink = h; }

static void list_remove(NT_LIST_ENTRY *e)
{
    e->Blink->Flink = e->Flink;
    e->Flink->Blink = e->Blink;
    e->Flink = e->Blink = e;
}

static void header_init(NT_DISPATCHER_HEADER *h, UINT8 type, UINT8 size_dwords, int state)
{
    h->Type = type;
    h->Signalling = 0;
    h->Size = size_dwords;
    h->Reserved1 = 0;
    h->SignalState = state;
    list_init(&h->WaitListHead);
}

void NtKeInitializeThreadDispatcher(NT_KEVENT *dispatcher)
{
    header_init(&dispatcher->Header, NT_ThreadObject, sizeof(*dispatcher) / 4, 0);
}

/* KMUTANT.OwnerThread: past the dispatcher header and MutantListEntry */
static void **mutant_owner(NT_DISPATCHER_HEADER *h) { return (void **)((UINT8 *)h + 0x28); }

/* Test or consume availability for the waiting thread with g_disp held. */
static bool available(NT_DISPATCHER_HEADER *h, Thread *thread)
{
    return h->SignalState > 0 || (h->Type == NT_MutantObject && *mutant_owner(h) == thread);
}

static void consume(NT_DISPATCHER_HEADER *h, Thread *thread)
{
    if (h->Type == NT_MutantObject) {
        h->SignalState--;
        *mutant_owner(h) = thread;
    } else if (h->Type == NT_SynchronizationEvent || h->Type == NT_TimerSynchronizationObject) h->SignalState = 0;
    else if (h->Type == NT_SemaphoreObject) h->SignalState--;
}

static NTSTATUS test_wait(Waiter *w, UINT32 index)
{
    if (!w->wait_all) {
        NT_DISPATCHER_HEADER *h = w->objects[index];
        if (!available(h, w->thread)) return NT_STATUS_TIMEOUT;
        consume(h, w->thread);
        return NT_STATUS_WAIT_0 + (NTSTATUS)index;
    }
    for (UINT32 i = 0; i < w->count; i++)
        if (!available(w->objects[i], w->thread)) return NT_STATUS_TIMEOUT;
    for (UINT32 i = 0; i < w->count; i++) consume(w->objects[i], w->thread);
    return NT_STATUS_WAIT_0;
}

static void unlink_wait(Waiter *w)
{
    for (UINT32 i = 0; i < w->count; i++) list_remove(&w->links[i].link);
}

/* Complete only waits that can acquire every required object now. */
static void satisfy(NT_DISPATCHER_HEADER *h, int increment)
{
    NT_LIST_ENTRY *head = &h->WaitListHead;
    if (!head->Flink) list_init(head);
    NT_LIST_ENTRY *entry = head->Flink;
    while (entry != head && h->SignalState > 0) {
        WaitLink *link = (WaitLink *)entry;
        Waiter *w = link->waiter;
        entry = entry->Flink;
        NTSTATUS status = test_wait(w, (UINT32)(link - w->links));
        if (status == NT_STATUS_TIMEOUT) continue;

        unlink_wait(w);
        /* WaitAny may link twice to this object, invalidating the saved next. */
        if (entry != head && entry->Flink == entry) entry = head->Flink;
        w->status = status;
        __atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
        sched_unblock_boost(w->thread, increment);
    }
}

/* A wait's deadline from a Windows timeout: NULL waits for ever, a
 * negative one is relative, a positive one absolute system time
 * (100 ns units); UINT64_MAX for ever, 0 do not wait */
static UINT64 deadline(const INT64 *timeout)
{
    if (!timeout) return UINT64_MAX;
    INT64 t = *timeout;
    if (t < 0) return sched_tsc_after((UINT64)-t);
    UINT64 now = um_now_100ns();
    return (UINT64)t <= now ? 0 : sched_tsc_after((UINT64)t - now);
}

static NTSTATUS wait_dispatcher(UINT32 count, void **objects, int type, const INT64 *timeout)
{
    if (!count || count > 64 || (type != NT_WaitAny && type != NT_WaitAll)) return NT_STATUS_INVALID_PARAMETER;
    if (type == NT_WaitAll)
        for (UINT32 i = 1; i < count; i++)
            for (UINT32 j = 0; j < i; j++)
                if (objects[i] == objects[j]) return NT_STATUS_INVALID_PARAMETER;

    WaitLink links[count];
    Waiter w = { .thread = sched_current(), .objects = objects, .links = links,
                 .count = count, .wait_all = type == NT_WaitAll };
    UINT64 until = deadline(timeout);
    NtApcDeliver();
    IrqState s = spin_lock_irqsave(&g_disp);
    for (UINT32 i = 0; i < (w.wait_all ? 1u : count); i++) {
        NTSTATUS status = test_wait(&w, i);
        if (status != NT_STATUS_TIMEOUT) { spin_unlock_irqrestore(&g_disp, s); return status; }
    }
    if (!until) { spin_unlock_irqrestore(&g_disp, s); return NT_STATUS_TIMEOUT; }
    if (KeIrql() >= DISPATCH_LEVEL) {
        spin_unlock_irqrestore(&g_disp, s);
        kprintf("[NT] IRQL_NOT_LESS_OR_EQUAL: a wait at IRQL %u\n", KeIrql());
        return NT_STATUS_TIMEOUT;
    }
    for (UINT32 i = 0; i < count; i++) {
        NT_DISPATCHER_HEADER *h = objects[i];
        NT_LIST_ENTRY *head = &h->WaitListHead;
        if (!head->Flink) list_init(head);
        links[i].waiter = &w;
        links[i].link.Flink = head;
        links[i].link.Blink = head->Blink;
        head->Blink->Flink = &links[i].link;
        head->Blink = &links[i].link;
    }
    spin_unlock_irqrestore(&g_disp, s);
    for (;;) {
        sched_sleep_until_tsc_nt(&w.done, until);
        NtApcDeliver();
        s = spin_lock_irqsave(&g_disp);
        if (w.done) { spin_unlock_irqrestore(&g_disp, s); return w.status; }
        if (until != UINT64_MAX && rdtsc() >= until) {
            unlink_wait(&w);
            spin_unlock_irqrestore(&g_disp, s);
            return NT_STATUS_TIMEOUT;
        }
        spin_unlock_irqrestore(&g_disp, s);             /* (woken early: wait on) */
    }
}

static NTSTATUS wait_one(void *object, const INT64 *timeout)
{
    return wait_dispatcher(1, &object, NT_WaitAny, timeout);
}

NT_API NT_STATUS nt_KeWaitForSingleObject(void *obj, int reason, char mode, UINT8 alertable, const INT64 *timeout)
{
    (void)reason; (void)mode; (void)alertable;
    NtDriverTrace trace = NtDriverTraceBlockingCall((UINT64)(uintptr_t)__builtin_return_address(0),
                                                   "KeWaitForSingleObject", false);
    if (trace.id) {
        NtDriverTracePoint(trace, "object", (UINT64)(uintptr_t)obj);
        NtDriverTracePoint(trace, "timeout-100ns", timeout ? (UINT64)*timeout : UINT64_MAX);
        NtDriverTracePoint(trace, "has-timeout", timeout != NULL);
    }
    NT_STATUS status = wait_one(obj, timeout);
    NtDriverTraceEnd(trace, status);
    return status;
}

NT_API NT_STATUS nt_KeDelayExecutionThread(char mode, UINT8 alertable, const INT64 *interval)
{
    (void)mode; (void)alertable;
    NtDriverTrace trace = NtDriverTraceBlockingCall((UINT64)(uintptr_t)__builtin_return_address(0),
                                                   "KeDelayExecutionThread", true);
    if (trace.id) NtDriverTracePoint(trace, "interval-100ns", interval ? (UINT64)*interval : UINT64_MAX);
    UINT64 until = deadline(interval);
    NtApcDeliver();
    while (until && KeIrql() < DISPATCH_LEVEL && rdtsc() < until) {
        sched_sleep_until_tsc_nt(NULL, until);
        NtApcDeliver();
    }
    NtDriverTraceEnd(trace, NT_STATUS_SUCCESS);
    return NT_STATUS_SUCCESS;
}

NT_API void nt_KeInitializeEvent(NT_KEVENT *ev, int type, UINT8 state)
{
    header_init(&ev->Header, (UINT8)type, sizeof(*ev) / 4, state ? 1 : 0);
}

NT_API int nt_KeSetEvent(NT_KEVENT *ev, int increment, UINT8 wait)
{
    (void)increment; (void)wait;
    IrqState s = spin_lock_irqsave(&g_disp);
    int prev = ev->Header.SignalState;
    ev->Header.SignalState = 1;
    satisfy(&ev->Header, BOOST_NONE);
    spin_unlock_irqrestore(&g_disp, s);
    return prev;
}

NT_API int nt_KeResetEvent(NT_KEVENT *ev)
{
    IrqState s = spin_lock_irqsave(&g_disp);
    int previous = __atomic_exchange_n(&ev->Header.SignalState, 0, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&g_disp, s);
    return previous;
}

NT_API int nt_KePulseEvent(NT_KEVENT *ev, int increment, UINT8 wait)
{
    (void)wait;  /* As with KeSetEvent, the dispatcher does not defer the IRQL restore. */
    IrqState s = spin_lock_irqsave(&g_disp);
    int previous = ev->Header.SignalState;
    if (!previous) {
        ev->Header.SignalState = 1;
        satisfy(&ev->Header, increment);
    }
    ev->Header.SignalState = 0;
    spin_unlock_irqrestore(&g_disp, s);
    return previous;
}

NT_API void nt_KeClearEvent(NT_KEVENT *ev) { (void)nt_KeResetEvent(ev); }
NT_API int nt_KeReadStateEvent(NT_KEVENT *ev) { return __atomic_load_n(&ev->Header.SignalState, __ATOMIC_ACQUIRE); }

NT_API void nt_KeInitializeSemaphore(NT_KSEMAPHORE *sem, int count, int limit)
{
    header_init(&sem->Header, NT_SemaphoreObject, sizeof(*sem) / 4, count);
    sem->Limit = limit;
}

NT_API int nt_KeReleaseSemaphore(NT_KSEMAPHORE *sem, int increment, int adjustment, UINT8 wait)
{
    (void)increment; (void)wait;
    IrqState s = spin_lock_irqsave(&g_disp);
    int prev = sem->Header.SignalState;
    if (adjustment <= 0 || prev + adjustment > sem->Limit) {
        spin_unlock_irqrestore(&g_disp, s);
        kprintf("[NT] KeReleaseSemaphore: STATUS_SEMAPHORE_LIMIT_EXCEEDED (count %d + %d, limit %d)\n", prev, adjustment,
                sem->Limit);
        return prev;
    }
    sem->Header.SignalState = prev + adjustment;
    satisfy(&sem->Header, BOOST_NONE);
    spin_unlock_irqrestore(&g_disp, s);
    return prev;
}

NT_API int nt_KeReadStateSemaphore(NT_KSEMAPHORE *sem) { return sem->Header.SignalState; }

/* -----------------------------------------------------------------------
 * Timers: the armed ones in a list (g_disp), due at a clock tick
 * (DueTime: NovaOS keeps the tick count it is due at)
 * ----------------------------------------------------------------------- */
static NT_LIST_ENTRY g_timers = { &g_timers, &g_timers };
static volatile UINT32 g_timer_count;

#define TICK_100NS  100000ull                         /* 10 ms */

NT_API void nt_KeInitializeTimerEx(NT_KTIMER *t, int type)
{
    header_init(&t->Header, type ? NT_TimerSynchronizationObject : NT_TimerNotificationObject, sizeof(*t) / 4, 0);
    t->DueTime = 0;
    t->TimerListEntry.Flink = t->TimerListEntry.Blink = NULL;
    t->Dpc = NULL;
    t->Period = 0;
}

NT_API void nt_KeInitializeTimer(NT_KTIMER *t) { nt_KeInitializeTimerEx(t, 0); }

/* (g_disp held) */
static bool timer_unlink(NT_KTIMER *t)
{
    if (!t->TimerListEntry.Flink) return false;
    list_remove(&t->TimerListEntry);
    t->TimerListEntry.Flink = t->TimerListEntry.Blink = NULL;
    __atomic_fetch_sub(&g_timer_count, 1, __ATOMIC_RELAXED);
    return true;
}

static UINT64 due_tick(INT64 due)
{
    UINT64 rel;
    if (due < 0) rel = (UINT64)-due;
    else {
        UINT64 now = um_now_100ns();
        rel = (UINT64)due > now ? (UINT64)due - now : 0;
    }
    /* (the tick now is partly gone: one more, so a timer never goes off early) */
    return sched_ticks() + (rel + TICK_100NS - 1) / TICK_100NS + 1;
}

NT_API UINT8 nt_KeSetTimerEx(NT_KTIMER *t, INT64 due, int period_ms, NT_KDPC *dpc)
{
    IrqState s = spin_lock_irqsave(&g_disp);
    bool was = timer_unlink(t);
    t->Header.SignalState = 0;
    t->DueTime = due_tick(due);
    t->Period = period_ms > 0 ? (unsigned)period_ms : 0;
    t->Dpc = dpc;
    NT_LIST_ENTRY *last = g_timers.Blink;
    t->TimerListEntry.Flink = &g_timers;
    t->TimerListEntry.Blink = last;
    last->Flink = &t->TimerListEntry;
    g_timers.Blink = &t->TimerListEntry;
    __atomic_fetch_add(&g_timer_count, 1, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&g_disp, s);
    return was;
}

NT_API UINT8 nt_KeSetTimer(NT_KTIMER *t, INT64 due, NT_KDPC *dpc) { return nt_KeSetTimerEx(t, due, 0, dpc); }

NT_API UINT8 nt_KeCancelTimer(NT_KTIMER *t)
{
    IrqState s = spin_lock_irqsave(&g_disp);
    bool was = timer_unlink(t);
    spin_unlock_irqrestore(&g_disp, s);
    return was;
}

NT_API UINT8 nt_KeReadStateTimer(NT_KTIMER *t) { return t->Header.SignalState > 0; }

void KiTimerTick(UINT64 tick)
{
    if (!__atomic_load_n(&g_timer_count, __ATOMIC_RELAXED)) return;
    spin_lock(&g_disp);                              /* (interrupts are off: the clock interrupt) */
    for (NT_LIST_ENTRY *e = g_timers.Flink; e != &g_timers;) {
        NT_KTIMER *t = (NT_KTIMER *)((UINT8 *)e - __builtin_offsetof(NT_KTIMER, TimerListEntry));
        e = e->Flink;
        if (t->DueTime > tick) continue;
        timer_unlink(t);
        t->Header.SignalState = 1;
        satisfy(&t->Header, BOOST_NONE);
        if (t->Period) {                             /* periodic: armed again */
            t->DueTime = tick + (t->Period + 9) / 10;
            NT_LIST_ENTRY *last = g_timers.Blink;
            t->TimerListEntry.Flink = &g_timers;
            t->TimerListEntry.Blink = last;
            last->Flink = &t->TimerListEntry;
            g_timers.Blink = &t->TimerListEntry;
            __atomic_fetch_add(&g_timer_count, 1, __ATOMIC_RELAXED);
        }
        if (t->Dpc) {
            UINT64 now = um_now_100ns();
            nt_KeInsertQueueDpc(t->Dpc, (void *)(uintptr_t)(UINT32)now, (void *)(uintptr_t)(now >> 32));
        }
    }
    spin_unlock(&g_disp);
}

/* -----------------------------------------------------------------------
 * Fast mutexes (APC_LEVEL while held) and critical regions
 * ----------------------------------------------------------------------- */
static void fm_acquire(NT_FAST_MUTEX *m)
{
    while (!(__atomic_fetch_and(&m->Count, ~1, __ATOMIC_ACQUIRE) & 1)) {
        __atomic_fetch_add(&m->Contention, 1, __ATOMIC_RELAXED);
        if (!(__atomic_load_n(&m->Count, __ATOMIC_ACQUIRE) & 1)) wait_one(&m->Event.Header, NULL);
        __atomic_fetch_sub(&m->Contention, 1, __ATOMIC_RELAXED);
    }
    m->Owner = sched_current();
}

static void fm_release(NT_FAST_MUTEX *m)
{
    m->Owner = NULL;
    __atomic_fetch_or(&m->Count, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&m->Contention, __ATOMIC_ACQUIRE)) nt_KeSetEvent(&m->Event, 0, 0);
}

NT_API void nt_ExAcquireFastMutex(NT_FAST_MUTEX *m)
{
    UINT8 old = KeIrql();
    if (old < APC_LEVEL) KeIrqlSet(APC_LEVEL);
    fm_acquire(m);
    m->OldIrql = old;
}

NT_API void nt_ExReleaseFastMutex(NT_FAST_MUTEX *m)
{
    UINT8 old = (UINT8)m->OldIrql;
    fm_release(m);
    KeIrqlSet(old);
}

NT_API UINT8 nt_ExTryToAcquireFastMutex(NT_FAST_MUTEX *m)
{
    UINT8 old = KeIrql();
    if (old < APC_LEVEL) KeIrqlSet(APC_LEVEL);
    if (!(__atomic_fetch_and(&m->Count, ~1, __ATOMIC_ACQUIRE) & 1)) { KeIrqlSet(old); return 0; }
    m->Owner = sched_current();
    m->OldIrql = old;
    return 1;
}

NT_API void nt_ExAcquireFastMutexUnsafe(NT_FAST_MUTEX *m) { fm_acquire(m); }
NT_API void nt_ExReleaseFastMutexUnsafe(NT_FAST_MUTEX *m) { fm_release(m); }

NT_API void nt_KeEnterCriticalRegion(void);
NT_API void nt_KeLeaveCriticalRegion(void);

NT_API void nt_ExEnterCriticalRegionAndAcquireFastMutexUnsafe(NT_FAST_MUTEX *m)
{
    nt_KeEnterCriticalRegion();
    fm_acquire(m);
}

NT_API void nt_ExReleaseFastMutexUnsafeAndLeaveCriticalRegion(NT_FAST_MUTEX *m)
{
    fm_release(m);
    nt_KeLeaveCriticalRegion();
}

/* Windows 8 and later use fast mutex semantics for guarded mutexes. */
NT_API void nt_KeInitializeGuardedMutex(NT_FAST_MUTEX *m)
{
    memset(m, 0, sizeof(*m));
    m->Count = 1;
    nt_KeInitializeEvent(&m->Event, NT_SynchronizationEvent, 0);
}

NT_API void nt_KeAcquireGuardedMutex(NT_FAST_MUTEX *m) { nt_ExAcquireFastMutex(m); }
NT_API void nt_KeReleaseGuardedMutex(NT_FAST_MUTEX *m) { nt_ExReleaseFastMutex(m); }

/* -----------------------------------------------------------------------
 * Executive push locks and rundown protection. Both objects are one
 * pointer-sized word, allocated and often zeroed inline by the driver.
 * Keep waiters off that word so the uncontended encoding remains usable
 * by the native driver's inline operations.
 * ----------------------------------------------------------------------- */
enum {
    PUSH_LOCKED = 1, PUSH_SHARE = 16,
    RUNDOWN_ACTIVE = 1, RUNDOWN_REF = 2,
    EXEC_WAIT_BUCKETS = 64,
};
enum PushReleaseMode { PUSH_EXCLUSIVE, PUSH_SHARED, PUSH_EITHER };

static WaitQueue exec_waiters[EXEC_WAIT_BUCKETS];

static WaitQueue *exec_waitq(const UINT64 *word)
{
    uintptr_t slot = (uintptr_t)word / sizeof(*word);
    return &exec_waiters[(slot ^ (slot >> 6)) % EXEC_WAIT_BUCKETS];
}

static bool push_try(UINT64 *lock, bool shared)
{
    UINT64 value = __atomic_load_n(lock, __ATOMIC_RELAXED);
    for (;;) {
        if (value && (!shared || value < PUSH_SHARE || value > UINT64_MAX - PUSH_SHARE))
            return false;
        UINT64 held = shared ? (value + PUSH_SHARE) | PUSH_LOCKED : PUSH_LOCKED;
        if (__atomic_compare_exchange_n(lock, &value, held, true,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
    }
}

static void push_acquire(UINT64 *lock, bool shared)
{
    WaitQueue *q = exec_waitq(lock);
    for (;;) {
        UINT32 generation = waitq_gen(q);
        if (push_try(lock, shared)) return;
        /* An inline unlock outside the exported DDIs does not wake the queue. */
        waitq_wait(q, generation, 1);
    }
}

static void push_release(UINT64 *lock, enum PushReleaseMode mode)
{
    UINT64 value = __atomic_load_n(lock, __ATOMIC_RELAXED), remaining;
    do {
        if (!value || (mode == PUSH_EXCLUSIVE && value != PUSH_LOCKED) ||
            (mode == PUSH_SHARED && value < PUSH_SHARE)) return;
        remaining = value < 2 * PUSH_SHARE ? 0 : value - PUSH_SHARE;
    } while (!__atomic_compare_exchange_n(lock, &value, remaining, true,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    if (!remaining) waitq_wake(exec_waitq(lock));
}

NT_API void nt_ExAcquirePushLockExclusiveEx(UINT64 *lock, UINT32 flags)
{
    (void)flags;
    push_acquire(lock, false);
}

NT_API void nt_ExAcquirePushLockSharedEx(UINT64 *lock, UINT32 flags)
{
    (void)flags;
    push_acquire(lock, true);
}

NT_API UINT8 nt_ExTryAcquirePushLockExclusiveEx(UINT64 *lock, UINT32 flags)
{
    (void)flags;
    return push_try(lock, false);
}

NT_API UINT8 nt_ExTryAcquirePushLockSharedEx(UINT64 *lock, UINT32 flags)
{
    (void)flags;
    return push_try(lock, true);
}

NT_API void nt_ExReleasePushLockExclusiveEx(UINT64 *lock, UINT32 flags)
{
    (void)flags;
    push_release(lock, PUSH_EXCLUSIVE);
}

NT_API void nt_ExReleasePushLockSharedEx(UINT64 *lock, UINT32 flags)
{
    (void)flags;
    push_release(lock, PUSH_SHARED);
}

NT_API void nt_ExReleasePushLockEx(UINT64 *lock, UINT32 flags)
{
    (void)flags;
    push_release(lock, PUSH_EITHER);
}

NT_API void nt_ExInitializeRundownProtection(UINT64 *ref)
{
    __atomic_store_n(ref, 0, __ATOMIC_RELAXED);
}

NT_API UINT8 nt_ExAcquireRundownProtection(UINT64 *ref)
{
    UINT64 value = __atomic_load_n(ref, __ATOMIC_RELAXED);
    do {
        if ((value & RUNDOWN_ACTIVE) || value > UINT64_MAX - RUNDOWN_REF) return 0;
    } while (!__atomic_compare_exchange_n(ref, &value, value + RUNDOWN_REF, true,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    return 1;
}

NT_API void nt_ExReleaseRundownProtection(UINT64 *ref)
{
    UINT64 value = __atomic_load_n(ref, __ATOMIC_RELAXED);
    do {
        if (value < RUNDOWN_REF) return;
    } while (!__atomic_compare_exchange_n(ref, &value, value - RUNDOWN_REF, true,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    if (value == (RUNDOWN_REF | RUNDOWN_ACTIVE)) waitq_wake(exec_waitq(ref));
}

NT_API void nt_ExWaitForRundownProtectionRelease(UINT64 *ref)
{
    __atomic_fetch_or(ref, RUNDOWN_ACTIVE, __ATOMIC_ACQ_REL);
    WaitQueue *q = exec_waitq(ref);
    for (;;) {
        UINT32 generation = waitq_gen(q);
        if (__atomic_load_n(ref, __ATOMIC_ACQUIRE) == RUNDOWN_ACTIVE) return;
        waitq_wait(q, generation, 1);
    }
}

/* -----------------------------------------------------------------------
 * Time and processors
 * ----------------------------------------------------------------------- */
NT_API UINT32 nt_KeQueryTimeIncrement(void) { return (UINT32)TICK_100NS; }

NT_API UINT32 nt_ExSetTimerResolution(UINT32 desired, UINT8 set)
{
    /* There is only one supported timer resolution. */
    (void)desired;
    (void)set;
    return nt_KeQueryTimeIncrement();
}

NT_API UINT8 nt_KeInvalidateAllCaches(void)
{
    smp_invalidate_caches();
    return 1;
}

NT_API void nt_KeInvalidateRangeAllCaches(void *base, UINT32 length)
{
    if (!length) return;
    CpuidResult features = cpuid(1, 0);
    UINT32 line = ((features.ebx >> 8) & 0xff) * 8;
    UINT64 address = (UINT64)(uintptr_t)base;
    if (!(features.edx & (1u << 19)) || !line || (line & (line - 1)) ||
        length - 1 > UINT64_MAX - address) {
        smp_invalidate_caches();
        return;
    }

    /* CLFLUSH is coherent across processors and aliases of each line. */
    UINT64 mask = (UINT64)line - 1;
    UINT64 last = (address + length - 1) & ~mask;
    __asm__ volatile ("mfence" ::: "memory");
    for (UINT64 at = address & ~mask;; at += line) {
        __asm__ volatile ("clflush (%0)" :: "r"((uintptr_t)at) : "memory");
        if (at == last) break;
    }
    __asm__ volatile ("mfence" ::: "memory");
}

NT_API INT64 nt_KeQueryPerformanceCounter(INT64 *freq)
{
    if (freq) *freq = (INT64)(g_tsc_per_tick * 100);
    return (INT64)rdtsc();
}

NT_API void nt_KeQuerySystemTimePrecise(INT64 *t) { *t = (INT64)um_now_100ns(); }
NT_API UINT64 nt_KeQueryInterruptTimePrecise(UINT64 *qpc)
{
    UINT64 tsc = rdtsc();
    if (qpc) *qpc = tsc;
    return g_tsc_per_tick ? tsc / g_tsc_per_tick * TICK_100NS + tsc % g_tsc_per_tick * TICK_100NS / g_tsc_per_tick : 0;
}

NT_API UINT32 nt_KeGetCurrentProcessorNumberEx(void *number)
{
    UINT32 cpu = KiGetCurrentKpcr()->CpuNumber;
    if (number) {                                    /* PROCESSOR_NUMBER: Group, Number, Reserved */
        UINT16 *g = number;
        g[0] = 0;
        ((UINT8 *)number)[2] = (UINT8)cpu;
        ((UINT8 *)number)[3] = 0;
    }
    return cpu;
}

NT_API UINT32 nt_KeQueryActiveProcessorCountEx(UINT16 group)
{
    return group == 0 || group == 0xFFFF ? g_cpu_count : 0;
}

NT_API UINT64 nt_KeQueryActiveProcessors(void)
{
    return g_cpu_count >= 64 ? ~(UINT64)0 : ((UINT64)1 << g_cpu_count) - 1;
}

NT_API UINT32 nt_KeQueryActiveProcessorCount(UINT64 *mask)
{
    if (mask) *mask = nt_KeQueryActiveProcessors();
    return nt_KeQueryActiveProcessorCountEx(0);
}

/* PROCESSOR_NUMBER (Group, Number, Reserved) <-> a system-wide index: one
 * group, so the index is the number */
NT_API UINT32 nt_KeGetProcessorIndexFromNumber(const void *number)
{
    const UINT8 *n = number;
    return n && !*(const UINT16 *)n && n[2] < g_cpu_count ? n[2] : 0xFFFFFFFFu;    /* (INVALID_PROCESSOR_INDEX) */
}

NT_API NT_STATUS nt_KeGetProcessorNumberFromIndex(UINT32 index, void *number)
{
    if (!number || index >= g_cpu_count) return NT_STATUS_INVALID_PARAMETER;
    *(UINT16 *)number = 0;
    ((UINT8 *)number)[2] = (UINT8)index;
    ((UINT8 *)number)[3] = 0;
    return NT_STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * KeBugCheckEx: a driver found the system in a state it cannot go on in
 * ----------------------------------------------------------------------- */
NT_API void nt_KeBugCheckEx(UINT32 code, UINT64 p1, UINT64 p2, UINT64 p3, UINT64 p4)
{
    extern UINT64 nt_KiBugCheckData[5];
    nt_KiBugCheckData[0] = code; nt_KiBugCheckData[1] = p1; nt_KiBugCheckData[2] = p2;
    nt_KiBugCheckData[3] = p3; nt_KiBugCheckData[4] = p4;
    KPANIC("*** STOP: 0x%08x (0x%016llx, 0x%016llx, 0x%016llx, 0x%016llx) from a driver (return address %p)",
           code, (unsigned long long)p1, (unsigned long long)p2, (unsigned long long)p3, (unsigned long long)p4,
           __builtin_return_address(0));
}

NT_API void nt_KeBugCheck(UINT32 code) { nt_KeBugCheckEx(code, 0, 0, 0, 0); }

/* -----------------------------------------------------------------------
 * Step 30.2 part 2: mutexes (KMUTEX), multi-object waits, processor
 * count, interrupt synchronization, the debugger flags and the bug-check
 * data a driver reads
 * ----------------------------------------------------------------------- */

/* KMUTEX / KMUTANT: a recursive mutex.  Acquire is through
 * KeWaitForSingleObject or KeWaitForMultipleObjects;
 * release gives it back, and satisfy() hands ownership to a waiter. */
NT_API void nt_KeInitializeMutex(NT_KMUTEX *m, UINT32 level)
{
    (void)level;
    header_init(&m->Header, NT_MutantObject, sizeof(*m) / 4, 1);     /* 1 = free */
    m->MutantListEntry.Flink = m->MutantListEntry.Blink = &m->MutantListEntry;
    m->OwnerThread = NULL;
}

NT_API int nt_KeReadStateMutex(NT_KMUTEX *m) { return m->Header.SignalState; }
NT_API int nt_KeReadStateMutant(NT_KMUTEX *m) { return m->Header.SignalState; }

NT_API int nt_KeReleaseMutex(NT_KMUTEX *m, UINT8 wait)
{
    (void)wait;
    IrqState s = spin_lock_irqsave(&g_disp);
    int prev = m->Header.SignalState;
    if (m->OwnerThread != (void *)sched_current()) {
        spin_unlock_irqrestore(&g_disp, s);
        kprintf("[NT] KeReleaseMutex: not held by the calling thread (STATUS_MUTANT_NOT_OWNED)\n");
        return prev;
    }
    if (++m->Header.SignalState == 1) {              /* fully released: free, then a waiter may take it */
        m->OwnerThread = NULL;
        satisfy(&m->Header, BOOST_NONE);
    }
    spin_unlock_irqrestore(&g_disp, s);
    return prev;
}

NT_API NT_STATUS nt_KeWaitForMultipleObjects(UINT32 count, void **objs, int type, int reason, char mode,
                                             UINT8 alertable, const INT64 *timeout, NT_KWAIT_BLOCK *blocks)
{
    (void)reason; (void)mode; (void)alertable; (void)blocks;
    NtDriverTrace trace = NtDriverTraceBlockingCall((UINT64)(uintptr_t)__builtin_return_address(0),
                                                   "KeWaitForMultipleObjects", false);
    if (trace.id) {
        NtDriverTracePoint(trace, "objects", count);
        NtDriverTracePoint(trace, "wait-type", type);
        NtDriverTracePoint(trace, "timeout-100ns", timeout ? (UINT64)*timeout : UINT64_MAX);
        NtDriverTracePoint(trace, "has-timeout", timeout != NULL);
    }
    NT_STATUS status = wait_dispatcher(count, objs, type, timeout);
    NtDriverTraceEnd(trace, status);
    return status;
}

/* KeNumberProcessors: a data export (the active CPU count, as a CCHAR),
 * kept current by NtKeInit and when a CPU comes online. */
char nt_KeNumberProcessors = 1;

/* The debugger flags a driver reads: no kernel debugger is attached. */
UINT8  nt_KdDebuggerEnabled = 0;
UINT8  nt_KdDebuggerNotPresent = 1;
NT_API UINT8 nt_KdRefreshDebuggerNotPresent(void) { return nt_KdDebuggerNotPresent; }

/* KiBugCheckData[5]: the bug-check code and parameters of the last stop,
 * which a driver's bug-check callback reads.  Set by KeBugCheckEx. */
UINT64 nt_KiBugCheckData[5];

/* Called from NtDrvInit once the CPUs are up */
void NtKeInit(void)
{
    nt_KeNumberProcessors = (char)(g_cpu_count ? g_cpu_count : 1);
    for (int i = 0; i < 5; i++) nt_KiBugCheckData[i] = 0;
}
