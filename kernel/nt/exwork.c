/* Executive work items retain Windows' embedded-list layout. The queued
 * routine runs on a system worker at PASSIVE_LEVEL. */
#include "nt.h"
#include "ntapi.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../ke/spinlock.h"

typedef void (NT_API *ExWorkRoutine)(void *);

typedef struct {
    NT_LIST_ENTRY list;
    ExWorkRoutine routine;
    void *parameter;
} ExWorkItem;

typedef struct {
    NT_LIST_ENTRY items;
    NT_KEVENT wake;
    bool started;
} ExWorkQueue;

static ExWorkQueue queues[3];
static KSpinLock queue_lock = KSPINLOCK_INIT;

_Static_assert(sizeof(ExWorkItem) == 0x20 && __builtin_offsetof(ExWorkItem, routine) == 0x10,
               "Windows x64 WORK_QUEUE_ITEM layout");

static void ex_worker(void *arg)
{
    ExWorkQueue *queue = arg;
    for (;;) {
        nt_KeWaitForSingleObject(&queue->wake, 0, 0, 0, NULL);
        for (;;) {
            IrqState flags = spin_lock_irqsave(&queue_lock);
            NT_LIST_ENTRY *head = &queue->items, *link = head->Flink;
            if (link == head) {
                spin_unlock_irqrestore(&queue_lock, flags);
                break;
            }
            head->Flink = link->Flink;
            link->Flink->Blink = head;
            ExWorkItem *item = (ExWorkItem *)link;
            ExWorkRoutine routine = item->routine;
            void *parameter = item->parameter;
            item->list = (NT_LIST_ENTRY){0};
            spin_unlock_irqrestore(&queue_lock, flags);
            routine(parameter);
        }
    }
}

void NtExWorkerInit(void)
{
    static const char *names[] = {"nt-ex-critical", "nt-ex-delayed", "nt-ex-hyper"};
    static const int priorities[] = {13, 12, 15};
    for (unsigned i = 0; i < sizeof(queues) / sizeof(queues[0]); i++) {
        ExWorkQueue *queue = &queues[i];
        queue->items.Flink = queue->items.Blink = &queue->items;
        nt_KeInitializeEvent(&queue->wake, NT_SynchronizationEvent, 0);
        queue->started = sched_create_thread(names[i], ex_worker, queue, priorities[i]) != NULL;
        if (!queue->started) kprintf("[NT] Could not start %s worker\n", names[i]);
    }
}

bool NtExQueueKernelWork(void *work, unsigned type)
{
    ExWorkItem *item = work;
    if (!item || !item->routine || type >= sizeof(queues) / sizeof(queues[0]) || !queues[type].started) {
        kprintf("[NT] Invalid or unavailable executive work queue %u\n", type);
        return false;
    }
    ExWorkQueue *queue = &queues[type];
    IrqState flags = spin_lock_irqsave(&queue_lock);
    if (item->list.Flink) {
        spin_unlock_irqrestore(&queue_lock, flags);
        kprintf("[NT] Executive work item already queued\n");
        return false;
    }
    NT_LIST_ENTRY *head = &queue->items;
    NT_LIST_ENTRY *tail = head->Blink;
    item->list.Flink = head;
    item->list.Blink = tail;
    tail->Flink = &item->list;
    head->Blink = &item->list;
    spin_unlock_irqrestore(&queue_lock, flags);
    nt_KeSetEvent(&queue->wake, 0, 0);
    return true;
}

NT_API void nt_ExQueueWorkItem(ExWorkItem *item, unsigned type)
{
    NtExQueueKernelWork(item, type);
}
