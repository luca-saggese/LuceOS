/* Kernel-mode WNF for well-known DX display states. State data is scoped
 * by session where the WNF name says so. Delivery runs on a system thread. */
#include "nt.h"
#include "ntapi.h"
#include "../ke/irql.h"
#include "../ke/scheduler.h"
#include "../ke/spinlock.h"
#include "../lib/string.h"
#include "../mm/vmm.h"

typedef struct WnfSubscription WnfSubscription;
typedef NT_STATUS (NT_API *WnfCallback)(WnfSubscription *, const UINT64 *, UINT32, UINT32, const void *, void *);

enum {
    WNF_SYSTEM_SCOPE = 0, WNF_SESSION_SCOPE = 1,
    WNF_NAME_EXISTS = 0, WNF_SUBSCRIBERS_PRESENT = 1, WNF_QUIESCENT = 2,
    WNF_DATA_CHANGED = 1, WNF_STATE_DELETED = 2,
    WNF_MAX_STATE_BYTES = 4096, WNF_MAX_INSTANCES = 64,
};

static const struct { UINT64 name; UINT32 scope; } known_names[] = {
    {0x41c61629a3bc1835ull, WNF_SESSION_SCOPE},  /* WNF_DX_OCCLUSION_CHANGE_NOTIFICATION */
    {0x41c61629a3bc1035ull, WNF_SESSION_SCOPE},  /* WNF_DX_MODE_CHANGE_NOTIFICATION */
    {0x41c61629a3bc0c75ull, WNF_SYSTEM_SCOPE},   /* WNF_DX_STEREO_CONFIG */
    {0x41c61629a3bc2035ull, WNF_SESSION_SCOPE},  /* WNF_DX_NETWORK_DISPLAY_STATE_CHANGE_NOTIFICATION */
};

typedef struct {
    UINT64 name;
    UINT32 session, stamp, length;
    void *data;
} WnfState;

struct WnfSubscription {
    WnfSubscription *next;
    WnfState *state;
    NtDriver *owner;
    WnfCallback callback;
    void *context;
    UINT32 mask;
    NT_KEVENT finished;
    bool enabled, pending, removed, reap;
};

static WnfState states[WNF_MAX_INSTANCES];
static WnfSubscription *subscriptions, *delivering;
static KSpinLock wnf_lock = KSPINLOCK_INIT;
static NT_KEVENT wnf_wake;
static Thread *wnf_worker;

NT_API UINT32 nt_PsGetCurrentProcessSessionId(void);

static NT_STATUS scope_session(UINT64 name, const void *explicit_scope, UINT32 *session)
{
    for (unsigned i = 0; i < sizeof(known_names) / sizeof(known_names[0]); i++) {
        if (known_names[i].name != name) continue;
        if (known_names[i].scope == WNF_SYSTEM_SCOPE) {
            if (explicit_scope) return NT_STATUS_INVALID_PARAMETER;
            *session = 0;
        } else {
            *session = explicit_scope ? *(const UINT32 *)explicit_scope : nt_PsGetCurrentProcessSessionId();
        }
        return NT_STATUS_SUCCESS;
    }
    return NT_STATUS_OBJECT_NAME_NOT_FOUND;
}

static WnfState *find_state(UINT64 name, UINT32 session, bool create)
{
    WnfState *empty = NULL;
    for (unsigned i = 0; i < WNF_MAX_INSTANCES; i++) {
        WnfState *state = &states[i];
        if (state->name == name && state->session == session) return state;
        if (!empty && !state->name) empty = state;
    }
    if (!create || !empty) return NULL;
    empty->name = name;
    empty->session = session;
    return empty;
}

static WnfSubscription *next_delivery(UINT32 *stamp)
{
    IrqState flags = spin_lock_irqsave(&wnf_lock);
    WnfSubscription *sub = subscriptions;
    while (sub && (!sub->enabled || !sub->pending)) sub = sub->next;
    if (sub) {
        sub->pending = false;
        *stamp = sub->state->stamp;
        delivering = sub;
    }
    spin_unlock_irqrestore(&wnf_lock, flags);
    return sub;
}

static void wnf_dispatch(void *unused)
{
    (void)unused;
    for (;;) {
        nt_KeWaitForSingleObject(&wnf_wake, 0, 0, 0, NULL);
        UINT32 stamp;
        WnfSubscription *sub;
        while ((sub = next_delivery(&stamp))) {
            NtDriver *pinned = NtIoPinDriverCode((UINT64)(uintptr_t)sub->callback);
            if (pinned && pinned == sub->owner)
                sub->callback(sub, &sub->state->name, WNF_DATA_CHANGED, stamp, NULL, sub->context);
            IrqState flags = spin_lock_irqsave(&wnf_lock);
            delivering = NULL;
            bool reap = sub->reap, signal = sub->removed && !reap;
            spin_unlock_irqrestore(&wnf_lock, flags);
            if (reap) kfree(sub);
            else if (signal) nt_KeSetEvent(&sub->finished, 0, 0);
            /* An unloading owner may be freed by the last callback reference. */
            if (pinned) NtIoReleaseDriver(pinned);
        }
    }
}

void NtWnfInit(void)
{
    nt_KeInitializeEvent(&wnf_wake, NT_SynchronizationEvent, 0);
    wnf_worker = sched_create_thread("nt-wnf", wnf_dispatch, NULL, PRIO_SERVICE);
}

NT_API NT_STATUS nt_ExSubscribeWnfStateChange(WnfSubscription **out, const UINT64 *name, UINT32 mask,
                                             UINT32 change_stamp, WnfCallback callback, void *context)
{
    if (!out || KeIrql() != PASSIVE_LEVEL) return NT_STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (!name || !callback || !mask || (mask & ~(WNF_DATA_CHANGED | WNF_STATE_DELETED)))
        return NT_STATUS_INVALID_PARAMETER;
    if (!wnf_worker) return NT_STATUS_DEVICE_NOT_READY;
    UINT64 callback_address = (UINT64)(uintptr_t)callback;
    NtDriver *owner = NtDrvByAddress(callback_address);
    if (!owner || owner != NtDrvByAddress((UINT64)(uintptr_t)__builtin_return_address(0)))
        return NT_STATUS_INVALID_PARAMETER;

    UINT64 state_name = *name;
    UINT32 session;
    NT_STATUS st = scope_session(state_name, NULL, &session);
    if (!NT_SUCCESS_(st)) return st;
    WnfSubscription *sub = kzalloc(sizeof(*sub));
    if (!sub) return NT_STATUS_INSUFFICIENT_RESOURCES;
    nt_KeInitializeEvent(&sub->finished, NT_NotificationEvent, 0);
    sub->owner = owner;
    sub->callback = callback;
    sub->context = context;
    sub->mask = mask;
    NtDriver *pinned = NtIoPinDriverCode(callback_address);
    if ((pinned && pinned != owner) || (!pinned && owner->started)) {
        if (pinned) NtIoReleaseDriver(pinned);
        kfree(sub);
        return NT_STATUS_DEVICE_NOT_READY;
    }

    IrqState flags = spin_lock_irqsave(&wnf_lock);
    WnfState *state = find_state(state_name, session, true);
    bool wake = false;
    if (state) {
        sub->state = state;
        sub->enabled = pinned != NULL;
        sub->pending = (mask & WNF_DATA_CHANGED) && state->stamp && state->stamp != change_stamp;
        sub->next = subscriptions;
        subscriptions = sub;
        *out = sub;
        wake = sub->enabled && sub->pending;
    }
    spin_unlock_irqrestore(&wnf_lock, flags);
    if (!state) kfree(sub);
    if (wake) nt_KeSetEvent(&wnf_wake, 0, 0);
    if (pinned) NtIoReleaseDriver(pinned);
    return state ? NT_STATUS_SUCCESS : NT_STATUS_INSUFFICIENT_RESOURCES;
}

/* Either the remover frees the subscription or the callback thread does
 * so after returning from a self-unsubscribe. A foreign remover waits
 * for a running callback without holding any WNF lock. */
static bool remove_subscription(WnfSubscription *handle, const NtDriver *owner)
{
    IrqState flags = spin_lock_irqsave(&wnf_lock);
    WnfSubscription **link = &subscriptions;
    while (*link && (handle ? *link != handle : (*link)->owner != owner)) link = &(*link)->next;
    WnfSubscription *sub = *link;
    if (!sub) {
        spin_unlock_irqrestore(&wnf_lock, flags);
        return false;
    }
    *link = sub->next;
    sub->removed = true;
    if (!sub->state->stamp) {
        const WnfSubscription *peer = subscriptions;
        while (peer && peer->state != sub->state) peer = peer->next;
        if (!peer) *sub->state = (WnfState){0};
    }
    bool running = delivering == sub;
    bool reap = running && sched_current() == wnf_worker;
    sub->reap = reap;
    spin_unlock_irqrestore(&wnf_lock, flags);
    if (!reap) {
        if (running) nt_KeWaitForSingleObject(&sub->finished, 0, 0, 0, NULL);
        kfree(sub);
    }
    return true;
}

NT_API void nt_ExUnsubscribeWnfStateChange(WnfSubscription *sub)
{
    if (sub && KeIrql() == PASSIVE_LEVEL) remove_subscription(sub, NULL);
}

void NtWnfDriverStarted(NtDriver *drv)
{
    IrqState flags = spin_lock_irqsave(&wnf_lock);
    bool wake = false;
    for (WnfSubscription *sub = subscriptions; sub; sub = sub->next) {
        if (sub->owner != drv) continue;
        sub->enabled = true;
        wake |= sub->pending;
    }
    spin_unlock_irqrestore(&wnf_lock, flags);
    if (wake) nt_KeSetEvent(&wnf_wake, 0, 0);
}

void NtWnfDriverGone(NtDriver *drv)
{
    while (remove_subscription(NULL, drv)) {}
}

NT_API NT_STATUS nt_ZwUpdateWnfStateData(const UINT64 *name, const void *data, UINT32 length, const void *type,
                                        const void *explicit_scope, UINT32 matching_stamp, UINT32 check_stamp)
{
    if (!name || (length && !data) || length > WNF_MAX_STATE_BYTES || type || KeIrql() != PASSIVE_LEVEL)
        return NT_STATUS_INVALID_PARAMETER;
    UINT64 state_name = *name;
    UINT32 session;
    NT_STATUS st = scope_session(state_name, explicit_scope, &session);
    if (!NT_SUCCESS_(st)) return st;

    void *copy = length ? kmalloc(length) : NULL;
    if (length && !copy) return NT_STATUS_INSUFFICIENT_RESOURCES;
    if (length) memcpy(copy, data, length);

    IrqState flags = spin_lock_irqsave(&wnf_lock);
    WnfState *state = find_state(state_name, session, false);
    bool wake = false;
    if (check_stamp && (state ? state->stamp : 0) != matching_stamp) st = NT_STATUS_UNSUCCESSFUL;
    else if (!state && !(state = find_state(state_name, session, true))) st = NT_STATUS_INSUFFICIENT_RESOURCES;
    else {
        void *old = state->data;
        state->data = copy;
        state->length = length;
        if (!++state->stamp) state->stamp++;
        copy = old;
        for (WnfSubscription *sub = subscriptions; sub; sub = sub->next) {
            if (sub->state != state || !(sub->mask & WNF_DATA_CHANGED)) continue;
            sub->pending = true;
            wake |= sub->enabled;
        }
    }
    spin_unlock_irqrestore(&wnf_lock, flags);
    kfree(copy);
    if (wake) nt_KeSetEvent(&wnf_wake, 0, 0);
    return st;
}

NT_API NT_STATUS nt_ExQueryWnfStateData(WnfSubscription *handle, UINT32 *stamp, void *buffer, UINT32 *length)
{
    if (!handle || !stamp || !length || (*length && !buffer) || KeIrql() != PASSIVE_LEVEL)
        return NT_STATUS_INVALID_PARAMETER;
    IrqState flags = spin_lock_irqsave(&wnf_lock);
    WnfSubscription *sub = subscriptions;
    while (sub && sub != handle) sub = sub->next;
    NT_STATUS st = NT_STATUS_INVALID_HANDLE;
    if (sub) {
        UINT32 capacity = *length;
        *stamp = sub->state->stamp;
        *length = sub->state->length;
        if (capacity < *length) st = NT_STATUS_BUFFER_TOO_SMALL;
        else {
            if (*length) memcpy(buffer, sub->state->data, *length);
            st = NT_STATUS_SUCCESS;
        }
    }
    spin_unlock_irqrestore(&wnf_lock, flags);
    return st;
}

NT_API NT_STATUS nt_ZwQueryWnfStateNameInformation(const UINT64 *name, UINT32 info_class, const void *explicit_scope,
                                                  void *buffer, UINT32 bytes)
{
    if (!name || !buffer || KeIrql() != PASSIVE_LEVEL || (info_class == WNF_NAME_EXISTS && explicit_scope))
        return NT_STATUS_INVALID_PARAMETER;
    if (info_class > WNF_QUIESCENT) return STATUS_INVALID_INFO_CLASS;
    if (bytes < sizeof(UINT32)) return NT_STATUS_BUFFER_TOO_SMALL;
    UINT64 state_name = *name;
    UINT32 session, value = 0;
    NT_STATUS st = scope_session(state_name, explicit_scope, &session);
    if (info_class == WNF_NAME_EXISTS) {
        *(UINT32 *)buffer = NT_SUCCESS_(st);
        return NT_STATUS_SUCCESS;
    }
    if (!NT_SUCCESS_(st)) return st;
    IrqState flags = spin_lock_irqsave(&wnf_lock);
    WnfState *state = find_state(state_name, session, false);
    if (info_class == WNF_SUBSCRIBERS_PRESENT) {
        for (const WnfSubscription *sub = subscriptions; state && sub; sub = sub->next)
            if (sub->state == state) { value = 1; break; }
    } else {
        value = !state || !delivering || delivering->state != state;
        for (const WnfSubscription *sub = subscriptions; state && value && sub; sub = sub->next)
            if (sub->state == state && sub->pending) value = 0;
    }
    spin_unlock_irqrestore(&wnf_lock, flags);
    *(UINT32 *)buffer = value;
    return NT_STATUS_SUCCESS;
}
