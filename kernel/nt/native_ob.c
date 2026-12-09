/* Driver-facing objects. The legacy executive allocator supplies the object
 * body. The kernel driver's handle and pointer APIs use this lifetime table
 * so a raw pointer is never mistaken for a managed object header. */
#include "native_ob.h"
#include "ntapi.h"
#include "../ke/irql.h"
#include "../ke/printf.h"
#include "../ke/spinlock.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../ob/ob.h"

#define NATIVE_HANDLE_BASE UINT64_C(0x0000400000000000)
#define NATIVE_HANDLE_LIMIT UINT64_C(0x0000500000000000)
#define NATIVE_NAME_MAX 128
#define NATIVE_OBJECT_MAX (1u << 20)
#define STATUS_TOO_MANY_OPENED_FILES ((NT_STATUS)0xc000011f)
#define STATUS_INVALID_DEVICE_STATE ((NT_STATUS)0xc0000184)

typedef NT_STATUS (NT_API *NativeOpen)(UINT32, UINT8, void *, void *, UINT32 *, UINT32);
typedef void (NT_API *NativeClose)(void *, void *, UINT64, UINT64);
typedef void (NT_API *NativeDelete)(void *);

typedef struct {
    UINT16 length;
    UINT8 flags, reserved;
    UINT32 type_code, invalid_attrs, generic[4], valid_access, retain_access;
    UINT32 pool_type, paged_charge, nonpaged_charge;
    void *dump;
    NativeOpen open;
    NativeClose close;
    NativeDelete destroy;
    void *parse, *security, *query_name, *okay_to_close;
    UINT32 wait_mask;
    UINT16 wait_flag_offset, wait_object_offset;
} NativeTypeInit;

typedef struct NativeType {
    struct NativeType *next;
    OBJECT_TYPE storage;
    NativeTypeInit abi;
    NT_UNICODE_STRING name;
    NT_WCHAR text[];
} NativeType;

typedef struct {
    UINT32 length;
    void *root;
    const NT_UNICODE_STRING *name;
    UINT32 flags;
    const void *security, *qos;
} NativeAttributes;

typedef struct NativeCreateInfo {
    UINT32 flags;
    NT_UNICODE_STRING name;
    NT_WCHAR text[];
} NativeCreateInfo;

typedef struct {
    NT_LIST_ENTRY links;
    void (NT_API *routine)(void *);
    void *argument;
} NativeObjectWork;

typedef struct NativeObject {
    struct NativeObject *next;
    NativeType *type;
    void *body;
    NativeCreateInfo *pending, *name;
    UINT32 refs, handles;
    bool inserting, inserted;
    NativeObjectWork work;
} NativeObject;

typedef struct NativeHandle {
    struct NativeHandle *next;
    NativeObject *object;
    uintptr_t value;
    UINT32 access;
} NativeHandle;

_Static_assert(sizeof(NativeTypeInit) == 0x78 && NT_OFFSET(NativeTypeInit, open) == 0x38 &&
               NT_OFFSET(NativeTypeInit, destroy) == 0x48, "Windows 8.1 OBJECT_TYPE_INITIALIZER");
_Static_assert(sizeof(NativeAttributes) == 0x30, "Windows x64 OBJECT_ATTRIBUTES");
_Static_assert(sizeof(NativeObjectWork) == 0x20, "Windows x64 WORK_QUEUE_ITEM");

NT_API void nt_ObfDereferenceObject(void *object);
NT_API void *nt_IoGetCurrentProcess(void);
NT_API UINT8 nt_RtlEqualUnicodeString(const NT_UNICODE_STRING *, const NT_UNICODE_STRING *, UINT8);
bool NtExQueueKernelWork(void *item, unsigned type);

static NativeType g_semaphore = {
    .storage = {.Name = "Semaphore"},
    .abi = {.generic = {0x20001, 0x20002, 0x120000, 0x1f0003}, .valid_access = 0x1f0003},
};
void *nt_ExSemaphoreObjectType = &g_semaphore;

static KSpinLock g_native_lock = KSPINLOCK_INIT;
static NativeType *g_types;
static NativeObject *g_objects;
static NativeHandle *g_handles;
static uintptr_t g_next_handle = NATIVE_HANDLE_BASE;

static NativeObject **object_link(void *body)
{
    NativeObject **link = &g_objects;
    while (*link && (*link)->body != body) link = &(*link)->next;
    return link;
}

static NativeHandle **handle_link(void *value)
{
    NativeHandle **link = &g_handles;
    uintptr_t id = (uintptr_t)value & ~(uintptr_t)3;
    while (*link && (*link)->value != id) link = &(*link)->next;
    return link;
}

static bool native_handle(void *handle)
{
    uintptr_t value = (uintptr_t)handle;
    return value > NATIVE_HANDLE_BASE && value < NATIVE_HANDLE_LIMIT;
}

static NT_STATUS map_access(NativeType *type, UINT32 want, UINT32 *access)
{
    if (want & MAXIMUM_ALLOWED) want = (want & ~MAXIMUM_ALLOWED) | type->abi.valid_access;
    for (unsigned i = 0; i < 4; i++) {
        static const UINT32 generic[] = {GENERIC_READ, GENERIC_WRITE, GENERIC_EXECUTE, GENERIC_ALL};
        if (want & generic[i]) want = (want & ~generic[i]) | type->abi.generic[i];
    }
    if (want & ~type->abi.valid_access) return STATUS_ACCESS_DENIED;
    *access = want;
    return NT_STATUS_SUCCESS;
}

static void NT_API destroy_object(void *argument)
{
    NativeObject *object = argument;
    if (object->type->abi.destroy) object->type->abi.destroy(object->body);
    ObDereferenceObject(object->body);
    kfree(object->pending);
    kfree(object->name);
    kfree(object);
}

static bool drop_or_reference(void *body, bool add, bool deferred)
{
    if (!body) return false;
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeObject **link = object_link(body);
    NativeObject *object = *link;
    bool found = object != NULL;
    bool release = false;
    if (object) {
        if (add) object->refs++;
        else if (!(--object->refs)) {
            release = true;
            *link = object->next;
        }
    }
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (release) {
        bool needs_worker = deferred || KeIrql() != PASSIVE_LEVEL;
        object->work = (NativeObjectWork){.routine = destroy_object, .argument = object};
        if (!needs_worker) destroy_object(object);
        else if (!NtExQueueKernelWork(&object->work, 1))
            kprintf("[OB] Native delete could not be queued for %p\n", object->body);
    }
    return found;
}

bool NtNativeObReference(void *object, bool add)
{
    return drop_or_reference(object, add, false);
}

typedef struct {
    NativeObjectWork work;
    void *object;
} DeferredReference;

static void NT_API deferred_external(void *argument)
{
    DeferredReference *deferred = argument;
    nt_ObfDereferenceObject(deferred->object);
    kfree(deferred);
}

NT_API void nt_ObDereferenceObjectDeferDelete(void *object)
{
    if (!object || drop_or_reference(object, false, true)) return;
    DeferredReference *deferred = kzalloc(sizeof(*deferred));
    if (!deferred) {
        kprintf("[OB] No work item available to dereference %p\n", object);
        return;
    }
    deferred->object = object;
    deferred->work.routine = deferred_external;
    deferred->work.argument = deferred;
    if (!NtExQueueKernelWork(&deferred->work, 1)) kfree(deferred);
}

static bool valid_name(const NT_UNICODE_STRING *name, bool path)
{
    if (!name || !name->Buffer || !name->Length || name->Length & 1 ||
        name->Length > name->MaximumLength || name->Length > NATIVE_NAME_MAX * sizeof(NT_WCHAR))
        return false;
    UINT16 count = name->Length / sizeof(NT_WCHAR);
    if (path && (count < 2 || name->Buffer[0] != '\\' || name->Buffer[count - 1] == '\\')) return false;
    for (UINT16 i = path ? 1 : 0; i < count; i++)
        if (!name->Buffer[i] || (!path && name->Buffer[i] == '\\') ||
            (path && name->Buffer[i] == '\\' && name->Buffer[i - 1] == '\\'))
            return false;
    return true;
}

static bool object_directory_exists(const NT_UNICODE_STRING *path)
{
    const NT_WCHAR *text = path->Buffer;
    UINT16 slash = 0;
    for (UINT16 i = 1; i < path->Length / sizeof(*text); i++) if (text[i] == '\\') slash = i;
    if (!slash) return true;
    char name[NATIVE_NAME_MAX + 1];
    for (UINT16 i = 0; i < slash; i++) {
        if (text[i] > 127) return false;
        name[i] = (char)text[i];
    }
    name[slash] = 0;
    return ObGetDirectory(name) != NULL;
}

static NativeType *type_of(const void *candidate)
{
    if (candidate == &g_semaphore) return &g_semaphore;
    for (NativeType *type = g_types; type; type = type->next)
        if (candidate == type) return type;
    return NULL;
}

NT_API NT_STATUS nt_ObCreateObjectType(const NT_UNICODE_STRING *name, const NativeTypeInit *init,
                                     void *security, void **out)
{
    if (!out) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (KeIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    if (!valid_name(name, false) || !init || init->length != sizeof(*init)) return NT_STATUS_INVALID_PARAMETER;
    if (security || init->dump || init->parse || init->security || init->query_name || init->okay_to_close ||
        init->wait_mask || init->wait_flag_offset || init->wait_object_offset || init->retain_access ||
        (init->flags & 0xe0))
        return NT_STATUS_NOT_SUPPORTED;

    NativeType *type = kzalloc(sizeof(*type) + name->Length);
    if (!type) return NT_STATUS_INSUFFICIENT_RESOURCES;
    type->abi = *init;
    type->name = (NT_UNICODE_STRING){name->Length, name->Length, type->text};
    memcpy(type->text, name->Buffer, name->Length);
    size_t chars = name->Length / sizeof(NT_WCHAR);
    if (chars >= sizeof(type->storage.Name)) chars = sizeof(type->storage.Name) - 1;
    for (size_t i = 0; i < chars; i++)
        type->storage.Name[i] = name->Buffer[i] < 128 ? (char)name->Buffer[i] : '?';

    /* A type persists for the life of the kernel; its callbacks must not
     * outlive the driver image that owns their code. */
    NtDriver *owners[3];
    uintptr_t callbacks[] = {(uintptr_t)init->open, (uintptr_t)init->close, (uintptr_t)init->destroy};
    for (unsigned i = 0; i < 3; i++) {
        owners[i] = callbacks[i] ? NtDrvByAddress(callbacks[i]) : NULL;
        if (owners[i] && !NtIoReferenceObject(owners[i]->obj)) {
            while (i) if (owners[--i]) NtIoDereferenceObject(owners[i]->obj);
            kfree(type);
            return NT_STATUS_DELETE_PENDING;
        }
    }
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    bool collision = false;
    for (NativeType *cur = g_types; cur && !collision; cur = cur->next)
        collision = nt_RtlEqualUnicodeString(&cur->name, name, 1);
    if (!collision) {
        type->next = g_types;
        g_types = type;
        *out = type;
    }
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (!collision) return NT_STATUS_SUCCESS;
    for (unsigned i = 0; i < 3; i++) if (owners[i]) NtIoDereferenceObject(owners[i]->obj);
    kfree(type);
    return NT_STATUS_OBJECT_NAME_COLLISION;
}

NT_API NT_STATUS nt_ObCreateObject(UINT8 mode, void *type_handle, const NativeAttributes *attrs,
                                 UINT8 ownership, void *parse, UINT32 size, UINT32 paged_charge,
                                 UINT32 nonpaged_charge, void **out)
{
    if (!out) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (KeIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    if (mode || ownership || parse || paged_charge || nonpaged_charge) return NT_STATUS_NOT_SUPPORTED;
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeType *type = type_of(type_handle);
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (!type || !size || size > NATIVE_OBJECT_MAX ||
        (type == &g_semaphore && size < sizeof(NT_KSEMAPHORE)))
        return NT_STATUS_INVALID_PARAMETER;
    if (attrs && attrs->length != sizeof(*attrs)) return NT_STATUS_INVALID_PARAMETER;
    if (attrs && (attrs->root || attrs->security || attrs->qos ||
        (attrs->flags & ~(OBJ_CASE_INSENSITIVE | OBJ_OPENIF | OBJ_KERNEL_HANDLE))))
        return NT_STATUS_NOT_SUPPORTED;
    if (attrs && attrs->flags & type->abi.invalid_attrs) return NT_STATUS_INVALID_PARAMETER;
    const NT_UNICODE_STRING *name = attrs ? attrs->name : NULL;
    if (name && (!valid_name(name, true) || type->abi.flags & 2)) return NT_STATUS_OBJECT_NAME_INVALID;

    NativeObject *object = kzalloc(sizeof(*object));
    if (!object) return NT_STATUS_INSUFFICIENT_RESOURCES;
    NativeCreateInfo *info = kzalloc(sizeof(*info) + (name ? name->Length : 0));
    if (!info) { kfree(object); return NT_STATUS_INSUFFICIENT_RESOURCES; }
    if (attrs) info->flags = attrs->flags;
    if (name) {
        info->name = (NT_UNICODE_STRING){name->Length, name->Length, info->text};
        memcpy(info->text, name->Buffer, name->Length);
    }
    NT_STATUS status = ObCreateObject(&type->storage, NULL, size, &object->body);
    if (!NT_SUCCESS_(status)) { kfree(info); kfree(object); return status; }
    object->type = type;
    object->pending = info;
    object->refs = 1;
    irq = spin_lock_irqsave(&g_native_lock);
    object->next = g_objects;
    g_objects = object;
    *out = object->body;
    spin_unlock_irqrestore(&g_native_lock, irq);
    return NT_STATUS_SUCCESS;
}

NT_API void nt_ObDeleteCapturedInsertInfo(void *body)
{
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeObject *object = *object_link(body);
    NativeCreateInfo *info = NULL;
    if (object) { info = object->pending; object->pending = NULL; }
    spin_unlock_irqrestore(&g_native_lock, irq);
    kfree(info);
}

static NativeObject *find_name(const NT_UNICODE_STRING *name, bool insensitive, bool inserting)
{
    for (NativeObject *object = g_objects; object; object = object->next) {
        if ((object->inserted || (inserting && object->inserting)) &&
            object->name && object->name->name.Length &&
            nt_RtlEqualUnicodeString(&object->name->name, name, insensitive || (object->type->abi.flags & 1)))
            return object;
    }
    return NULL;
}

/* The caller holds a temporary object reference across the open callback.
 * The handle is published only after the callback accepts its access. */
static NT_STATUS publish_handle(NativeObject *object, UINT32 want, UINT32 bias,
                               UINT32 reason, void **body, void **out)
{
    UINT32 access;
    NT_STATUS status = map_access(object->type, want, &access);
    if (status != NT_STATUS_SUCCESS) return status;
    NativeHandle *handle = kzalloc(sizeof(*handle));
    if (!handle) return NT_STATUS_INSUFFICIENT_RESOURCES;
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    if (g_next_handle == NATIVE_HANDLE_LIMIT - 4 || bias >= UINT32_MAX - object->refs) {
        spin_unlock_irqrestore(&g_native_lock, irq);
        kfree(handle);
        return STATUS_TOO_MANY_OPENED_FILES;
    }
    handle->value = (g_next_handle += 4);
    UINT32 count = ++object->handles;
    object->refs += 1 + bias;
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (object->type->abi.open) {
        status = object->type->abi.open(reason, 0, nt_IoGetCurrentProcess(), object->body, &access, count);
        if (!NT_SUCCESS_(status)) {
            irq = spin_lock_irqsave(&g_native_lock);
            object->handles--;
            object->refs -= 1 + bias;
            spin_unlock_irqrestore(&g_native_lock, irq);
            kfree(handle);
            return status;
        }
    }
    irq = spin_lock_irqsave(&g_native_lock);
    handle->object = object;
    handle->access = access & object->type->abi.valid_access;
    handle->next = g_handles;
    g_handles = handle;
    if (body) *body = object->body;
    *out = (void *)handle->value;
    spin_unlock_irqrestore(&g_native_lock, irq);
    return NT_STATUS_SUCCESS;
}

NT_API NT_STATUS nt_ObInsertObject(void *body, void *access_state, UINT32 access, UINT32 bias,
                                 void **new_body, void **out)
{
    if (new_body) *new_body = NULL;
    if (out) *out = NULL;
    if (KeIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeObject *candidate = *object_link(body);
    if (!candidate || candidate->inserted || candidate->inserting) {
        spin_unlock_irqrestore(&g_native_lock, irq);
        return NT_STATUS_INVALID_PARAMETER;
    }
    NativeCreateInfo *info = candidate->pending;
    NT_STATUS status = NT_STATUS_SUCCESS;
    NativeObject *target = candidate;
    bool named = info && info->name.Length;
    /* Kernel handles only until captured user descriptors and per-process
     * handle callbacks can be preserved by the same object lifetime. */
    if (!out || access_state || !info || !(info->flags & OBJ_KERNEL_HANDLE)) status = NT_STATUS_NOT_SUPPORTED;
    else if (named && !object_directory_exists(&info->name)) status = STATUS_OBJECT_PATH_INVALID;
    else if (named) {
        NativeObject *existing = find_name(&info->name, info->flags & OBJ_CASE_INSENSITIVE, true);
        if (existing && !(info->flags & OBJ_OPENIF)) status = NT_STATUS_OBJECT_NAME_COLLISION;
        else if (existing && existing->type != candidate->type) status = STATUS_OBJECT_TYPE_MISMATCH;
        else if (existing && existing->inserting) status = NT_STATUS_DELETE_PENDING;
        else if (existing) { target = existing; target->refs++; }
    }
    if (status == NT_STATUS_SUCCESS && target == candidate) {
        candidate->pending = NULL;
        candidate->name = info;
        candidate->inserting = true;
    }
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (status == NT_STATUS_SUCCESS)
        status = publish_handle(target, access, bias, target == candidate ? 0 : 1, new_body, out);
    bool opened_existing = target != candidate;
    if (opened_existing) drop_or_reference(target->body, false, false);
    else {
        irq = spin_lock_irqsave(&g_native_lock);
        candidate->inserting = false;
        candidate->inserted = status == NT_STATUS_SUCCESS;
        spin_unlock_irqrestore(&g_native_lock, irq);
    }
    drop_or_reference(body, false, false);               /* ObInsertObject consumes the creation reference */
    return status == NT_STATUS_SUCCESS && opened_existing ? STATUS_OBJECT_NAME_EXISTS : status;
}

NT_API NT_STATUS nt_ObOpenObjectByName(const NativeAttributes *attrs, void *type, UINT8 mode,
                                     void *access_state, UINT32 access, void *parse, void **out)
{
    if (!out) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (!attrs || attrs->length != sizeof(*attrs) || !valid_name(attrs->name, true))
        return NT_STATUS_INVALID_PARAMETER;
    if (mode || access_state || parse || attrs->root || attrs->security || attrs->qos ||
        !(attrs->flags & OBJ_KERNEL_HANDLE) || attrs->flags & ~(OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE))
        return NT_STATUS_NOT_SUPPORTED;
    if (KeIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    if (!object_directory_exists(attrs->name)) return STATUS_OBJECT_PATH_INVALID;
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeObject *object = find_name(attrs->name, attrs->flags & OBJ_CASE_INSENSITIVE, false);
    NT_STATUS status = !object ? NT_STATUS_OBJECT_NAME_NOT_FOUND
                       : type && type != object->type ? STATUS_OBJECT_TYPE_MISMATCH : NT_STATUS_SUCCESS;
    if (status == NT_STATUS_SUCCESS) object->refs++;
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (status != NT_STATUS_SUCCESS) return status;
    status = publish_handle(object, access, 0, 1, NULL, out);
    drop_or_reference(object->body, false, false);
    return status;
}

NT_STATUS NtNativeObReferenceHandle(void *handle, UINT32 wanted, const void *type,
                                    UINT8 mode, void **body)
{
    if (!native_handle(handle) || mode) return NT_STATUS_INVALID_HANDLE;
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeHandle *found = *handle_link(handle);
    NT_STATUS status = NT_STATUS_INVALID_HANDLE;
    if (found) {
        UINT32 access;
        NativeObject *object = found->object;
        status = type && type != object->type ? STATUS_OBJECT_TYPE_MISMATCH
                 : map_access(object->type, wanted, &access);
        if (status == NT_STATUS_SUCCESS && (access & ~found->access)) status = STATUS_ACCESS_DENIED;
        if (status == NT_STATUS_SUCCESS) {
            object->refs++;
            *body = object->body;
        }
    }
    spin_unlock_irqrestore(&g_native_lock, irq);
    return status;
}

bool NtNativeObClose(void *handle)
{
    if (!native_handle(handle)) return false;
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeHandle **link = handle_link(handle);
    NativeHandle *found = *link;
    NativeObject *object = NULL;
    NativeCreateInfo *name = NULL;
    UINT32 count = 0;
    if (found) {
        *link = found->next;
        object = found->object;
        count = object->handles--;
        if (count == 1) {
            name = object->name;
            object->name = NULL;              /* temporary name ends with its last handle */
        }
    }
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (!found) return false;
    kfree(name);
    if (object->type->abi.close)
        object->type->abi.close(nt_IoGetCurrentProcess(), object->body, count, count);
    drop_or_reference(object->body, false, false);
    kfree(found);
    return true;
}

NT_STATUS NtNativeObOpenPointer(void *body, UINT32 attrs, const void *access_state,
                               UINT32 access, const void *type, UINT8 mode, void **handle)
{
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeObject *object = *object_link(body);
    NT_STATUS status = !object ? NT_STATUS_INVALID_HANDLE :
        type && type != object->type ? STATUS_OBJECT_TYPE_MISMATCH :
        mode || access_state || attrs != OBJ_KERNEL_HANDLE || KeIrql() != PASSIVE_LEVEL ? NT_STATUS_NOT_SUPPORTED :
        NT_STATUS_SUCCESS;
    if (status == NT_STATUS_SUCCESS) object->refs++;
    spin_unlock_irqrestore(&g_native_lock, irq);
    if (status != NT_STATUS_SUCCESS) return status;
    status = publish_handle(object, access, 0, 1, NULL, handle);
    drop_or_reference(body, false, false);
    return status;
}

NT_STATUS NtNativeObReferencePointer(void *body, UINT32 wanted, const void *type, UINT8 mode)
{
    IrqState irq = spin_lock_irqsave(&g_native_lock);
    NativeObject *object = *object_link(body);
    UINT32 access;
    NT_STATUS status = !object ? NT_STATUS_INVALID_HANDLE :
        mode ? STATUS_ACCESS_DENIED : type && type != object->type ? STATUS_OBJECT_TYPE_MISMATCH :
        map_access(object->type, wanted, &access);
    if (status == NT_STATUS_SUCCESS) object->refs++;
    spin_unlock_irqrestore(&g_native_lock, irq);
    return status;
}
