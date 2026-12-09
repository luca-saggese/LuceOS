/* Host fixture for the native driver object lifetime and kernel-handle ABI.
 * clang -arch x86_64 -Iinclude tests/unit/native_ob.c -o build/native-ob-test */
#include <assert.h>
#include <stdlib.h>
#undef __unused
#undef __used
#include "../../kernel/ke/irql.h"
#include "../../kernel/ke/spinlock.h"

static IrqState host_lock(KSpinLock *lock)
{
    assert(!__atomic_exchange_n(&lock->next, 1, __ATOMIC_ACQUIRE));
    return 0;
}

static void host_unlock(KSpinLock *lock, IrqState state)
{
    (void)state;
    __atomic_store_n(&lock->next, 0, __ATOMIC_RELEASE);
}

static UINT8 irql;
static UINT8 host_irql(void) { return irql; }
#define spin_lock_irqsave host_lock
#define spin_unlock_irqrestore host_unlock
#define KeIrql host_irql
#include "../../kernel/nt/native_ob.c"

static size_t allocations;
static unsigned opened, closed, deleted, external;
static NativeObjectWork *queued;
static OBJECT_DIRECTORY directory;

void *kzalloc(size_t size)
{
    void *p = calloc(1, size);
    if (p) allocations++;
    return p;
}

void kfree(void *p)
{
    if (!p) return;
    allocations--;
    free(p);
}

void kprintf(const char *format, ...) { (void)format; assert(0); }
NtDriver *NtDrvByAddress(UINT64 address) { (void)address; return NULL; }
bool NtIoReferenceObject(void *object) { (void)object; assert(0); return false; }
bool NtIoDereferenceObject(void *object) { (void)object; assert(0); return false; }
NT_API void nt_ObfDereferenceObject(void *object) { assert(object == &external); external++; }
NT_API void *nt_IoGetCurrentProcess(void) { return (void *)4; }

NTSTATUS ObCreateObject(POBJECT_TYPE type, POBJECT_ATTRIBUTES attrs, UINT32 additional, void **object)
{
    assert(type && !attrs);
    *object = kzalloc(additional);
    return *object ? NT_STATUS_SUCCESS : NT_STATUS_INSUFFICIENT_RESOURCES;
}

void ObDereferenceObject(void *object) { kfree(object); }
POBJECT_DIRECTORY ObGetDirectory(const char *path)
{
    return !strcmp(path, "\\KernelObjects") ? &directory : NULL;
}

bool NtExQueueKernelWork(void *work, unsigned queue)
{
    assert(!queued && queue == 1);
    queued = work;
    return true;
}

static void drain(void)
{
    assert(queued && !irql);
    NativeObjectWork *work = queued;
    queued = NULL;
    work->routine(work->argument);
}

NT_API UINT8 nt_RtlEqualUnicodeString(const NT_UNICODE_STRING *a, const NT_UNICODE_STRING *b,
                                     UINT8 ignore_case)
{
    if (a->Length != b->Length) return 0;
    for (UINT16 i = 0; i < a->Length / 2; i++) {
        NT_WCHAR x = a->Buffer[i], y = b->Buffer[i];
        if (ignore_case && x >= 'A' && x <= 'Z') x += 32;
        if (ignore_case && y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return 1;
}

static NT_STATUS NT_API open_object(UINT32 reason, UINT8 mode, void *process, void *body,
                                    UINT32 *access, UINT32 count)
{
    assert(reason <= 1 && !mode && process == (void *)4 && *(UINT32 *)body == 0x12345678);
    assert(count >= 1 && *access == 1);
    opened++;
    return NT_STATUS_SUCCESS;
}

static void NT_API close_object(void *process, void *body, UINT64 process_count, UINT64 system_count)
{
    assert(process == (void *)4 && *(UINT32 *)body == 0x12345678);
    assert(process_count && system_count == process_count);
    closed++;
}

static void NT_API delete_object(void *body)
{
    assert(!irql && *(UINT32 *)body == 0x12345678);
    deleted++;
}

int main(void)
{
    NT_WCHAR label[] = {'T','e','s','t'};
    NT_UNICODE_STRING type_name = {sizeof(label), sizeof(label), label};
    NativeTypeInit init = {.length = sizeof(init), .flags = 0x1d, .generic = {1, 2, 1, 3},
                           .valid_access = 3, .open = open_object, .close = close_object,
                           .destroy = delete_object};
    void *type;
    assert(nt_ObCreateObjectType(&type_name, &init, NULL, &type) == NT_STATUS_SUCCESS && type);
    size_t permanent = allocations;
    NT_WCHAR leaf[] = {'\\','K','e','r','n','e','l','O','b','j','e','c','t','s','\\','T','e','s','t'};
    NT_UNICODE_STRING object_name = {sizeof(leaf), sizeof(leaf), leaf};
    NativeAttributes attrs = {.length = sizeof(attrs), .name = &object_name,
                              .flags = OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE};
    void *object, *handle, *opened_again, *reference;
    assert(nt_ObCreateObject(1, type, &attrs, 1, NULL, 8, 0, 0, &object) == NT_STATUS_NOT_SUPPORTED);
    assert(nt_ObCreateObject(0, type, &attrs, 0, NULL, 8, 0, 0, &object) == NT_STATUS_SUCCESS);
    *(UINT32 *)object = 0x12345678;
    assert(nt_ObInsertObject(object, NULL, GENERIC_READ, 0, NULL, &handle) == NT_STATUS_SUCCESS);
    assert(NtNativeObReferenceHandle(handle, 2, type, 0, &reference) == STATUS_ACCESS_DENIED);
    assert(NtNativeObReferenceHandle(handle, 1, nt_ExSemaphoreObjectType, 0, &reference) ==
           STATUS_OBJECT_TYPE_MISMATCH);
    assert(NtNativeObReferenceHandle(handle, 1, type, 1, &reference) == NT_STATUS_INVALID_HANDLE);
    assert(NtNativeObReferenceHandle((void *)((uintptr_t)handle | 3), 1, type, 0, &reference) ==
           NT_STATUS_SUCCESS && reference == object);
    leaf[15] = 't';
    assert(nt_ObOpenObjectByName(&attrs, type, 0, NULL, 1, NULL, &opened_again) == NT_STATUS_SUCCESS);
    assert(NtNativeObClose(handle) && NtNativeObClose(opened_again) && !NtNativeObClose(handle));
    assert(closed == 2 && opened == 2 && !deleted);
    assert(nt_ObOpenObjectByName(&attrs, type, 0, NULL, 1, NULL, &opened_again) ==
           NT_STATUS_OBJECT_NAME_NOT_FOUND);
    irql = DISPATCH_LEVEL;
    nt_ObDereferenceObjectDeferDelete(reference);
    assert(queued && !deleted);
    irql = PASSIVE_LEVEL;
    drain();
    assert(deleted == 1 && allocations == permanent);
    assert(nt_ObOpenObjectByName(&attrs, type, 0, NULL, 1, NULL, &opened_again) ==
           NT_STATUS_OBJECT_NAME_NOT_FOUND);

    NativeAttributes semaphore = {.length = sizeof(semaphore), .flags = OBJ_CASE_INSENSITIVE};
    assert(nt_ObCreateObject(0, nt_ExSemaphoreObjectType, &semaphore, 0, NULL, sizeof(NT_KSEMAPHORE),
                          0, 0, &object) == NT_STATUS_SUCCESS);
    assert(allocations == permanent + 3);
    nt_ObDeleteCapturedInsertInfo(object);
    nt_ObDeleteCapturedInsertInfo(object);
    assert(allocations == permanent + 2 && NtNativeObReference(object, false));
    assert(allocations == permanent);
    nt_ObDereferenceObjectDeferDelete(&external);
    assert(!external);
    drain();
    assert(external == 1 && allocations == permanent);
    return 0;
}
