/* Kernel-issued authority, the desktop control queue and its test display grant. */
#include "um_internal.h"
#include "../../include/nova_wm_scene.h"
#include "../../include/nova_wm_backdrop.h"
#include "../../include/nova_wm_geometry.h"
#include "../../include/nova_wm_focus.h"
#include "../../include/nova_wm_position.h"
#include "../../include/nova_wm_activation.h"
#include "../../include/nova_wm_visibility.h"
#include "../../include/nova_wm_modal.h"
#include "../../include/nova_wm_capture.h"
#include "../../include/nova_wm_click.h"
#include "../../include/nova_wm_show_desktop.h"
#include "../../include/nova_wm_scene_frames.h"
#include "um_scanout_turn.h"
#include "um_wm_target.h"
#include "wm_consent_role.h"
#include "../ke/printf.h"
#include "../ke/probe.h"
#include "../ke/prof.h"
#include "../ke/smp.h"
#include "../ke/waitq.h"
#include "../gdi/raster.h"
#include "../apps/apps.h"
#include "../apps/explorer_snapshot.h"
#include "../apps/explorer_view.h"
#include "../apps/photos_snapshot.h"
#include "../apps/welcome_snapshot.h"
#include "../apps/store_snapshot.h"
#include "../hal/display.h"
#include "../lib/string.h"
#include "../mm/vmm.h"
#include "../wm/consent.h"
#include "../wm/desktop.h"
#ifndef NOVA_WM_SURFACES_ONLY
#include "../../userland/programs/nova-wm/legacy/start_home_view.h"
#endif
#include "../../include/nova_wm_dock.h"
#include "../../include/nova_wm_switcher.h"
#include "../../include/nova_wm_context_menu.h"
#include "../../include/nova_wm_start_search.h"
#include "../../include/nova_wm_start_home.h"
#include "../../include/nova_wm_workspace.h"
#include "../wm/logon.h"
#include "../wm/wm.h"
#include "../wm/frame.h"
#ifndef NOVA_WM_SURFACES_ONLY
#include "../../userland/programs/nova-wm/legacy/workspace_view.h"
#endif

#define ST_ACCESS_DENIED          0xC0000022u
#define ST_INVALID_PARAMETER      0xC000000Du
#define ST_REVISION_MISMATCH      0xC0000059u
#define ST_INVALID_DEVICE_STATE   0xC0000184u
#define ST_TIMEOUT                0x00000102u
#define ST_NO_MEMORY              0xC0000017u
#define ST_DEVICE_NOT_READY       0xC00000A3u
#define ST_NOT_SUPPORTED          0xC00000BBu
#define ST_RETRY                  0xC000022Du

#define WM_DRIVE_PREVIEW_PIXELS (4 * NOVA_WM_EXPLORER_DRIVE_ICON_SIDE * NOVA_WM_EXPLORER_DRIVE_ICON_SIDE)
#define WM_WORKSPACE_ICON_PIXELS (4 * 48 * 48)
#define WM_HOME_ICON_PIXELS (4 * NOVA_WM_START_HOME_MAX_ICON * NOVA_WM_START_HOME_MAX_ICON)

/* surface_ctl() runs under DesktopLockAlone(), so one bounded scratch buffer
 * can serve the single authorized compositor request at a time. It is kept
 * for the kernel lifetime: the WM may be restarted while UmWmRoleProcessGone()
 * runs outside DesktopLock. Bytes are copied to user only after a complete,
 * successful surface read has overwritten the whole requested range. */
static UINT8 *g_surface_copy_scratch;

#define WM_HEARTBEAT_TICKS 500
#define WM_WATCHDOG_TICKS 3000
#define WM_RESTART_TICKS 100

/* Protected by DesktopLock. The single outstanding request stays present
 * until acknowledged, so a failed CopyToUser cannot lose a message. */
static WaitQueue g_events = WAITQ_INIT;
static UmProcess *g_owner;
static UINT64 g_epoch, g_sequence, g_pending;
static UINT64 g_deadline, g_ping_at, g_retry_at;
static UINT32 g_session;
static bool g_launching, g_registered, g_delivered, g_revoked;
static bool g_warmed;
static WmConsentRole g_consent_role;

#ifdef NOVA_WM_DISPLAY_TEST
#define WM_DISPLAY_LEFT 64
#define WM_DISPLAY_TOP 64

_Static_assert(NOVA_WM_DISPLAY_SIDE * NOVA_WM_DISPLAY_SIDE * sizeof(UINT32) == PAGE_SIZE,
               "one dedicated staging page");

static UINT64 g_display_generation = 1, g_last_grant;
static struct {
    UINT32 *pixels;
    UINT64 address, grant, sequence;
    GdiRect last_damage;
} g_display;

/* The view's teardown only drops its mapping of the page. The display
 * lease owns that page independently of the view. */
static void display_view_released(void *ctx) { (void)ctx; }
#endif

#ifdef NOVA_WM_SCENE_TEST
static bool g_scene_active;
static UINT32 g_scene_recovery_session;
static bool g_scene_recovery_drawn;
static UINT64 g_scene_generation = 1, g_scene_background, g_scene_sequence;
static UINT32 g_scene_flags;
static UINT32 g_scene_blocked;
/* Last dirty generation reported to the compositor. A generation is reported
 * once even if output is temporarily unavailable; a later invalidation or
 * the bounded watchdog wait provides the next retry opportunity. */
static volatile UINT32 g_scene_notified_generation;
static struct {
    NovaWmDockPaint paint;
    UINT64 generation, background;
    UINT32 scene, wanted, copied;
    UINT32 order;
} g_scene_dock;
#define WM_DOCK_PAIRED_PIXELS (4u * NOVA_WM_DOCK_ICON_SIDE * NOVA_WM_DOCK_ICON_SIDE)
static UINT32 g_scene_paired_dock_pixels[NOVA_WM_DOCK_MAX_ITEMS][WM_DOCK_PAIRED_PIXELS];

#define WM_START_ICON_PIXELS (4 * NOVA_WM_START_RESULT_ICON_SIDE * NOVA_WM_START_RESULT_ICON_SIDE)
static struct {
    NovaWmStartSearchPaint paint;
    UINT64 generation, background;
    UINT32 scene, wanted, copied;
    UINT32 pixels[NOVA_WM_START_MAX_RESULTS][WM_START_ICON_PIXELS];
    UINT32 scratch[WM_START_ICON_PIXELS];
} g_scene_start;
static struct {
    NovaWmStartHomePaint paint, live;
    UINT64 generation, background;
    UINT32 scene, wanted, copied;
    UINT8 slot[NOVA_WM_START_HOME_MAX_ITEMS];
    UINT32 pixels[NOVA_WM_START_HOME_MAX_ARGB][WM_HOME_ICON_PIXELS];
    UINT32 scratch[WM_HOME_ICON_PIXELS];
} g_scene_home;
static struct {
    NovaWmSwitcherScenePaint paint;
    UINT64 generation, background, wanted, copied;
    UINT32 scene;
    UINT8 slots[NOVA_WM_SWITCHER_MAX_CARDS];
    UINT32 pixels[NOVA_WM_SWITCHER_MAX_BITMAPS][NOVA_WM_SWITCHER_BITMAP_PIXELS];
    UINT32 scratch[NOVA_WM_SWITCHER_BITMAP_PIXELS];
} g_scene_switcher;
static struct {
    NovaWmContextMenuPaint paint;
    UINT64 generation, background;
    UINT32 scene;
} g_scene_context_menu;
typedef struct {
    NovaWmExplorerPaint paint;
    UINT64 generation, background;
    UINT32 scene, window, remaining;
    UINT8 slots[NOVA_WM_EXPLORER_MAX_ROWS];
    bool copied[NOVA_WM_EXPLORER_MAX_ROWS];
    UINT8 *row_pixels;
    NovaWmExplorerDrivePreview preview;
    UINT8 *preview_pixels;
    UINT32 preview_copied;
    bool preview_sent;
    NovaWmExplorerItemPreview item;
    UINT32 *item_pixels;
    size_t item_copied;
    bool item_sent;
} SceneExplorer;

/* Keep captured windows until PRESENT validates the full scene. The desktop
 * lock serializes this table and its reusable live-state comparison buffers. */
static SceneExplorer *g_scene_explorers[WM_MAX_WINDOWS];
static NovaWmExplorerPaint g_scene_explorer_live;
static UINT32 g_scene_explorer_scratch[WM_DRIVE_PREVIEW_PIXELS];

static void scene_free_explorer(SceneExplorer **slot)
{
    SceneExplorer *explorer = *slot;
    if (!explorer) return;
    *slot = NULL;
    kfree(explorer->row_pixels);
    kfree(explorer->preview_pixels);
    kfree(explorer->item_pixels);
    kfree(explorer);
}

static void scene_discard_explorer(void)
{
    for (unsigned i = 0; i < WM_MAX_WINDOWS; i++) scene_free_explorer(&g_scene_explorers[i]);
}
static struct {
    _Alignas(UINT32) UINT8 paint[NOVA_WM_WELCOME_MAX_BYTES], live[NOVA_WM_WELCOME_MAX_BYTES];
    UINT64 generation, background;
    UINT32 scene, window;
    size_t bytes;
} g_scene_welcome;
static struct {
    NovaWmStoreScenePaint paint, live;
    UpdateStatus update;
    UINT64 generation, background;
    UINT32 scene, window;
} g_scene_store;
static struct {
    NovaWmBackdropPaint layout;
    NovaWmWorkspacePaint workspace, live_workspace;
    UINT64 generation, background, wanted, copied;
    UINT32 wallpaper_bytes;
    bool workspace_loaded;
    UINT32 pixels[NOVA_WM_WORKSPACE_MAX_ASSETS][WM_WORKSPACE_ICON_PIXELS];
    UINT32 scratch[WM_WORKSPACE_ICON_PIXELS];
} g_scene_backdrop;
typedef struct {
    NovaWmPhotosPaint paint;
    UINT64 generation, background;
    UINT32 scene, window;
    UINT8 *pixels;
    size_t bytes;
    struct { UINT32 offset, bytes, copied; } asset[NOVA_WM_PHOTOS_MAX_TILES];
} ScenePhotos;

static ScenePhotos *g_scene_photos[WM_MAX_WINDOWS];
static NovaWmPhotosPaint g_scene_photos_live;

static void scene_free_photos(ScenePhotos **slot)
{
    ScenePhotos *photos = *slot;
    if (!photos) return;
    *slot = NULL;
    kfree(photos->pixels);
    kfree(photos);
}

static void scene_discard_photos(void)
{
    for (unsigned i = 0; i < WM_MAX_WINDOWS; i++) scene_free_photos(&g_scene_photos[i]);
}

static struct {
    UINT64 generation, background;
    UINT32 scene, copied;
    UINT32 pixels[NOVA_WM_WALLPAPER_THUMB_PIXELS];
    UINT32 scratch[NOVA_WM_WALLPAPER_THUMB_PIXELS];
} g_scene_avatar;

#endif

bool UmWmDisplayActive(void)
{
#ifdef NOVA_WM_DISPLAY_TEST
    return g_display.pixels != NULL;
#elif defined(NOVA_WM_SCENE_TEST)
    return g_scene_active;
#else
    return false;
#endif
}

#ifdef NOVA_WM_SCENE_TEST
static void reset_scene(bool redraw)
{
    if (++g_scene_generation == 0) ++g_scene_generation;
    g_scene_sequence = 0;
    g_scene_blocked = 0;
    __atomic_store_n(&g_scene_notified_generation, 0, __ATOMIC_RELEASE);
    g_scene_recovery_drawn = false;
    g_scene_dock.scene = 0;
    g_scene_home.scene = 0;
    g_scene_avatar.scene = 0;
    g_scene_start.scene = 0;
    g_scene_switcher.scene = 0;
    g_scene_context_menu.scene = 0;
    scene_discard_explorer();
    g_scene_welcome.scene = 0;
    g_scene_store.scene = 0;
    g_scene_backdrop.background = 0;
    scene_discard_photos();
    if (g_scene_active) {
        kprintf("[WM SCENE] released generation %llu\n", (unsigned long long)(g_scene_generation - 1));
        g_scene_active = false;
        if (redraw) WmInvalidate();
    }
}

void UmWmDisplaySuspend(void)
{
    /* Retire the old peer generation. The direct writer owns the screen
     * now, so native painting is requested only when it drains. */
    reset_scene(false);
}
#endif

void UmWmDisplayReset(void)
{
#ifdef NOVA_WM_DISPLAY_TEST
    if (++g_display_generation == 0) ++g_display_generation;
    if (!g_display.pixels) return;
    um_unmap_view_at(g_owner, g_display.address, &g_display);
    kernel_free_pages(g_display.pixels, 1);
    kprintf("[WM DISPLAY] revoked grant %llu\n", (unsigned long long)g_display.grant);
    memset(&g_display, 0, sizeof(g_display));
    WmInvalidateBackground();
    WmInvalidate();
#elif defined(NOVA_WM_SCENE_TEST)
#ifdef NOVA_WM_GL_SCENE_DIAG
    if (UmScanoutGlSceneRevoke()) WmInvalidateBackground();
#endif
    reset_scene(true);
#endif
}

static void queue_ping(UINT64 now)
{
    if (++g_sequence == 0) ++g_sequence;
    g_pending = g_sequence;
    g_delivered = false;
    g_deadline = now + WM_WATCHDOG_TICKS;
    waitq_wake(&g_events);
}

bool UmWmRoleCanLaunch(UINT32 session)
{
    return g_launching && !g_owner && !LogonActive() && !ConsentActive() &&
           session == g_session && session == um_session_rid();
}

static void scene_role_lost(void)
{
#ifdef NOVA_WM_SCENE_TEST
    bool presenting_desktop = g_scene_active;
#ifdef NOVA_WM_SURFACES_ONLY
    presenting_desktop = presenting_desktop || UmWmSceneCanPresentDesktop();
#endif
    if (presenting_desktop && g_session && !LogonActive() && !ConsentActive())
        g_scene_recovery_session = g_session;
#endif
}

void UmWmRoleLaunchFinished(UmProcess *p)
{
    g_launching = false;
    if (!p) {
        scene_role_lost();
        g_retry_at = sched_ticks() + WM_RESTART_TICKS;
        return;
    }
    g_owner = p;
    if (++g_epoch == 0) ++g_epoch;
    g_sequence = 0;
    g_deadline = sched_ticks() + WM_WATCHDOG_TICKS;
}

void UmWmRoleProcessGone(UmProcess *p)
{
    if (g_owner != p) return;
    kprintf("[WM ROLE] released PID %u epoch %llu\n", p->pid, (unsigned long long)g_epoch);
    scene_role_lost();
    UmWmDisplayReset();
    g_owner = NULL;
    g_registered = g_delivered = g_revoked = false;
    g_warmed = false;
    g_consent_role = (WmConsentRole){0};
    g_pending = 0;
    g_retry_at = sched_ticks() + WM_RESTART_TICKS;
    waitq_wake(&g_events);
}

void UmWmRolePoll(bool available)
{
#ifndef NOVA_WM_ROLE_TEST
    (void)available;
#else
    UINT32 session = available ? um_session_rid() : 0;
    g_session = session && um_session_signed_in(session) ? session : 0;
#ifdef NOVA_WM_SCENE_TEST
    if (g_scene_recovery_session != g_session || ConsentActive()) g_scene_recovery_session = 0;
#endif

    UINT64 now = sched_ticks();
    bool consent = ConsentActive();
    if (g_owner) {
        if (g_revoked) return;
        bool unavailable = g_owner->session != g_session ||
                           (consent && !g_consent_role.retired_epoch && (!g_warmed || !g_registered));
        if (g_owner->exited || g_owner->kill_pending || unavailable ||
            (!g_consent_role.parked && now >= g_deadline)) {
            g_revoked = true;
            if (!unavailable) scene_role_lost();
            UmWmDisplayReset();
            waitq_wake(&g_events);
            if (!g_owner->exited && !g_owner->kill_pending) {
                kprintf("[WM ROLE] revoking PID %u (%s)\n", g_owner->pid,
                        unavailable ? "session unavailable" : "control timeout");
                UmKill(g_owner, 1);
            }
        } else if (consent) {
            if (!g_consent_role.parked) {
                WmConsentRolePark(&g_consent_role, g_epoch);
                g_registered = g_delivered = false;
                g_pending = 0;
                if (++g_epoch == 0) ++g_epoch;
                UmWmDisplayReset();
                waitq_wake(&g_events);
                kprintf("[WM ROLE] parked PID %u epoch %llu for consent\n", g_owner->pid,
                        (unsigned long long)g_consent_role.retired_epoch);
            }
        } else if (g_consent_role.parked) {
            g_consent_role.parked = false;
            g_deadline = now + WM_WATCHDOG_TICKS;
            waitq_wake(&g_events);
        } else if (g_registered && !g_pending && now >= g_ping_at) {
            queue_ping(now);
        }
        return;
    }
    if (!g_session || consent || g_launching || now < g_retry_at) return;
    g_launching = true;
    if (!UmSpawnWmRole(g_session)) UmWmRoleLaunchFinished(NULL);
#endif
}

static NovaWmReply make_reply(UINT32 size, UINT16 event, UINT64 sequence)
{
    return (NovaWmReply){
        .size = size, .version = NOVA_WM_PROTOCOL_VERSION, .event = event,
        .epoch = g_epoch, .sequence = sequence, .session = g_session,
    };
}

static bool copy_reply(UINT64 address, UINT16 event, UINT64 sequence)
{
    NovaWmReply reply = make_reply(sizeof(reply), event, sequence);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)address, &reply, sizeof(reply)));
}

#ifdef NOVA_WM_DISPLAY_TEST
static UINT64 display_acquire(UmProcess *p, UINT64 reply)
{
    /* This diagnostic grant requires a software scanout. The normal GPU
     * path keeps its ownership, including host writes still in flight. */
    if (!DisplayCanTestWmGrant()) return ST_NOT_SUPPORTED;
    if (g_display.pixels) return ST_INVALID_DEVICE_STATE;
    if (!GdiHasBackBuffer() || DisplayHeadCount() != 1 ||
        GdiScreenW() < WM_DISPLAY_LEFT + NOVA_WM_DISPLAY_SIDE ||
        GdiScreenH() < WM_DISPLAY_TOP + NOVA_WM_DISPLAY_SIDE)
        return ST_DEVICE_NOT_READY;

    UINT32 *page = kernel_alloc_pages(1);
    if (!page) return ST_NO_MEMORY;
    memset(page, 0, PAGE_SIZE);
    PADDR pa = VIRT_TO_PHYS(page);
    UINT64 address = um_map_frames_view(p, &pa, 1, 0x04 /* PAGE_READWRITE */,
                                        display_view_released, &g_display);
    if (!address) {
        kernel_free_pages(page, 1);
        return ST_NO_MEMORY;
    }
    if (++g_last_grant == 0) ++g_last_grant;
    NovaWmDisplayGrant grant = {
        .header = make_reply(sizeof(grant), NOVA_WM_EVENT_DISPLAY_GRANT, 0),
        .generation = g_display_generation, .grant = g_last_grant, .address = address,
        .bytes = PAGE_SIZE, .stride = NOVA_WM_DISPLAY_SIDE * sizeof(UINT32),
        .x = WM_DISPLAY_LEFT, .y = WM_DISPLAY_TOP,
        .width = NOVA_WM_DISPLAY_SIDE, .height = NOVA_WM_DISPLAY_SIDE,
        .scale = (UINT32)GdiMonitorScale(0),
    };
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &grant, sizeof(grant)))) {
        um_unmap_view_at(p, address, &g_display);
        kernel_free_pages(page, 1);
        return UM_STATUS_ACCESS_VIOLATION;
    }
    WmCursorHide();
    g_display.pixels = page;
    g_display.address = address;
    g_display.grant = grant.grant;
    return 0;
}

static UINT64 display_present(const NovaWmDisplayRequest *r, UINT64 reply)
{
    if (r->x < 0 || r->y < 0 || r->x >= NOVA_WM_DISPLAY_SIDE || r->y >= NOVA_WM_DISPLAY_SIDE ||
        !r->width || !r->height || r->width > NOVA_WM_DISPLAY_SIDE - (UINT32)r->x ||
        r->height > NOVA_WM_DISPLAY_SIDE - (UINT32)r->y)
        return ST_INVALID_PARAMETER;
    GdiRect damage = RECT(WM_DISPLAY_LEFT + r->x, WM_DISPLAY_TOP + r->y, r->width, r->height);
    UINT64 sequence = r->header.sequence;
    if (sequence < g_display.sequence) return ST_INVALID_DEVICE_STATE;
    if (sequence == g_display.sequence) {
        /* Retry a reply that could not be copied after submission. */
        GdiRect last = g_display.last_damage;
        if (damage.x != last.x || damage.y != last.y || damage.w != last.w || damage.h != last.h)
            return ST_INVALID_DEVICE_STATE;
    } else {
        if (!GdiHasBackBuffer() || !GdiSetBounds(&damage)) return ST_DEVICE_NOT_READY;
        const UINT32 *pixels = g_display.pixels + (UINT32)r->y * NOVA_WM_DISPLAY_SIDE + (UINT32)r->x;
        GdiBlitBGRA(damage, pixels, NOVA_WM_DISPLAY_SIDE);
        GdiPresent();
        GdiFlip();
        if (!g_display.sequence)
            kprintf("[WM DISPLAY] presented grant %llu generation %llu at %d,%d %dx%d scale %d\n",
                    (unsigned long long)g_display.grant, (unsigned long long)g_display_generation,
                    damage.x, damage.y, damage.w, damage.h, GdiMonitorScale(0));
        g_display.sequence = sequence;
        g_display.last_damage = damage;
    }
    return copy_reply(reply, NOVA_WM_EVENT_DISPLAY_ACK, sequence) ? 0 : UM_STATUS_ACCESS_VIOLATION;
}
#endif

static UINT64 display_ctl(UmProcess *p, const NovaWmDisplayRequest *r, UINT64 reply)
{
#ifndef NOVA_WM_DISPLAY_TEST
    (void)p;
    (void)r;
    (void)reply;
    return ST_NOT_SUPPORTED;
#else
    if (LogonActive() || ConsentActive()) return ST_ACCESS_DENIED;
    if (r->header.operation == NOVA_WM_DISPLAY_ACQUIRE) return display_acquire(p, reply);
    if (g_display.pixels && !DisplayCanTestWmGrant()) UmWmDisplayReset();
    if (!g_display.pixels || r->grant != g_display.grant || r->generation != g_display_generation)
        return ST_INVALID_DEVICE_STATE;
    if (r->header.operation == NOVA_WM_DISPLAY_PRESENT) return display_present(r, reply);
    UmWmDisplayReset();
    return 0;
#endif
}

_Static_assert(NOVA_WM_SURFACE_LIMIT == WM_MAX_WINDOWS, "surface list fits the WM window table");

static UINT64 surface_list(UINT64 reply)
{
    WND *order[WM_MAX_WINDOWS];
    int count = WmListPaintOrder(order);
    NovaWmSurfaceList list;
    list.count = 0;
    list.reserved = 0;
    for (int i = 0; i < count; i++) {
        if (UmGuiWmDescribeSurface(order[i], g_session, &list.surfaces[list.count]))
            list.count++;
    }
    size_t size = offsetof(NovaWmSurfaceList, surfaces) + list.count * sizeof(list.surfaces[0]);
    list.header = make_reply((UINT32)size, NOVA_WM_EVENT_SURFACE_LIST, 0);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &list, size)) ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 surface_ctl(const NovaWmCopySurfaceRequest *r, UINT64 reply, size_t bytes)
{
    if (LogonActive() || ConsentActive()) return ST_ACCESS_DENIED;
    if (r->header.operation == NOVA_WM_LIST_SURFACES) return surface_list(reply);

    DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_CALLS, 1);
    if (!bytes || bytes > NOVA_WM_SURFACE_COPY_MAX) {
        DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_FAILURES, 1);
        return ST_INVALID_PARAMETER;
    }
    if (!g_surface_copy_scratch) {
        g_surface_copy_scratch = kmalloc(NOVA_WM_SURFACE_COPY_MAX);
        if (!g_surface_copy_scratch) {
            DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_FAILURES, 1);
            return ST_NO_MEMORY;
        }
        DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_ALLOCATIONS, 1);
    }
    if (!UmGuiWmCopySurface(g_session, &r->expected, &r->slice,
                            g_surface_copy_scratch, bytes)) {
        DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_FAILURES, 1);
        return ST_INVALID_DEVICE_STATE;
    }
    DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_BYTES, bytes);
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, g_surface_copy_scratch, bytes))) {
        DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_FAILURES, 1);
        return UM_STATUS_ACCESS_VIOLATION;
    }
    DisplayStatAdd(DISPLAY_STAT_SURFACE_COPY_SUCCESSES, 1);
    return 0;
}

static size_t explorer_icon_bytes(UINT32 scale)
{
    size_t side = NOVA_WM_EXPLORER_ROW_ICON_SIDE * scale;
    return side * side * sizeof(UINT32);
}

static bool wm_peer_identity(const UmProcess *p)
{
    return g_owner == p && !g_revoked && !p->exited && !p->kill_pending && !LogonActive() &&
           p->session == g_session && p->session == um_session_rid();
}

#ifdef NOVA_WM_SCENE_TEST
static bool wm_is_owner(const UmProcess *p)
{
    return wm_peer_identity(p) && !g_consent_role.retired_epoch && !ConsentActive();
}

UINT64 UmWmGeometryRoleEpoch(UINT32 session)
{
    if (!g_owner || !wm_is_owner(g_owner) || !g_registered || session != g_session ||
        !g_scene_active || g_scene_flags == NOVA_WM_SCENE_SURFACES_ONLY)
        return 0;
    return g_epoch;
}

void UmWmGeometrySignal(void)
{
    waitq_wake(&g_events);
}

static UINT64 authority_notice(UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_TIMEOUT;
    UINT16 event = NOVA_WM_EVENT_GEOMETRY_PENDING;
    UINT64 token = WmGeometryNotice(g_session, epoch);
    if (!token) {
        event = NOVA_WM_EVENT_FOCUS_PENDING;
        token = WmFocusNotice(g_session, epoch);
    }
    if (!token) {
        event = NOVA_WM_EVENT_POSITION_PENDING;
        token = WmPositionNotice(g_session, epoch);
    }
    if (!token) {
        event = NOVA_WM_EVENT_ACTIVATION_PENDING;
        token = WmActivationNotice(g_session, epoch);
    }
    if (!token) {
        event = NOVA_WM_EVENT_VISIBILITY_PENDING;
        token = WmVisibilityNotice(g_session, epoch);
    }
    if (!token) {
        event = NOVA_WM_EVENT_MODAL_PENDING;
        token = WmModalNotice(g_session, epoch);
    }
    if (!token) {
        event = NOVA_WM_EVENT_CAPTURE_PENDING;
        token = WmCaptureNotice(g_session, epoch);
    }
    if (!token) {
        event = NOVA_WM_EVENT_CLICK_PENDING;
        token = WmClickNotice(g_session, epoch);
    }
    if (!token) {
        event = NOVA_WM_EVENT_SHOW_DESKTOP_PENDING;
        token = WmShowDesktopNotice(g_session, epoch);
    }
    if (!token) return ST_TIMEOUT;
    if (!copy_reply(reply, event, token)) return UM_STATUS_ACCESS_VIOLATION;
    WmGeometryMarkNotice(token);
    return 0;
}

static UINT64 capture_ctl(const NovaWmCaptureApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_CAPTURE_APPLY)
        return WmCaptureApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmCaptureIntent intent;
    if (!WmCaptureGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_CAPTURE_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 click_ctl(const NovaWmClickApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_CLICK_APPLY)
        return WmClickApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmClickIntent intent;
    if (!WmClickGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_CLICK_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 show_desktop_ctl(const NovaWmShowDesktopApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_SHOW_DESKTOP_APPLY)
        return WmShowDesktopApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmShowDesktopIntent intent;
    if (!WmShowDesktopGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_SHOW_DESKTOP_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 geometry_ctl(const NovaWmGeometryApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_GEOMETRY_APPLY)
        return WmGeometryApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmGeometryIntent intent;
    if (!WmGeometryGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_GEOMETRY_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 focus_ctl(const NovaWmFocusApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_FOCUS_APPLY)
        return WmFocusApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmFocusIntent intent;
    if (!WmFocusGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_FOCUS_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 position_ctl(const NovaWmPositionApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_POSITION_APPLY)
        return WmPositionApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmPositionIntent intent;
    if (!WmPositionGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_POSITION_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 activation_ctl(const NovaWmActivationApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_ACTIVATION_APPLY)
        return WmActivationApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmActivationIntent intent;
    if (!WmActivationGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_ACTIVATION_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 visibility_ctl(const NovaWmVisibilityApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_VISIBILITY_APPLY)
        return WmVisibilityApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmVisibilityIntent intent;
    if (!WmVisibilityGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_VISIBILITY_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

static UINT64 modal_ctl(const NovaWmModalApplyRequest *r, UINT64 reply)
{
    UINT64 epoch = UmWmGeometryRoleEpoch(g_session);
    if (!epoch) return ST_ACCESS_DENIED;
    UINT64 token = r->header.sequence;
    if (r->header.operation == NOVA_WM_MODAL_APPLY)
        return WmModalApplyDecision(g_session, epoch, token, &r->decision)
               ? 0 : ST_INVALID_DEVICE_STATE;

    NovaWmModalIntent intent;
    if (!WmModalGetIntent(g_session, epoch, token, &intent.state))
        return ST_INVALID_DEVICE_STATE;
    intent.header = make_reply(sizeof(intent), NOVA_WM_EVENT_MODAL_INTENT, token);
    return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &intent, sizeof(intent)))
           ? 0 : UM_STATUS_ACCESS_VIOLATION;
}

#ifndef NOVA_WM_SURFACES_ONLY
static bool scene_describe_backdrop(const NovaWmTargetMode *mode, NovaWmBackdropPaint *out)
{
    int count = GdiMonitorCount();
    _Static_assert(GDI_MAX_MONITORS <= NOVA_WM_BACKDROP_MAX_HEADS, "backdrop head capacity");
    if (count <= 0 || count > NOVA_WM_BACKDROP_MAX_HEADS) return false;
    *out = (NovaWmBackdropPaint){.count = (UINT32)count, .scale = mode->scale};
    if (!DesktopDescribeWallpaperPaint(&out->wallpaper)) return false;
    for (int i = 0; i < count; ++i) {
        GdiRect rect = GdiMonitorRect(i);
        out->heads[i] = (NovaWmSceneRect){rect.x, rect.y, rect.w, rect.h};
    }
    return NovaWmBackdropFits(out, mode);
}
#endif

static bool scene_ready(NovaWmTargetMode *mode, UINT64 *background, UINT32 *flags)
{
    if (!g_session || LogonActive() || ConsentActive() || DesktopBasicGraphics() ||
        !UmWmTargetSnapshotEligible(mode))
        return false;

    *flags = NOVA_WM_SCENE_SURFACES_ONLY;
#ifdef NOVA_WM_SURFACES_ONLY
    /* A desktop without a shell still has a canonical composition target. */
    if (UmScanoutProtecting() || !WmCanExportSurfaceFrames(g_session)) return false;
#else
    if (!WmCanExportSceneFrames(g_session)) return false;
    if ((!UmDesktopShellVisible() && !UmDesktopShellDisabled()) || !WmCanExportSurfaceFrames(g_session)) {
        NovaWmBackdropPaint layout;
        if (!scene_describe_backdrop(mode, &layout)) return false;
        *flags = NOVA_WM_SCENE_BACKDROP_REPLAY;
    }
#endif
    *background = WmBackdropGeneration();
    return *background != 0;
}

void UmWmSceneMaintain(void)
{
    NovaWmTargetMode mode;
    UINT64 background;
    UINT32 flags;
    if (g_scene_active && !scene_ready(&mode, &background, &flags))
        UmWmDisplayReset();
}

#ifdef NOVA_WM_SURFACES_ONLY
bool UmWmSceneCanPresentDesktop(void)
{
    if (!g_registered || g_revoked) return false;
    if (g_scene_blocked) {
        GdiRect ignored;
        if (WmSceneDamage(true, &ignored) == g_scene_blocked) return false;
    }
    NovaWmTargetMode mode;
    UINT64 background;
    UINT32 flags;
    return scene_ready(&mode, &background, &flags);
}
#endif

bool UmWmSceneRecovery(void)
{
    if (DesktopBasicGraphics() || !g_scene_recovery_session || g_scene_recovery_session != g_session ||
        LogonActive() || ConsentActive() || UmScanoutProtecting()) return false;

    if (!g_scene_recovery_drawn && WmDrawRecoveryScreen()) {
        kprintf("[WM SCENE] showing compositor recovery screen for session %u\n", g_session);
        g_scene_recovery_drawn = true;
    }
    return true;
}

static UINT64 scene_query(NovaWmSceneGrant *grant)
{
    if (!scene_ready(&grant->mode, &grant->background, &grant->flags)) {
        return ST_DEVICE_NOT_READY;
    }
    int w = GdiScreenW(), h = GdiScreenH();
    if (w <= 0 || h <= 0 || w > UINT16_MAX || h > UINT16_MAX) return ST_DEVICE_NOT_READY;
    GdiRect part;
    bool refresh = grant->background != g_scene_background || grant->flags != g_scene_flags;
    grant->scene = WmSceneDamage(!g_scene_active || refresh, &part);
    if (!grant->scene) return ST_TIMEOUT;
    if (grant->scene == g_scene_blocked) return ST_DEVICE_NOT_READY;
    /* VirGL's writer turn requires one confirmed full upload per accepted scene. */
    VgpuSceneOutput output;
    if (!DisplayCanPresentWmScene() && DisplaySceneRamPrimary(&output) && output.fenced)
        part = GdiVirtualRect();
    grant->header = make_reply(sizeof(*grant), NOVA_WM_EVENT_SCENE_GRANT, 0);
    grant->generation = g_scene_generation;
    grant->damage = (NovaWmTargetDamage){part.x, part.y, part.w, part.h};
    grant->primary_width = (UINT16)w;
    grant->primary_height = (UINT16)h;
    return 0;
}

static bool same_scene(const NovaWmSceneGrant *grant, UINT64 generation, UINT64 background, UINT32 scene)
{
    return grant->generation == generation && grant->background == background && grant->scene == scene;
}

static bool scene_is_partial(const NovaWmSceneGrant *grant)
{
    return (UINT64)grant->damage.width * grant->mode.scale != grant->mode.width ||
           (UINT64)grant->damage.height * grant->mode.scale != grant->mode.height;
}

#ifndef NOVA_WM_SURFACES_ONLY
static bool backdrop_lease(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *request)
{
    return (grant->flags & NOVA_WM_SCENE_BACKDROP_REPLAY) &&
           grant->generation == request->generation && grant->background == request->background;
}

static bool backdrop_loaded(const NovaWmSceneGrant *grant)
{
    return grant->generation == g_scene_backdrop.generation &&
           grant->background == g_scene_backdrop.background;
}

static UINT64 scene_read_backdrop(const NovaWmSceneGrant *grant, UINT64 reply)
{
    NovaWmBackdropPaint paint;
    if (!scene_describe_backdrop(&grant->mode, &paint)) return ST_RETRY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &paint, sizeof(paint))))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_backdrop.layout = paint;
    g_scene_backdrop.generation = grant->generation;
    g_scene_backdrop.background = grant->background;
    g_scene_backdrop.wallpaper_bytes = 0;
    g_scene_backdrop.workspace_loaded = false;
    return 0;
}

static UINT64 scene_read_wallpaper(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *request,
                                   UINT64 reply)
{
    if (!backdrop_loaded(grant) || request->offset != g_scene_backdrop.wallpaper_bytes)
        return ST_RETRY;

    void *pixels = kmalloc(request->bytes);
    if (!pixels) return ST_NO_MEMORY;
    UINT64 status = ST_RETRY;
    if (DesktopCopyWallpaperPixels(&g_scene_backdrop.layout.wallpaper, request->offset, pixels, request->bytes)) {
        status = NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, pixels, request->bytes))
                 ? 0 : UM_STATUS_ACCESS_VIOLATION;
        if (!status) g_scene_backdrop.wallpaper_bytes += request->bytes;
    }
    kfree(pixels);
    return status;
}

static size_t workspace_icon_bytes(const NovaWmWorkspacePaint *paint, unsigned index, UINT32 scale)
{
    size_t side = (size_t)WorkspaceAssetSide(paint, index) * scale;
    return side * side * sizeof(UINT32);
}

static UINT64 scene_read_workspace(const NovaWmSceneGrant *grant, UINT64 reply)
{
    if (!backdrop_loaded(grant)) return ST_RETRY;
    g_scene_backdrop.workspace_loaded = false;
    g_scene_backdrop.wanted = g_scene_backdrop.copied = 0;
    UINT32 scale = grant->mode.scale;
    FsLock();
    bool valid = DesktopDescribeWorkspacePaint(scale, &g_scene_backdrop.workspace);
    for (unsigned i = 0; valid && i < NOVA_WM_WORKSPACE_MAX_ASSETS; ++i) {
        const NovaWmIconPaint *icon = WorkspaceAsset(&g_scene_backdrop.workspace, i);
        if (!icon || icon->kind != NOVA_WM_ICON_ARGB) continue;
        size_t bytes = workspace_icon_bytes(&g_scene_backdrop.workspace, i, scale);
        valid = bytes && bytes <= sizeof(g_scene_backdrop.pixels[i]) &&
                DesktopCopyWorkspaceIcon(i, scale, g_scene_backdrop.pixels[i]);
        g_scene_backdrop.wanted |= UINT64_C(1) << i;
    }
    FsUnlock();
    if (!valid) return ST_DEVICE_NOT_READY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &g_scene_backdrop.workspace, sizeof(g_scene_backdrop.workspace))))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_backdrop.workspace_loaded = true;
    return 0;
}

static UINT64 scene_read_workspace_icon(const NovaWmSceneGrant *grant,
                                         const NovaWmSceneReadRequest *request, UINT64 reply)
{
    unsigned i = request->offset;
    UINT64 bit = UINT64_C(1) << i;
    if (!backdrop_loaded(grant) || !g_scene_backdrop.workspace_loaded ||
        !(g_scene_backdrop.wanted & bit) ||
        request->bytes != workspace_icon_bytes(&g_scene_backdrop.workspace, i, grant->mode.scale))
        return ST_RETRY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, g_scene_backdrop.pixels[i], request->bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_backdrop.copied |= bit;
    return 0;
}

static bool scene_backdrop_matches(const NovaWmSceneGrant *grant)
{
    NovaWmBackdropPaint layout;
    if (!backdrop_loaded(grant) || !g_scene_backdrop.workspace_loaded ||
        g_scene_backdrop.wallpaper_bytes != g_scene_backdrop.layout.wallpaper.image.bytes ||
        g_scene_backdrop.copied != g_scene_backdrop.wanted ||
        !scene_describe_backdrop(&grant->mode, &layout) ||
        memcmp(&layout, &g_scene_backdrop.layout, sizeof(layout)) ||
        !DesktopDescribeWorkspacePaint(layout.scale, &g_scene_backdrop.live_workspace) ||
        memcmp(&g_scene_backdrop.workspace, &g_scene_backdrop.live_workspace, sizeof(g_scene_backdrop.workspace)))
        return false;

    for (unsigned i = 0; i < NOVA_WM_WORKSPACE_MAX_ASSETS; ++i) {
        if (!(g_scene_backdrop.wanted & (UINT64_C(1) << i))) continue;
        if (!DesktopCopyWorkspaceIcon(i, layout.scale, g_scene_backdrop.scratch) ||
            memcmp(g_scene_backdrop.scratch, g_scene_backdrop.pixels[i],
                   workspace_icon_bytes(&g_scene_backdrop.workspace, i, layout.scale)))
            return false;
    }
    return true;
}

static size_t scene_start_icon_bytes(const NovaWmSceneGrant *grant)
{
    if (grant->mode.scale != 1 && grant->mode.scale != 2) return 0;
    UINT32 side = NOVA_WM_START_RESULT_ICON_SIDE * grant->mode.scale;
    return (size_t)side * side * sizeof(UINT32);
}

static bool scene_start_complete(const NovaWmSceneGrant *grant)
{
    return scene_start_icon_bytes(grant) && !scene_is_partial(grant) &&
           same_scene(grant, g_scene_start.generation, g_scene_start.background, g_scene_start.scene) &&
           g_scene_start.copied == g_scene_start.wanted;
}

static bool scene_seal_avatar(const NovaWmSceneGrant *grant, const NovaWmStartFooterPaint *footer)
{
    if (!(footer->flags & NOVA_WM_START_ACCOUNT_PICTURE)) return true;
    g_scene_avatar.scene = 0;
    if (!DesktopCopyStartAccountPicture(g_scene_avatar.pixels)) return false;
    g_scene_avatar.generation = grant->generation;
    g_scene_avatar.background = grant->background;
    g_scene_avatar.scene = grant->scene;
    g_scene_avatar.copied = 0;
    return true;
}

static UINT64 scene_read_avatar(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    if (scene_is_partial(grant) || r->offset != g_scene_avatar.copied ||
        !same_scene(grant, g_scene_avatar.generation, g_scene_avatar.background, g_scene_avatar.scene))
        return ST_RETRY;
    const UINT8 *source = (const UINT8 *)g_scene_avatar.pixels + r->offset;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, source, r->bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_avatar.copied += r->bytes;
    return 0;
}

static bool scene_avatar_matches(const NovaWmSceneGrant *grant, const NovaWmStartFooterPaint *footer)
{
    if (!(footer->flags & NOVA_WM_START_ACCOUNT_PICTURE)) return true;
    return same_scene(grant, g_scene_avatar.generation, g_scene_avatar.background, g_scene_avatar.scene) &&
           g_scene_avatar.copied == sizeof(g_scene_avatar.pixels) &&
           DesktopCopyStartAccountPicture(g_scene_avatar.scratch) &&
           !memcmp(g_scene_avatar.pixels, g_scene_avatar.scratch, sizeof(g_scene_avatar.pixels));
}

static UINT64 scene_read_start(const NovaWmSceneGrant *grant, UINT64 reply)
{
    if (scene_is_partial(grant) || !scene_start_icon_bytes(grant)) return ST_DEVICE_NOT_READY;
    /* Seal all bitmap data on the same filesystem view as the metadata.
     * Publish a new capture only after both capture and CopyToUser succeed. */
    g_scene_start.scene = 0;
    FsLock();
    bool captured = DesktopDescribeStartSearchPaint(&g_scene_start.paint) &&
                    scene_seal_avatar(grant, &g_scene_start.paint.footer);
    UINT32 wanted = 0;
    for (unsigned i = 0; captured && i < g_scene_start.paint.count; i++) {
        if (g_scene_start.paint.results[i].icon.kind != NOVA_WM_ICON_ARGB) continue;
        wanted |= 1u << i;
        captured = DesktopCopyStartResultIcon(i, grant->mode.scale, g_scene_start.pixels[i]);
    }
    FsUnlock();
    if (!captured) return ST_DEVICE_NOT_READY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &g_scene_start.paint, sizeof(g_scene_start.paint))))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_start.generation = grant->generation;
    g_scene_start.background = grant->background;
    g_scene_start.scene = grant->scene;
    g_scene_start.wanted = wanted;
    g_scene_start.copied = 0;
    return 0;
}

static UINT64 scene_read_start_icon(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    size_t bytes = scene_start_icon_bytes(grant);
    if (!bytes || r->bytes != bytes) return ST_INVALID_PARAMETER;
    UINT32 bit = 1u << r->offset;
    if (scene_is_partial(grant) || !(g_scene_start.wanted & bit) ||
        !same_scene(grant, g_scene_start.generation, g_scene_start.background, g_scene_start.scene))
        return ST_RETRY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, g_scene_start.pixels[r->offset], bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_start.copied |= bit;
    return 0;
}

static bool scene_start_matches(const NovaWmSceneGrant *grant)
{
    if (!scene_start_complete(grant)) return false;
    NovaWmStartSearchPaint current;
    FsLock();
    bool matches = DesktopDescribeStartSearchPaint(&current) &&
                   !memcmp(&g_scene_start.paint, &current, sizeof(current)) &&
                   scene_avatar_matches(grant, &g_scene_start.paint.footer);
    size_t bytes = scene_start_icon_bytes(grant);
    for (unsigned i = 0; matches && i < g_scene_start.paint.count; i++) {
        if (!(g_scene_start.wanted & (1u << i))) continue;
        matches = DesktopCopyStartResultIcon(i, grant->mode.scale, g_scene_start.scratch) &&
                  !memcmp(g_scene_start.pixels[i], g_scene_start.scratch, bytes);
    }
    FsUnlock();
    return matches;
}

static size_t scene_switcher_icon_bytes(const NovaWmSceneGrant *grant)
{
    if (grant->mode.scale != 1 && grant->mode.scale != 2) return 0;
    UINT32 side = NOVA_WM_SWITCHER_ICON_SIDE * grant->mode.scale;
    return (size_t)side * side * sizeof(UINT32);
}

static bool scene_switcher_complete(const NovaWmSceneGrant *grant)
{
    return scene_switcher_icon_bytes(grant) && !scene_is_partial(grant) &&
           same_scene(grant, g_scene_switcher.generation, g_scene_switcher.background, g_scene_switcher.scene) &&
           g_scene_switcher.copied == g_scene_switcher.wanted;
}

static UINT64 scene_read_switcher(const NovaWmSceneGrant *grant, UINT64 reply)
{
    if (scene_is_partial(grant) || !scene_switcher_icon_bytes(grant)) return ST_DEVICE_NOT_READY;
    g_scene_switcher.scene = 0;
    FsLock();
    bool captured = DesktopDescribeSwitcherScenePaint(&g_scene_switcher.paint);
    UINT64 wanted = 0;
    unsigned slot = 0;
    for (unsigned i = 0; captured && i < g_scene_switcher.paint.paint.count; i++) {
        if (g_scene_switcher.paint.icons[i].kind != NOVA_WM_ICON_ARGB) continue;
        if (slot == NOVA_WM_SWITCHER_MAX_BITMAPS) { captured = false; break; }
        wanted |= 1ull << i;
        g_scene_switcher.slots[i] = (UINT8)slot;
        captured = DesktopCopySwitcherIcon(i, grant->mode.scale, g_scene_switcher.pixels[slot]);
        slot++;
    }
    FsUnlock();
    if (!captured) return ST_DEVICE_NOT_READY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &g_scene_switcher.paint, sizeof(g_scene_switcher.paint))))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_switcher.generation = grant->generation;
    g_scene_switcher.background = grant->background;
    g_scene_switcher.scene = grant->scene;
    g_scene_switcher.wanted = wanted;
    g_scene_switcher.copied = 0;
    return 0;
}

static UINT64 scene_read_switcher_icon(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    size_t bytes = scene_switcher_icon_bytes(grant);
    if (!bytes || r->bytes != bytes || r->offset >= NOVA_WM_SWITCHER_MAX_CARDS) return ST_INVALID_PARAMETER;
    UINT64 bit = 1ull << r->offset;
    if (scene_is_partial(grant) || !(g_scene_switcher.wanted & bit) ||
        !same_scene(grant, g_scene_switcher.generation, g_scene_switcher.background, g_scene_switcher.scene))
        return ST_RETRY;
    UINT8 slot = g_scene_switcher.slots[r->offset];
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, g_scene_switcher.pixels[slot], bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_switcher.copied |= bit;
    return 0;
}

static bool scene_switcher_matches(const NovaWmSceneGrant *grant)
{
    if (!scene_switcher_complete(grant)) return false;
    NovaWmSwitcherScenePaint current;
    if (!DesktopDescribeSwitcherScenePaint(&current) ||
        memcmp(&g_scene_switcher.paint, &current, sizeof(current)))
        return false;
    size_t bytes = scene_switcher_icon_bytes(grant);
    for (unsigned i = 0; i < current.paint.count; i++) {
        if (!(g_scene_switcher.wanted & (1ull << i))) continue;
        UINT8 slot = g_scene_switcher.slots[i];
        if (!DesktopCopySwitcherIcon(i, grant->mode.scale, g_scene_switcher.scratch) ||
            memcmp(g_scene_switcher.pixels[slot], g_scene_switcher.scratch, bytes))
            return false;
    }
    return true;
}

static bool context_menu_matches(const NovaWmSceneGrant *grant)
{
    NovaWmContextMenuPaint live;
    return !scene_is_partial(grant) &&
           same_scene(grant, g_scene_context_menu.generation, g_scene_context_menu.background,
                      g_scene_context_menu.scene) &&
           DesktopDescribeContextMenuPaint(&live) && !memcmp(&g_scene_context_menu.paint, &live, sizeof(live));
}

static UINT64 scene_read_context_menu(const NovaWmSceneGrant *grant, UINT64 reply)
{
    g_scene_context_menu.scene = 0;
    if (scene_is_partial(grant) || !DesktopDescribeContextMenuPaint(&g_scene_context_menu.paint))
        return ST_DEVICE_NOT_READY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &g_scene_context_menu.paint, sizeof(g_scene_context_menu.paint))))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_context_menu.generation = grant->generation;
    g_scene_context_menu.background = grant->background;
    g_scene_context_menu.scene = grant->scene;
    return 0;
}

static bool dock_order_seals_assets(UINT32 order)
{
    return order == NOVA_WM_SCENE_DOCK_BEFORE_SWITCHER || order == NOVA_WM_SCENE_DOCK_BEFORE_CONTEXT_MENU;
}

static bool copy_paired_dock_icon(UINT32 order, unsigned i, UINT32 scale, UINT32 *pixels)
{
    return order == NOVA_WM_SCENE_DOCK_BEFORE_CONTEXT_MENU ?
           DesktopCopyDockIconBeforeContextMenu(i, scale, pixels) :
           DesktopCopyDockIconBeforeSwitcher(i, scale, pixels);
}

static bool describe_dock(NovaWmDockPaint *paint, UINT32 order)
{
    if (order == NOVA_WM_SCENE_DOCK_BEFORE_SWITCHER) return DesktopDescribeDockPaintBeforeSwitcher(paint);
    if (order == NOVA_WM_SCENE_DOCK_BEFORE_CONTEXT_MENU) return DesktopDescribeDockPaintBeforeContextMenu(paint);
    if (order == NOVA_WM_SCENE_DOCK_AFTER_START) return DesktopDescribeDockPaintAfterStart(paint);
    return DesktopDescribeDockPaint(paint);
}

static bool scene_dock_identity_matches(const NovaWmSceneGrant *grant)
{
    return !scene_is_partial(grant) &&
           same_scene(grant, g_scene_dock.generation, g_scene_dock.background, g_scene_dock.scene);
}

static bool scene_dock_matches(const NovaWmSceneGrant *grant)
{
    NovaWmDockPaint current;
    return scene_dock_identity_matches(grant) && describe_dock(&current, g_scene_dock.order) &&
           !memcmp(&g_scene_dock.paint, &current, sizeof(current));
}

static size_t scene_dock_icon_bytes(const NovaWmSceneGrant *grant)
{
    if (grant->mode.scale != 1 && grant->mode.scale != 2) return 0;
    UINT32 side = NOVA_WM_DOCK_ICON_SIDE * grant->mode.scale;
    return (size_t)side * side * sizeof(UINT32);
}

static bool scene_paired_dock_assets_match(const NovaWmSceneGrant *grant)
{
    size_t bytes = scene_dock_icon_bytes(grant);
    if (!bytes) return false;
    for (unsigned i = 0; i < g_scene_dock.paint.count; i++) {
        if (!(g_scene_dock.wanted & (1u << i))) continue;
        if (!copy_paired_dock_icon(g_scene_dock.order, i, grant->mode.scale, g_scene_switcher.scratch) ||
            memcmp(g_scene_paired_dock_pixels[i], g_scene_switcher.scratch, bytes))
            return false;
    }
    return true;
}

static bool scene_home_matches(const NovaWmSceneGrant *grant);

static UINT64 scene_read_dock(const NovaWmSceneGrant *grant, UINT32 order, UINT64 reply)
{
    bool paired = dock_order_seals_assets(order);
    if ((order == NOVA_WM_SCENE_DOCK_BEFORE_SWITCHER && !scene_switcher_complete(grant)) ||
        (order == NOVA_WM_SCENE_DOCK_BEFORE_CONTEXT_MENU && !context_menu_matches(grant)) ||
        (order == NOVA_WM_SCENE_DOCK_AFTER_START && !scene_start_complete(grant) && !scene_home_matches(grant)))
        return ST_RETRY;
    if (scene_is_partial(grant) || !scene_dock_icon_bytes(grant)) return ST_DEVICE_NOT_READY;

    NovaWmDockPaint paint;
    g_scene_dock.scene = 0;
    if (paired) FsLock();
    bool captured = describe_dock(&paint, order);
    UINT32 wanted = 0;
    for (unsigned i = 0; captured && i < paint.count; i++) {
        if (paint.items[i].icon.kind != NOVA_WM_ICON_ARGB) continue;
        wanted |= 1u << i;
        if (paired)
            captured = copy_paired_dock_icon(order, i, grant->mode.scale, g_scene_paired_dock_pixels[i]);
    }
    if (paired) FsUnlock();
    if (!captured) return ST_DEVICE_NOT_READY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &paint, sizeof(paint))))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_dock.paint = paint;
    g_scene_dock.generation = grant->generation;
    g_scene_dock.background = grant->background;
    g_scene_dock.scene = grant->scene;
    g_scene_dock.wanted = wanted;
    g_scene_dock.copied = 0;
    g_scene_dock.order = order;
    return 0;
}

static UINT64 scene_copy_dock_icon(const NovaWmSceneReadRequest *r, const UINT32 *pixels, UINT64 reply)
{
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, pixels, r->bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_dock.copied |= 1u << r->offset;
    return 0;
}

static UINT64 scene_read_dock_icon(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    size_t bytes = scene_dock_icon_bytes(grant);
    if (!bytes || r->bytes != bytes) return ST_INVALID_PARAMETER;
    if (!(g_scene_dock.wanted & (1u << r->offset)) || !scene_dock_identity_matches(grant))
        return ST_RETRY;
    if (dock_order_seals_assets(g_scene_dock.order))
        return scene_copy_dock_icon(r, g_scene_paired_dock_pixels[r->offset], reply);
    if (!scene_dock_matches(grant)) return ST_RETRY;

    UINT32 *pixels = kmalloc(bytes);
    if (!pixels) return ST_NO_MEMORY;
    bool captured = g_scene_dock.order == NOVA_WM_SCENE_DOCK_AFTER_START
                  ? DesktopCopyDockIconAfterStart((unsigned)r->offset, grant->mode.scale, pixels)
                  : DesktopCopyDockIcon((unsigned)r->offset, grant->mode.scale, pixels);
    UINT64 status = captured ? scene_copy_dock_icon(r, pixels, reply) : ST_RETRY;
    kfree(pixels);
    return status;
}

static size_t home_icon_bytes(const NovaWmStartHomeItem *item, unsigned scale)
{
    size_t side = StartHomeIconSide(item->section) * scale;
    return side * side * sizeof(UINT32);
}

static UINT64 scene_read_home(const NovaWmSceneGrant *grant, UINT64 reply)
{
    if (scene_is_partial(grant)) return ST_DEVICE_NOT_READY;
    g_scene_home.scene = 0;
    UINT64 status = ST_DEVICE_NOT_READY;
    FsLock();
    bool valid = DesktopDescribeStartHomePaint(&g_scene_home.paint) &&
                 scene_seal_avatar(grant, &g_scene_home.paint.footer);
    unsigned slots = 0;
    UINT32 wanted = 0;
    for (unsigned i = 0; valid && i < g_scene_home.paint.count; ++i) {
        if (g_scene_home.paint.items[i].icon.kind != NOVA_WM_ICON_ARGB) continue;
        if (slots >= NOVA_WM_START_HOME_MAX_ARGB ||
            !DesktopCopyStartHomeIcon(i, grant->mode.scale, g_scene_home.pixels[slots])) {
            valid = false;
            break;
        }
        g_scene_home.slot[i] = (UINT8)slots++;
        wanted |= 1u << i;
    }
    if (valid) {
        if (NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &g_scene_home.paint, sizeof(g_scene_home.paint)))) {
            g_scene_home.generation = grant->generation;
            g_scene_home.background = grant->background;
            g_scene_home.scene = grant->scene;
            g_scene_home.wanted = wanted;
            g_scene_home.copied = 0;
            status = 0;
        } else {
            status = UM_STATUS_ACCESS_VIOLATION;
        }
    }
    FsUnlock();
    return status;
}

static UINT64 scene_read_home_icon(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    unsigned i = (unsigned)r->offset;
    UINT32 bit = 1u << i;
    if (!same_scene(grant, g_scene_home.generation, g_scene_home.background, g_scene_home.scene) ||
        !(g_scene_home.wanted & bit))
        return ST_RETRY;
    size_t bytes = home_icon_bytes(&g_scene_home.paint.items[i], grant->mode.scale);
    if (!bytes || bytes != r->bytes) return ST_INVALID_PARAMETER;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, g_scene_home.pixels[g_scene_home.slot[i]], bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_home.copied |= bit;
    return 0;
}

static bool scene_home_matches(const NovaWmSceneGrant *grant)
{
    if (scene_is_partial(grant) || g_scene_home.copied != g_scene_home.wanted ||
        !same_scene(grant, g_scene_home.generation, g_scene_home.background, g_scene_home.scene))
        return false;

    FsLock();
    bool valid = DesktopDescribeStartHomePaint(&g_scene_home.live) &&
                 !memcmp(&g_scene_home.paint, &g_scene_home.live, sizeof(g_scene_home.paint)) &&
                 scene_avatar_matches(grant, &g_scene_home.paint.footer);
    for (unsigned i = 0; valid && i < g_scene_home.paint.count; ++i) {
        if (!(g_scene_home.wanted & (1u << i))) continue;
        valid = DesktopCopyStartHomeIcon(i, grant->mode.scale, g_scene_home.scratch) &&
                !memcmp(g_scene_home.scratch, g_scene_home.pixels[g_scene_home.slot[i]],
                        home_icon_bytes(&g_scene_home.paint.items[i], grant->mode.scale));
    }
    FsUnlock();
    return valid;
}

static bool scene_overlays_match(const NovaWmSceneGrant *grant, UINT32 flags)
{
    bool home = (flags & NOVA_WM_SCENE_PRESENT_START_HOME) != 0;
    if (home && !scene_home_matches(grant)) return false;
    if (flags & (NOVA_WM_SCENE_PRESENT_SWITCHER | NOVA_WM_SCENE_PRESENT_CONTEXT_MENU)) {
        bool menu = (flags & NOVA_WM_SCENE_PRESENT_CONTEXT_MENU) != 0;
        UINT32 order = menu ? NOVA_WM_SCENE_DOCK_BEFORE_CONTEXT_MENU : NOVA_WM_SCENE_DOCK_BEFORE_SWITCHER;
        FsLock();
        bool matches = g_scene_dock.order == order && g_scene_dock.copied == g_scene_dock.wanted &&
                       scene_dock_matches(grant) &&
                       (menu ? context_menu_matches(grant) : scene_switcher_matches(grant)) &&
                       scene_paired_dock_assets_match(grant);
        FsUnlock();
        return matches;
    }
    bool start = (flags & NOVA_WM_SCENE_PRESENT_START_SEARCH) != 0;
    if (start && !scene_start_matches(grant)) return false;
    if (flags & NOVA_WM_SCENE_PRESENT_DOCK)
        return g_scene_dock.order == ((home || start) ? NOVA_WM_SCENE_DOCK_AFTER_START : 0) &&
               g_scene_dock.copied == g_scene_dock.wanted && scene_dock_matches(grant);
    return true;
}
#endif

static bool capture_drive_preview(const NovaWmSceneGrant *grant, const WND *w, SceneExplorer *explorer)
{
    if (!(explorer->paint.flags & NOVA_WM_EXPLORER_PREVIEW_DRIVE)) return true;
    if (!ExplorerDescribeDrivePreview(w, grant->scene, grant->mode.scale, &explorer->preview))
        return false;
    size_t bytes = ExplorerDrivePreviewAssetBytes(&explorer->preview);
    if (!bytes) return true;
    if (bytes > sizeof(g_scene_explorer_scratch)) return false;
    explorer->preview_pixels = kmalloc(bytes);
    return explorer->preview_pixels &&
           ExplorerCopyDrivePreviewIcon(w, &explorer->preview, (UINT32 *)explorer->preview_pixels, bytes);
}

static bool drive_preview_matches(const NovaWmSceneGrant *grant, const WND *w, SceneExplorer *explorer)
{
    if (!(explorer->paint.flags & NOVA_WM_EXPLORER_PREVIEW_DRIVE)) return true;
    NovaWmExplorerDrivePreview live;
    size_t bytes = ExplorerDrivePreviewAssetBytes(&explorer->preview);
    if (!explorer->preview_sent || explorer->preview_copied != bytes ||
        !ExplorerDescribeDrivePreview(w, grant->scene, grant->mode.scale, &live) ||
        memcmp(&explorer->preview, &live, sizeof(live)))
        return false;
    return !bytes ||
           (ExplorerCopyDrivePreviewIcon(w, &explorer->preview, g_scene_explorer_scratch, bytes) &&
            !memcmp(explorer->preview_pixels, g_scene_explorer_scratch, bytes));
}

static bool capture_item_preview(const NovaWmSceneGrant *grant, const WND *w, SceneExplorer *explorer)
{
    if (!(explorer->paint.flags & NOVA_WM_EXPLORER_PREVIEW_ITEM)) return true;
    if (!ExplorerDescribeItemPreview(w, grant->scene, grant->mode.scale, &explorer->item))
        return false;
    size_t bytes = ExplorerItemPreviewAssetBytes(&explorer->item);
    if (!bytes) return true;
    explorer->item_pixels = kmalloc(bytes);
    return explorer->item_pixels &&
           ExplorerCopyItemPreviewAsset(w, &explorer->item, explorer->item_pixels, bytes);
}

static bool item_preview_matches(const NovaWmSceneGrant *grant, const WND *w, SceneExplorer *explorer)
{
    if (!(explorer->paint.flags & NOVA_WM_EXPLORER_PREVIEW_ITEM)) return true;
    NovaWmExplorerItemPreview live;
    size_t bytes = ExplorerItemPreviewAssetBytes(&explorer->item);
    if (!explorer->item_sent || explorer->item_copied != bytes ||
        !ExplorerDescribeItemPreview(w, grant->scene, grant->mode.scale, &live) ||
        memcmp(&explorer->item, &live, sizeof(live)))
        return false;
    return !bytes || ExplorerItemPreviewAssetMatches(w, &explorer->item, explorer->item_pixels, bytes);
}

static bool scene_asset_window_valid(UINT64 offset)
{
    UINT64 window = offset >> 32;
    return window && window <= INT32_MAX;
}

static bool explorer_scene_matches(const SceneExplorer *explorer, const NovaWmSceneGrant *grant)
{
    return explorer && same_scene(grant, explorer->generation, explorer->background, explorer->scene);
}

static SceneExplorer *scene_find_explorer(const NovaWmSceneGrant *grant, UINT32 window)
{
    for (unsigned i = 0; i < WM_MAX_WINDOWS; i++) {
        SceneExplorer *explorer = g_scene_explorers[i];
        if (explorer_scene_matches(explorer, grant) && explorer->window == window) return explorer;
    }
    return NULL;
}

static SceneExplorer **scene_explorer_slot(const NovaWmSceneGrant *grant, UINT32 window)
{
    SceneExplorer **available = NULL;
    for (unsigned i = 0; i < WM_MAX_WINDOWS; i++) {
        SceneExplorer **slot = &g_scene_explorers[i];
        if (!explorer_scene_matches(*slot, grant)) {
            scene_free_explorer(slot);
            if (!available) available = slot;
        } else if ((*slot)->window == window) {
            scene_free_explorer(slot);
            available = slot;
        }
    }
    return available;
}

static bool capture_explorer_rows(const WND *w, UINT32 scale, SceneExplorer *explorer)
{
    unsigned count = 0;
    for (unsigned i = 0; i < explorer->paint.row_count; i++) {
        if (explorer->paint.rows[i].icon.kind != NOVA_WM_ICON_ARGB) continue;
        if (count == NOVA_WM_EXPLORER_MAX_ARGB) return false;
        explorer->slots[i] = (UINT8)count++;
    }
    if (!count) return true;

    size_t bytes = explorer_icon_bytes(scale);
    explorer->row_pixels = kmalloc(count * bytes);
    if (!explorer->row_pixels) return false;
    for (unsigned i = 0; i < explorer->paint.row_count; i++) {
        if (explorer->paint.rows[i].icon.kind == NOVA_WM_ICON_ARGB &&
            !ExplorerCopyRowIcon(w, scale, i, (UINT32 *)(explorer->row_pixels + explorer->slots[i] * bytes)))
            return false;
    }
    explorer->remaining = count;
    return true;
}

static UINT64 scene_read_explorer(const NovaWmSceneGrant *grant, UINT32 id, UINT64 reply)
{
    const WND *w = WmWindowById((int)id);
    if (!ExplorerIsWindow(w) || !w->visible || w->minimized || w->away || w->session != g_session)
        return ST_INVALID_DEVICE_STATE;

    SceneExplorer **slot = scene_explorer_slot(grant, id);
    if (!slot) return ST_DEVICE_NOT_READY;
    SceneExplorer *explorer = kzalloc(sizeof(*explorer));
    if (!explorer) return ST_NO_MEMORY;
    *slot = explorer;

    UINT32 scale = grant->mode.scale;
    FsLock();
    bkl_acquire();
    bool valid = ExplorerDescribePaint(w, grant->scene, scale, &explorer->paint) &&
                 capture_drive_preview(grant, w, explorer) && capture_item_preview(grant, w, explorer) &&
                 capture_explorer_rows(w, scale, explorer);
    bkl_release();
    FsUnlock();
    if (!valid) {
        scene_free_explorer(slot);
        return ST_DEVICE_NOT_READY;
    }
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &explorer->paint, sizeof(explorer->paint)))) {
        scene_free_explorer(slot);
        return UM_STATUS_ACCESS_VIOLATION;
    }
    explorer->window = id;
    explorer->generation = grant->generation;
    explorer->background = grant->background;
    explorer->scene = grant->scene;
    return 0;
}

static UINT64 scene_read_explorer_icon(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    SceneExplorer *explorer = scene_find_explorer(grant, (UINT32)(r->offset >> 32));
    unsigned i = (UINT32)r->offset;
    size_t bytes = explorer_icon_bytes(grant->mode.scale);
    if (!explorer || i >= explorer->paint.row_count ||
        explorer->paint.rows[i].icon.kind != NOVA_WM_ICON_ARGB || r->bytes != bytes)
        return ST_INVALID_DEVICE_STATE;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, explorer->row_pixels + explorer->slots[i] * bytes, bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    if (!explorer->copied[i]) {
        explorer->copied[i] = true;
        --explorer->remaining;
    }
    return 0;
}

static UINT64 scene_read_explorer_drive(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    SceneExplorer *explorer = scene_find_explorer(grant, (UINT32)(r->offset >> 32));
    UINT32 offset = (UINT32)r->offset;
    if (!explorer || !(explorer->paint.flags & NOVA_WM_EXPLORER_PREVIEW_DRIVE))
        return ST_RETRY;

    if (r->header.operation == NOVA_WM_SCENE_EXPLORER_DRIVE) {
        if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &explorer->preview, sizeof(explorer->preview))))
            return UM_STATUS_ACCESS_VIOLATION;
        explorer->preview_sent = true;
        explorer->preview_copied = 0;
        return 0;
    }

    size_t bytes = ExplorerDrivePreviewAssetBytes(&explorer->preview);
    if (!explorer->preview_sent || offset != explorer->preview_copied ||
        offset >= bytes || r->bytes > bytes - offset)
        return ST_RETRY;
    const UINT8 *pixels = explorer->preview_pixels + offset;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, pixels, r->bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    explorer->preview_copied += r->bytes;
    return 0;
}

static UINT64 scene_read_explorer_item(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    SceneExplorer *explorer = scene_find_explorer(grant, (UINT32)(r->offset >> 32));
    UINT32 offset = (UINT32)r->offset;
    if (!explorer || !(explorer->paint.flags & NOVA_WM_EXPLORER_PREVIEW_ITEM))
        return ST_RETRY;

    if (r->header.operation == NOVA_WM_SCENE_EXPLORER_ITEM) {
        if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &explorer->item, sizeof(explorer->item))))
            return UM_STATUS_ACCESS_VIOLATION;
        explorer->item_sent = true;
        explorer->item_copied = 0;
        return 0;
    }

    size_t bytes = ExplorerItemPreviewAssetBytes(&explorer->item);
    if (!explorer->item_sent || !explorer->item_pixels ||
        offset != explorer->item_copied || offset >= bytes || r->bytes > bytes - offset)
        return ST_RETRY;
    const UINT8 *pixels = (const UINT8 *)explorer->item_pixels + offset;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, pixels, r->bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    explorer->item_copied += r->bytes;
    return 0;
}

static unsigned scene_native_windows(WND *views[WM_MAX_WINDOWS], WND **welcome, WND **store)
{
    int count = WmListPaintOrder(views);
    unsigned view_count = 0;
    *welcome = *store = NULL;
    for (int i = 0; i < count; ++i) {
        WND *w = views[i];
        if (ExplorerIsWindow(w) || PhotosIsWindow(w)) views[view_count++] = w;
        if (WelcomeIsWindow(w)) *welcome = w;
        if (StoreIsWindow(w)) *store = w;
    }
    return view_count;
}

static bool photos_scene_matches(const ScenePhotos *photos, const NovaWmSceneGrant *grant)
{
    return photos && same_scene(grant, photos->generation, photos->background, photos->scene);
}

static ScenePhotos *scene_find_photos(const NovaWmSceneGrant *grant, UINT32 window)
{
    for (unsigned i = 0; i < WM_MAX_WINDOWS; i++) {
        ScenePhotos *photos = g_scene_photos[i];
        if (photos_scene_matches(photos, grant) && photos->window == window) return photos;
    }
    return NULL;
}

static ScenePhotos **scene_photos_slot(const NovaWmSceneGrant *grant, UINT32 window, size_t *budget)
{
    ScenePhotos **available = NULL;
    /* Charge only other captures in this frame; retries replace their old copy. */
    *budget = NOVA_WM_PHOTOS_MAX_SOURCE_BYTES;
    for (unsigned i = 0; i < WM_MAX_WINDOWS; i++) {
        ScenePhotos **slot = &g_scene_photos[i];
        if (!photos_scene_matches(*slot, grant)) {
            scene_free_photos(slot);
            if (!available) available = slot;
        } else if ((*slot)->window == window) {
            scene_free_photos(slot);
            available = slot;
        } else {
            *budget -= (*slot)->bytes;
        }
    }
    return available;
}

static UINT64 scene_read_photos(const NovaWmSceneGrant *grant, UINT32 id, UINT64 reply)
{
    const WND *w = WmWindowById((int)id);
    if (!PhotosIsWindow(w) || !w->visible || w->minimized || w->away || w->session != g_session)
        return ST_INVALID_DEVICE_STATE;

    size_t budget;
    ScenePhotos **slot = scene_photos_slot(grant, id, &budget);
    if (!slot) return ST_DEVICE_NOT_READY;
    ScenePhotos *photos = kzalloc(sizeof(*photos));
    if (!photos) return ST_NO_MEMORY;
    *slot = photos;
    FsLock();
    bkl_acquire();
    bool valid = PhotosDescribePaint(w, grant->scene, grant->mode.scale, &photos->paint);
    size_t total = 0;
    for (unsigned i = 0; valid && i < NOVA_WM_PHOTOS_MAX_TILES; ++i) {
        size_t bytes = PhotosAssetBytes(&photos->paint, i);
        if (bytes > budget - total) {
            valid = false;
            break;
        }
        photos->asset[i].offset = (UINT32)total;
        photos->asset[i].bytes = (UINT32)bytes;
            total += bytes;
    }
    photos->bytes = total;
    if (valid && total) {
        photos->pixels = kmalloc(total);
        valid = photos->pixels != NULL;
    }
    for (unsigned i = 0; valid && i < NOVA_WM_PHOTOS_MAX_TILES; ++i) {
        size_t bytes = photos->asset[i].bytes;
        if (!bytes) continue;
        UINT32 *pixels = (UINT32 *)(photos->pixels + photos->asset[i].offset);
        valid = PhotosCopyAsset(w, &photos->paint, i, pixels, bytes);
    }
    bkl_release();
    FsUnlock();
    if (!valid) {
        scene_free_photos(slot);
        return ST_DEVICE_NOT_READY;
    }
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &photos->paint, sizeof(photos->paint)))) {
        scene_free_photos(slot);
        return UM_STATUS_ACCESS_VIOLATION;
    }
    photos->window = id;
    photos->generation = grant->generation;
    photos->background = grant->background;
    photos->scene = grant->scene;
    return 0;
}

static UINT64 scene_read_photos_pixels(const NovaWmSceneGrant *grant, const NovaWmSceneReadRequest *r, UINT64 reply)
{
    ScenePhotos *photos = scene_find_photos(grant, (UINT32)(r->offset >> 32));
    if (!photos) return ST_RETRY;

    unsigned i = NovaWmPhotosAssetSlot(r->offset);
    UINT32 offset = NovaWmPhotosAssetByteOffset(r->offset);
    UINT32 bytes = photos->asset[i].bytes;
    if (offset != photos->asset[i].copied || offset >= bytes || r->bytes > bytes - offset)
        return ST_RETRY;

    const UINT8 *pixels = photos->pixels + photos->asset[i].offset + offset;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, pixels, r->bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    photos->asset[i].copied += r->bytes;
    return 0;
}

static bool scene_photos_matches(const NovaWmSceneGrant *grant, const WND *w)
{
    const ScenePhotos *photos = scene_find_photos(grant, (UINT32)w->id);
    if (!photos ||
        !PhotosDescribePaint(w, grant->scene, grant->mode.scale, &g_scene_photos_live) ||
        memcmp(&photos->paint, &g_scene_photos_live, sizeof(photos->paint)))
        return false;

    for (unsigned i = 0; i < NOVA_WM_PHOTOS_MAX_TILES; ++i) {
        UINT32 bytes = photos->asset[i].bytes;
        if (!bytes) continue;
        const UINT32 *pixels = (const UINT32 *)(photos->pixels + photos->asset[i].offset);
        if (photos->asset[i].copied != bytes ||
            !PhotosAssetMatches(w, &photos->paint, i, pixels, bytes))
            return false;
    }
    return true;
}

static UINT64 scene_read_welcome(const NovaWmSceneGrant *grant, UINT32 id, UINT64 reply)
{
    const WND *w = WmWindowById((int)id);
    if (!WelcomeIsWindow(w) || !w->visible || w->minimized || w->away || w->session != g_session ||
        scene_is_partial(grant)) return ST_INVALID_DEVICE_STATE;

    g_scene_welcome.scene = 0;
    size_t bytes;
    bkl_acquire();
    bool captured = WelcomeDescribePaint(w, grant->scene, grant->mode.scale, g_scene_welcome.paint,
                                         sizeof(g_scene_welcome.paint), &bytes);
    bkl_release();
    if (!captured) return ST_DEVICE_NOT_READY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, g_scene_welcome.paint, bytes)))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_welcome.bytes = bytes;
    g_scene_welcome.window = id;
    g_scene_welcome.generation = grant->generation;
    g_scene_welcome.background = grant->background;
    g_scene_welcome.scene = grant->scene;
    return 0;
}

static bool scene_welcome_matches(const NovaWmSceneGrant *grant, const WND *w)
{
    size_t bytes;
    return !scene_is_partial(grant) && g_scene_welcome.window == (UINT32)w->id &&
           same_scene(grant, g_scene_welcome.generation, g_scene_welcome.background, g_scene_welcome.scene) &&
           WelcomeDescribePaint(w, grant->scene, grant->mode.scale, g_scene_welcome.live,
                                sizeof(g_scene_welcome.live), &bytes) &&
           bytes == g_scene_welcome.bytes && !memcmp(g_scene_welcome.paint, g_scene_welcome.live, bytes);
}

static UINT64 scene_read_simple_native(UINT32 operation, UINT32 id, UINT64 reply)
{
    const WND *w = WmWindowById((int)id);
    if (!w || !w->visible || w->minimized || w->away || w->session != g_session)
        return ST_INVALID_DEVICE_STATE;
    if (operation == NOVA_WM_SCENE_NETWORK_PROMPT) {
        NovaWmNetworkPromptPaint prompt;
        if (!NetworkPromptDescribe(w, &prompt)) return ST_INVALID_DEVICE_STATE;
        return NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &prompt, sizeof(prompt)))
               ? 0 : UM_STATUS_ACCESS_VIOLATION;
    }

    if (!PlaceholderIsWindow(w)) return ST_INVALID_DEVICE_STATE;
    UINT32 scale = GdiScale();
    if (scale != 1 && scale != 2) return ST_DEVICE_NOT_READY;
    NovaWmPlaceholderPaint *paint = kzalloc(sizeof(*paint));
    if (!paint) return ST_NO_MEMORY;
    FsLock();
    bkl_acquire();
    AppDescribeIcon((AppId)w->app, NOVA_WM_PLACEHOLDER_ICON_SIDE, (int)scale, &paint->icon, paint->pixels);
    bkl_release();
    FsUnlock();
    UINT64 status = NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, paint, sizeof(*paint)))
                    ? 0 : UM_STATUS_ACCESS_VIOLATION;
    kfree(paint);
    return status;
}

static UINT64 scene_read_store(const NovaWmSceneGrant *grant, UINT32 id, UINT64 reply)
{
    const WND *w = WmWindowById((int)id);
    if (!StoreIsWindow(w) || !w->visible || w->minimized || w->away || w->session != g_session ||
        scene_is_partial(grant))
        return ST_INVALID_DEVICE_STATE;

    g_scene_store.scene = 0;
    FsLock();
    bkl_acquire();
    bool captured = StoreDescribeScenePaint(w, grant->scene, grant->mode.scale,
                                            &g_scene_store.paint, &g_scene_store.update);
    bkl_release();
    FsUnlock();
    if (!captured) return ST_DEVICE_NOT_READY;
    if (!NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &g_scene_store.paint, sizeof(g_scene_store.paint))))
        return UM_STATUS_ACCESS_VIOLATION;
    g_scene_store.window = id;
    g_scene_store.generation = grant->generation;
    g_scene_store.background = grant->background;
    g_scene_store.scene = grant->scene;
    return 0;
}

static bool scene_store_matches(const NovaWmSceneGrant *grant, const WND *w)
{
    return !scene_is_partial(grant) && g_scene_store.window == (UINT32)w->id &&
           same_scene(grant, g_scene_store.generation, g_scene_store.background, g_scene_store.scene) &&
           StoreDescribeScenePaint(w, grant->scene, grant->mode.scale, &g_scene_store.live, &g_scene_store.update) &&
           !memcmp(&g_scene_store.paint, &g_scene_store.live, sizeof(g_scene_store.paint));
}

static bool scene_explorer_matches(const NovaWmSceneGrant *grant, const WND *w)
{
    UINT32 scale = grant->mode.scale;
    SceneExplorer *explorer = scene_find_explorer(grant, (UINT32)w->id);
    if (!explorer || explorer->remaining ||
        !ExplorerDescribePaint(w, grant->scene, scale, &g_scene_explorer_live) ||
        !ExplorerPaintMatches(&explorer->paint, &g_scene_explorer_live) ||
        !drive_preview_matches(grant, w, explorer) || !item_preview_matches(grant, w, explorer))
        return false;

    size_t bytes = explorer_icon_bytes(scale);
    for (unsigned i = 0; i < explorer->paint.row_count; ++i) {
        if (explorer->paint.rows[i].icon.kind != NOVA_WM_ICON_ARGB) continue;
        if (!ExplorerCopyRowIcon(w, scale, i, g_scene_explorer_scratch) ||
            memcmp(g_scene_explorer_scratch, explorer->row_pixels + explorer->slots[i] * bytes, bytes))
            return false;
    }
    return true;
}

static bool scene_frame_matches(const NovaWmSceneGrant *grant, const NovaWmScenePresentRequest *r)
{
    return same_scene(grant, r->generation, r->background, r->scene) &&
           !memcmp(&grant->damage, &r->damage, sizeof(r->damage)) &&
           r->header.sequence > g_scene_sequence;
}

static bool scene_native_matches(const NovaWmSceneGrant *grant, WND *const *views, unsigned view_count,
                                 WND *welcome, WND *store)
{
    if (!view_count && !welcome && !store) return true;
    bkl_acquire();
    bool match = true;
    for (unsigned i = 0; match && i < view_count; i++) {
        WND *view = views[i];
        match = ExplorerIsWindow(view) ? scene_explorer_matches(grant, view) : scene_photos_matches(grant, view);
    }
    match = match && (!welcome || scene_welcome_matches(grant, welcome)) &&
                 (!store || scene_store_matches(grant, store));
    bkl_release();
    return match;
}

static UINT64 scene_present(UmProcess *p, const NovaWmScenePresentRequest *r, UINT64 reply)
{
    NovaWmSceneGrant grant, live;
    VgpuSceneOutput output;
    DesktopLockAlone();
    bool allowed = wm_is_owner(p) && g_registered && r->header.epoch == g_epoch;
    bool ram_output = !DisplayCanPresentWmScene();
    bool current = allowed && !scene_query(&grant) && scene_frame_matches(&grant, r) &&
                   (!ram_output || DisplaySceneRamPrimary(&output));
    bool complete = current && ((grant.flags == NOVA_WM_SCENE_SURFACES_ONLY || scene_is_partial(&grant))
#ifdef NOVA_WM_SURFACES_ONLY
                                ? !r->flags : false);
#else
                                ? !r->flags : DesktopSceneOverlayComplete(r->flags));
#endif
    bool fenced = current && ram_output && output.fenced;
    DesktopUnlockAlone();
    if (!allowed) return ST_ACCESS_DENIED;
    if (!current) return ST_RETRY;
    if (!complete) return ST_NOT_SUPPORTED;

    UmWmTargetFrame frame = {0};
    NTSTATUS copied = UmWmTargetStage(&grant.mode, &r->damage, r->address, r->bytes, &frame);
    if (!NT_SUCCESS(copied)) {
        DesktopLockAlone();
        DesktopUnlockAlone();
        return copied;
    }

    DesktopLockAlone();
    UINT64 status = ST_RETRY;
    if (!wm_is_owner(p) || !g_registered || r->header.epoch != g_epoch)
        status = ST_ACCESS_DENIED;
    else if (!scene_query(&live) && live.flags == grant.flags &&
             (!fenced || UmScanoutGlSceneCanStage()) &&
             scene_frame_matches(&live, r) &&
#ifdef NOVA_WM_SURFACES_ONLY
             !r->flags) {
#else
             scene_overlays_match(&live, r->flags)) {
#endif
        WND *views[WM_MAX_WINDOWS], *welcome, *store;
        unsigned view_count = scene_native_windows(views, &welcome, &store);
        bool backdrop = live.flags == NOVA_WM_SCENE_BACKDROP_REPLAY &&
                        (!g_scene_active || live.background != g_scene_background || live.flags != g_scene_flags);
        bool fs_locked = view_count || store || backdrop;
        if (fs_locked) FsLock();
        WmScenePresentation presented = WM_SCENE_RETRY;
        bool native_matches = scene_native_matches(&live, views, view_count, welcome, store);
#ifndef NOVA_WM_SURFACES_ONLY
        if (backdrop && !scene_backdrop_matches(&live)) {
            status = ST_REVISION_MISMATCH;
        } else
#endif
        if (native_matches && UmWmTargetApply(&frame)) {
            presented = WmPresentScene(grant.scene, scene_is_partial(&live),
                                       ram_output ? &output : NULL);
        }
        if (presented == WM_SCENE_STAGED) {
            UINT64 job = UmScanoutGlSceneSeal();
            if (fs_locked) FsUnlock();
            fs_locked = false;
            DesktopUnlockAlone();
            if (job) UmScanoutGlSceneWait(job);
            DesktopLockAlone();
            presented = WM_SCENE_DISPLAY_FAILED;
            if (UmScanoutGlSceneFinish(job)) {
                presented = WM_SCENE_RETRY;
                if (!wm_is_owner(p) || !g_registered || r->header.epoch != g_epoch) {
                    status = ST_ACCESS_DENIED;
                } else {
                    NovaWmSceneGrant verified;
                    if (!scene_query(&verified) && verified.flags == live.flags &&
                        !memcmp(&verified.mode, &live.mode, sizeof(live.mode)) &&
                        scene_frame_matches(&verified, r) &&
#ifdef NOVA_WM_SURFACES_ONLY
                        !r->flags) {
#else
                        scene_overlays_match(&verified, r->flags)) {
#endif
                        view_count = scene_native_windows(views, &welcome, &store);
                        fs_locked = view_count || store || backdrop;
                        if (fs_locked) FsLock();
                        if (scene_native_matches(&verified, views, view_count, welcome, store) &&
#ifdef NOVA_WM_SURFACES_ONLY
                            true) {
#else
                            (!backdrop || scene_backdrop_matches(&verified))) {
#endif
                            WmSceneCommit(grant.scene);
                            presented = WM_SCENE_PRESENTED;
                        }
                    }
                }
                if (presented != WM_SCENE_PRESENTED) WmInvalidateBackground();
            }
        }
        if (presented == WM_SCENE_DISPLAY_FAILED) {
#ifdef NOVA_WM_GL_RUNTIME
            if (fenced) UmScanoutGlSceneRevoke();
#endif
            UmWmDisplayReset();
            WmInvalidateBackground();
            GdiRect ignored;
            g_scene_blocked = WmSceneDamage(true, &ignored);
            kprintf("[WM SCENE] display completion unconfirmed; released presenter generation\n");
            status = ST_DEVICE_NOT_READY;
        } else if (presented == WM_SCENE_PRESENTED) {
            ProfSceneFrame(!scene_is_partial(&live));
#ifndef NOVA_WM_SURFACES_ONLY
            if (backdrop) DesktopCommitWorkspacePaint();
#endif
            if (view_count || store) {
                bkl_acquire();
                for (unsigned i = 0; i < view_count; i++) {
                    WND *view = views[i];
                    if (ExplorerIsWindow(view)) ExplorerCommitPaint(view);
                    else {
                        const ScenePhotos *photos = scene_find_photos(&live, (UINT32)view->id);
                        if (photos) PhotosCommitPaint(view, &photos->paint);
                    }
                }
                if (store) StoreCommitPaint(store, &g_scene_store.paint.viewport, &g_scene_store.update);
                bkl_release();
            }
            scene_discard_explorer();
            scene_discard_photos();
            g_scene_welcome.scene = 0;
            g_scene_store.scene = 0;
            if (!g_scene_active) {
                kprintf("[WM SCENE] Ring 3 presenter PID %u generation %llu %ux%u scale %u\n",
                        p->pid, (unsigned long long)grant.generation,
                        live.mode.width, live.mode.height, live.mode.scale);
                kprintf("[DESKTOP GRAPHICS] scene rasterizer=CPU output=%s presentation=%s\n",
                        DisplayDriverName(), !ram_output ? "CPU framebuffer copy" :
                        fenced ? "fenced virtio transfer" : "virtio upload");
            }
            g_scene_active = true;
            g_scene_recovery_session = 0;
            g_warmed = true;
            g_scene_background = grant.background;
            g_scene_flags = grant.flags;
            g_scene_sequence = r->header.sequence;
            status = copy_reply(reply, NOVA_WM_EVENT_SCENE_ACK, g_scene_sequence)
                   ? 0 : UM_STATUS_ACCESS_VIOLATION;
            if (!status && fenced) UmScanoutGlSceneAccepted();
        }
        if (fs_locked) FsUnlock();
    }
    DesktopUnlockAlone();
    UmWmTargetDiscard(&frame);
    return status;
}

static UINT64 scene_read_frames(UINT64 reply)
{
    NovaWmSceneFrames *list = kmalloc(sizeof(*list));
    if (!list) return ST_NO_MEMORY;
    UINT64 status = ST_DEVICE_NOT_READY;
    if (WmExportSceneFrames(g_session, list->frames, &list->count)) {
        size_t size = offsetof(NovaWmSceneFrames, frames) + list->count * sizeof(list->frames[0]);
        list->reserved = 0;
        GdiRect preview = WmSnapPreview();
        list->snap_preview = (NovaWmSceneRect){ preview.x, preview.y, preview.w, preview.h };
        list->header = make_reply((UINT32)size, NOVA_WM_EVENT_SCENE_FRAMES, 0);
        status = NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, list, size))
               ? 0 : UM_STATUS_ACCESS_VIOLATION;
    }
    kfree(list);
    return status;
}

static UINT64 scene_read_icon(const NovaWmCopySurfaceRequest *r, UINT64 reply, size_t bytes)
{
    void *pixels = kmalloc(bytes);
    if (!pixels) return ST_NO_MEMORY;
    UINT64 status = ST_RETRY;
    if (WmExportSceneFrameIcon(g_session, &r->expected, r->slice.width / NOVA_WM_SCENE_ICON_SIDE, pixels, bytes))
        status = NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, pixels, bytes))
               ? 0 : UM_STATUS_ACCESS_VIOLATION;
    kfree(pixels);
    return status;
}
#endif

static UINT64 sys_wm_ctl(UINT64 address, UINT64 size, UINT64 reply, UINT64 reply_size)
{
    UmProcess *p = UmCurrent();
    if (!p || p->wow || !p->wm_role) return ST_ACCESS_DENIED;
    union {
        NovaWmRequest header;
        NovaWmDisplayRequest display;
        NovaWmCopySurfaceRequest surface;
        NovaWmSceneReadRequest read;
        NovaWmScenePresentRequest present;
        NovaWmGeometryApplyRequest geometry;
        NovaWmFocusApplyRequest focus;
        NovaWmPositionApplyRequest position;
        NovaWmActivationApplyRequest activation;
        NovaWmVisibilityApplyRequest visibility;
        NovaWmModalApplyRequest modal;
        NovaWmCaptureApplyRequest capture;
        NovaWmClickApplyRequest click;
        NovaWmShowDesktopApplyRequest show_desktop;
        NovaWmFrameMetricsRequest frame_metrics;
    } request = {0};
    if (size != sizeof(request.header) && size != sizeof(request.display) &&
        size != sizeof(request.surface) && size != sizeof(request.read) &&
        size != sizeof(request.present) && size != sizeof(request.geometry) &&
        size != sizeof(request.focus) && size != sizeof(request.position) &&
        size != sizeof(request.activation) && size != sizeof(request.visibility) &&
        size != sizeof(request.modal) && size != sizeof(request.capture) &&
        size != sizeof(request.click) && size != sizeof(request.show_desktop) &&
        size != sizeof(request.frame_metrics)) return ST_INVALID_PARAMETER;
    if (!NT_SUCCESS(CopyFromUser(&request, (const void *)(uintptr_t)address, size)))
        return UM_STATUS_ACCESS_VIOLATION;
    NovaWmRequest q = request.header;
    if (q.version != NOVA_WM_PROTOCOL_VERSION) return ST_REVISION_MISMATCH;
    if (q.size != size || q.reserved ||
        q.operation == NOVA_WM_SCENE_BACKGROUND_RETIRED || q.operation == NOVA_WM_SCENE_TRAY_RETIRED ||
        q.operation < NOVA_WM_REGISTER ||
        (q.operation > NOVA_WM_SHOW_DESKTOP_APPLY && q.operation != NOVA_WM_FRAME_METRICS_APPLY) ||
        (q.operation > NOVA_WM_SCENE_TERMINAL && q.operation < NOVA_WM_SCENE_SWITCHER))
        return ST_INVALID_PARAMETER;
    size_t expected_size = sizeof(q);
    if (q.operation == NOVA_WM_COPY_SURFACE || q.operation == NOVA_WM_SCENE_ICON)
        expected_size = sizeof(request.surface);
    if (q.operation == NOVA_WM_SCENE_FRAMES ||
        q.operation == NOVA_WM_SCENE_REDRAW || q.operation == NOVA_WM_SCENE_DEFER ||
        q.operation == NOVA_WM_SCENE_WELCOME || q.operation == NOVA_WM_SCENE_STORE ||
        q.operation == NOVA_WM_SCENE_PLACEHOLDER || q.operation == NOVA_WM_SCENE_NETWORK_PROMPT ||
        q.operation == NOVA_WM_SCENE_DOCK ||
        q.operation == NOVA_WM_SCENE_DOCK_ICON || q.operation == NOVA_WM_SCENE_START_SEARCH ||
        q.operation == NOVA_WM_SCENE_START_SEARCH_ICON ||
        q.operation == NOVA_WM_SCENE_SWITCHER ||
        q.operation == NOVA_WM_SCENE_SWITCHER_ICON ||
        q.operation == NOVA_WM_SCENE_START_HOME || q.operation == NOVA_WM_SCENE_START_HOME_ICON ||
        q.operation == NOVA_WM_SCENE_EXPLORER || q.operation == NOVA_WM_SCENE_EXPLORER_ICON ||
        q.operation == NOVA_WM_SCENE_BACKDROP || q.operation == NOVA_WM_SCENE_WALLPAPER_PIXELS ||
        q.operation == NOVA_WM_SCENE_WORKSPACE || q.operation == NOVA_WM_SCENE_WORKSPACE_ICON ||
        q.operation == NOVA_WM_SCENE_CONTEXT_MENU ||
        q.operation == NOVA_WM_SCENE_PHOTOS || q.operation == NOVA_WM_SCENE_PHOTOS_PIXELS ||
        q.operation == NOVA_WM_SCENE_START_AVATAR ||
        q.operation == NOVA_WM_SCENE_EXPLORER_DRIVE || q.operation == NOVA_WM_SCENE_EXPLORER_DRIVE_PIXELS ||
        q.operation == NOVA_WM_SCENE_EXPLORER_ITEM || q.operation == NOVA_WM_SCENE_EXPLORER_ITEM_PIXELS)
        expected_size = sizeof(request.read);
    if (q.operation == NOVA_WM_MODAL_APPLY)
        expected_size = sizeof(request.modal);
    if (q.operation == NOVA_WM_CAPTURE_APPLY)
        expected_size = sizeof(request.capture);
    if (q.operation == NOVA_WM_CLICK_APPLY)
        expected_size = sizeof(request.click);
    if (q.operation == NOVA_WM_SHOW_DESKTOP_APPLY)
        expected_size = sizeof(request.show_desktop);
    if (q.operation == NOVA_WM_FRAME_METRICS_APPLY)
        expected_size = sizeof(request.frame_metrics);
    if (q.operation == NOVA_WM_VISIBILITY_APPLY)
        expected_size = sizeof(request.visibility);
    if (q.operation == NOVA_WM_ACTIVATION_APPLY)
        expected_size = sizeof(request.activation);
    if (q.operation == NOVA_WM_POSITION_APPLY)
        expected_size = sizeof(request.position);
    if (q.operation == NOVA_WM_FOCUS_APPLY)
        expected_size = sizeof(request.focus);
    if (q.operation == NOVA_WM_GEOMETRY_APPLY)
        expected_size = sizeof(request.geometry);
    if (q.operation == NOVA_WM_SCENE_PRESENT)
        expected_size = sizeof(request.present);
    if (q.operation == NOVA_WM_DISPLAY_PRESENT || q.operation == NOVA_WM_DISPLAY_RELEASE)
        expected_size = sizeof(request.display);
    if (size != expected_size) return ST_INVALID_PARAMETER;
    if (q.wait_ms > NOVA_WM_WAIT_MAX_MS || (q.operation != NOVA_WM_WAIT && q.wait_ms))
        return ST_INVALID_PARAMETER;
    bool sequence_required = q.operation == NOVA_WM_ACK || q.operation == NOVA_WM_DISPLAY_PRESENT ||
                             q.operation == NOVA_WM_SCENE_PRESENT || q.operation == NOVA_WM_GEOMETRY_GET ||
                             q.operation == NOVA_WM_GEOMETRY_APPLY || q.operation == NOVA_WM_FOCUS_GET ||
                             q.operation == NOVA_WM_FOCUS_APPLY || q.operation == NOVA_WM_POSITION_GET ||
                             q.operation == NOVA_WM_POSITION_APPLY || q.operation == NOVA_WM_ACTIVATION_GET ||
                             q.operation == NOVA_WM_ACTIVATION_APPLY || q.operation == NOVA_WM_VISIBILITY_GET ||
                             q.operation == NOVA_WM_VISIBILITY_APPLY || q.operation == NOVA_WM_MODAL_GET ||
                             q.operation == NOVA_WM_MODAL_APPLY || q.operation == NOVA_WM_CAPTURE_GET ||
                             q.operation == NOVA_WM_CAPTURE_APPLY || q.operation == NOVA_WM_CLICK_GET ||
                             q.operation == NOVA_WM_CLICK_APPLY || q.operation == NOVA_WM_SHOW_DESKTOP_GET ||
                             q.operation == NOVA_WM_SHOW_DESKTOP_APPLY;
    if ((q.sequence != 0) != sequence_required) return ST_INVALID_PARAMETER;
    if (q.operation == NOVA_WM_DISPLAY_RELEASE &&
        (request.display.x || request.display.y || request.display.width || request.display.height))
        return ST_INVALID_PARAMETER;
    if (q.operation == NOVA_WM_SCENE_PRESENT) {
        const UINT32 dock_start = NOVA_WM_SCENE_PRESENT_DOCK | NOVA_WM_SCENE_PRESENT_START_SEARCH;
        const UINT32 dock_home = NOVA_WM_SCENE_PRESENT_DOCK | NOVA_WM_SCENE_PRESENT_START_HOME;
        const UINT32 dock_switcher = NOVA_WM_SCENE_PRESENT_DOCK | NOVA_WM_SCENE_PRESENT_SWITCHER;
        const UINT32 dock_menu = NOVA_WM_SCENE_PRESENT_DOCK | NOVA_WM_SCENE_PRESENT_CONTEXT_MENU;
        if (request.present.flags != dock_switcher &&
            request.present.flags != dock_menu &&
            request.present.flags != NOVA_WM_SCENE_PRESENT_START_HOME && request.present.flags != dock_home &&
            (request.present.flags & ~dock_start))
            return ST_INVALID_PARAMETER;
    }
    UINT64 expected_reply = sizeof(NovaWmReply);
    switch (q.operation) {
        case NOVA_WM_ACK:
        case NOVA_WM_GEOMETRY_APPLY:
        case NOVA_WM_FOCUS_APPLY:
        case NOVA_WM_POSITION_APPLY:
        case NOVA_WM_ACTIVATION_APPLY:
        case NOVA_WM_VISIBILITY_APPLY:
        case NOVA_WM_MODAL_APPLY:
        case NOVA_WM_CAPTURE_APPLY:
        case NOVA_WM_CLICK_APPLY:
        case NOVA_WM_SHOW_DESKTOP_APPLY:
        case NOVA_WM_FRAME_METRICS_APPLY:
        case NOVA_WM_DISPLAY_RELEASE: expected_reply = 0; break;
        case NOVA_WM_DISPLAY_ACQUIRE: expected_reply = sizeof(NovaWmDisplayGrant); break;
        case NOVA_WM_LIST_SURFACES: expected_reply = sizeof(NovaWmSurfaceList); break;
        case NOVA_WM_CLICK_GET: expected_reply = sizeof(NovaWmClickIntent); break;
        case NOVA_WM_SHOW_DESKTOP_GET: expected_reply = sizeof(NovaWmShowDesktopIntent); break;
        case NOVA_WM_CAPTURE_GET: expected_reply = sizeof(NovaWmCaptureIntent); break;
        case NOVA_WM_MODAL_GET: expected_reply = sizeof(NovaWmModalIntent); break;
        case NOVA_WM_VISIBILITY_GET: expected_reply = sizeof(NovaWmVisibilityIntent); break;
        case NOVA_WM_ACTIVATION_GET: expected_reply = sizeof(NovaWmActivationIntent); break;
        case NOVA_WM_POSITION_GET: expected_reply = sizeof(NovaWmPositionIntent); break;
        case NOVA_WM_FOCUS_GET: expected_reply = sizeof(NovaWmFocusIntent); break;
        case NOVA_WM_GEOMETRY_GET: expected_reply = sizeof(NovaWmGeometryIntent); break;
        case NOVA_WM_SCENE_QUERY: expected_reply = sizeof(NovaWmSceneGrant); break;
        case NOVA_WM_SCENE_REDRAW:
        case NOVA_WM_SCENE_DEFER:
            if (request.read.bytes || request.read.offset) return ST_INVALID_PARAMETER;
            expected_reply = 0;
            break;
        case NOVA_WM_SCENE_WELCOME:
            if (request.read.bytes || !request.read.offset || request.read.offset > INT32_MAX)
                return ST_INVALID_PARAMETER;
            expected_reply = NOVA_WM_WELCOME_MAX_BYTES;
            break;
        case NOVA_WM_SCENE_PLACEHOLDER:
        case NOVA_WM_SCENE_NETWORK_PROMPT:
            if (request.read.bytes || !request.read.offset || request.read.offset > INT32_MAX)
                return ST_INVALID_PARAMETER;
            expected_reply = q.operation == NOVA_WM_SCENE_PLACEHOLDER
                           ? sizeof(NovaWmPlaceholderPaint) : sizeof(NovaWmNetworkPromptPaint);
            break;
        case NOVA_WM_SCENE_STORE:
            if (request.read.bytes || !request.read.offset || request.read.offset > INT32_MAX)
                return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmStoreScenePaint);
            break;
        case NOVA_WM_SCENE_BACKDROP:
        case NOVA_WM_SCENE_WORKSPACE:
            if (request.read.bytes || request.read.offset) return ST_INVALID_PARAMETER;
            expected_reply = q.operation == NOVA_WM_SCENE_BACKDROP ?
                             sizeof(NovaWmBackdropPaint) : sizeof(NovaWmWorkspacePaint);
            break;
        case NOVA_WM_SCENE_WALLPAPER_PIXELS:
            if (!request.read.bytes || request.read.bytes > NOVA_WM_WALLPAPER_SLICE_MAX ||
                request.read.offset > NOVA_WM_WALLPAPER_MAX_BYTES - request.read.bytes ||
                (request.read.offset | request.read.bytes) % sizeof(UINT32))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        case NOVA_WM_SCENE_WORKSPACE_ICON:
            if (request.read.offset >= NOVA_WM_WORKSPACE_MAX_ASSETS || !request.read.bytes ||
                request.read.bytes > sizeof(UINT32) * WM_WORKSPACE_ICON_PIXELS)
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        case NOVA_WM_SCENE_CONTEXT_MENU:
            if (request.read.bytes || request.read.offset) return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmContextMenuPaint);
            break;
        case NOVA_WM_SCENE_START_AVATAR: {
            const size_t bytes = NOVA_WM_WALLPAPER_THUMB_PIXELS * sizeof(UINT32);
            if (!request.read.bytes || request.read.bytes > NOVA_WM_WALLPAPER_SLICE_MAX ||
                request.read.offset > bytes - request.read.bytes ||
                (request.read.offset | request.read.bytes) % sizeof(UINT32))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        }
        case NOVA_WM_SCENE_START_HOME:
            if (request.read.bytes || request.read.offset) return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmStartHomePaint);
            break;
        case NOVA_WM_SCENE_START_HOME_ICON:
            if (request.read.offset >= NOVA_WM_START_HOME_MAX_ITEMS || !request.read.bytes ||
                request.read.bytes > sizeof(UINT32) * WM_HOME_ICON_PIXELS)
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        case NOVA_WM_SCENE_PHOTOS:
            if (request.read.bytes || !request.read.offset || request.read.offset > INT32_MAX)
                return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmPhotosPaint);
            break;
        case NOVA_WM_SCENE_PHOTOS_PIXELS:
            if (!scene_asset_window_valid(request.read.offset) ||
                NovaWmPhotosAssetSlot(request.read.offset) >= NOVA_WM_PHOTOS_MAX_TILES || !request.read.bytes ||
                request.read.bytes > NOVA_WM_PHOTOS_SLICE_MAX ||
                NovaWmPhotosAssetByteOffset(request.read.offset) > NOVA_WM_PHOTOS_MAX_SOURCE_BYTES - request.read.bytes ||
                (request.read.offset | request.read.bytes) % sizeof(UINT32))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        case NOVA_WM_SCENE_EXPLORER_DRIVE:
            if (!scene_asset_window_valid(request.read.offset) || request.read.bytes || (UINT32)request.read.offset)
                return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmExplorerDrivePreview);
            break;
        case NOVA_WM_SCENE_EXPLORER_DRIVE_PIXELS:
            if (!scene_asset_window_valid(request.read.offset) || !request.read.bytes ||
                request.read.bytes > NOVA_WM_EXPLORER_DRIVE_ICON_SLICE_MAX ||
                request.read.bytes > NOVA_WM_EXPLORER_DRIVE_ICON_MAX_BYTES ||
                (UINT32)request.read.offset > NOVA_WM_EXPLORER_DRIVE_ICON_MAX_BYTES - request.read.bytes ||
                (request.read.offset | request.read.bytes) % sizeof(UINT32))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        case NOVA_WM_SCENE_EXPLORER_ITEM:
            if (!scene_asset_window_valid(request.read.offset) || request.read.bytes || (UINT32)request.read.offset)
                return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmExplorerItemPreview);
            break;
        case NOVA_WM_SCENE_EXPLORER_ITEM_PIXELS:
            if (!scene_asset_window_valid(request.read.offset) || !request.read.bytes ||
                request.read.bytes > NOVA_WM_EXPLORER_ITEM_SLICE_MAX ||
                (UINT32)request.read.offset > NOVA_WM_EXPLORER_ITEM_MAX_BYTES - request.read.bytes ||
                (request.read.offset | request.read.bytes) % sizeof(UINT32))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        case NOVA_WM_SCENE_EXPLORER:
            if (request.read.bytes || !request.read.offset || request.read.offset > INT32_MAX)
                return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmExplorerPaint);
            break;
        case NOVA_WM_SCENE_EXPLORER_ICON:
            if (!scene_asset_window_valid(request.read.offset) || (UINT32)request.read.offset >= NOVA_WM_EXPLORER_MAX_ROWS ||
                (request.read.bytes != explorer_icon_bytes(1) && request.read.bytes != explorer_icon_bytes(2)))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        case NOVA_WM_SCENE_START_SEARCH:
            if (request.read.bytes || request.read.offset) return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmStartSearchPaint);
            break;
        case NOVA_WM_SCENE_START_SEARCH_ICON: {
            const UINT32 icon_bytes = NOVA_WM_START_RESULT_ICON_SIDE * NOVA_WM_START_RESULT_ICON_SIDE * sizeof(UINT32);
            if (request.read.offset >= NOVA_WM_START_MAX_RESULTS ||
                (request.read.bytes != icon_bytes && request.read.bytes != 4 * icon_bytes))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        }
        case NOVA_WM_SCENE_SWITCHER:
            if (request.read.bytes || request.read.offset) return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmSwitcherScenePaint);
            break;
        case NOVA_WM_SCENE_SWITCHER_ICON: {
            const UINT32 icon_bytes = NOVA_WM_SWITCHER_ICON_SIDE * NOVA_WM_SWITCHER_ICON_SIDE * sizeof(UINT32);
            if (request.read.offset >= NOVA_WM_SWITCHER_MAX_CARDS ||
                (request.read.bytes != icon_bytes && request.read.bytes != 4 * icon_bytes))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        }
        case NOVA_WM_SCENE_DOCK:
            if (request.read.bytes || request.read.offset > NOVA_WM_SCENE_DOCK_BEFORE_CONTEXT_MENU)
                return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmDockPaint);
            break;
        case NOVA_WM_SCENE_DOCK_ICON: {
            const UINT32 icon_bytes = NOVA_WM_DOCK_ICON_SIDE * NOVA_WM_DOCK_ICON_SIDE * sizeof(UINT32);
            if (request.read.offset >= NOVA_WM_DOCK_MAX_ITEMS ||
                (request.read.bytes != icon_bytes && request.read.bytes != 4 * icon_bytes))
                return ST_INVALID_PARAMETER;
            expected_reply = request.read.bytes;
            break;
        }
        case NOVA_WM_SCENE_FRAMES:
            if (request.read.bytes || request.read.offset) return ST_INVALID_PARAMETER;
            expected_reply = sizeof(NovaWmSceneFrames);
            break;
        case NOVA_WM_SCENE_ICON: {
            NovaWmSurfaceSlice r = request.surface.slice;
            if (r.x || r.y || r.width != r.height ||
                (r.width != NOVA_WM_SCENE_ICON_SIDE && r.width != NOVA_WM_SCENE_ICON_SIDE * 2))
                return ST_INVALID_PARAMETER;
            expected_reply = r.width * r.height * sizeof(UINT32);
            break;
        }
        case NOVA_WM_COPY_SURFACE:
            if (!NovaWmSurfaceSliceFits(&request.surface.expected, &request.surface.slice, reply_size))
                return ST_INVALID_PARAMETER;
            expected_reply = reply_size;
            break;
    }
    if (reply_size != expected_reply || (!reply) != (!expected_reply)) return ST_INVALID_PARAMETER;
    if (q.operation == NOVA_WM_REGISTER ? q.epoch != 0 : q.epoch == 0)
        return ST_INVALID_PARAMETER;

#ifdef NOVA_WM_SCENE_TEST
    if (q.operation == NOVA_WM_SCENE_PRESENT) return scene_present(p, &request.present, reply);
#else
    if (q.operation >= NOVA_WM_SCENE_QUERY && q.operation != NOVA_WM_FRAME_METRICS_APPLY)
        return ST_NOT_SUPPORTED;
#endif

    UINT64 until = sched_ticks() + (q.wait_ms + 9) / 10;
    for (;;) {
        UINT32 wake = waitq_gen(&g_events);
        DesktopLockAlone();
        if (!wm_peer_identity(p)) {
            DesktopUnlockAlone();
            return ST_ACCESS_DENIED;
        }
        WmConsentAccess access = WmConsentRoleAccess(&g_consent_role, ConsentActive(), g_epoch, &q);
        UINT64 status = 0;
        if (access == WM_CONSENT_DENY) {
            status = ST_ACCESS_DENIED;
        } else if (access == WM_CONSENT_PARK) {
            status = ST_TIMEOUT;
        } else if (access == WM_CONSENT_CHALLENGE) {
            if (copy_reply(reply, NOVA_WM_EVENT_CONSENT_REJOIN, g_epoch))
                g_consent_role.challenge_delivered = true;
            else
                status = UM_STATUS_ACCESS_VIOLATION;
        } else if (access == WM_CONSENT_ACCEPT) {
            g_consent_role = (WmConsentRole){0};
            g_registered = true;
            g_sequence = 0;
            queue_ping(sched_ticks());
            kprintf("[WM ROLE] rejoined PID %u session %u epoch %llu after consent\n",
                    p->pid, p->session, (unsigned long long)g_epoch);
        } else if (q.operation == NOVA_WM_REGISTER) {
            if (g_registered) status = ST_INVALID_DEVICE_STATE;
            else if (!copy_reply(reply, NOVA_WM_EVENT_NONE, 0)) status = UM_STATUS_ACCESS_VIOLATION;
            else {
                g_registered = true;
                queue_ping(sched_ticks());
                kprintf("[WM ROLE] registered PID %u session %u epoch %llu\n",
                        p->pid, p->session, (unsigned long long)g_epoch);
            }
        } else if (!g_registered || q.epoch != g_epoch) {
            status = ST_INVALID_DEVICE_STATE;
        } else if (q.operation == NOVA_WM_FRAME_METRICS_APPLY) {
            WmFrameMetrics metrics = {
                request.frame_metrics.caption_height, request.frame_metrics.button_width,
                request.frame_metrics.close_button_width, request.frame_metrics.button_height,
                request.frame_metrics.button_gap,
                request.frame_metrics.button_inset, request.frame_metrics.button_side,
                request.frame_metrics.title_alignment, request.frame_metrics.corner_radius,
            };
            if (!WmFrameSetMetrics(&metrics)) status = ST_INVALID_PARAMETER;
            else WmInvalidate();
#ifdef NOVA_WM_SCENE_TEST
        } else if (q.operation == NOVA_WM_GEOMETRY_GET || q.operation == NOVA_WM_GEOMETRY_APPLY) {
            status = geometry_ctl(&request.geometry, reply);
        } else if (q.operation == NOVA_WM_FOCUS_GET || q.operation == NOVA_WM_FOCUS_APPLY) {
            status = focus_ctl(&request.focus, reply);
        } else if (q.operation == NOVA_WM_POSITION_GET || q.operation == NOVA_WM_POSITION_APPLY) {
            status = position_ctl(&request.position, reply);
        } else if (q.operation == NOVA_WM_ACTIVATION_GET || q.operation == NOVA_WM_ACTIVATION_APPLY) {
            status = activation_ctl(&request.activation, reply);
        } else if (q.operation == NOVA_WM_VISIBILITY_GET || q.operation == NOVA_WM_VISIBILITY_APPLY) {
            status = visibility_ctl(&request.visibility, reply);
        } else if (q.operation == NOVA_WM_MODAL_GET || q.operation == NOVA_WM_MODAL_APPLY) {
            status = modal_ctl(&request.modal, reply);
        } else if (q.operation == NOVA_WM_CAPTURE_GET || q.operation == NOVA_WM_CAPTURE_APPLY) {
            status = capture_ctl(&request.capture, reply);
        } else if (q.operation == NOVA_WM_CLICK_GET || q.operation == NOVA_WM_CLICK_APPLY) {
            status = click_ctl(&request.click, reply);
        } else if (q.operation == NOVA_WM_SHOW_DESKTOP_GET || q.operation == NOVA_WM_SHOW_DESKTOP_APPLY) {
            status = show_desktop_ctl(&request.show_desktop, reply);
        } else if (q.operation == NOVA_WM_SCENE_REDRAW && !request.read.generation &&
                   !request.read.background && !request.read.scene) {
            /* The registered compositor can invalidate its output when its
             * local drawing inputs change, even when no scene is pending. */
            if (LogonActive() || ConsentActive()) status = ST_ACCESS_DENIED;
            else WmInvalidate();
        } else if (q.operation >= NOVA_WM_SCENE_QUERY) {
            NovaWmSceneGrant grant;
            status = scene_query(&grant);
            if (LogonActive() || ConsentActive()) status = ST_ACCESS_DENIED;
            if (!status) {
                if (q.operation == NOVA_WM_SCENE_QUERY)
                    status = NT_SUCCESS(CopyToUser((void *)(uintptr_t)reply, &grant, sizeof(grant)))
                           ? 0 : UM_STATUS_ACCESS_VIOLATION;
                else if (q.operation == NOVA_WM_SCENE_ICON) {
                    status = grant.flags == NOVA_WM_SCENE_SURFACES_ONLY &&
                             request.surface.expected.format != NOVA_WM_SURFACE_COLORREF
                           ? ST_ACCESS_DENIED : scene_read_icon(&request.surface, reply, reply_size);
#ifdef NOVA_WM_SURFACES_ONLY
                } else if (q.operation != NOVA_WM_SCENE_FRAMES && q.operation != NOVA_WM_SCENE_REDRAW &&
                           q.operation != NOVA_WM_SCENE_DEFER) status = ST_NOT_SUPPORTED;
#else
                } else if (grant.flags == NOVA_WM_SCENE_SURFACES_ONLY &&
                           q.operation != NOVA_WM_SCENE_FRAMES && q.operation != NOVA_WM_SCENE_REDRAW &&
                           q.operation != NOVA_WM_SCENE_DEFER)
                    status = ST_NOT_SUPPORTED;
                else if (q.operation >= NOVA_WM_SCENE_BACKDROP && q.operation <= NOVA_WM_SCENE_WORKSPACE_ICON) {
                    if (!backdrop_lease(&grant, &request.read)) status = ST_RETRY;
                    else if (q.operation == NOVA_WM_SCENE_BACKDROP) status = scene_read_backdrop(&grant, reply);
                    else if (q.operation == NOVA_WM_SCENE_WALLPAPER_PIXELS)
                        status = scene_read_wallpaper(&grant, &request.read, reply);
                    else if (q.operation == NOVA_WM_SCENE_WORKSPACE) status = scene_read_workspace(&grant, reply);
                    else status = scene_read_workspace_icon(&grant, &request.read, reply);
#endif
                else if (!same_scene(&grant, request.read.generation, request.read.background, request.read.scene))
                    status = ST_RETRY;
                else if (q.operation == NOVA_WM_SCENE_FRAMES)
                    status = scene_read_frames(reply);
                else if (q.operation == NOVA_WM_SCENE_WELCOME)
                    status = scene_read_welcome(&grant, (UINT32)request.read.offset, reply);
                else if (q.operation == NOVA_WM_SCENE_PLACEHOLDER || q.operation == NOVA_WM_SCENE_NETWORK_PROMPT)
                    status = scene_read_simple_native(q.operation, (UINT32)request.read.offset, reply);
                else if (q.operation == NOVA_WM_SCENE_STORE)
                    status = scene_read_store(&grant, (UINT32)request.read.offset, reply);
#ifndef NOVA_WM_SURFACES_ONLY
                else if (q.operation == NOVA_WM_SCENE_START_AVATAR)
                    status = scene_read_avatar(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_START_HOME)
                    status = scene_read_home(&grant, reply);
                else if (q.operation == NOVA_WM_SCENE_START_HOME_ICON)
                    status = scene_read_home_icon(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_PHOTOS)
                    status = scene_read_photos(&grant, (UINT32)request.read.offset, reply);
                else if (q.operation == NOVA_WM_SCENE_PHOTOS_PIXELS)
                    status = scene_read_photos_pixels(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_EXPLORER_DRIVE || q.operation == NOVA_WM_SCENE_EXPLORER_DRIVE_PIXELS)
                    status = scene_read_explorer_drive(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_EXPLORER_ITEM ||
                         q.operation == NOVA_WM_SCENE_EXPLORER_ITEM_PIXELS)
                    status = scene_read_explorer_item(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_EXPLORER)
                    status = scene_read_explorer(&grant, (UINT32)request.read.offset, reply);
                else if (q.operation == NOVA_WM_SCENE_EXPLORER_ICON)
                    status = scene_read_explorer_icon(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_START_SEARCH)
                    status = scene_read_start(&grant, reply);
                else if (q.operation == NOVA_WM_SCENE_START_SEARCH_ICON)
                    status = scene_read_start_icon(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_SWITCHER)
                    status = scene_read_switcher(&grant, reply);
                else if (q.operation == NOVA_WM_SCENE_SWITCHER_ICON)
                    status = scene_read_switcher_icon(&grant, &request.read, reply);
                else if (q.operation == NOVA_WM_SCENE_CONTEXT_MENU)
                    status = scene_read_context_menu(&grant, reply);
                else if (q.operation == NOVA_WM_SCENE_DOCK)
                    status = scene_read_dock(&grant, (UINT32)request.read.offset, reply);
                else if (q.operation == NOVA_WM_SCENE_DOCK_ICON)
                    status = scene_read_dock_icon(&grant, &request.read, reply);
#endif
                else if (q.operation == NOVA_WM_SCENE_REDRAW)
                    WmInvalidate();
                else if (q.operation == NOVA_WM_SCENE_DEFER) {
                    GdiRect ignored;
                    UmWmDisplayReset();
                    g_scene_blocked = WmSceneDamage(true, &ignored);
                } else
                    status = ST_NOT_SUPPORTED;
            }
#endif
        } else if (q.operation == NOVA_WM_LIST_SURFACES || q.operation == NOVA_WM_COPY_SURFACE) {
            status = surface_ctl(&request.surface, reply, reply_size);
        } else if (q.operation >= NOVA_WM_DISPLAY_ACQUIRE && q.operation <= NOVA_WM_DISPLAY_RELEASE) {
            status = display_ctl(p, &request.display, reply);
        } else if (q.operation == NOVA_WM_ACK) {
            if (!g_delivered || q.sequence != g_pending) status = ST_INVALID_DEVICE_STATE;
            else {
                if (g_pending == 1)
                    kprintf("[WM ROLE] control acknowledged epoch %llu sequence 1\n",
                            (unsigned long long)g_epoch);
                g_pending = 0;
                g_delivered = false;
                g_ping_at = sched_ticks() + WM_HEARTBEAT_TICKS;
                g_deadline = g_ping_at + WM_WATCHDOG_TICKS;
            }
        } else if (g_pending) {
            if (!copy_reply(reply, NOVA_WM_EVENT_PING, g_pending)) status = UM_STATUS_ACCESS_VIOLATION;
            else g_delivered = true;
        } else {
#ifdef NOVA_WM_SCENE_TEST
            status = authority_notice(reply);
            if (status == ST_TIMEOUT && q.operation == NOVA_WM_WAIT &&
                g_registered && !LogonActive() && !ConsentActive()) {
                GdiRect ignored;
                UINT32 dirty = WmSceneDamage(false, &ignored);
                UINT32 notified = __atomic_load_n(&g_scene_notified_generation, __ATOMIC_ACQUIRE);
                if (dirty && dirty != notified &&
                    __atomic_compare_exchange_n(&g_scene_notified_generation, &notified, dirty,
                                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    if (copy_reply(reply, NOVA_WM_EVENT_SCENE_DIRTY, dirty)) {
                        status = 0;
                    } else {
                        __atomic_compare_exchange_n(&g_scene_notified_generation, &dirty, notified,
                                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                        status = UM_STATUS_ACCESS_VIOLATION;
                    }
                }
            }
#else
            status = ST_TIMEOUT;
#endif
        }
        DesktopUnlockAlone();

        if (status != ST_TIMEOUT) return status;
        UINT64 now = sched_ticks();
        if (now >= until) return access == WM_CONSENT_PARK ? ST_DEVICE_NOT_READY : ST_TIMEOUT;
        if (um_stopping()) return ST_ACCESS_DENIED;
        waitq_wait(&g_events, wake, until - now);
    }
}

void UmWmRoleInstall(void)
{
    um_install(SYSCALL_NtNovaWmCtl, sys_wm_ctl);
}
