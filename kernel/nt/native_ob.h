#pragma once
#include "nt.h"

extern void *nt_ExSemaphoreObjectType;
bool NtNativeObReference(void *object, bool add);
bool NtNativeObClose(void *handle);
NT_STATUS NtNativeObReferenceHandle(void *handle, UINT32 access, const void *type,
                                    UINT8 mode, void **object);
NT_STATUS NtNativeObOpenPointer(void *object, UINT32 attrs, const void *access_state,
                               UINT32 access, const void *type, UINT8 mode, void **handle);
NT_STATUS NtNativeObReferencePointer(void *object, UINT32 access, const void *type, UINT8 mode);
