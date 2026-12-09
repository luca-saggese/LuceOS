/* clang -arch x86_64 -Iinclude tests/unit/alpc.c -o build/alpc-test (macOS)
 * Host callbacks supply the platform dependencies of the kernel ALPC unit. */
#include <assert.h>
#include <stdlib.h>
#undef __unused
#undef __used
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

#define spin_lock_irqsave host_lock
#define spin_unlock_irqrestore host_unlock
#include "../../kernel/nt/alpc.c"

static size_t allocations;
static UINT64 now = 100;
static UINT8 irql;

void *kmalloc(size_t size)
{
    void *p = malloc(size);
    if (p) allocations++;
    return p;
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *p)
{
    if (!p) return;
    allocations--;
    free(p);
}

NT_API UINT8 nt_KeGetCurrentIrql(void) { return irql; }
NT_API UINT64 nt_KeQueryInterruptTimePrecise(UINT64 *unused) { (void)unused; return now; }
NT_API void nt_KeQuerySystemTimePrecise(INT64 *time) { *time = (INT64)(1000 + now); }
NT_API void *nt_PsGetCurrentProcessId(void) { return (void *)4; }
NT_API void *nt_PsGetCurrentThreadId(void) { return (void *)16; }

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

typedef struct {
    NtAlpcMessage header;
    UINT8 data[0x550];
} Message;

typedef struct {
    NtAlpcEndpoint *endpoint;
    void *close_during_exchange;
    bool reject_connection;
    UINT32 last_id, connections, requests;
} Server;

static NT_STATUS dispatch(void *context, bool connecting, const NtAlpcMessage *request,
                          void *reply, UINT16 *reply_length)
{
    Server *server = context;
    assert(NtAlpcUnregisterEndpoint(server->endpoint) == NT_STATUS_DEVICE_BUSY);
    if (connecting) {
        server->connections++;
        if (server->reject_connection) return (NT_STATUS)0xc0000041;
        if (!request) {
            assert(!reply && !*reply_length);
            return NT_STATUS_SUCCESS;
        }
    } else {
        server->requests++;
    }
    assert(request->type == (ALPC_KERNEL_MESSAGE | (connecting ? ALPC_LPC_CONNECTION_REQUEST : ALPC_LPC_REQUEST)));
    assert(request->process_id == 4 && request->thread_id == 16);
    assert(request->message_id && request->message_id != server->last_id);
    server->last_id = request->message_id;
    assert(request->data_length == sizeof(((Message *)0)->data));
    assert(request->total_length == sizeof(Message));
    assert(*reply_length >= 2);
    const UINT8 *payload = (const UINT8 *)(request + 1);
    ((UINT8 *)reply)[0] = payload[0];
    ((UINT8 *)reply)[1] = payload[sizeof(((Message *)0)->data) - 1];
    *reply_length = 2;
    if (server->close_during_exchange) assert(NtAlpcCloseHandle(server->close_during_exchange));
    now += 10;
    return NT_STATUS_SUCCESS;
}

static NT_STATUS connect(void **port, NT_UNICODE_STRING *name, const UINT8 *sid,
                         NtAlpcMessage *message, UINT64 *length)
{
    AlpcObjectAttributes oa = {.length = sizeof(oa), .attributes = 0x200};
    AlpcPortAttributes pa = {.max_message_length = sizeof(Message)};
    return nt_ZwAlpcConnectPort(port, name, &oa, &pa, ALPC_SYNC_REQUEST, sid, message,
                               length, NULL, NULL, NULL);
}

int main(void)
{
    NT_WCHAR text[] = {'\\', 'A', 'l', 'p', 'c'};
    NT_WCHAR equivalent[] = {'\\', 'a', 'l', 'p', 'c'};
    NT_UNICODE_STRING name = {sizeof(text), sizeof(text), text};
    NT_UNICODE_STRING alias = {sizeof(equivalent), sizeof(equivalent), equivalent};
    const UINT8 system[] = {1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};
    const UINT8 other[] = {1, 1, 0, 0, 0, 0, 0, 5, 19, 0, 0, 0};
    Message request = {.header = {.data_length = sizeof(request.data), .total_length = sizeof(request)}};
    Message reply;
    request.data[0] = 0x12;
    request.data[sizeof(request.data) - 1] = 0xa5;
    void *port;
    UINT64 length = sizeof(reply);
    Server server = {0};
    assert(sizeof(Message) == 0x578);
    assert(connect(&port, &name, system, NULL, NULL) == NT_STATUS_OBJECT_NAME_NOT_FOUND && !port);
    assert(NtAlpcRegisterEndpoint(&name, system, sizeof(Message), dispatch, &server,
                                 &server.endpoint) == NT_STATUS_SUCCESS);
    NtAlpcEndpoint *duplicate;
    assert(NtAlpcRegisterEndpoint(&alias, system, sizeof(Message), dispatch, &server,
                                 &duplicate) == NT_STATUS_OBJECT_NAME_COLLISION && !duplicate);
    assert(connect(&port, &alias, other, NULL, NULL) == STATUS_SERVER_SID_MISMATCH && !port);
    irql = 2;
    assert(connect(&port, &alias, system, NULL, NULL) == STATUS_INVALID_DEVICE_STATE && !port);
    irql = 0;
    server.reject_connection = true;
    assert(connect(&port, &alias, system, NULL, NULL) == (NT_STATUS)0xc0000041 && !port);
    server.reject_connection = false;
    reply = request;
    assert(connect(&port, &alias, system, &reply.header, &length) == NT_STATUS_SUCCESS && port);
    assert(length == sizeof(reply.header) + 2 && reply.header.type == (ALPC_KERNEL_MESSAGE | ALPC_LPC_REPLY));
    assert(reply.data[0] == 0x12 && reply.data[1] == 0xa5 && reply.header.message_id == server.last_id);
    assert(NtAlpcCloseHandle(port));
    assert(connect(&port, &alias, system, NULL, NULL) == NT_STATUS_SUCCESS && port);

    length = sizeof(reply);
    request.header.data_length++;
    assert(nt_ZwAlpcSendWaitReceivePort(port, 0, &request.header, NULL, &reply.header, &length,
                                      NULL, NULL) == NT_STATUS_INVALID_PARAMETER);
    request.header.data_length--;
    INT64 elapsed = -5;
    assert(nt_ZwAlpcSendWaitReceivePort(port, 0, &request.header, NULL, &reply.header, &length,
                                      NULL, &elapsed) == NT_STATUS_TIMEOUT && length == sizeof(reply));
    INT64 past = 1000;
    assert(nt_ZwAlpcSendWaitReceivePort(port, 0, &request.header, NULL, &reply.header, &length,
                                      NULL, &past) == NT_STATUS_TIMEOUT);
    length = sizeof(reply.header);
    assert(nt_ZwAlpcSendWaitReceivePort(port, 0, &request.header, NULL, &reply.header, &length,
                                      NULL, NULL) == NT_STATUS_BUFFER_TOO_SMALL);
    assert(length == sizeof(reply.header) + 2);
    server.close_during_exchange = port;
    assert(nt_ZwAlpcSendWaitReceivePort(port, 0, &request.header, NULL, &reply.header, &length,
                                      NULL, NULL) == NT_STATUS_SUCCESS);
    assert(reply.data[0] == 0x12 && reply.data[1] == 0xa5);
    assert(!NtAlpcCloseHandle(port));
    assert(nt_ZwAlpcSendWaitReceivePort(port, 0, &request.header, NULL, &reply.header, &length,
                                      NULL, NULL) == NT_STATUS_INVALID_HANDLE);
    assert(connect(&port, &name, system, NULL, NULL) == NT_STATUS_SUCCESS && port);
    assert(NtAlpcUnregisterEndpoint(server.endpoint) == NT_STATUS_SUCCESS);
    assert(nt_ZwAlpcSendWaitReceivePort(port, 0, &request.header, NULL, &reply.header, &length,
                                      NULL, NULL) == STATUS_PORT_DISCONNECTED);
    assert(NtAlpcCloseHandle(port));
    assert(connect(&port, &alias, system, NULL, NULL) == NT_STATUS_OBJECT_NAME_NOT_FOUND && !port);
    assert(server.connections == 4 && server.requests == 3 && !allocations);
    return 0;
}
