/* The kernel APC queue for threads used by WDM drivers. */
#include "nt.h"
#include "../mm/vmm.h"
#include "../ke/irql.h"
#include "../ke/scheduler.h"
#include "../ke/spinlock.h"
#include "../lib/string.h"

typedef struct NtApc NtApc;
typedef void (NT_API *ApcNormalRoutine)(void *, void *, void *);
typedef void (NT_API *ApcKernelRoutine)(NtApc *, ApcNormalRoutine *, void **, void **, void **);
typedef void (NT_API *ApcRundownRoutine)(NtApc *);

struct NtApc {
    UINT8 type, spare, size, spare2;
    UINT32 spare3;
    void *thread;
    NT_LIST_ENTRY list;
    ApcKernelRoutine kernel;
    ApcRundownRoutine rundown;
    ApcNormalRoutine normal;
    void *context, *arg1, *arg2;
    UINT8 environment, mode, inserted;
};

_Static_assert(sizeof(NtApc) == 0x58 &&
               __builtin_offsetof(NtApc, kernel) == 0x20 &&
               __builtin_offsetof(NtApc, inserted) == 0x52, "x64 KAPC layout");

typedef struct NtApcEntry {
    struct NtApcEntry *next;
    NtApc *apc;
    NtDriver *driver;
    void *arg1, *arg2;
} NtApcEntry;

static KSpinLock g_apc_lock = KSPINLOCK_INIT;

NT_API void nt_KeInitializeApc(NtApc *apc, void *thread, int environment, ApcKernelRoutine kernel,
                               ApcRundownRoutine rundown, ApcNormalRoutine normal, char mode,
                               void *context)
{
    memset(apc, 0, sizeof(*apc));
    apc->type = 18;                         /* ApcObject */
    apc->size = sizeof(*apc);
    apc->thread = thread;
    apc->kernel = kernel;
    apc->rundown = rundown;
    apc->normal = normal;
    apc->context = normal ? context : NULL;
    apc->mode = normal ? mode : 0;
    apc->environment = (UINT8)environment;
}

bool NtApcQueueThread(Thread *thread, void *opaque)
{
    NtApcEntry *entry = opaque;
    NtApc *apc = entry->apc;
    IrqState irq = spin_lock_irqsave(&g_apc_lock);
    if (thread->nt_apc_exiting || apc->inserted) {
        spin_unlock_irqrestore(&g_apc_lock, irq);
        return false;
    }
    apc->arg1 = entry->arg1;
    apc->arg2 = entry->arg2;
    apc->inserted = 1;
    if (!apc->normal) {
        NtApcEntry **link = &thread->nt_apc_head;
        while (*link && !(*link)->apc->normal) link = &(*link)->next;
        entry->next = *link;
        *link = entry;
    } else if (thread->nt_apc_tail) {
        thread->nt_apc_tail->next = entry;
    } else {
        thread->nt_apc_head = entry;
    }
    if (!entry->next) thread->nt_apc_tail = entry;
    __atomic_add_fetch(apc->normal ? &thread->nt_apc_normal : &thread->nt_apc_special, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&g_apc_lock, irq);
    sched_wake_nt_apc(thread);
    return true;
}

NT_API UINT8 nt_KeInsertQueueApc(NtApc *apc, void *arg1, void *arg2, int increment)
{
    (void)increment;
    if (!apc || apc->type != 18 || !apc->thread || !apc->kernel || apc->mode != 0 ||
        apc->environment == 1 || apc->environment > 3 || KeIrql() > DISPATCH_LEVEL)
        return 0;

    NtApcEntry *entry = kzalloc(sizeof(*entry));
    if (!entry) return 0;

    NtDriver *driver = NtIoPinDriverCode((UINT64)(uintptr_t)apc->kernel);
    if (!driver) {
        kfree(entry);
        return 0;
    }
    entry->apc = apc;
    entry->driver = driver;
    entry->arg1 = arg1;
    entry->arg2 = arg2;

    Thread *current = sched_current();
    bool self = apc->thread == current;
    bool queued = self ? NtApcQueueThread(current, entry) : NtPsQueueThreadApc(apc->thread, entry);
    if (!queued) {
        kfree(entry);
        NtIoReleaseDriver(driver);
    } else if (self) {
        NtApcDeliver();
    }
    return queued;
}

bool NtApcPending(const Thread *thread)
{
    return __atomic_load_n(&thread->nt_apc_special, __ATOMIC_ACQUIRE) ||
           (!thread->nt_apc_disable && !thread->nt_apc_in_progress &&
            __atomic_load_n(&thread->nt_apc_normal, __ATOMIC_ACQUIRE));
}

static NtApcEntry *take_apc(Thread *thread, bool rundown)
{
    IrqState irq = spin_lock_irqsave(&g_apc_lock);
    if (rundown) thread->nt_apc_exiting = true;
    NtApcEntry *entry = thread->nt_apc_head;
    if (entry && !rundown && entry->apc->normal && (thread->nt_apc_disable || thread->nt_apc_in_progress))
        entry = NULL;
    if (entry) {
        thread->nt_apc_head = entry->next;
        if (!entry->next) thread->nt_apc_tail = NULL;
        entry->apc->inserted = 0;
        __atomic_sub_fetch(entry->apc->normal ? &thread->nt_apc_normal : &thread->nt_apc_special,
                           1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_apc_lock, irq);
    return entry;
}

void NtApcDeliver(void)
{
    Thread *thread = sched_current();
    if (!thread || KeIrql() != PASSIVE_LEVEL || !interrupts_enabled() ||
        !NtApcPending(thread) || thread->nt_attach)
        return;

    NtApcEntry *entry;
    while ((entry = take_apc(thread, false))) {
        NtApc *apc = entry->apc;
        ApcNormalRoutine normal = apc->normal;
        void *context = apc->context, *arg1 = entry->arg1, *arg2 = entry->arg2;
        /* The kernel routine may free the KAPC. Its inputs are now local. */
        KeIrqlSet(APC_LEVEL);
        apc->kernel(apc, &normal, &context, &arg1, &arg2);
        KeIrqlSet(PASSIVE_LEVEL);
        if (normal) {
            thread->nt_apc_in_progress = true;
            normal(context, arg1, arg2);
            thread->nt_apc_in_progress = false;
        }
        NtIoReleaseDriver(entry->driver);
        kfree(entry);
    }
}

void NtApcRundown(Thread *thread)
{
    NtApcEntry *entry;
    while ((entry = take_apc(thread, true))) {
        if (entry->apc->rundown && KeIrql() == PASSIVE_LEVEL && interrupts_enabled())
            entry->apc->rundown(entry->apc);
        NtIoReleaseDriver(entry->driver);
        kfree(entry);
    }
}

NT_API void nt_KeEnterCriticalRegion(void)
{
    Thread *thread = sched_current();
    if (thread) thread->nt_apc_disable++;
}

NT_API void nt_KeLeaveCriticalRegion(void)
{
    Thread *thread = sched_current();
    if (thread && thread->nt_apc_disable && --thread->nt_apc_disable == 0)
        NtApcDeliver();
}

NT_API UINT8 nt_KeAreApcsDisabled(void)
{
    Thread *thread = sched_current();
    return thread && thread->nt_apc_disable;
}

NT_API UINT8 nt_KeAreAllApcsDisabled(void)
{
    /* A critical region suppresses normal APCs only. Guarded mutexes
     * use fast-mutex semantics on Windows 8 and later and raise IRQL. */
    return KeIrql() >= APC_LEVEL;
}
