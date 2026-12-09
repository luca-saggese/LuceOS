#pragma once

#include "../include/types.h"
#include "dxgk.h"
#include "dxgklegacy.h"

typedef struct DxgkLegacyPrimary DxgkLegacyPrimary;

DxgkLegacyPrimary *DxgkLegacyPrimaryCreate(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx,
                                         const char *service, DxgkLegacyMemory *mem,
                                         const D3DKMDT_VIDPN_SOURCE_MODE *source,
                                         const D3DKMDT_VIDPN_TARGET_MODE *target);
void DxgkLegacyPrimaryDestroy(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                              DxgkLegacyMemory *mem, DxgkLegacyPrimary *primary);
NT_STATUS DxgkLegacyPrimaryMap(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                               DxgkLegacyMemory *mem, const NT_CM_RESOURCE_LIST *resources,
                               DxgkLegacyPrimary *primary);
NT_STATUS DxgkLegacyPrimaryDescribe(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                                   const DxgkLegacyPrimary *primary);
NT_STATUS DxgkLegacyPrimaryUnmap(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx, const char *service,
                                 DxgkLegacyMemory *mem, DxgkLegacyPrimary *primary);
void *DxgkLegacyPrimaryHandle(const DxgkLegacyPrimary *primary);
NT_STATUS DxgkLegacyPrimarySelect(const DRIVER_INITIALIZATION_DATA *ddi, void *ctx,
                                  const char *service, const DxgkLegacyPrimary *primary);
bool DxgkLegacyPrimaryCopy(DxgkLegacyPrimary *primary, const UINT32 *px, int stride, int x, int y, int w, int h);
