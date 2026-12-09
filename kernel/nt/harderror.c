/* Deliver informational hard errors outside the driver's I/O path. */
#include "nt.h"
#include "ntapi.h"
#include "../fs/ramfs.h"
#include "../ke/irql.h"
#include "../ke/printf.h"
#include "../ke/scheduler.h"
#include "../ke/spinlock.h"
#include "../lib/string.h"
#include "../um/um.h"

#define ERROR_QUEUE_SIZE 8u
#define ERROR_STRING_CHARS 128u

typedef struct {
    UINT32 status, session;
    UINT16 length;
    NT_WCHAR text[ERROR_STRING_CHARS];
} HardError;

static HardError errors[ERROR_QUEUE_SIZE], active;
static unsigned read_pos, queued;
static bool displaying, worker_ready;
static NT_KEVENT wake;
static KSpinLock lock = KSPINLOCK_INIT;

static void report(const HardError *error)
{
    char status[24], text[ERROR_STRING_CHARS + 1];
    ksnprintf(status, sizeof(status), "0x%08x", error->status);
    for (unsigned i = 0; i < error->length; ++i)
        text[i] = error->text[i] >= 0x20 && error->text[i] <= 0x7e ? (char)error->text[i] : '?';
    text[error->length] = 0;
    const char *strings[] = {status, text};
    EvLogReport("System", 1, "Application Popup", error->status, 2, strings);
    kprintf("[HARDERROR] %s session=%u %s\n", status, error->session, text);
    if (!error->session) return;

    char command[64 + 4 * ERROR_STRING_CHARS];
    int start = ksnprintf(command, sizeof(command), "nova_shell.exe --informational-error %08x ", error->status);
    if (start < 0 || (unsigned)start + 4 * error->length >= sizeof(command)) return;
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < error->length; ++i)
        for (unsigned j = 0; j < 4; ++j)
            command[start++] = hex[(error->text[i] >> (12 - 4 * j)) & 15];
    command[start] = 0;

    UmProcess *popup = NULL;
    char load_error[128] = {0};
    DesktopLock();
    if (UmDesktopShell() && UmCurrentSession() == error->session) {
        RamNode *exe = RamfsResolve(NULL, "C:\\Windows\\System32\\nova_shell.exe");
        if (exe) popup = UmSpawn(exe, command, exe->parent, NULL, load_error, sizeof(load_error));
    }
    DesktopUnlock();
    if (!popup) {
        if (load_error[0]) kprintf("[HARDERROR] Dialog: %s\n", load_error);
        return;
    }
    UINT32 result;
    while (!UmHasExited(popup, &result, NULL, 0))
        sched_sleep_until_tsc(NULL, sched_tsc_after(1000000));
    UmRelease(popup);
}

static void worker(void *context)
{
    (void)context;
    for (;;) {
        nt_KeWaitForSingleObject(&wake, 0, 0, 0, NULL);
        for (;;) {
            IrqState flags = spin_lock_irqsave(&lock);
            displaying = queued != 0;
            if (!displaying) { spin_unlock_irqrestore(&lock, flags); break; }
            active = errors[read_pos];
            read_pos = (read_pos + 1) % ERROR_QUEUE_SIZE;
            --queued;
            spin_unlock_irqrestore(&lock, flags);
            report(&active);
        }
    }
}

void NtHardErrorInit(void)
{
    nt_KeInitializeEvent(&wake, NT_SynchronizationEvent, 0);
    worker_ready = sched_create_thread("nt-hard-error", worker, NULL, PRIO_SERVICE) != NULL;
}

static bool same_error(const HardError *a, const HardError *b)
{
    return a->status == b->status && a->session == b->session && a->length == b->length &&
           !memcmp(a->text, b->text, a->length * sizeof(NT_WCHAR));
}

NT_API UINT8 nt_IoSetThreadHardErrorMode(UINT8 enable)
{
    Thread *thread = sched_current();
    if (!thread) return 0;
    return !__atomic_exchange_n(&thread->hard_errors_disabled, !enable, __ATOMIC_RELAXED);
}

NT_API UINT8 nt_IoRaiseInformationalHardError(NTSTATUS status, const NT_UNICODE_STRING *string, void *target)
{
    HardError request = {.status = (UINT32)status};
    if (!worker_ready || KeIrql() > APC_LEVEL || !NtPsHardErrorSession(target, &request.session)) return 0;
    if (string) {
        if (string->Length % sizeof(NT_WCHAR) || string->Length > string->MaximumLength ||
            string->Length > sizeof(request.text) || (string->Length && !string->Buffer)) return 0;
        request.length = string->Length / sizeof(NT_WCHAR);
        if (string->Length) memcpy(request.text, string->Buffer, string->Length);
    }
    IrqState flags = spin_lock_irqsave(&lock);
    bool duplicate = displaying && same_error(&request, &active);
    for (unsigned i = 0; i < queued && !duplicate; ++i)
        duplicate = same_error(&request, &errors[(read_pos + i) % ERROR_QUEUE_SIZE]);
    bool accepted = !duplicate && queued < ERROR_QUEUE_SIZE;
    if (accepted) {
        errors[(read_pos + queued) % ERROR_QUEUE_SIZE] = request;
        ++queued;
    }
    spin_unlock_irqrestore(&lock, flags);
    if (accepted) nt_KeSetEvent(&wake, 0, 0);
    return accepted;
}
