/* The ALPC kernel-client ABI, backed by registered LuceOS kernel services. */
#include "alpc.h"
#include "ntapi.h"
#include "../ke/spinlock.h"
#include "../lib/string.h"
#include "../mm/vmm.h"

#define ALPC_SYNC_REQUEST 0x20000u
#define ALPC_HANDLE_BASE UINT64_C(0x0000300000000000)
#define ALPC_HANDLE_LIMIT UINT64_C(0x0000400000000000)
#define ALPC_NAME_MAX 128
#define ALPC_SID_MAX 68
#define ALPC_LPC_REQUEST 1
#define ALPC_LPC_REPLY 2
#define ALPC_LPC_CONNECTION_REQUEST 10
#define ALPC_KERNEL_MESSAGE 0x8000
#define STATUS_PORT_MESSAGE_TOO_LONG ((NT_STATUS)0xc000002f)
#define STATUS_PORT_DISCONNECTED ((NT_STATUS)0xc0000037)
#define STATUS_SERVER_SID_MISMATCH ((NT_STATUS)0xc00002a0)
#define STATUS_INVALID_DEVICE_STATE ((NT_STATUS)0xc0000184)

typedef struct {
    UINT32 length;
    void *root_directory;
    const NT_UNICODE_STRING *name;
    UINT32 attributes;
    const void *security_descriptor, *security_qos;
} AlpcObjectAttributes;

typedef struct {
    UINT32 flags, qos_length, impersonation_level;
    UINT8 context_tracking_mode, effective_only;
    UINT64 max_message_length, memory_bandwidth, max_pool_usage;
    UINT64 max_section_size, max_view_size, max_total_section_size;
    UINT32 dup_object_types;
} AlpcPortAttributes;

typedef struct AlpcConnection {
    struct AlpcConnection *next;
    NtAlpcEndpoint *endpoint;
    uintptr_t handle;
    UINT16 max_message_length;
} AlpcConnection;

struct NtAlpcEndpoint {
    NtAlpcEndpoint *next;
    NtAlpcDispatch dispatch;
    void *context;
    UINT32 connections, active;
    UINT16 max_message_length, sid_length;
    bool registered;
    NT_UNICODE_STRING name;
    UINT8 sid[ALPC_SID_MAX];
    NT_WCHAR text[];
};

_Static_assert(sizeof(NtAlpcMessage) == 40, "x64 PORT_MESSAGE size");
_Static_assert(__builtin_offsetof(NtAlpcMessage, message_id) == 24, "PORT_MESSAGE message ID");
_Static_assert(sizeof(AlpcObjectAttributes) == 0x30, "x64 OBJECT_ATTRIBUTES size");
_Static_assert(sizeof(AlpcPortAttributes) == 0x48, "x64 ALPC_PORT_ATTRIBUTES size");
_Static_assert(__builtin_offsetof(AlpcPortAttributes, max_message_length) == 0x10,
               "ALPC_PORT_ATTRIBUTES message length");

NT_API UINT8 nt_KeGetCurrentIrql(void);
NT_API void nt_KeQuerySystemTimePrecise(INT64 *time);
NT_API void *nt_PsGetCurrentProcessId(void);
NT_API void *nt_PsGetCurrentThreadId(void);
NT_API UINT8 nt_RtlEqualUnicodeString(const NT_UNICODE_STRING *, const NT_UNICODE_STRING *, UINT8);

static KSpinLock g_alpc_lock = KSPINLOCK_INIT;
static NtAlpcEndpoint *g_endpoints;
static AlpcConnection *g_connections;
static uintptr_t g_next_handle = ALPC_HANDLE_BASE;
static UINT32 g_next_message_id;

static bool valid_name(const NT_UNICODE_STRING *name)
{
    if (!name || !name->Buffer || name->Length < 4 || (name->Length & 1) ||
        name->Length > name->MaximumLength || name->Length > ALPC_NAME_MAX * sizeof(NT_WCHAR) ||
        name->Buffer[0] != '\\')
        return false;
    for (UINT16 i = 1; i < name->Length / sizeof(NT_WCHAR); i++)
        if (!name->Buffer[i]) return false;
    return true;
}

static UINT16 sid_length(const UINT8 *sid)
{
    return sid && sid[0] == 1 && sid[1] <= 15 ? (UINT16)(8 + sid[1] * 4) : 0;
}

static NtAlpcEndpoint *find_endpoint(const NT_UNICODE_STRING *name)
{
    for (NtAlpcEndpoint *p = g_endpoints; p; p = p->next)
        if (nt_RtlEqualUnicodeString(&p->name, name, 1)) return p;
    return NULL;
}

NT_STATUS NtAlpcRegisterEndpoint(const NT_UNICODE_STRING *name, const void *server_sid,
                                 UINT16 max_message_length, NtAlpcDispatch dispatch,
                                 void *context, NtAlpcEndpoint **out)
{
    if (!out) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (!valid_name(name)) return NT_STATUS_OBJECT_NAME_INVALID;
    UINT16 length = sid_length(server_sid);
    if (!dispatch || (server_sid && !length) ||
        max_message_length < sizeof(NtAlpcMessage) || max_message_length > INT16_MAX)
        return NT_STATUS_INVALID_PARAMETER;
    NtAlpcEndpoint *endpoint = kzalloc(sizeof(*endpoint) + name->Length);
    if (!endpoint) return NT_STATUS_INSUFFICIENT_RESOURCES;
    endpoint->dispatch = dispatch;
    endpoint->context = context;
    endpoint->registered = true;
    endpoint->max_message_length = max_message_length;
    endpoint->name = (NT_UNICODE_STRING){name->Length, name->Length, endpoint->text};
    memcpy(endpoint->text, name->Buffer, name->Length);
    endpoint->sid_length = length;
    if (length) memcpy(endpoint->sid, server_sid, length);

    IrqState irq = spin_lock_irqsave(&g_alpc_lock);
    bool exists = find_endpoint(name) != NULL;
    if (!exists) {
        endpoint->next = g_endpoints;
        g_endpoints = endpoint;
        *out = endpoint;
    }
    spin_unlock_irqrestore(&g_alpc_lock, irq);
    if (exists) kfree(endpoint);
    return exists ? NT_STATUS_OBJECT_NAME_COLLISION : NT_STATUS_SUCCESS;
}

NT_STATUS NtAlpcUnregisterEndpoint(NtAlpcEndpoint *endpoint)
{
    IrqState irq = spin_lock_irqsave(&g_alpc_lock);
    NtAlpcEndpoint **link = &g_endpoints;
    while (*link && *link != endpoint) link = &(*link)->next;
    if (!*link) {
        spin_unlock_irqrestore(&g_alpc_lock, irq);
        return NT_STATUS_INVALID_HANDLE;
    }
    if (endpoint->active) {
        spin_unlock_irqrestore(&g_alpc_lock, irq);
        return NT_STATUS_DEVICE_BUSY;
    }
    *link = endpoint->next;
    endpoint->registered = false;
    bool release = !endpoint->connections;
    spin_unlock_irqrestore(&g_alpc_lock, irq);
    if (release) kfree(endpoint);
    return NT_STATUS_SUCCESS;
}

bool NtAlpcCloseHandle(void *handle)
{
    uintptr_t value = (uintptr_t)handle;
    if (value <= ALPC_HANDLE_BASE || value >= ALPC_HANDLE_LIMIT) return false;
    IrqState irq = spin_lock_irqsave(&g_alpc_lock);
    AlpcConnection **link = &g_connections;
    while (*link && (*link)->handle != value) link = &(*link)->next;
    AlpcConnection *connection = *link;
    if (!connection) {
        spin_unlock_irqrestore(&g_alpc_lock, irq);
        return false;
    }
    *link = connection->next;
    NtAlpcEndpoint *endpoint = connection->endpoint;
    endpoint->connections--;
    bool release = !endpoint->registered && !endpoint->connections;
    spin_unlock_irqrestore(&g_alpc_lock, irq);
    if (release) kfree(endpoint);
    kfree(connection);
    return true;
}

typedef struct {
    bool absolute, limited;
    UINT64 time;
} AlpcDeadline;

static UINT64 alpc_time(bool absolute)
{
    if (!absolute) return nt_KeQueryInterruptTimePrecise(NULL);
    INT64 now;
    nt_KeQuerySystemTimePrecise(&now);
    return (UINT64)now;
}

static AlpcDeadline deadline(const INT64 *timeout)
{
    /* A poll can always reach an inline handler immediately. */
    if (!timeout || !*timeout) return (AlpcDeadline){0};
    if (*timeout > 0) return (AlpcDeadline){true, true, (UINT64)*timeout};
    UINT64 interval = 0 - (UINT64)*timeout;
    UINT64 now = alpc_time(false);
    return (AlpcDeadline){false, true, interval > UINT64_MAX - now ? UINT64_MAX : now + interval};
}

static bool expired(AlpcDeadline limit)
{
    return limit.limited && alpc_time(limit.absolute) >= limit.time;
}

static NT_STATUS message_status(const NtAlpcMessage *message, UINT64 capacity, UINT16 maximum)
{
    if (capacity < sizeof(*message) || message->total_length < sizeof(*message) ||
        message->data_length > message->total_length - sizeof(*message) ||
        message->total_length > capacity)
        return NT_STATUS_INVALID_PARAMETER;
    if (message->total_length > maximum) return STATUS_PORT_MESSAGE_TOO_LONG;
    if (message->data_info_offset) return NT_STATUS_NOT_SUPPORTED;
    return NT_STATUS_SUCCESS;
}

static NT_STATUS exchange(NtAlpcEndpoint *endpoint, bool connecting, UINT16 maximum,
                          const NtAlpcMessage *request, NtAlpcMessage *reply,
                          UINT64 *reply_length, AlpcDeadline limit)
{
    if (expired(limit)) return NT_STATUS_TIMEOUT;
    NtAlpcMessage *input = NULL, *output = NULL;
    if (request) {
        input = kmalloc(request->total_length);
        if (!input) return NT_STATUS_INSUFFICIENT_RESOURCES;
        memcpy(input, request, request->total_length);
        input->process_id = (UINT64)(uintptr_t)nt_PsGetCurrentProcessId();
        input->thread_id = (UINT64)(uintptr_t)nt_PsGetCurrentThreadId();
        do {
            input->message_id = __atomic_add_fetch(&g_next_message_id, 1, __ATOMIC_RELAXED);
        } while (!input->message_id);
        input->type = ALPC_KERNEL_MESSAGE | (connecting ? ALPC_LPC_CONNECTION_REQUEST : ALPC_LPC_REQUEST);
        input->client_view_or_callback_id = 0;
    }
    if (reply) {
        output = kzalloc(maximum);
        if (!output) {
            kfree(input);
            return NT_STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    UINT16 size = reply ? maximum - sizeof(*output) : 0;
    NT_STATUS status = expired(limit) ? NT_STATUS_TIMEOUT
        : endpoint->dispatch(endpoint->context, connecting, input, output ? output + 1 : NULL, &size);
    if (status == NT_STATUS_PENDING) status = NT_STATUS_INVALID_DEVICE_REQUEST;
    if (status != NT_STATUS_SUCCESS) goto done;
    if (expired(limit)) {
        status = NT_STATUS_TIMEOUT;
        goto done;
    }
    if (size > (reply ? maximum - sizeof(*output) : 0)) {
        status = STATUS_PORT_MESSAGE_TOO_LONG;
        goto done;
    }
    if (reply) {
        output->data_length = size;
        output->total_length = sizeof(*output) + size;
        output->type = ALPC_KERNEL_MESSAGE | ALPC_LPC_REPLY;
        output->process_id = input->process_id;
        output->thread_id = input->thread_id;
        output->message_id = input->message_id;
        UINT64 capacity = *reply_length;
        *reply_length = output->total_length;
        if (capacity < output->total_length) status = NT_STATUS_BUFFER_TOO_SMALL;
        else memcpy(reply, output, output->total_length);
    }
done:
    kfree(output);
    kfree(input);
    return status;
}

NT_API NT_STATUS nt_ZwAlpcConnectPort(void **out, const NT_UNICODE_STRING *name,
                                    const void *object_attributes, const void *port_attributes,
                                    UINT32 flags, const void *server_sid,
                                    NtAlpcMessage *message, UINT64 *message_length,
                                    void *out_attributes, void *in_attributes,
                                    const INT64 *timeout)
{
    if (!out) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (nt_KeGetCurrentIrql()) return STATUS_INVALID_DEVICE_STATE;
    if (!valid_name(name)) return NT_STATUS_OBJECT_NAME_INVALID;
    if (!!message != !!message_length) return NT_STATUS_INVALID_PARAMETER;
    if (flags & ~ALPC_SYNC_REQUEST || out_attributes || in_attributes) return NT_STATUS_NOT_SUPPORTED;
    const AlpcObjectAttributes *oa = object_attributes;
    if (oa && oa->length != sizeof(*oa)) return NT_STATUS_INVALID_PARAMETER;
    if (oa && (oa->root_directory || oa->name || oa->attributes & ~0x240u ||
               oa->security_descriptor || oa->security_qos))
        return NT_STATUS_NOT_SUPPORTED;
    const AlpcPortAttributes *pa = port_attributes;
    if (pa && (pa->flags || pa->dup_object_types || pa->memory_bandwidth ||
               pa->max_pool_usage || pa->max_section_size ||
               pa->max_view_size || pa->max_total_section_size))
        return NT_STATUS_NOT_SUPPORTED;
    UINT16 required_sid_length = sid_length(server_sid);
    if (server_sid && !required_sid_length) return NT_STATUS_INVALID_PARAMETER;
    AlpcDeadline limit = deadline(timeout);

    IrqState irq = spin_lock_irqsave(&g_alpc_lock);
    NtAlpcEndpoint *endpoint = find_endpoint(name);
    if (!endpoint) {
        spin_unlock_irqrestore(&g_alpc_lock, irq);
        return NT_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (server_sid && (required_sid_length != endpoint->sid_length ||
                       memcmp(server_sid, endpoint->sid, required_sid_length))) {
        spin_unlock_irqrestore(&g_alpc_lock, irq);
        return STATUS_SERVER_SID_MISMATCH;
    }
    UINT16 maximum = endpoint->max_message_length;
    if (pa && pa->max_message_length && pa->max_message_length < maximum)
        maximum = (UINT16)pa->max_message_length;
    endpoint->active++;
    spin_unlock_irqrestore(&g_alpc_lock, irq);

    NT_STATUS status = maximum < sizeof(NtAlpcMessage) ? NT_STATUS_INVALID_PARAMETER : NT_STATUS_SUCCESS;
    if (status == NT_STATUS_SUCCESS && message)
        status = message_status(message, *message_length, maximum);
    AlpcConnection *connection = status == NT_STATUS_SUCCESS ? kzalloc(sizeof(*connection)) : NULL;
    if (status == NT_STATUS_SUCCESS)
        status = connection ? exchange(endpoint, true, maximum, message, message, message_length, limit)
                            : NT_STATUS_INSUFFICIENT_RESOURCES;

    irq = spin_lock_irqsave(&g_alpc_lock);
    endpoint->active--;
    if (status == NT_STATUS_SUCCESS && g_next_handle == ALPC_HANDLE_LIMIT - 1)
        status = NT_STATUS_INSUFFICIENT_RESOURCES;
    if (status == NT_STATUS_SUCCESS) {
        connection->endpoint = endpoint;
        connection->max_message_length = maximum;
        connection->handle = ++g_next_handle;
        connection->next = g_connections;
        g_connections = connection;
        endpoint->connections++;
        *out = (void *)connection->handle;
    }
    spin_unlock_irqrestore(&g_alpc_lock, irq);
    if (status != NT_STATUS_SUCCESS) kfree(connection);
    return status;
}

NT_API NT_STATUS nt_ZwAlpcSendWaitReceivePort(void *handle, UINT32 flags,
                                            const NtAlpcMessage *send, void *send_attributes,
                                            NtAlpcMessage *receive, UINT64 *receive_length,
                                            void *receive_attributes, const INT64 *timeout)
{
    if (nt_KeGetCurrentIrql()) return STATUS_INVALID_DEVICE_STATE;
    if (flags & ~ALPC_SYNC_REQUEST || send_attributes || receive_attributes)
        return NT_STATUS_NOT_SUPPORTED;
    if (!send || !receive || !receive_length) return NT_STATUS_INVALID_PARAMETER;
    AlpcDeadline limit = deadline(timeout);
    IrqState irq = spin_lock_irqsave(&g_alpc_lock);
    AlpcConnection *connection = g_connections;
    while (connection && connection->handle != (uintptr_t)handle) connection = connection->next;
    if (!connection || !connection->endpoint->registered) {
        NT_STATUS status = connection ? STATUS_PORT_DISCONNECTED : NT_STATUS_INVALID_HANDLE;
        spin_unlock_irqrestore(&g_alpc_lock, irq);
        return status;
    }
    NtAlpcEndpoint *endpoint = connection->endpoint;
    UINT16 maximum = connection->max_message_length;
    endpoint->active++;
    spin_unlock_irqrestore(&g_alpc_lock, irq);

    NT_STATUS status = message_status(send, maximum, maximum);
    if (status == NT_STATUS_SUCCESS)
        status = exchange(endpoint, false, maximum, send, receive, receive_length, limit);
    irq = spin_lock_irqsave(&g_alpc_lock);
    endpoint->active--;
    spin_unlock_irqrestore(&g_alpc_lock, irq);
    return status;
}
