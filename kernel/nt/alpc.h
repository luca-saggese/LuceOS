/* Kernel-hosted ALPC endpoints for local request/reply clients. */
#pragma once
#include "nt.h"

typedef struct {
    UINT16 data_length, total_length, type, data_info_offset;
    UINT64 process_id, thread_id;
    UINT32 message_id;
    UINT64 client_view_or_callback_id;
} NtAlpcMessage;

typedef struct NtAlpcEndpoint NtAlpcEndpoint;

/* Invoked without the port lock, at PASSIVE_LEVEL in the client thread.
 * The request payload follows the header in memory. The handler completes
 * inline and must write at most the initial reply_length bytes. A NULL
 * request is a connection attempt without initial data. */
typedef NT_STATUS (*NtAlpcDispatch)(void *context, bool connecting,
                                    const NtAlpcMessage *request,
                                    void *reply, UINT16 *reply_length);

NT_STATUS NtAlpcRegisterEndpoint(const NT_UNICODE_STRING *name, const void *server_sid,
                                 UINT16 max_message_length, NtAlpcDispatch dispatch,
                                 void *context, NtAlpcEndpoint **out);
/* Retry DEVICE_BUSY if a dispatch is active before releasing the context. */
NT_STATUS NtAlpcUnregisterEndpoint(NtAlpcEndpoint *endpoint);
bool NtAlpcCloseHandle(void *handle);

NT_API NT_STATUS nt_ZwAlpcConnectPort(void **out, const NT_UNICODE_STRING *name,
                                    const void *object_attributes, const void *port_attributes,
                                    UINT32 flags, const void *server_sid,
                                    NtAlpcMessage *message, UINT64 *message_length,
                                    void *out_attributes, void *in_attributes,
                                    const INT64 *timeout);
NT_API NT_STATUS nt_ZwAlpcSendWaitReceivePort(void *handle, UINT32 flags,
                                            const NtAlpcMessage *send, void *send_attributes,
                                            NtAlpcMessage *receive, UINT64 *receive_length,
                                            void *receive_attributes, const INT64 *timeout);
