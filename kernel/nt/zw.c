/*
 * zw.c — the Zw* calls a kernel-mode driver makes
 *
 * A driver reads and writes the registry, opens files and asks the system
 * about itself with the Zw* system services, called from kernel mode (the
 * previous mode is KernelMode, so no user-pointer probing: the buffers are
 * the driver's own).  NovaOS routes the registry ones to the kernel
 * registry (um/um_registry.c), files to the RAM file system (fs/ramfs),
 * ZwLoadDriver / ZwUnloadDriver to the driver loader (ldr.c), and
 * ZwQuerySystemInformation's SystemModuleInformation to the loaded-driver
 * list, which is what a driver (KMDF among them) reads to find its own
 * image base.
 *
 * A Zw registry handle is a small kernel object holding the key's path
 * (NovaOS keeps the registry as a tree of names, not of objects a handle
 * can point straight at); a relative open appends to its parent's path.
 * The kernel event table keeps independent object and handle references.
 * ZwClose releases whichever kind of handle it is given.
 */
#include "nt.h"
#include "alpc.h"
#include "native_ob.h"
#include "ntapi.h"
#include "../ke/printf.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../mm/section.h"
#include "../mm/pmm.h"
#include "../fs/ramfs.h"
#include "../fs/persist.h"
#include "../um/um.h"
#include "../um/um_internal.h"
#include "../ps/ps.h"
#include "../ke/kpcr.h"
#include "../ke/irql.h"
#include "../arch/x86_64/paging.h"
#include "../ke/spinlock.h"
#include "../hal/display.h"
#include "../hal/firmware.h"

#define KERNEL_IMAGE_BASE  UINT64_C(0xFFFFFFFF80200000)
#define NT_STATUS_KEY_DELETED  ((NT_STATUS)0xC000017C)   /* the handle's key is gone */

/* ProductOptions\ProductPolicy is a versioned registry binary; each entry
 * contains a UTF-16 name followed by its typed value. */
typedef struct {
    UINT32 length, values_length, end_length, reserved, version;
} NtProductPolicy;

typedef struct {
    UINT16 length, name_length, type, value_length;
    UINT32 flags, reserved;
} NtLicenseEntry;

static NT_WCHAR license_fold(NT_WCHAR ch)
{
    return ch >= 'a' && ch <= 'z' ? (NT_WCHAR)(ch - ('a' - 'A')) : ch;
}

static bool license_name_equal(const NT_UNICODE_STRING *name, const UINT8 *encoded, UINT16 bytes)
{
    NT_WCHAR tail;
    memcpy(&tail, encoded + bytes - sizeof(tail), sizeof(tail));
    if (!tail) bytes -= sizeof(tail);
    if (name->Length != bytes) return false;
    for (UINT16 i = 0; i < bytes; i += sizeof(NT_WCHAR)) {
        NT_WCHAR ch;
        memcpy(&ch, encoded + i, sizeof(ch));
        if (license_fold(ch) != license_fold(name->Buffer[i / sizeof(ch)])) return false;
    }
    return true;
}

static NT_STATUS query_product_policy(const UINT8 *data, UINT32 len, const NT_UNICODE_STRING *name,
                                      UINT32 *type, void *target, UINT32 cap, UINT32 *required)
{
    NtProductPolicy policy;
    if (len < sizeof(policy)) return NT_STATUS_INVALID_PARAMETER;
    memcpy(&policy, data, sizeof(policy));
    if (policy.version != 1 || policy.length != len || policy.end_length != sizeof(UINT32) ||
        policy.values_length > len - sizeof(policy) || len - sizeof(policy) - policy.values_length != policy.end_length)
        return NT_STATUS_INVALID_PARAMETER;
    const UINT8 *entry = data + sizeof(policy), *end = entry + policy.values_length;
    UINT32 marker;
    memcpy(&marker, end, sizeof(marker));
    if (marker != 0x45) return NT_STATUS_INVALID_PARAMETER;

    const UINT8 *value = NULL;
    NtLicenseEntry match = {0};
    while (entry != end) {
        NtLicenseEntry header;
        if ((size_t)(end - entry) < sizeof(header)) return NT_STATUS_INVALID_PARAMETER;
        memcpy(&header, entry, sizeof(header));
        if (header.length < sizeof(header) || header.length > (size_t)(end - entry) ||
            !header.name_length || (header.name_length & 1) ||
            (size_t)header.name_length + header.value_length > header.length - sizeof(header))
            return NT_STATUS_INVALID_PARAMETER;
        const UINT8 *encoded = entry + sizeof(header);
        if (!value && license_name_equal(name, encoded, header.name_length)) {
            match = header;
            value = encoded + header.name_length;
        }
        entry += header.length;
    }
    if (!value || (match.flags & 1)) return NT_STATUS_OBJECT_NAME_NOT_FOUND; /* no proxy license provider */
    *required = match.value_length;
    if (type) *type = match.type;
    if (cap < match.value_length) return NT_STATUS_BUFFER_TOO_SMALL;
    if (match.value_length) memcpy(target, value, match.value_length);
    return NT_STATUS_SUCCESS;
}

NT_API NT_STATUS nt_ZwQueryLicenseValue(const NT_UNICODE_STRING *name, UINT32 *type, void *target,
                                       UINT32 cap, UINT32 *required)
{
    if (!name || !name->Buffer || !name->Length || (name->Length & 1) || name->Length > name->MaximumLength ||
        !required || (cap && !target)) return NT_STATUS_INVALID_PARAMETER;
    static const char key[] = "Machine\\SYSTEM\\CurrentControlSet\\Control\\ProductOptions";
    static const char value[] = "ProductPolicy";
    UINT32 stored_type = 0;
    int bytes = um_registry_get_value(key, value, &stored_type, NULL, 0);
    if (bytes < 0) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    if (stored_type != 3 /* REG_BINARY */ || bytes == 0 || bytes > 65536) return NT_STATUS_INVALID_PARAMETER;
    UINT8 *data = kmalloc((size_t)bytes);
    if (!data) return NT_STATUS_INSUFFICIENT_RESOURCES;
    int got = um_registry_get_value(key, value, &stored_type, data, bytes);
    NT_STATUS status = got == bytes && stored_type == 3
        ? query_product_policy(data, (UINT32)bytes, name, type, target, cap, required)
        : NT_STATUS_OBJECT_NAME_NOT_FOUND;
    kfree(data);
    return status;
}

bool NtZwKeyPath(void *handle, char *out, int cap);   /* (ntoskrnl.c's RtlQueryRegistryValues) */

/* OBJECT_ATTRIBUTES, as far as a driver fills it */
typedef struct {
    UINT32             Length;
    UINT32             pad;
    void              *RootDirectory;        /* a key handle, for a relative name */
    NT_UNICODE_STRING *ObjectName;
    UINT32             Attributes;
    void              *SecurityDescriptor;
    void              *SecurityQualityOfService;
} NtObjectAttributes;

#define ZW_MAGIC  0x5A774F62u                 /* 'ZwOb' */
enum { ZW_KEY = 1, ZW_FILE, ZW_SYMBOLIC_LINK, ZW_PROCESS, ZW_TOKEN, ZW_SECTION, ZW_DEVICE,
       ZW_PHYSICAL_SECTION };

typedef struct ZwObject {
    UINT32   magic;
    UINT32   kind;
    UINT32   access;
    char     path[256];                       /* ZW_KEY: registry path without "\Registry\" */
    RamNode *node;                            /* ZW_FILE */
    UmObject *object;                         /* a referenced process or token */
    NT_FILE_OBJECT *device;
    UINT64   offset;
    bool     io_access, write_through;
    struct ZwObject *process_next;
} ZwObject;

static KSpinLock g_process_handles_lock = KSPINLOCK_INIT;
static ZwObject *g_process_handles;
static KSpinLock g_section_lock = KSPINLOCK_INIT;
static ZwObject *g_section_handles;

typedef struct ZwSectionRef {
    struct ZwSectionRef *next;
    UmObject *section;
    UINT32 refs;
} ZwSectionRef;

static ZwSectionRef *g_section_refs;
static UINT8 g_section_object_type;
void *nt_MmSectionObjectType = &g_section_object_type;

/* A UNICODE_STRING as ASCII (truncated to fit) */
static void ustr_ascii(const NT_UNICODE_STRING *u, char *out, int cap)
{
    int n = u && u->Buffer ? u->Length / 2 : 0;
    if (n > cap - 1) n = cap - 1;
    for (int i = 0; i < n; i++) { UINT16 c = u->Buffer[i]; out[i] = c && c < 0x80 ? (char)c : '?'; }
    out[n < 0 ? 0 : n] = 0;
}

/* The registry path OBJECT_ATTRIBUTES names, without the "\Registry\"
 * prefix (relative to a RootDirectory key handle, if given) */
static bool oa_reg_path(const NtObjectAttributes *oa, char *out, int cap)
{
    char name[256];
    ustr_ascii(oa->ObjectName, name, sizeof(name));
    ZwObject *root = oa->RootDirectory;
    if (root && root->magic == ZW_MAGIC && root->kind == ZW_KEY) {
        ksnprintf(out, cap, "%s%s%s", root->path, name[0] ? "\\" : "", name);
        return true;
    }
    const char *p = name;
    static const char pre[] = "\\registry\\";
    bool same = true;
    for (int i = 0; pre[i] && same; i++) same = (pre[i] == '\\' ? p[i] : p[i] | 0x20) == pre[i];
    if (same) p += 10;
    else if (*p == '\\') p++;
    ksnprintf(out, cap, "%s", p);
    return p[0] != 0;
}

static ZwObject *zw_new(UINT32 kind)
{
    ZwObject *o = kzalloc(sizeof(*o));
    if (o) { o->magic = ZW_MAGIC; o->kind = kind; }
    return o;
}

static bool put_handle(void *handle_ptr, ZwObject *o)
{
    if (!handle_ptr) return false;
    *(void **)handle_ptr = o;
    return true;
}

/* The kernel event table is shared by the Zw and Io event entry points.
 * Keep name lookup and handles under the same lock so creation is atomic
 * and a close cannot free an object while a waiter holds a reference. */
typedef struct ZwEvent {
    NT_KEVENT dispatcher;
    struct ZwEvent *next;
    UINT32 refs, handles;
    NT_UNICODE_STRING name;
    NT_WCHAR text[];
} ZwEvent;

typedef struct ZwEventHandle {
    struct ZwEventHandle *next;
    ZwEvent *event;
    UINT32 access;
} ZwEventHandle;

enum {
    ZW_SYNCHRONIZE = 0x00100000, ZW_EVENT_QUERY_STATE = 1, ZW_EVENT_MODIFY_STATE = 2,
    ZW_EVENT_ALL_ACCESS = 0x001f0003,
};

static KSpinLock g_event_lock = KSPINLOCK_INIT;
static ZwEvent *g_events;
static ZwEventHandle *g_event_handles;

NT_API UINT8 nt_RtlEqualUnicodeString(const NT_UNICODE_STRING *, const NT_UNICODE_STRING *, UINT8);
NT_API void nt_ObfDereferenceObject(void *object);

static UINT32 event_access(UINT32 access)
{
    UINT32 result = access & 0x0fffffffu;
    if (access & 0x10000000u) result |= ZW_EVENT_ALL_ACCESS;           /* GENERIC_ALL */
    if (access & 0x20000000u) result |= ZW_SYNCHRONIZE | 0x20000u;    /* GENERIC_EXECUTE */
    if (access & 0x40000000u) result |= ZW_EVENT_MODIFY_STATE | 0x20000u;
    if (access & 0x80000000u) result |= ZW_EVENT_QUERY_STATE | 0x20000u;
    if (result & 0x02000000u) result = (result & ~0x02000000u) | ZW_EVENT_ALL_ACCESS;
    return result;
}

static ZwEvent **event_ref_locked(const void *object)
{
    ZwEvent **link = &g_events;
    while (*link && object != &(*link)->dispatcher) link = &(*link)->next;
    return link;
}

static ZwEvent *event_drop_locked(ZwEvent **link)
{
    ZwEvent *event = *link;
    if (--event->refs) return NULL;
    *link = event->next;
    return event;
}

bool NtZwEventObjectRef(void *object, bool add)
{
    IrqState s = spin_lock_irqsave(&g_event_lock);
    ZwEvent **link = event_ref_locked(object);
    ZwEvent *event = *link, *last = NULL;
    if (event) {
        if (add) event->refs++;
        else last = event_drop_locked(link);
    }
    spin_unlock_irqrestore(&g_event_lock, s);
    kfree(last);
    return event != NULL;
}

static NT_STATUS event_handle(void **out, UINT32 access, const NtObjectAttributes *oa,
                              bool create, UINT32 type, UINT8 initial_state, NT_KEVENT **result)
{
    if (!out || (oa && oa->Length < sizeof(*oa))) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (create && type != NT_NotificationEvent && type != NT_SynchronizationEvent)
        return NT_STATUS_INVALID_PARAMETER;
    /* Directory handles and forced ACL checks are part of the wider
     * object namespace and cannot be resolved by this kernel event table. */
    if (oa && (oa->RootDirectory || oa->SecurityDescriptor || (oa->Attributes & (OBJ_PERMANENT | OBJ_FORCE_ACCESS_CHECK))))
        return NT_STATUS_NOT_SUPPORTED;

    const NT_UNICODE_STRING *name = oa ? oa->ObjectName : NULL;
    if (!create && !name) return NT_STATUS_INVALID_PARAMETER;
    if (name && (!name->Buffer || !name->Length || (name->Length & 1) ||
                 name->Length > name->MaximumLength || name->Buffer[0] != '\\'))
        return NT_STATUS_OBJECT_NAME_INVALID;
    access = event_access(access);
    if (access & ~ZW_EVENT_ALL_ACCESS) return STATUS_ACCESS_DENIED;

    ZwEventHandle *handle = kzalloc(sizeof(*handle));
    if (!handle) return NT_STATUS_INSUFFICIENT_RESOURCES;
    ZwEvent *spare = NULL;
    if (create) {
        spare = kzalloc(sizeof(*spare) + (name ? name->Length : 0));
        if (!spare) { kfree(handle); return NT_STATUS_INSUFFICIENT_RESOURCES; }
        nt_KeInitializeEvent(&spare->dispatcher, (int)type, initial_state);
        if (name) {
            memcpy(spare->text, name->Buffer, name->Length);
            spare->name = (NT_UNICODE_STRING){name->Length, name->Length, spare->text};
        }
    }

    IrqState s = spin_lock_irqsave(&g_event_lock);
    ZwEvent *event = NULL;
    if (name) {
        UINT8 ignore_case = (oa->Attributes & OBJ_CASE_INSENSITIVE) != 0;
        for (ZwEvent *v = g_events; v; v = v->next) {
            if (v->handles && v->name.Length && nt_RtlEqualUnicodeString(&v->name, name, ignore_case)) {
                event = v;
                break;
            }
        }
    }
    NT_STATUS status = NT_STATUS_SUCCESS;
    if (event && create) {
        status = (oa->Attributes & OBJ_OPENIF) ? STATUS_OBJECT_NAME_EXISTS : NT_STATUS_OBJECT_NAME_COLLISION;
    } else if (!event && create) {
        event = spare;
        spare = NULL;
        event->next = g_events;
        g_events = event;
    } else if (!event) status = NT_STATUS_OBJECT_NAME_NOT_FOUND;
    if (NT_SUCCESS_(status)) {
        event->handles++;
        event->refs++;
        handle->event = event;
        handle->access = access;
        handle->next = g_event_handles;
        g_event_handles = handle;
        *out = handle;
        if (result) *result = &event->dispatcher;
    }
    spin_unlock_irqrestore(&g_event_lock, s);
    kfree(spare);
    if (!NT_SUCCESS_(status)) kfree(handle);
    return status;
}

NT_API NT_STATUS nt_ZwCreateEvent(void **out, UINT32 access, const NtObjectAttributes *oa, UINT32 type, UINT8 state)
{
    return event_handle(out, access, oa, true, type, state, NULL);
}

NT_API NT_STATUS nt_ZwOpenEvent(void **out, UINT32 access, const NtObjectAttributes *oa)
{
    return event_handle(out, access, oa, false, 0, 0, NULL);
}

NT_API NT_KEVENT *nt_IoCreateNotificationEvent(NT_UNICODE_STRING *name, void **handle)
{
    if (!name) return NULL;
    NtObjectAttributes oa = {.Length = sizeof(oa), .ObjectName = name,
                             .Attributes = OBJ_CASE_INSENSITIVE | OBJ_OPENIF | OBJ_KERNEL_HANDLE};
    NT_KEVENT *event = NULL;
    event_handle(handle, ZW_EVENT_ALL_ACCESS, &oa, true, NT_NotificationEvent, 1, &event);
    return event;
}

NT_STATUS NtZwReferenceEventHandle(void *handle, UINT32 access, void *type, void **out)
{
    extern void *nt_ExEventObjectType;
    if (!handle || !out) return NT_STATUS_INVALID_HANDLE;
    IrqState s = spin_lock_irqsave(&g_event_lock);
    NT_STATUS status = NT_STATUS_INVALID_HANDLE;
    for (ZwEventHandle *h = g_event_handles; h; h = h->next) {
        if (h != handle) continue;
        if (type && type != nt_ExEventObjectType) status = STATUS_OBJECT_TYPE_MISMATCH;
        else if (event_access(access) & ~h->access) status = STATUS_ACCESS_DENIED;
        else {
            h->event->refs++;
            *out = &h->event->dispatcher;
            status = NT_STATUS_SUCCESS;
        }
        break;
    }
    spin_unlock_irqrestore(&g_event_lock, s);
    return status;
}

static bool event_close_handle(void *handle)
{
    IrqState s = spin_lock_irqsave(&g_event_lock);
    ZwEventHandle **link = &g_event_handles;
    while (*link && *link != handle) link = &(*link)->next;
    ZwEventHandle *h = *link;
    ZwEvent *dead = NULL;
    if (h) {
        *link = h->next;
        h->event->handles--;
        dead = event_drop_locked(event_ref_locked(&h->event->dispatcher));
    }
    spin_unlock_irqrestore(&g_event_lock, s);
    kfree(dead);
    kfree(h);
    return h != NULL;
}

NT_API NT_STATUS nt_ZwWaitForSingleObject(void *handle, UINT8 alertable, const INT64 *timeout)
{
    void *object = NULL;
    NT_STATUS status = NtZwReferenceEventHandle(handle, ZW_SYNCHRONIZE, NULL, &object);
    if (status == NT_STATUS_INVALID_HANDLE)
        status = NtNativeObReferenceHandle(handle, ZW_SYNCHRONIZE, nt_ExSemaphoreObjectType, 0, &object);
    if (status == NT_STATUS_INVALID_HANDLE && NtPsReferenceThreadHandle(handle, &object))
        status = NT_STATUS_SUCCESS;
    if (!NT_SUCCESS_(status)) return status;
    status = nt_KeWaitForSingleObject(object, 0, 0, alertable, timeout);
    nt_ObfDereferenceObject(object);
    return status;
}

NT_API NTSTATUS nt_ZwOpenSymbolicLinkObject(void *handle, UINT32 access, NtObjectAttributes *oa)
{
    (void)access;
    if (!handle || !oa || oa->Length < sizeof(*oa) || !oa->ObjectName || oa->RootDirectory)
        return NT_STATUS_INVALID_PARAMETER;
    ZwObject *link = zw_new(ZW_SYMBOLIC_LINK);
    if (!link) return NT_STATUS_INSUFFICIENT_RESOURCES;
    if (!NtIoLinkTarget(oa->ObjectName, link->path, sizeof(link->path))) {
        kfree(link);
        return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    put_handle(handle, link);
    return NT_STATUS_SUCCESS;
}

NT_API NTSTATUS nt_ZwQuerySymbolicLinkObject(ZwObject *link, NT_UNICODE_STRING *target, UINT32 *required)
{
    if (!link || link->magic != ZW_MAGIC || link->kind != ZW_SYMBOLIC_LINK)
        return NT_STATUS_INVALID_HANDLE;
    if (!target) return NT_STATUS_INVALID_PARAMETER;
    size_t chars = strlen(link->path);
    UINT32 bytes = (UINT32)(chars + 1) * sizeof(NT_WCHAR);
    if (required) *required = bytes;
    if (!target->Buffer || target->MaximumLength < bytes) return NT_STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i <= chars; i++) target->Buffer[i] = (UINT8)link->path[i];
    target->Length = (UINT16)(bytes - sizeof(NT_WCHAR));
    return NT_STATUS_SUCCESS;
}

NT_API NTSTATUS nt_ZwOpenProcess(void *handle, UINT32 access, NtObjectAttributes *oa, const UINT64 *client)
{
    if (!handle || !oa || oa->Length < sizeof(*oa) || oa->ObjectName || !client ||
        client[0] > 0xffffffffu || !client[0]) return NT_STATUS_INVALID_PARAMETER;
    bool system = PsInitialSystemProcess && client[0] == PsInitialSystemProcess->UniqueProcessId;
    UmObject *process = system ? NULL : um_open_process((UINT32)client[0]);
    if (!system && !process) return (NT_STATUS)0xc000000b;   /* STATUS_INVALID_CID */
    if (oa->Attributes & OBJ_FORCE_ACCESS_CHECK) {
        bool limited;
        UINT32 granted;
        NT_STATUS st = process ? um_integrity_gate(process, access, &limited, &granted) : STATUS_ACCESS_DENIED;
        if (st || limited) { um_ob_unref(process); return st ? st : STATUS_ACCESS_DENIED; }
    }
    ZwObject *o = zw_new(ZW_PROCESS);
    if (!o) { um_ob_unref(process); return NT_STATUS_INSUFFICIENT_RESOURCES; }
    o->object = process;
    o->access = access;
    IrqState irq = spin_lock_irqsave(&g_process_handles_lock);
    o->process_next = g_process_handles;
    g_process_handles = o;
    spin_unlock_irqrestore(&g_process_handles_lock, irq);
    put_handle(handle, o);
    return NT_STATUS_SUCCESS;
}

NT_STATUS NtZwReferenceProcessHandle(void *handle, UmObject **object, bool *system)
{
    *object = NULL;
    *system = false;
    IrqState irq = spin_lock_irqsave(&g_process_handles_lock);
    ZwObject *entry = g_process_handles;
    while (entry && entry != handle) entry = entry->process_next;
    if (entry) {
        if (entry->object) *object = um_ob_ref(entry->object);
        else *system = true;
    }
    spin_unlock_irqrestore(&g_process_handles_lock, irq);
    return entry ? NT_STATUS_SUCCESS : NT_STATUS_INVALID_HANDLE;
}

static bool close_process_handle(void *handle)
{
    IrqState irq = spin_lock_irqsave(&g_process_handles_lock);
    ZwObject **link = &g_process_handles;
    while (*link && *link != handle) link = &(*link)->process_next;
    ZwObject *entry = *link;
    if (entry) *link = entry->process_next;
    spin_unlock_irqrestore(&g_process_handles_lock, irq);
    if (!entry) return false;
    um_ob_unref(entry->object);
    kfree(entry);
    return true;
}

NT_API NTSTATUS nt_ZwOpenProcessTokenEx(ZwObject *process, UINT32 access, UINT32 attrs, void *handle)
{
    (void)attrs;
    if (!handle) return NT_STATUS_INVALID_PARAMETER;
    UmObject *token = NULL;
    if ((UINT64)(uintptr_t)process == ~(UINT64)0) {
        UmProcess *current = UmCurrent();
        token = current ? um_token_for_process(current) : um_kernel_system_token();
    } else {
        if (!process || process->magic != ZW_MAGIC || process->kind != ZW_PROCESS) return NT_STATUS_INVALID_HANDLE;
        if (!(process->access & (0x400 | 0x1000 | 0x02000000 | 0x10000000))) return STATUS_ACCESS_DENIED;
        if (!process->object) {
            token = um_kernel_system_token();
        } else {
            IrqState s = ob_lock();
            UmProcess *p = process->object->proc;
            if (p) token = um_ob_ref(p->token);
            ob_unlock(s);
        }
    }
    if (!token) return (NT_STATUS)0xc000007c;         /* STATUS_NO_TOKEN */
    ZwObject *o = zw_new(ZW_TOKEN);
    if (!o) { um_ob_unref(token); return NT_STATUS_INSUFFICIENT_RESOURCES; }
    o->object = token;
    o->access = access;
    um_map_access(UO_TOKEN, access, &o->access);
    put_handle(handle, o);
    return NT_STATUS_SUCCESS;
}

NT_API NTSTATUS nt_ZwQueryInformationToken(ZwObject *token, UINT32 type, void *target, UINT32 cap, UINT32 *required)
{
    if (!token || token->magic != ZW_MAGIC || token->kind != ZW_TOKEN) return NT_STATUS_INVALID_HANDLE;
    if (!(token->access & 0x8)) return STATUS_ACCESS_DENIED;    /* TOKEN_QUERY */
    return um_query_token_kernel(token->object, type, target, cap, required);
}

static bool section_name(const NtObjectAttributes *oa, char *out, size_t cap)
{
    if (oa && (oa->Length < sizeof(*oa) || oa->RootDirectory)) return false;
    if (oa && oa->ObjectName && oa->ObjectName->Length / 2 >= cap) return false;
    ustr_ascii(oa ? oa->ObjectName : NULL, out, (int)cap);
    static const char *const prefixes[] = { "\\BaseNamedObjects\\", "\\Sessions\\1\\BaseNamedObjects\\" };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++) {
        size_t len = strlen(prefixes[i]);
        if (!strncmp(out, prefixes[i], len)) {
            memmove(out, out + len, strlen(out + len) + 1);
            break;
        }
    }
    return true;
}

static NT_STATUS section_handle(void *handle, UmObject *section, UINT32 access)
{
    ZwObject *o = zw_new(section ? ZW_SECTION : ZW_PHYSICAL_SECTION);
    if (!o) { um_ob_unref(section); return NT_STATUS_INSUFFICIENT_RESOURCES; }
    o->object = section;
    o->access = access;
    um_map_access(UO_SECTION, access, &o->access);
    IrqState irq = spin_lock_irqsave(&g_section_lock);
    o->process_next = g_section_handles;
    g_section_handles = o;
    spin_unlock_irqrestore(&g_section_lock, irq);
    put_handle(handle, o);
    return NT_STATUS_SUCCESS;
}

static ZwObject *section_handle_locked(const void *handle)
{
    ZwObject *entry = g_section_handles;
    while (entry && entry != handle) entry = entry->process_next;
    return entry;
}

static ZwSectionRef *section_register_pointer_locked(UmObject *section, ZwSectionRef *fresh)
{
    ZwSectionRef *ref = g_section_refs;
    while (ref && ref->section != section) ref = ref->next;
    if (ref) {
        ref->refs++;
        return fresh;
    }
    *fresh = (ZwSectionRef){g_section_refs, um_ob_ref(section), 1};
    g_section_refs = fresh;
    return NULL;
}

NT_STATUS NtZwReferenceSectionHandle(void *handle, UINT32 access, void *type, void **out)
{
    IrqState irq = spin_lock_irqsave(&g_section_lock);
    bool found = section_handle_locked(handle) != NULL;
    spin_unlock_irqrestore(&g_section_lock, irq);
    if (!found) return NT_STATUS_INVALID_HANDLE;
    if (type && type != nt_MmSectionObjectType) return STATUS_OBJECT_TYPE_MISMATCH;
    ZwSectionRef *fresh = kmalloc(sizeof(*fresh));
    if (!fresh) return NT_STATUS_INSUFFICIENT_RESOURCES;
    irq = spin_lock_irqsave(&g_section_lock);
    ZwObject *entry = section_handle_locked(handle);
    NT_STATUS st = NT_STATUS_INVALID_HANDLE;
    if (entry && entry->kind == ZW_PHYSICAL_SECTION) {
        st = NT_STATUS_NOT_SUPPORTED;
    } else if (entry) {
        um_map_access(UO_SECTION, access, &access);
        st = STATUS_ACCESS_DENIED;
        if (!(access & ~entry->access)) {
            fresh = section_register_pointer_locked(entry->object, fresh);
            *out = entry->object;
            st = NT_STATUS_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&g_section_lock, irq);
    kfree(fresh);
    return st;
}

bool NtZwSectionObjectRef(void *object, bool add)
{
    IrqState irq = spin_lock_irqsave(&g_section_lock);
    ZwSectionRef **link = &g_section_refs;
    while (*link && (*link)->section != object) link = &(*link)->next;
    ZwSectionRef *ref = *link, *last = NULL;
    if (ref) {
        if (add) ref->refs++;
        else if (!--ref->refs) { *link = ref->next; last = ref; }
    }
    spin_unlock_irqrestore(&g_section_lock, irq);
    if (last) { um_ob_unref(last->section); kfree(last); }
    return ref != NULL;
}

static bool close_section_handle(void *handle)
{
    IrqState irq = spin_lock_irqsave(&g_section_lock);
    ZwObject **link = &g_section_handles;
    while (*link && *link != handle) link = &(*link)->process_next;
    ZwObject *entry = *link;
    if (entry) *link = entry->process_next;
    spin_unlock_irqrestore(&g_section_lock, irq);
    if (!entry) return false;
    um_ob_unref(entry->object);
    kfree(entry);
    return true;
}

static NT_STATUS create_section(const NtObjectAttributes *oa, const INT64 *size, UINT32 prot,
                                UINT32 flags, ZwObject *file, UmObject **section)
{
    if (size && *size < 0) return NT_STATUS_INVALID_PARAMETER;
    bool image = flags == SEC_IMAGE || flags == SEC_IMAGE_NO_EXECUTE;
    bool write_combine = flags == (SEC_COMMIT | SEC_WRITECOMBINE);
    if (flags != SEC_COMMIT && !write_combine && !image) return NT_STATUS_NOT_SUPPORTED;
    if (flags == SEC_IMAGE_NO_EXECUTE && prot != 0x02) return NT_STATUS_INVALID_PARAMETER;
    if (oa && oa->Length >= sizeof(*oa) && oa->SecurityDescriptor) return NT_STATUS_NOT_SUPPORTED;
    if (file && (file->magic != ZW_MAGIC || file->kind != ZW_FILE || !file->node))
        return NT_STATUS_INVALID_HANDLE;
    char name[256];
    if (!section_name(oa, name, sizeof(name))) return NT_STATUS_INVALID_PARAMETER;
    NT_STATUS st = image
        ? um_create_image_section_kernel(name, file ? file->node : NULL, section)
        : um_create_section_kernel(name, size ? (UINT64)*size : 0, prot, file ? file->node : NULL,
                                   write_combine, section);
    if (write_combine)
        kprintf("[NT] CreateSection SEC_COMMIT|SEC_WRITECOMBINE: bytes=%llu status=0x%08x\n",
                size ? (unsigned long long)*size : 0, (UINT32)st);
    return st;
}

NT_API NTSTATUS nt_ZwCreateSection(void *handle, UINT32 access, NtObjectAttributes *oa, const INT64 *size,
                                  UINT32 prot, UINT32 flags, ZwObject *file)
{
    if (!handle) return NT_STATUS_INVALID_PARAMETER;
    UmObject *section;
    NT_STATUS st = create_section(oa, size, prot, flags, file, &section);
    return NT_SUCCESS_(st) ? section_handle(handle, section, access) : st;
}

NT_API NTSTATUS nt_MmCreateSection(void **object, UINT32 access, NtObjectAttributes *oa, const INT64 *size,
                                  UINT32 prot, UINT32 flags, ZwObject *file, NT_FILE_OBJECT *file_object)
{
    if (!object || (file && file_object)) return NT_STATUS_INVALID_PARAMETER;
    *object = NULL;
    if (file_object) return NT_STATUS_NOT_SUPPORTED;             /* native device FILE_OBJECT backing */
    UINT32 mapped;
    if (!um_map_access(UO_SECTION, access, &mapped)) return STATUS_ACCESS_DENIED;
    ZwSectionRef *ref = kmalloc(sizeof(*ref));
    if (!ref) return NT_STATUS_INSUFFICIENT_RESOURCES;
    UmObject *section;
    NT_STATUS st = create_section(oa, size, prot, flags, file, &section);
    if (!NT_SUCCESS_(st)) { kfree(ref); return st; }
    IrqState irq = spin_lock_irqsave(&g_section_lock);
    ref = section_register_pointer_locked(section, ref);
    spin_unlock_irqrestore(&g_section_lock, irq);
    kfree(ref);
    *object = section;
    um_ob_unref(section);
    return NT_STATUS_SUCCESS;
}

NT_API NTSTATUS nt_ZwOpenSection(void *handle, UINT32 access, NtObjectAttributes *oa)
{
    static const NT_WCHAR physical_name[] = u"\\Device\\PhysicalMemory";
    static const NT_UNICODE_STRING physical = {
        sizeof(physical_name) - sizeof(NT_WCHAR), sizeof(physical_name), (NT_WCHAR *)physical_name
    };
    char name[256];
    if (!handle || !section_name(oa, name, sizeof(name)) || !name[0]) return NT_STATUS_INVALID_PARAMETER;
    if (oa->ObjectName && oa->ObjectName->Buffer &&
        nt_RtlEqualUnicodeString(oa->ObjectName, &physical,
                                 (oa->Attributes & OBJ_CASE_INSENSITIVE) != 0)) {
        if (!(oa->Attributes & OBJ_KERNEL_HANDLE) || (oa->Attributes & OBJ_FORCE_ACCESS_CHECK))
            return STATUS_ACCESS_DENIED;
        /* VidMm keeps this kernel handle from adapter initialization until
         * teardown. The object has no ordinary section backing. */
        NT_STATUS st = section_handle(handle, NULL, access);
        kprintf("[NT] ZwOpenSection PhysicalMemory: status=0x%08x\n", (UINT32)st);
        return st;
    }
    UmObject *section;
    NT_STATUS st = um_open_section_kernel(name, access, (oa->Attributes & OBJ_FORCE_ACCESS_CHECK) != 0, &section);
    return NT_SUCCESS_(st) ? section_handle(handle, section, access) : st;
}

static UmProcess *section_process(ZwObject *process, bool *pinned, bool *system)
{
    *pinned = false;
    *system = false;
    if ((UINT64)(uintptr_t)process == ~(UINT64)0) {
        UmProcess *current = UmCurrent();
        *system = !current;
        return current;
    }
    IrqState irq = spin_lock_irqsave(&g_process_handles_lock);
    ZwObject *entry = g_process_handles;
    while (entry && entry != process) entry = entry->process_next;
    UmObject *object = NULL;
    if (entry && (entry->access & (0x8 | 0x02000000 | 0x10000000))) {
        object = um_ob_ref(entry->object);                       /* PROCESS_VM_OPERATION */
        *system = !object;
    }
    spin_unlock_irqrestore(&g_process_handles_lock, irq);
    UmProcess *p = um_kernel_pin_process(object);
    um_ob_unref(object);
    *pinned = p != NULL;
    return p;
}

static NT_STATUS map_section_view(UmObject *section, UmProcess *process, bool system, void **base,
                                  UINT64 zero_bits, const UINT64 *offset, UINT64 *size,
                                  UINT32 inherit, UINT32 type, UINT32 prot)
{
    if (!base || !size || (inherit != 1 && inherit != 2)) return NT_STATUS_INVALID_PARAMETER;
    if (zero_bits || type || (inherit == 1 && !um_is_image_section(section))) return NT_STATUS_NOT_SUPPORTED;
    if (prot != 0x02 && prot != 0x04 && prot != 0x08 && prot != 0x10 && prot != 0x20 &&
        prot != 0x40 && prot != 0x80) return NT_STATUS_INVALID_PARAMETER;
    if (system) {
        return um_map_kernel_section(section, base, size, offset ? *offset : 0, prot);
    }
    if (!process) return NT_STATUS_INVALID_HANDLE;
    UINT64 va = (UINT64)(uintptr_t)*base;
    if (va && (va < 0x10000 || va > process->lay.alloc_max)) return NT_STATUS_INVALID_PARAMETER;
    NT_STATUS st = um_map_section_object(process, section, &va, offset ? *offset : 0, size, type, prot,
                                        process->lay.alloc_min, process->lay.alloc_max, 0);
    if (NT_SUCCESS_(st)) *base = (void *)(uintptr_t)va;
    return st;
}

NT_API NTSTATUS nt_ZwMapViewOfSection(ZwObject *section, ZwObject *process, void **base,
                                     UINT64 zero_bits, UINT64 commit, const UINT64 *offset, UINT64 *size,
                                     UINT32 inherit, UINT32 type, UINT32 prot)
{
    (void)commit;
    UINT32 required = 4;                                                  /* SECTION_MAP_READ */
    if (prot == 4 || prot == 0x40) required |= 2;                         /* SECTION_MAP_WRITE */
    if (prot == 0x10 || prot == 0x20 || prot == 0x40 || prot == 0x80) required |= 8;
    IrqState irq = spin_lock_irqsave(&g_section_lock);
    ZwObject *entry = section_handle_locked(section);
    bool physical = entry && entry->kind == ZW_PHYSICAL_SECTION;
    UmObject *object = entry && (entry->access & required) == required ? um_ob_ref(entry->object) : NULL;
    spin_unlock_irqrestore(&g_section_lock, irq);
    if (physical) return NT_STATUS_NOT_SUPPORTED;
    if (!object) return entry ? STATUS_ACCESS_DENIED : NT_STATUS_INVALID_HANDLE;
    bool pinned, system;
    UmProcess *p = section_process(process, &pinned, &system);
    NT_STATUS st = map_section_view(object, p, system, base, zero_bits, offset, size, inherit, type, prot);
    if (pinned) um_kernel_unpin_process(p);
    um_ob_unref(object);
    return st;
}

NT_API NTSTATUS nt_ZwUnmapViewOfSection(ZwObject *process, void *address)
{
    bool pinned, system;
    UmProcess *p = section_process(process, &pinned, &system);
    if (system) return um_unmap_kernel_section(address);
    if (!p) return NT_STATUS_INVALID_HANDLE;
    NT_STATUS st = um_unmap_section_object(p, (UINT64)(uintptr_t)address);
    if (pinned) um_kernel_unpin_process(p);
    return st;
}

NT_API NTSTATUS nt_MmMapViewOfSection(void *section, void *process, void **base,
                                     UINT64 zero_bits, UINT64 commit, const UINT64 *offset, UINT64 *size,
                                     UINT32 inherit, UINT32 type, UINT32 prot)
{
    (void)commit;
    if (!NtZwSectionObjectRef(section, true)) return NT_STATUS_INVALID_HANDLE;
    bool system = process && process == PsInitialSystemProcess;
    UmProcess *p = system ? NULL : NtPsPinProcessObject(process);
    NT_STATUS st = map_section_view(section, p, system, base, zero_bits, offset, size, inherit, type, prot);
    if (p) um_kernel_unpin_process(p);
    NtZwSectionObjectRef(section, false);
    return st;
}

NT_API NTSTATUS nt_MmUnmapViewOfSection(void *process, void *address)
{
    if (process && process == PsInitialSystemProcess) return um_unmap_kernel_section(address);
    UmProcess *p = NtPsPinProcessObject(process);
    if (!p) return NT_STATUS_INVALID_HANDLE;
    NT_STATUS st = um_unmap_section_object(p, (UINT64)(uintptr_t)address);
    um_kernel_unpin_process(p);
    return st;
}

NT_API NTSTATUS nt_MmMapViewInSystemSpaceEx(void *section, void **base, UINT64 *size,
                                          UINT64 *offset, UINT64 flags)
{
    if (!base || !size) return NT_STATUS_INVALID_PARAMETER;
    if (flags & ~UINT64_C(1)) return NT_STATUS_NOT_SUPPORTED;
    /* Frames are loaded when the section is created, so the in-page
     * exception flag does not change how a resident view is mapped. */
    if (!NtZwSectionObjectRef(section, true)) return NT_STATUS_INVALID_HANDLE;
    void *view = NULL;                                            /* MappedBase is output-only */
    UINT64 off = offset ? ALIGN_DOWN(*offset, PAGE_SIZE) : 0;
    NT_STATUS st = um_map_kernel_section(section, &view, size, off, 0);
    NtZwSectionObjectRef(section, false);
    if (NT_SUCCESS_(st)) {
        *base = view;
        if (offset) *offset = off;
    }
    return st;
}

NT_API NTSTATUS nt_MmMapViewInSystemSpace(void *section, void **base, UINT64 *size)
{
    return nt_MmMapViewInSystemSpaceEx(section, base, size, NULL, 0);
}

NT_API NTSTATUS nt_MmUnmapViewInSystemSpace(void *base)
{
    return um_unmap_kernel_section(base);
}

/* Kernel Zw buffers are captured as native pointers. The modern process
 * VM owns these ranges, so its lock and lifetime rules also apply here. */
static NTSTATUS zw_vm_lock(ZwObject *handle, UINT32 required, UmProcess **target, bool *pinned)
{
    if (KeIrql() != PASSIVE_LEVEL) return (NTSTATUS)0xC0000184u; /* STATUS_INVALID_DEVICE_STATE */
    *pinned = false;
    UmProcess *p;
    if ((UINT64)(uintptr_t)handle == ~(UINT64)0) {
        p = UmCurrent();
        if (!p) return NT_STATUS_NOT_SUPPORTED;     /* System has no modern process VADs */
    } else {
        if ((uintptr_t)handle < PHYSMAP_BASE || !paging_virt_to_phys((uintptr_t)handle) ||
            handle->magic != ZW_MAGIC || handle->kind != ZW_PROCESS) return NT_STATUS_INVALID_HANDLE;
        UINT32 granted;
        if (!um_map_access(UO_PROCESS, handle->access, &granted) || !(granted & required))
            return STATUS_ACCESS_DENIED;
        if (!handle->object) return NT_STATUS_NOT_SUPPORTED;
        p = um_kernel_pin_process(handle->object);
        if (!p) return (NTSTATUS)0xC000010Au;       /* STATUS_PROCESS_IS_TERMINATING */
        *pinned = true;
    }
    um_lock_excl(&p->lock);
    *target = p;
    return NT_STATUS_SUCCESS;
}

static void zw_vm_unlock(UmProcess *p, bool pinned)
{
    um_unlock_excl(&p->lock);
    if (pinned) um_kernel_unpin_process(p);
}

enum { ZW_VM_OPERATION = 0x8, ZW_VM_QUERY = 0x400 };

NT_API NTSTATUS nt_ZwAllocateVirtualMemory(ZwObject *process, void **base, UINT64 zero_bits,
                                          UINT64 *size, UINT32 type, UINT32 protect)
{
    const UINT32 reserve_commit = 0x3000u, reset = 0x80000u, top_down = 0x100000u;
    if (!base || !size || !*size || (!*base && zero_bits > 20)) return NT_STATUS_INVALID_PARAMETER;
    if (type != reset && (!(type & reserve_commit) || (type & ~(reserve_commit | top_down))))
        return NT_STATUS_NOT_SUPPORTED;
    UmProcess *p;
    bool pinned;
    NTSTATUS st = zw_vm_lock(process, ZW_VM_OPERATION, &p, &pinned);
    if (!NT_SUCCESS_(st)) return st;
    UINT64 address = (UINT64)(uintptr_t)*base, bytes = *size;
    UINT64 hi = p->lay.alloc_max;
    if (!address && zero_bits) {
        UINT64 limit = (UINT64)1 << (64 - zero_bits);
        if (limit < hi) hi = limit;
    }
    st = um_allocate_vm_locked(p, &address, &bytes, type, protect, p->lay.alloc_min, hi, 0);
    zw_vm_unlock(p, pinned);
    if (NT_SUCCESS_(st)) {
        *base = (void *)(uintptr_t)address;
        *size = bytes;
    }
    return st;
}

NT_API NTSTATUS nt_ZwFreeVirtualMemory(ZwObject *process, void **base, UINT64 *size, UINT32 type)
{
    if (!base || !size || (type != 0x4000 && type != 0x8000)) return NT_STATUS_INVALID_PARAMETER;
    UmProcess *p;
    bool pinned;
    NTSTATUS st = zw_vm_lock(process, ZW_VM_OPERATION, &p, &pinned);
    if (!NT_SUCCESS_(st)) return st;
    UINT64 address = (UINT64)(uintptr_t)*base, bytes = *size;
    st = um_free_vm_locked(p, &address, &bytes, type);
    zw_vm_unlock(p, pinned);
    if (NT_SUCCESS_(st)) {
        *base = (void *)(uintptr_t)address;
        *size = bytes;
    }
    return st;
}

NT_API NTSTATUS nt_ZwQueryVirtualMemory(ZwObject *process, const void *base, UINT32 type,
                                       void *information, UINT64 length, UINT64 *returned)
{
    if (type) return STATUS_INVALID_INFO_CLASS;     /* MemoryBasicInformation */
    if (!information) return NT_STATUS_INVALID_PARAMETER;
    if (length < sizeof(UmMemoryBasicInfo)) return NT_STATUS_INFO_LENGTH_MISMATCH;
    UmProcess *p;
    bool pinned;
    NTSTATUS st = zw_vm_lock(process, ZW_VM_QUERY, &p, &pinned);
    if (!NT_SUCCESS_(st)) return st;
    UmMemoryBasicInfo info;
    st = um_query_vm_locked(p, (UINT64)(uintptr_t)base, &info);
    zw_vm_unlock(p, pinned);
    if (NT_SUCCESS_(st)) {
        memcpy(information, &info, sizeof(info));
        if (returned) *returned = sizeof(info);
    }
    return st;
}

NT_API NTSTATUS nt_ZwProtectVirtualMemory(ZwObject *process, void **base, UINT64 *size,
                                         UINT32 protect, UINT32 *old)
{
    if (!base || !size || !old) return NT_STATUS_INVALID_PARAMETER;
    UmProcess *p;
    bool pinned;
    NTSTATUS st = zw_vm_lock(process, ZW_VM_OPERATION, &p, &pinned);
    if (!NT_SUCCESS_(st)) return st;
    UINT64 address = (UINT64)(uintptr_t)*base, bytes = *size;
    st = um_protect_vm_locked(p, &address, &bytes, protect, old);
    zw_vm_unlock(p, pinned);
    if (NT_SUCCESS_(st)) {
        *base = (void *)(uintptr_t)address;
        *size = bytes;
    }
    return st;
}

static NTSTATUS zw_resident_vm(ZwObject *process, void **base, UINT64 *size, UINT32 map, bool lock)
{
    if (!base || !size || !map || (map & ~3u)) return NT_STATUS_INVALID_PARAMETER;
    UmProcess *p;
    bool pinned;
    NTSTATUS st = zw_vm_lock(process, ZW_VM_OPERATION, &p, &pinned);
    if (!NT_SUCCESS_(st)) return st;
    UINT64 address = (UINT64)(uintptr_t)*base, bytes = *size;
    st = um_resident_vm_locked(p, &address, &bytes, lock);
    zw_vm_unlock(p, pinned);
    if (NT_SUCCESS_(st)) {
        *base = (void *)(uintptr_t)address;
        *size = bytes;
    }
    return st;
}

NT_API NTSTATUS nt_ZwLockVirtualMemory(ZwObject *process, void **base, UINT64 *size, UINT32 map)
{
    return zw_resident_vm(process, base, size, map, true);
}

NT_API NTSTATUS nt_ZwUnlockVirtualMemory(ZwObject *process, void **base, UINT64 *size, UINT32 map)
{
    return zw_resident_vm(process, base, size, map, false);
}

typedef struct {
    const void *address;
    UINT64 size;
} ZwMemoryRange;

NT_API NTSTATUS nt_ZwSetInformationVirtualMemory(ZwObject *process, UINT32 kind, UINT64 count,
                                                const ZwMemoryRange *ranges, const void *information,
                                                UINT32 length)
{
    if (kind == 1) return NT_STATUS_NOT_SUPPORTED;               /* VmPagePriorityInformation */
    if (kind) return STATUS_INVALID_INFO_CLASS;                  /* VmPrefetchInformation */
    if (length != sizeof(UINT32)) return NT_STATUS_INFO_LENGTH_MISMATCH;
    if (!information || *(const UINT32 *)information || !ranges ||
        !count || count > SIZE_MAX / sizeof(*ranges))
        return NT_STATUS_INVALID_PARAMETER;
    UmProcess *p;
    bool pinned;
    NT_STATUS st = zw_vm_lock(process, ZW_VM_OPERATION, &p, &pinned);
    if (!NT_SUCCESS_(st)) return st;
    for (UINT64 i = 0; i < count; i++) {
        UINT64 base = (UINT64)(uintptr_t)ranges[i].address, bytes = ranges[i].size;
        st = um_resident_vm_locked(p, &base, &bytes, true);
        if (!NT_SUCCESS_(st)) break;
    }
    zw_vm_unlock(p, pinned);
    return st;
}

/* -----------------------------------------------------------------------
 * Registry
 * ----------------------------------------------------------------------- */
NT_API NTSTATUS nt_ZwCreateKey(void *handle, UINT32 access, NtObjectAttributes *oa, UINT32 title,
                               NT_UNICODE_STRING *cls, UINT32 options, UINT32 *disposition)
{
    (void)access; (void)title; (void)cls; (void)options;
    char path[256];
    if (!oa || !oa_reg_path(oa, path, sizeof(path))) return NT_STATUS_INVALID_PARAMETER;
    bool existed = um_registry_key_exists(path);
    if (!um_registry_create_key(path)) return NT_STATUS_INSUFFICIENT_RESOURCES;
    ZwObject *o = zw_new(ZW_KEY);
    if (!o) return NT_STATUS_INSUFFICIENT_RESOURCES;
    strncpy(o->path, path, sizeof(o->path) - 1);
    if (!put_handle(handle, o)) { kfree(o); return NT_STATUS_ACCESS_VIOLATION; }
    if (disposition) *disposition = existed ? 2 : 1;   /* OPENED_EXISTING / CREATED_NEW */
    return NT_STATUS_SUCCESS;
}

NT_API NTSTATUS nt_ZwOpenKey(void *handle, UINT32 access, NtObjectAttributes *oa)
{
    (void)access;
    char path[256];
    if (!oa || !oa_reg_path(oa, path, sizeof(path))) return NT_STATUS_INVALID_PARAMETER;
    if (!um_registry_key_exists(path)) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    ZwObject *o = zw_new(ZW_KEY);
    if (!o) return NT_STATUS_INSUFFICIENT_RESOURCES;
    strncpy(o->path, path, sizeof(o->path) - 1);
    if (!put_handle(handle, o)) { kfree(o); return NT_STATUS_ACCESS_VIOLATION; }
    return NT_STATUS_SUCCESS;
}

static NTSTATUS edit_zw_value(ZwObject *key, NT_UNICODE_STRING *name, UINT32 title,
                              UINT32 type, const void *data, UINT32 size, bool remove)
{
    if (!key || key->magic != ZW_MAGIC || key->kind != ZW_KEY) return NT_STATUS_INVALID_HANDLE;
    char narrow[128];
    UINT16 wide[128];
    ustr_ascii(name, narrow, sizeof(narrow));
    UINT32 length = 0;
    for (; narrow[length]; length++) wide[length] = (UINT8)narrow[length];
    wide[length] = 0;
    NT_UNICODE_STRING value_name = {length * 2, (length + 1) * 2, wide};
    return NtRegEditValueByPath(key->path, &value_name, title, type, data, size, remove);
}

NT_API NTSTATUS nt_ZwSetValueKey(ZwObject *key, NT_UNICODE_STRING *name, UINT32 title, UINT32 type,
                                 void *data, UINT32 size)
{
    return edit_zw_value(key, name, title, type, data, size, false);
}

static bool is_key(const ZwObject *key)
{
    return key && key->magic == ZW_MAGIC && key->kind == ZW_KEY;
}

NT_API NT_STATUS nt_ZwFlushKey(ZwObject *key)
{
    return is_key(key) ? (NT_STATUS)um_registry_flush_key(key->path) : NT_STATUS_INVALID_HANDLE;
}

/* Hand an information record built in @info (@need bytes, of which the
 * first @fixed are its fixed part) to a caller's buffer, as the registry
 * does on Windows: *ResultLength is always the full size; a buffer shorter
 * than the fixed part gets nothing (BUFFER_TOO_SMALL); one that holds the
 * fixed part but not the rest gets as much as fits (BUFFER_OVERFLOW). */
static NTSTATUS give_info(const UINT8 *info, UINT32 need, UINT32 fixed, void *out, UINT32 cap, UINT32 *result_len)
{
    if (result_len) *result_len = need;
    if (cap < fixed) return NT_STATUS_BUFFER_TOO_SMALL;
    if (!out) return NT_STATUS_ACCESS_VIOLATION;
    memcpy(out, info, cap < need ? cap : need);
    return cap < need ? NT_STATUS_BUFFER_OVERFLOW : NT_STATUS_SUCCESS;
}

/* KEY_VALUE_{BASIC 0, FULL 1, PARTIAL 2}_INFORMATION for one value (its
 * name UTF-16, @nchars characters), shared by ZwQueryValueKey and
 * ZwEnumerateValueKey */
static NTSTATUS value_info(const UINT16 *name, UINT32 nchars, UINT32 type, const void *data, UINT32 dlen,
                           UINT32 cls, void *out, UINT32 cap, UINT32 *result_len)
{
    UINT32 nlen = 2 * nchars, need, fixed, doff = 0;
    switch (cls) {
    case 0: fixed = 12; need = fixed + nlen; break;               /* TitleIndex, Type, NameLength, Name[] */
    case 1: fixed = 20; doff = (fixed + nlen + 7) & ~7u; need = doff + dlen; break;
                                                                  /* + DataOffset, DataLength; data 8-aligned */
    case 2: fixed = 12; need = fixed + dlen; break;               /* TitleIndex, Type, DataLength, Data[] */
    default: return STATUS_INVALID_INFO_CLASS;
    }
    UINT8 *info = kzalloc(need);
    if (!info) return NT_STATUS_INSUFFICIENT_RESOURCES;
    memcpy(info + 4, &type, 4);
    if (cls == 0) {
        memcpy(info + 8, &nlen, 4);
        memcpy(info + 12, name, nlen);
    } else if (cls == 1) {
        memcpy(info + 8, &doff, 4);
        memcpy(info + 12, &dlen, 4);
        memcpy(info + 16, &nlen, 4);
        memcpy(info + 20, name, nlen);
        if (dlen) memcpy(info + doff, data, dlen);
    } else {
        memcpy(info + 8, &dlen, 4);
        if (dlen) memcpy(info + 12, data, dlen);
    }
    NTSTATUS st = give_info(info, need, fixed, out, cap, result_len);
    kfree(info);
    return st;
}

NT_API NTSTATUS nt_ZwQueryValueKey(ZwObject *key, NT_UNICODE_STRING *name, UINT32 cls, void *out,
                                   UINT32 cap, UINT32 *result_len)
{
    if (!is_key(key)) return NT_STATUS_INVALID_HANDLE;
    char nm[128];
    ustr_ascii(name, nm, sizeof(nm));
    UINT32 type = 0;
    int len = um_registry_get_value(key->path, nm, &type, NULL, 0);
    if (len < 0) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    UINT8 *data = kmalloc((UINT32)len + 1);
    if (!data) return NT_STATUS_INSUFFICIENT_RESOURCES;
    int got = um_registry_get_value(key->path, nm, &type, data, len);
    if (got < 0) { kfree(data); return NT_STATUS_OBJECT_NAME_NOT_FOUND; }
    if (got > len) got = len;                         /* (grew in between: what was read) */
    UINT16 wn[128];
    UINT32 n = 0;
    for (; nm[n]; n++) wn[n] = (UINT8)nm[n];
    NTSTATUS st = value_info(wn, n, type, data, (UINT32)got, cls, out, cap, result_len);
    kfree(data);
    return st;
}

/* ZwEnumerateValueKey: the @index'th value, as ZwQueryValueKey gives it */
NT_API NTSTATUS nt_ZwEnumerateValueKey(ZwObject *key, UINT32 index, UINT32 cls, void *out,
                                       UINT32 cap, UINT32 *result_len)
{
    if (!is_key(key)) return NT_STATUS_INVALID_HANDLE;
    UINT16 name[256];
    int nlen = 0;
    UINT32 type = 0;
    int len = um_registry_enum_value(key->path, index, name, 256, &nlen, &type, NULL, 0);
    if (len == -2) return NT_STATUS_KEY_DELETED;
    if (len < 0) return STATUS_NO_MORE_ENTRIES;
    UINT8 *data = kmalloc((UINT32)len + 1);
    if (!data) return NT_STATUS_INSUFFICIENT_RESOURCES;
    int got = um_registry_enum_value(key->path, index, name, 256, &nlen, &type, data, len);
    if (got < 0) { kfree(data); return STATUS_NO_MORE_ENTRIES; }
    if (got > len) got = len;
    if (nlen > 256) nlen = 256;
    NTSTATUS st = value_info(name, (UINT32)nlen, type, data, (UINT32)got, cls, out, cap, result_len);
    kfree(data);
    return st;
}

/* KEY_{BASIC 0, NODE 1, FULL 2, NAME 3}_INFORMATION for the key at @path
 * (named @name, @nchars UTF-16 characters), shared by ZwQueryKey and
 * ZwEnumerateKey.  NovaOS keys have no class, so ClassOffset is -1 and
 * ClassLength 0. */
static NTSTATUS key_info(const char *path, const UINT16 *name, UINT32 nchars, UINT32 cls,
                         void *out, UINT32 cap, UINT32 *result_len)
{
    UmRegKeyInfo ki;
    if (!um_registry_query_key(path, &ki)) return NT_STATUS_KEY_DELETED;
    UINT32 nlen = 2 * nchars, need, fixed, no_class = 0xFFFFFFFFu;
    UINT8 *info;
    switch (cls) {
    case 0:                                               /* LastWriteTime, TitleIndex, NameLength, Name[] */
        fixed = 16; need = fixed + nlen;
        if (!(info = kzalloc(need))) return NT_STATUS_INSUFFICIENT_RESOURCES;
        memcpy(info, &ki.wtime, 8);
        memcpy(info + 12, &nlen, 4);
        memcpy(info + 16, name, nlen);
        break;
    case 1:                                               /* + ClassOffset, ClassLength before NameLength */
        fixed = 24; need = fixed + nlen;
        if (!(info = kzalloc(need))) return NT_STATUS_INSUFFICIENT_RESOURCES;
        memcpy(info, &ki.wtime, 8);
        memcpy(info + 12, &no_class, 4);
        memcpy(info + 20, &nlen, 4);
        memcpy(info + 24, name, nlen);
        break;
    case 2:                                               /* the counts; Class[] (none) */
        fixed = 44; need = fixed;
        if (!(info = kzalloc(need))) return NT_STATUS_INSUFFICIENT_RESOURCES;
        memcpy(info, &ki.wtime, 8);
        memcpy(info + 12, &no_class, 4);
        memcpy(info + 20, &ki.subkeys, 4);
        memcpy(info + 24, &ki.max_name, 4);
        memcpy(info + 32, &ki.values, 4);
        memcpy(info + 36, &ki.max_value_name, 4);
        memcpy(info + 40, &ki.max_data, 4);
        break;
    case 3: {                                             /* NameLength, Name[]: the full "\REGISTRY\..." */
        char full[300];
        ksnprintf(full, sizeof(full), "\\REGISTRY\\%s", path);
        UINT32 n = (UINT32)strlen(full);
        fixed = 4; need = fixed + 2 * n;
        if (!(info = kzalloc(need))) return NT_STATUS_INSUFFICIENT_RESOURCES;
        UINT32 fl = 2 * n;
        memcpy(info, &fl, 4);
        for (UINT32 i = 0; i < n; i++) { UINT16 c = (UINT8)full[i]; memcpy(info + 4 + 2 * i, &c, 2); }
        break;
    }
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
    NTSTATUS st = give_info(info, need, fixed, out, cap, result_len);
    kfree(info);
    return st;
}

NT_API NTSTATUS nt_ZwQueryKey(ZwObject *key, UINT32 cls, void *out, UINT32 cap, UINT32 *result_len)
{
    if (!is_key(key)) return NT_STATUS_INVALID_HANDLE;
    const char *leaf = key->path;                         /* the key's own name: its last component */
    for (const char *c = key->path; *c; c++) if (*c == '\\') leaf = c + 1;
    UINT16 name[256];
    UINT32 n = 0;
    for (; leaf[n] && n < 255; n++) name[n] = (UINT8)leaf[n];
    return key_info(key->path, name, n, cls, out, cap, result_len);
}

/* ZwEnumerateKey: the @index'th subkey, as ZwQueryKey would describe it */
NT_API NTSTATUS nt_ZwEnumerateKey(ZwObject *key, UINT32 index, UINT32 cls, void *out,
                                  UINT32 cap, UINT32 *result_len)
{
    if (!is_key(key)) return NT_STATUS_INVALID_HANDLE;
    if (cls > 2) return STATUS_INVALID_INFO_CLASS;        /* (KeyNameInformation is ZwQueryKey's) */
    UINT16 name[256];
    int n = um_registry_enum_key(key->path, index, name, 255, NULL);
    if (n == -2) return NT_STATUS_KEY_DELETED;
    if (n < 0) return STATUS_NO_MORE_ENTRIES;
    if (n > 255) n = 255;
    char sub[300];
    int at = ksnprintf(sub, sizeof(sub), "%s\\", key->path);
    if (at < 0 || at >= (int)sizeof(sub)) return NT_STATUS_OBJECT_NAME_INVALID;
    for (int i = 0; i < n && at < (int)sizeof(sub) - 1; i++) sub[at++] = name[i] && name[i] < 0x80 ? (char)name[i] : '?';
    sub[at] = 0;
    return key_info(sub, name, (UINT32)n, cls, out, cap, result_len);
}

/* NovaOS's registry keeps no security descriptors (no ACLs on keys), so
 * there is nothing to change: accepted, as a driver setting its key's
 * ACL expects */
NT_API NTSTATUS nt_ZwSetSecurityObject(void *handle, UINT32 info, void *sd)
{
    (void)info; (void)sd;
    if (!handle) return NT_STATUS_INVALID_HANDLE;
    return NT_STATUS_SUCCESS;
}

/* The registry path a Zw key handle stands for (without "\Registry\"), for
 * RtlQueryRegistryValues' RTL_REGISTRY_HANDLE (ntoskrnl.c) */
bool NtZwKeyPath(void *handle, char *out, int cap)
{
    const ZwObject *key = handle;
    if (!is_key(key) || cap <= 0) return false;
    ksnprintf(out, cap, "%s", key->path);
    return true;
}

NT_API NTSTATUS nt_ZwDeleteValueKey(ZwObject *key, NT_UNICODE_STRING *name)
{
    return edit_zw_value(key, name, 0, 0, NULL, 0, true);
}

NT_API NTSTATUS nt_ZwDeleteKey(ZwObject *key)
{
    if (!key || key->magic != ZW_MAGIC || key->kind != ZW_KEY) return NT_STATUS_INVALID_HANDLE;
    (void)key;   /* NovaOS keeps keys in a shared tree; a driver's test key is left for the hive to drop */
    return NT_STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * Files
 * ----------------------------------------------------------------------- */
/* IO_STATUS_BLOCK */
typedef struct {
    NT_STATUS Status;
    UINT32    pad;
    UINT64    Information;
} NtIoStatus;

#define FILE_DIRECTORY_FILE     0x00000001
#define FILE_WRITE_THROUGH      0x00000002
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#define FILE_NON_DIRECTORY_FILE 0x00000040
#define FILE_OPEN               1
#define FILE_CREATE             2
#define FILE_OPEN_IF            3
#define FILE_OVERWRITE          4
#define FILE_OVERWRITE_IF       5
#define FILE_OPENED             1
#define FILE_CREATED            2
#define FILE_OVERWRITTEN        3
#define ST_OBJECT_NAME_COLLISION ((NT_STATUS)0xC0000035)
#define ST_FILE_IS_A_DIRECTORY   ((NT_STATUS)0xC00000BA)
#define ST_NOT_A_DIRECTORY       ((NT_STATUS)0xC0000103)
#define ST_END_OF_FILE           ((NT_STATUS)0xC0000011)
#define ST_DISK_FULL             ((NT_STATUS)0xC000007F)
#define ST_IO_DEVICE_ERROR       ((NT_STATUS)0xC0000185)
#define ST_NAME_TOO_LONG         ((NT_STATUS)0xC0000106)
#define FILE_READ_DATA           1u
#define FILE_WRITE_DATA          2u
#define FILE_APPEND_DATA         4u

NT_API NT_STATUS nt_ZwClose(ZwObject *object);

static void iosb_set(void *iosb, NT_STATUS st, UINT64 info)
{
    if (!iosb) return;
    ((NtIoStatus *)iosb)->Status = st;
    ((NtIoStatus *)iosb)->Information = info;
}

static bool sync_file_changes(void)
{
    FsLock();
    bool written = RamfsFlush();
    FsUnlock();
    return written && PersistSync();
}

/* The file OBJECT_ATTRIBUTES names, as a NovaOS path: \??\C:\... and
 * \DosDevices\C:\... are the drive-letter path, \SystemRoot\... is
 * C:\Windows\...; a name relative to a RootDirectory file handle (a
 * directory) is resolved from it.  *@dir the directory to start from
 * (NULL: the root). */
static bool oa_file_path(const NtObjectAttributes *oa, char *out, int cap, RamNode **dir)
{
    char name[256];
    ustr_ascii(oa->ObjectName, name, sizeof(name));
    *dir = NULL;
    const ZwObject *root = oa->RootDirectory;
    if (root) {
        if (root->magic != ZW_MAGIC || root->kind != ZW_FILE || !root->node || !root->node->dir) return false;
        *dir = root->node;
        ksnprintf(out, cap, "%s", name);
        return true;
    }
    const char *p = name;
    if (!strncmp(p, "\\??\\", 4)) p += 4;
    else if (!strncmp(p, "\\DosDevices\\", 12)) p += 12;
    else {
        static const char sr[] = "\\systemroot\\";
        bool same = true;
        for (int i = 0; sr[i] && same; i++) same = (sr[i] == '\\' ? p[i] : p[i] | 0x20) == sr[i];
        if (same) { ksnprintf(out, cap, "C:\\Windows\\%s", p + 12); return true; }
    }
    ksnprintf(out, cap, "%s", p);
    return true;
}

/* A file handle on @n (pinned while open, so a read needs no lock) */
static NT_STATUS file_handle(void *handle, RamNode *n)
{
    ZwObject *o = zw_new(ZW_FILE);
    if (!o) return NT_STATUS_INSUFFICIENT_RESOURCES;
    o->node = n;
    if (!put_handle(handle, o)) { kfree(o); return NT_STATUS_ACCESS_VIOLATION; }
    return NT_STATUS_SUCCESS;
}

/* ZwCreateFile / ZwOpenFile on drive paths: files and directories (a
 * directory handle is a RootDirectory for relative opens), created as
 * the disposition says */
NT_API NTSTATUS nt_ZwCreateFile(void *handle, UINT32 access, NtObjectAttributes *oa, void *iosb,
                                void *alloc, UINT32 attribs, UINT32 share, UINT32 disposition,
                                UINT32 options, void *ea, UINT32 ea_len)
{
    (void)access; (void)alloc; (void)attribs; (void)share; (void)ea; (void)ea_len;
    char path[260];
    RamNode *dir;
    if (!oa || !oa_file_path(oa, path, sizeof(path), &dir)) return NT_STATUS_INVALID_PARAMETER;
    if (!oa->RootDirectory && NtIoIsDevice(path)) {
        ZwObject *o = zw_new(ZW_DEVICE);
        if (!o) return NT_STATUS_INSUFFICIENT_RESOURCES;
        NT_STATUS st = NtIoOpenKernel(path, access, share, disposition, options, &o->device);
        if (NT_SUCCESS_(st) && !put_handle(handle, o)) { NtIoClose(o->device); st = NT_STATUS_INVALID_PARAMETER; }
        if (!NT_SUCCESS_(st)) kfree(o);
        iosb_set(iosb, st, NT_SUCCESS_(st) ? FILE_OPENED : 0);
        return st;
    }
    UINT32 result = FILE_OPENED;
    FsLock();
    RamNode *n = path[0] ? RamfsResolve(dir, path) : dir;
    NT_STATUS st = NT_STATUS_SUCCESS;
    if (n && disposition == FILE_CREATE) st = ST_OBJECT_NAME_COLLISION;
    else if (!n && (disposition == FILE_OPEN || disposition == FILE_OVERWRITE)) st = NT_STATUS_OBJECT_NAME_NOT_FOUND;
    else if (!n) {                                          /* (create it, in its parent) */
        char *leaf = path;
        for (char *c = path; *c; c++) if (*c == '\\') leaf = c + 1;
        RamNode *parent = dir;
        if (leaf != path) {
            leaf[-1] = 0;
            parent = RamfsResolve(dir, path[0] ? path : "\\");
        }
        n = parent && parent->dir ? RamfsCreate(parent, leaf, (options & FILE_DIRECTORY_FILE) != 0) : NULL;
        if (!n) st = NT_STATUS_OBJECT_NAME_NOT_FOUND;
        result = FILE_CREATED;
    } else if ((options & FILE_DIRECTORY_FILE) && !n->dir) st = ST_NOT_A_DIRECTORY;
    else if ((options & FILE_NON_DIRECTORY_FILE) && n->dir) st = ST_FILE_IS_A_DIRECTORY;
    else if (!n->dir && disposition >= FILE_OVERWRITE) {
        if (!RamfsResize(n, 0)) st = ST_DISK_FULL;
        result = FILE_OVERWRITTEN;
    }
    if (NT_SUCCESS_(st) && n->dir) RamfsLoad(n);
    if (NT_SUCCESS_(st)) RamfsPin(n);
    FsUnlock();
    if (NT_SUCCESS_(st)) {
        st = file_handle(handle, n);
        if (!NT_SUCCESS_(st)) { FsLock(); RamfsUnpin(n); FsUnlock(); }
    }
    iosb_set(iosb, st, NT_SUCCESS_(st) ? result : 0);
    return st;
}

NT_API NTSTATUS nt_ZwOpenFile(void *handle, UINT32 access, NtObjectAttributes *oa, void *iosb, UINT32 share,
                              UINT32 options)
{
    return nt_ZwCreateFile(handle, access, oa, iosb, NULL, 0, share, FILE_OPEN, options, NULL, 0);
}

NT_API NT_STATUS nt_IoCreateFile(ZwObject **handle, UINT32 access, NtObjectAttributes *oa, NtIoStatus *iosb,
                                const INT64 *allocation, UINT32 attrs, UINT32 share, UINT32 disposition,
                                UINT32 create_options, void *ea, UINT32 ea_length, UINT32 type,
                                void *internal, UINT32 io_options)
{
    const UINT32 supported = FILE_DIRECTORY_FILE | FILE_WRITE_THROUGH |
                             FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE;
    if (!handle || !iosb) return NT_STATUS_INVALID_PARAMETER;
    *handle = NULL;
    iosb_set(iosb, NT_STATUS_INVALID_PARAMETER, 0);
    if (!oa || oa->Length < sizeof(*oa) || !oa->ObjectName || !oa->ObjectName->Buffer ||
        !oa->ObjectName->Length || (oa->ObjectName->Length & 1) ||
        oa->ObjectName->Length > oa->ObjectName->MaximumLength || share > 7 ||
        disposition > FILE_OVERWRITE_IF ||
        ((create_options & FILE_DIRECTORY_FILE) && (create_options & FILE_NON_DIRECTORY_FILE)))
        return NT_STATUS_INVALID_PARAMETER;

    /* CreateFileTypeNone and IO_NO_PARAMETER_CHECKING are sufficient for
     * kernel opens. Do not silently drop EAs, special IRP flags or ACLs. */
    if (type || internal || ea || ea_length || (allocation && *allocation) ||
        (attrs && attrs != 0x80 /* FILE_ATTRIBUTE_NORMAL */) ||
        (io_options & ~0x100u /* IO_NO_PARAMETER_CHECKING */) || (create_options & ~supported) ||
        !disposition || oa->SecurityDescriptor || oa->SecurityQualityOfService ||
        (oa->Attributes & ~(OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE))) {
        iosb_set(iosb, NT_STATUS_NOT_SUPPORTED, 0);
        return NT_STATUS_NOT_SUPPORTED;
    }
    UINT32 chars = oa->ObjectName->Length / sizeof(NT_WCHAR);
    if (chars >= 256) {
        iosb_set(iosb, ST_NAME_TOO_LONG, 0);
        return ST_NAME_TOO_LONG;
    }
    /* The existing Zw path accepts ASCII. Do not let its lossy
     * conversion open a different file for a Unicode or embedded NUL. */
    for (UINT32 i = 0; i < chars; i++)
        if (!oa->ObjectName->Buffer[i] || oa->ObjectName->Buffer[i] > 0x7f)
            return NT_STATUS_INVALID_PARAMETER;

    NT_STATUS status = nt_ZwCreateFile(handle, access, oa, iosb, NULL, attrs, share, disposition,
                                       create_options, NULL, 0);
    if (!NT_SUCCESS_(status) || (*handle)->kind != ZW_FILE) return status;
    ZwObject *opened = *handle;
    opened->io_access = true;
    opened->access = access;
    if (access & (0x02000000u | 0x10000000u)) opened->access |= FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA;
    if (access & 0x80000000u) opened->access |= FILE_READ_DATA;
    if (access & 0x40000000u) opened->access |= FILE_WRITE_DATA | FILE_APPEND_DATA;
    opened->write_through = (create_options & FILE_WRITE_THROUGH) != 0;
    if (opened->write_through && iosb->Information != FILE_OPENED && !sync_file_changes()) {
        nt_ZwClose(opened);
        *handle = NULL;
        iosb_set(iosb, ST_IO_DEVICE_ERROR, 0);
        return ST_IO_DEVICE_ERROR;
    }
    return status;
}

NT_API NTSTATUS nt_ZwDeviceIoControlFile(ZwObject *o, void *event, void *apc, void *context, void *iosb,
                                        UINT32 code, const void *in, UINT32 in_len, void *out, UINT32 out_len)
{
    (void)context;
    UINT64 info = 0;
    NT_STATUS st;
    if (!o || o->magic != ZW_MAGIC) st = NT_STATUS_INVALID_HANDLE;
    else if (o->kind != ZW_DEVICE) st = NT_STATUS_INVALID_DEVICE_REQUEST;
    else if (event || apc) st = NT_STATUS_NOT_SUPPORTED;
    else if ((in_len && !in) || (out_len && !out)) st = NT_STATUS_INVALID_PARAMETER;
    else if (((code & 0x4000) && !o->device->ReadAccess) || ((code & 0x8000) && !o->device->WriteAccess))
        st = STATUS_ACCESS_DENIED;
    else st = NtIoControlKernel(o->device, code, in, in_len, out, out_len, &info);
    iosb_set(iosb, st, info);
    return st;
}

static ZwObject *file_of(void *h)
{
    ZwObject *o = h;
    return o && o->magic == ZW_MAGIC && o->kind == ZW_FILE && o->node ? o : NULL;
}

/* At @offset (NULL: where the last read or write ended), synchronously */
NT_API NTSTATUS nt_ZwReadFile(void *h, void *event, void *apc, void *apc_ctx, void *iosb, void *buf, UINT32 len,
                              INT64 *offset, UINT32 *key)
{
    (void)event; (void)apc; (void)apc_ctx; (void)key;
    ZwObject *o = file_of(h);
    if (!o) return NT_STATUS_INVALID_HANDLE;
    if (o->node->dir) { iosb_set(iosb, ST_FILE_IS_A_DIRECTORY, 0); return ST_FILE_IS_A_DIRECTORY; }
    if (o->io_access && !(o->access & FILE_READ_DATA)) {
        iosb_set(iosb, STATUS_ACCESS_DENIED, 0);
        return STATUS_ACCESS_DENIED;
    }
    UINT64 at = offset && *offset >= 0 ? (UINT64)*offset : o->offset;
    FsLock();
    if (o->io_access && !RamfsLoad(o->node)) {
        FsUnlock();
        iosb_set(iosb, ST_IO_DEVICE_ERROR, 0);
        return ST_IO_DEVICE_ERROR;
    }
    UINT32 size = o->node->size, n = 0;
    if (at < size) {
        n = size - (UINT32)at < len ? size - (UINT32)at : len;
        memcpy(buf, o->node->data + at, n);
    }
    FsUnlock();
    o->offset = at + n;
    NT_STATUS st = n || !len ? NT_STATUS_SUCCESS : ST_END_OF_FILE;
    iosb_set(iosb, st, n);
    return st;
}

NT_API NTSTATUS nt_ZwWriteFile(void *h, void *event, void *apc, void *apc_ctx, void *iosb, const void *buf, UINT32 len,
                               INT64 *offset, UINT32 *key)
{
    (void)event; (void)apc; (void)apc_ctx; (void)key;
    ZwObject *o = file_of(h);
    if (!o) return NT_STATUS_INVALID_HANDLE;
    if (o->node->dir) { iosb_set(iosb, ST_FILE_IS_A_DIRECTORY, 0); return ST_FILE_IS_A_DIRECTORY; }
    if (o->io_access && !(o->access & (FILE_WRITE_DATA | FILE_APPEND_DATA))) {
        iosb_set(iosb, STATUS_ACCESS_DENIED, 0);
        return STATUS_ACCESS_DENIED;
    }
    FsLock();
    UINT64 at = offset && *offset >= 0 ? (UINT64)*offset : offset && *offset == -1 ? o->node->size : o->offset;
    if (o->io_access && !(o->access & FILE_WRITE_DATA)) at = o->node->size;
    bool ok = at <= 0xFFFFFFFFu && RamfsWriteAt(o->node, (UINT32)at, buf, len);
    FsUnlock();
    NT_STATUS st = ok ? NT_STATUS_SUCCESS : ST_DISK_FULL;
    if (ok) o->offset = at + len;
    if (ok && o->write_through && !sync_file_changes()) st = ST_IO_DEVICE_ERROR;
    iosb_set(iosb, st, NT_SUCCESS_(st) ? len : 0);
    return st;
}

/* FileBasicInformation, FileStandardInformation, FilePositionInformation */
NT_API NTSTATUS nt_ZwQueryInformationFile(void *h, void *iosb, void *info, UINT32 len, int cls)
{
    ZwObject *o = file_of(h);
    if (!o) return NT_STATUS_INVALID_HANDLE;
    RamNode *n = o->node;
    UINT32 need;
    switch (cls) {
    case 4: {                                           /* FileBasicInformation */
        need = 40;
        if (len < need) break;
        INT64 *t = info;
        t[0] = (INT64)n->ctime; t[1] = t[2] = t[3] = (INT64)n->mtime;
        ((UINT32 *)info)[8] = n->dir ? 0x10 : (n->attrs ? n->attrs : 0x80);
        ((UINT32 *)info)[9] = 0;
        break;
    }
    case 5: {                                           /* FileStandardInformation */
        need = 24;
        if (len < need) break;
        INT64 *v = info;
        v[0] = (INT64)((n->size + 4095ull) & ~4095ull);  /* AllocationSize */
        v[1] = (INT64)n->size;                          /* EndOfFile */
        ((UINT32 *)info)[4] = (UINT32)RamfsLinks(n);
        ((UINT8 *)info)[20] = 0;                        /* DeletePending */
        ((UINT8 *)info)[21] = n->dir ? 1 : 0;           /* Directory */
        break;
    }
    case 14:                                            /* FilePositionInformation */
        need = 8;
        if (len >= need) *(INT64 *)info = (INT64)o->offset;
        break;
    default:
        iosb_set(iosb, STATUS_INVALID_INFO_CLASS, 0);
        return STATUS_INVALID_INFO_CLASS;
    }
    if (len < need) { iosb_set(iosb, NT_STATUS_INFO_LENGTH_MISMATCH, 0); return NT_STATUS_INFO_LENGTH_MISMATCH; }
    iosb_set(iosb, NT_STATUS_SUCCESS, need);
    return NT_STATUS_SUCCESS;
}

/* IoGetDriverDirectory: a handle on the directory the driver's image was
 * loaded from (DriverDirectoryImage: its driver-store folder, where its
 * package keeps firmware beside it), or on its own data directory
 * (DriverDirectoryData, C:\Windows\System32\DriverData\<service>, made
 * when missing) */
NT_API NTSTATUS nt_IoGetDriverDirectory(NT_DRIVER_OBJECT *obj, int type, UINT32 flags, void *handle)
{
    (void)flags;
    NtDriver *drv = NtIoDriverOf(obj);
    if (!drv || !handle || (type != 0 && type != 1)) return NT_STATUS_INVALID_PARAMETER;
    char path[260];
    if (type == 0) {
        ksnprintf(path, sizeof(path), "%s", drv->path);
        char *leaf = NULL;
        for (char *c = path; *c; c++) if (*c == '\\') leaf = c;
        if (!leaf) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
        *leaf = 0;
    } else {
        ksnprintf(path, sizeof(path), "C:\\Windows\\System32\\DriverData\\%s", drv->service);
    }
    FsLock();
    RamNode *n = RamfsResolve(NULL, path);
    if (!n && type == 1) {
        RamNode *dd = RamfsResolve(NULL, "C:\\Windows\\System32\\DriverData");
        if (!dd) dd = RamfsCreate(RamfsResolve(NULL, "C:\\Windows\\System32"), "DriverData", true);
        n = dd ? RamfsCreate(dd, drv->service, true) : NULL;
    }
    if (n && n->dir) { RamfsLoad(n); RamfsPin(n); }
    FsUnlock();
    if (!n || !n->dir) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    NT_STATUS st = file_handle(handle, n);
    if (!NT_SUCCESS_(st)) { FsLock(); RamfsUnpin(n); FsUnlock(); }
    return st;
}

NT_API NTSTATUS nt_ZwPowerInformation(UINT32 level, const void *in, UINT32 in_len, void *out, UINT32 out_len)
{
    if (in || in_len) return NT_STATUS_INVALID_PARAMETER;
    return UmPowerInformation(level, out, out_len, false);
}

NT_API NTSTATUS nt_ZwClose(ZwObject *o)
{
    if (!o) return NT_STATUS_INVALID_HANDLE;
    if (NtAlpcCloseHandle(o)) return NT_STATUS_SUCCESS;
    if (NtNativeObClose(o)) return NT_STATUS_SUCCESS;
    if (event_close_handle(o)) return NT_STATUS_SUCCESS;
    if (close_process_handle(o)) return NT_STATUS_SUCCESS;
    if (close_section_handle(o)) return NT_STATUS_SUCCESS;
    UINT64 address = (UINT64)(uintptr_t)o;
    if (address < UINT64_C(0xffff800000000000))
        return UmCurrent() && address <= UINT32_MAX ? (NT_STATUS)um_close_handle(address) : NT_STATUS_INVALID_HANDLE;
    if (address > UINT64_MAX - 0xfff) return NT_STATUS_INVALID_HANDLE;   /* pseudo-handles */
    if (NtPsHandleClose(o)) return NT_STATUS_SUCCESS;   /* a system-thread handle (ps.c) */
    if (o->magic != ZW_MAGIC) return NT_STATUS_INVALID_HANDLE;
    if (o->kind == ZW_FILE && o->node) { FsLock(); RamfsUnpin(o->node); FsUnlock(); }
    if (o->device) NtIoClose(o->device);
    if (o->object) um_ob_unref(o->object);
    o->magic = 0;
    kfree(o);
    return NT_STATUS_SUCCESS;
}

NT_API NT_STATUS nt_NtClose(ZwObject *o)
{
    UINT64 address = (UINT64)(uintptr_t)o;
    if (UmCurrentThread() && address > UINT32_MAX) return NT_STATUS_INVALID_HANDLE;
    return nt_ZwClose(o);
}

/* -----------------------------------------------------------------------
 * ZwLoadDriver / ZwUnloadDriver: a driver (wdfldr) loads another
 * ----------------------------------------------------------------------- */
/* The service name at the end of "\Registry\...\Services\<name>" */
static void service_of(const NT_UNICODE_STRING *path, char *out, int cap)
{
    char full[260];
    ustr_ascii(path, full, sizeof(full));
    const char *s = full;
    for (const char *c = full; *c; c++) if (*c == '\\') s = c + 1;
    ksnprintf(out, cap, "%s", s);
}

NT_API NTSTATUS nt_ZwLoadDriver(NT_UNICODE_STRING *service_path)
{
    char name[64];
    service_of(service_path, name, sizeof(name));
    return NtDrvLoad(name);
}

NT_API NTSTATUS nt_ZwUnloadDriver(NT_UNICODE_STRING *service_path)
{
    char name[64];
    service_of(service_path, name, sizeof(name));
    return NtDrvUnload(name);
}

/* -----------------------------------------------------------------------
 * ZwQuerySystemInformation: SystemModuleInformation (class 11), which a
 * driver reads to find image bases (ntoskrnl.exe and the loaded .sys)
 * ----------------------------------------------------------------------- */
#define SystemBasicInformation 0
#define SystemModuleInformation 11
#define SystemBootGraphicsInformation 126
#define SystemEdidInformation 156

typedef struct {
    UINT64 framebuffer;
    UINT32 width, height, pixel_stride, flags, format, rotation;
} NtBootGraphicsInformation;

_Static_assert(sizeof(NtBootGraphicsInformation) == 32, "SystemBootGraphicsInformation ABI");

typedef struct {
    UINT32 reserved, timer_resolution, page_size, physical_pages;
    UINT32 lowest_page, highest_page, allocation_granularity;
    UINT64 minimum_user_address, maximum_user_address, active_processors;
    UINT8 processor_count;
} NtBasicSystemInformation;

_Static_assert(sizeof(NtBasicSystemInformation) == 64 &&
               __builtin_offsetof(NtBasicSystemInformation, highest_page) == 0x14 &&
               __builtin_offsetof(NtBasicSystemInformation, processor_count) == 0x38,
               "SystemBasicInformation x64 ABI");

NT_API UINT32 nt_KeQueryTimeIncrement(void);
NT_API int nt__stricmp(const char *a, const char *b);

static void query_basic_system_information(void *info)
{
    NtBasicSystemInformation data;
    memset(&data, 0, sizeof(data));
    UINT32 cpus = g_cpu_count;
    if (!cpus) cpus = 1;
    data.timer_resolution = nt_KeQueryTimeIncrement();
    data.page_size = PAGE_SIZE;
    data.physical_pages = (UINT32)pmm_ram_pages();
    data.allocation_granularity = 65536;
    data.minimum_user_address = 0x10000;
    data.maximum_user_address = UINT64_C(0x7FFFFFFEFFFF);
    data.active_processors = cpus >= 64 ? UINT64_MAX : (UINT64_C(1) << cpus) - 1;
    data.processor_count = (UINT8)cpus;
    size_t count;
    const PmmPhysicalRange *ranges = pmm_physical_ranges(&count);
    UINT64 lowest = count ? UINT64_MAX : 0;
    UINT64 highest = 0;
    for (size_t i = 0; i < count; ++i) {
        UINT64 first = ranges[i].base / PAGE_SIZE;
        UINT64 last = (ranges[i].base + ranges[i].bytes - 1) / PAGE_SIZE;
        if (first < lowest) lowest = first;
        if (last > highest) highest = last;
    }
    data.lowest_page = (UINT32)lowest;
    data.highest_page = (UINT32)highest;
    memcpy(info, &data, sizeof(data));
}

typedef struct {
    void   *Section, *MappedBase, *ImageBase;
    UINT32  ImageSize, Flags;
    UINT16  LoadOrderIndex, InitOrderIndex, LoadCount, OffsetToFileName;
    UINT8   FullPathName[256];
} RtlProcessModule;

NT_API NTSTATUS nt_ZwQuerySystemInformation(UINT32 cls, void *info, UINT32 len, UINT32 *ret_len)
{
    if (cls == SystemBasicInformation) {
        if (ret_len) *ret_len = sizeof(NtBasicSystemInformation);
        if (len < sizeof(NtBasicSystemInformation)) return NT_STATUS_INFO_LENGTH_MISMATCH;
        if (!info) return NT_STATUS_INVALID_PARAMETER;
        query_basic_system_information(info);
        return NT_STATUS_SUCCESS;
    }
    if (cls == SystemBootGraphicsInformation) {
        if (ret_len) *ret_len = sizeof(NtBootGraphicsInformation);
        if (len < sizeof(NtBootGraphicsInformation)) return NT_STATUS_INFO_LENGTH_MISMATCH;
        if (!info) return NT_STATUS_INVALID_PARAMETER;
        UINT64 phys;
        int width, height, pitch;
        bool bgr;
        if (!DisplayPostInfo(&phys, &width, &height, &pitch, &bgr))
            return NT_STATUS_DEVICE_NOT_READY;
        NtBootGraphicsInformation graphics = {
            .framebuffer = phys, .width = width, .height = height, .pixel_stride = pitch / 4,
            .flags = 1, .format = bgr ? 4 : 2,
        };
        memcpy(info, &graphics, sizeof(graphics));
        return NT_STATUS_SUCCESS;
    }
    if (cls == SystemEdidInformation) {
        const UINT8 *edid = FirmwareBootEdid();
        if (ret_len) *ret_len = edid ? BOOT_EDID_BYTES : 0;
        if (!edid) return NT_STATUS_OBJECT_NAME_NOT_FOUND;
        if (len < BOOT_EDID_BYTES) return NT_STATUS_INFO_LENGTH_MISMATCH;
        if (!info) return NT_STATUS_INVALID_PARAMETER;
        memcpy(info, edid, BOOT_EDID_BYTES);
        return NT_STATUS_SUCCESS;
    }
    if (cls != SystemModuleInformation) {
        if (ret_len) *ret_len = 0;
        return NT_STATUS_NOT_IMPLEMENTED;
    }
    UINT64 base[16];
    UINT32 size[16];
    char path[16][260];
    int n = NtDrvModules(base, size, path, 16);
    UINT32 need = 4 + (UINT32)(n + 1) * sizeof(RtlProcessModule);   /* +1 for ntoskrnl.exe */
    if (ret_len) *ret_len = need;
    if (len < need) return NT_STATUS_INFO_LENGTH_MISMATCH;
    *(UINT32 *)info = (UINT32)(n + 1);
    RtlProcessModule *m = (RtlProcessModule *)((UINT8 *)info + 8);   /* ULONG count + 4 pad */
    memset(m, 0, (n + 1) * sizeof(*m));
    m[0].ImageBase = m[0].MappedBase = (void *)(uintptr_t)KERNEL_IMAGE_BASE;
    m[0].LoadOrderIndex = 0;
    ksnprintf((char *)m[0].FullPathName, 256, "\\SystemRoot\\system32\\ntoskrnl.exe");
    m[0].OffsetToFileName = (UINT16)(strlen("\\SystemRoot\\system32\\") );
    for (int i = 0; i < n; i++) {
        RtlProcessModule *e = &m[i + 1];
        e->ImageBase = e->MappedBase = (void *)(uintptr_t)base[i];
        e->ImageSize = size[i];
        e->LoadOrderIndex = (UINT16)(i + 1);
        const char *leaf = path[i];
        for (const char *c = path[i]; *c; c++) if (*c == '\\' || *c == '/') leaf = c + 1;
        ksnprintf((char *)e->FullPathName, 256, "\\SystemRoot\\system32\\drivers\\%s", leaf);
        e->OffsetToFileName = (UINT16)(strlen("\\SystemRoot\\system32\\drivers\\"));
    }
    return NT_STATUS_SUCCESS;
}

/* -----------------------------------------------------------------------
 * RtlQueryRegistryValues(Ex): a table of values to read from a key, each
 * stored straight into the caller's variable (RTL_QUERY_REGISTRY_DIRECT)
 * or handed to a query routine, with a default for a missing one
 * ----------------------------------------------------------------------- */
typedef NTSTATUS (NT_API *RtlQueryRoutine)(NT_WCHAR *name, UINT32 type, void *data, UINT32 len, void *ctx, void *entry_ctx);

typedef struct {                                     /* RTL_QUERY_REGISTRY_TABLE */
    RtlQueryRoutine QueryRoutine;
    UINT32          Flags;
    NT_WCHAR       *Name;
    void           *EntryContext;
    UINT32          DefaultType;
    void           *DefaultData;
    UINT32          DefaultLength;
} RtlQueryTable;

#define RTL_REGISTRY_ABSOLUTE     0
#define RTL_REGISTRY_SERVICES     1
#define RTL_REGISTRY_CONTROL      2
#define RTL_REGISTRY_WINDOWS_NT   3
#define RTL_REGISTRY_DEVICEMAP    4
#define RTL_REGISTRY_HANDLE       0x40000000u
#define RTL_REGISTRY_OPTIONAL     0x80000000u
#define RTL_QUERY_REGISTRY_SUBKEY     0x01u
#define RTL_QUERY_REGISTRY_TOPKEY     0x02u
#define RTL_QUERY_REGISTRY_REQUIRED   0x04u
#define RTL_QUERY_REGISTRY_NOVALUE    0x08u
#define RTL_QUERY_REGISTRY_DIRECT     0x20u
#define RTL_QUERY_REGISTRY_DELETE     0x40u
#define RTL_QUERY_REGISTRY_TYPECHECK  0x100u
#define REG_NONE 0
#define REG_SZ 1
#define REG_EXPAND_SZ 2
#define REG_MULTI_SZ 7

/* (RtlQueryRegistryValues itself is ntoskrnl.c's) */
NT_API NTSTATUS nt_RtlQueryRegistryValues(UINT32 relative, const NT_WCHAR *path, void *table, void *ctx,
                                          void *environment);

/* The Ex form: the same, but a DIRECT value of a type the table did not
 * check is refused rather than written over the caller's variable */
NT_API NTSTATUS nt_RtlQueryRegistryValuesEx(UINT32 relative, const NT_WCHAR *path, RtlQueryTable *table,
                                            void *ctx, void *environment)
{
    for (RtlQueryTable *q = table; q->QueryRoutine || q->Name; q++)
        if ((q->Flags & RTL_QUERY_REGISTRY_DIRECT) && !(q->Flags & RTL_QUERY_REGISTRY_TYPECHECK)) {
            kprintf("[NT] RtlQueryRegistryValuesEx: a DIRECT entry without RTL_QUERY_REGISTRY_TYPECHECK\n");
            return NT_STATUS_INVALID_PARAMETER;
        }
    return nt_RtlQueryRegistryValues(relative, path, table, ctx, environment);
}

/* IoOpenDriverRegistryKey: the driver's Parameters key, or its State key
 * for state it keeps across starts (under its service key, created when
 * missing) */
NT_API NTSTATUS nt_IoOpenDriverRegistryKey(NT_DRIVER_OBJECT *obj, int type, UINT32 access, UINT32 flags, void *handle)
{
    (void)access; (void)flags;
    NtDriver *drv = NtIoDriverOf(obj);
    if (!drv || (type != 0 && type != 1)) return NT_STATUS_INVALID_PARAMETER;   /* DriverRegKeyParameters, DriverRegKeyPersistentState */
    ZwObject *o = zw_new(ZW_KEY);
    if (!o) return STATUS_INSUFFICIENT_RESOURCES;
    ksnprintf(o->path, sizeof(o->path), "Machine\\System\\CurrentControlSet\\Services\\%s\\%s", drv->service,
              type ? "State" : "Parameters");
    if (!um_registry_create_key(o->path)) { kfree(o); return STATUS_INSUFFICIENT_RESOURCES; }
    if (!put_handle(handle, o)) { kfree(o); return NT_STATUS_ACCESS_VIOLATION; }
    return NT_STATUS_SUCCESS;
}
