/* Kernel-owned WM input, protected desktop, display, and power services.
 * The ordinary desktop UI runs in nova_shell.exe. */
#include "../um/um.h"
#include "desktop.h"
#include "logon.h"
#include "../um/um_scanout_turn.h"
#include "consent.h"
#include "wallpaper.h"
#include "wallpaper_view.h"
#include "../apps/iconset.h"
#include "../hal/display.h"
#include "../fs/setup.h"
#include "../fs/update.h"
#include "wm.h"
#include "input.h"
#include "kbdlayout.h"
#include "tablet.h"
#include "../gdi/gdi.h"
#include "../gdi/png.h"
#include "../mm/vmm.h"
#include "../ke/printf.h"
#include "../ke/prof.h"
#include "../ke/scheduler.h"
#include "../ke/smp.h"
#include "../lib/string.h"
#include "../hal/ps2.h"
#include "../hal/acpi.h"
#include "../hal/aml.h"
#include "../ke/sleep.h"
#include "../arch/x86_64/cpu.h"
#include "../arch/x86_64/apic.h"
#include "../apps/apps.h"
#include "../net/net.h"
#include "../drivers/audio.h"
#include "../drivers/virtio_input.h"
#include "../drivers/gamepad.h"
#include "../fs/recovery.h"

/* -----------------------------------------------------------------------
 * Themes
 * ----------------------------------------------------------------------- */
static int g_theme = NOVA_WM_WALLPAPER_AURORA;

static bool g_ready;
static bool g_basic_graphics;

bool DesktopBasicGraphics(void) { return g_basic_graphics || RecoverySafeMode(); }

/* -----------------------------------------------------------------------
 * Power: the Start menu, the power button and NtShutdownSystem/ExitWindowsEx
 * all end up here, on the desktop thread, which owns the screen and drive C:
 * ----------------------------------------------------------------------- */
static volatile UINT64 g_desktop_beat;             /* the desktop loop's last pass */
static volatile int    g_power_req;                /* POWER_* from another thread */
static volatile UINT32 g_sleeps;                   /* sleep requests carried out */
static volatile bool   g_slept;                    /* ... and whether the last one slept */
static volatile bool   g_sleeping;                 /* (the watchdog's clock jumps meanwhile) */

static void power_screen(const char *msg)
{
    DesktopLockAlone();
    UmWmRolePoll(false);
    WmCursorHide();
    GdiFillRect(RECT(0, 0, GdiScreenW(), GdiScreenH()), 0x0B1E3A);
    GdiTextShadowCenter(0, GdiScreenH() / 2 - GDI_FONT_H / 2, GdiScreenW(), msg, 0xFFFFFF, 0);
    GdiPresent();
    DesktopUnlockAlone();
}

static void power_restart(void)
{
    kprintf("[SHELL] Restarting\n");
    if (g_ready) power_screen("Restarting");
    NetShutdown();                                  /* (a DHCPv6 Release to the server) */
    UmSaveAll();
    AcpiReset();
}

void DesktopRestart(void) { power_restart(); }

static void power_stop(bool power_off)
{
    kprintf("[SHELL] Shutting down\n");
    if (g_ready) power_screen("Shutting down");
    NetShutdown();                                  /* (a DHCPv6 Release to the server) */
    UmSaveAll();
    if (power_off) {
        AcpiPowerOff();
        kprintf("[SHELL] The machine didn't power off\n");
    }
    if (g_ready) power_screen("It's now safe to turn off your computer");
    cli();
    for (;;) hlt();
}

static void power_shutdown(void) { power_stop(true); }

/* Sleep (S3): drive C: is saved first, in case the machine never wakes */
static bool power_sleep(void)
{
    if (!UmScanoutQuiesce(UM_SCANOUT_TRANSITION_TRY)) return false;
    UmWmRolePoll(false);
    kprintf("[SHELL] Sleeping\n");
    UmSaveAll();
    g_sleeping = true;
    bool ok = SleepEnter();
    sched_sleep_tick();                           /* the tick count catches up */
    g_desktop_beat = sched_ticks();
    g_sleeping = false;
    if (ok) {
        WmCursorHide();
        WmInvalidateBackground();
        WmInvalidate();
        WmCursorShow(WmCursorX(), WmCursorY());
    } else {
        kprintf("[SHELL] Sleep failed\n");
    }
    return ok;
}

bool DesktopPowerRequest(int what)
{
    if (!g_desktop_beat) {                        /* no desktop loop: do it here */
        DesktopLock();
        if (what == POWER_SLEEP) { bool ok = power_sleep(); DesktopUnlock(); return ok; }
        if (what == POWER_RESTART) power_restart(); else power_stop(what != POWER_HALT);
    }
    UINT32 n = g_sleeps;
    __atomic_store_n(&g_power_req, what, __ATOMIC_RELEASE);
    if (what != POWER_SLEEP) return true;
    while (g_sleeps == n) sched_sleep_tick();     /* until the machine is awake again */
    return g_slept;
}

/* The desktop loop: a pending request, the power button (which shuts
 * down, as Windows does by default), closing the lid (which sleeps) or a
 * thermal zone that got too hot (sleep at _HOT, shut down at _CRT) */
static void power_poll(void)
{
    if (AcpiPowerButtonPressed()) {
        kprintf("[SHELL] Power button pressed\n");
        power_shutdown();
    }
    int heat = AmlThermalRequest();
    if (heat == AML_THERMAL_SHUTDOWN) power_shutdown();
    if (AmlLidClosedEvent() && SleepSupported()) {
        kprintf("[SHELL] Lid closed: sleeping\n");
        g_slept = power_sleep();
    } else if (heat == AML_THERMAL_SLEEP && SleepSupported()) {
        g_slept = power_sleep();
    }
    int req = __atomic_exchange_n(&g_power_req, POWER_NONE, __ATOMIC_ACQ_REL);
    if (req == POWER_RESTART) power_restart();
    else if (req == POWER_SHUTDOWN) power_shutdown();
    else if (req == POWER_HALT) power_stop(false);
    else if (req == POWER_SLEEP) {
        g_slept = power_sleep();
        __atomic_fetch_add(&g_sleeps, 1, __ATOMIC_RELEASE);
    }
}

/* -----------------------------------------------------------------------
 * Themes (public)
 * ----------------------------------------------------------------------- */
int         DesktopThemeCount(void)      { return NOVA_WM_WALLPAPER_THEME_COUNT; }
const char *DesktopThemeName(int i)      { return WallpaperThemeName((unsigned)i); }
int         DesktopTheme(void)           { return g_theme; }
bool        DesktopAurora(void)          { return !DesktopBasicGraphics() && g_theme == NOVA_WM_WALLPAPER_AURORA; }

void DesktopSetTheme(int i)
{
    if (i < 0 || i >= NOVA_WM_WALLPAPER_THEME_COUNT || i == g_theme) return;
    g_theme = i;
    um_registry_set_sz(PERSONALIZE_KEY, "Theme", WallpaperThemeName((unsigned)i));
    WmInvalidateBackground();
}

void DesktopSetPicture(const char *path)
{
    DesktopSetTheme(NOVA_WM_WALLPAPER_AURORA);              /* (pictures are the Aurora theme's) */
    WallpaperSet(path);
}

/* The theme chosen last time (Settings > Personalization) */
static void load_theme(void)
{
    char name[32];
    if (!um_registry_get_sz(PERSONALIZE_KEY, "Theme", name, sizeof(name))) return;
    for (int i = 0; i < NOVA_WM_WALLPAPER_THEME_COUNT; i++)
        if (!strcmp(name, WallpaperThemeName((unsigned)i))) g_theme = i;
}

void DesktopDrawThemePreview(int i, GdiRect r)
{
    if (i < 0 || i >= NOVA_WM_WALLPAPER_THEME_COUNT) return;
    WallpaperDrawTheme((unsigned)i, r, false);
    WallpaperPaintPreviewDock(r);
}

/* -----------------------------------------------------------------------
 * Shell layers (registered with the WM)
 * ----------------------------------------------------------------------- */
/* Safe mode: a black desktop with "Safe Mode" in its four corners, as
 * Windows shows it */
static void draw_safe_mode(void)
{
    static const char text[] = "Safe Mode";
    int w = GdiScreenW(), h = GdiScreenH(), tw = GdiTextW(text), m = 8;
    GdiFillRect(RECT(0, 0, w, h), 0x000000);
    GdiTextT(m, m, text, 0xFFFFFF);
    GdiTextT(w - tw - m, m, text, 0xFFFFFF);
    GdiTextT(m, h - GDI_FONT_H - m - 56, text, 0xFFFFFF);         /* (above the dock) */
    GdiTextT(w - tw - m, h - GDI_FONT_H - m - 56, text, 0xFFFFFF);
}

static void shell_background(void)
{
    /* Ordinary desktop surfaces belong to nova_shell.exe. The kernel paints
     * only its recovery backdrop here; sign-in/UAC stay in the secure layer. */
    if (RecoverySafeMode()) draw_safe_mode();
    else GdiFillRect(GdiVirtualRect(), 0);
}

static void shell_secure_overlay(void)
{
    ConsentDraw();                                      /* (UAC's prompt: over everything too) */
}

/* -----------------------------------------------------------------------
 * Public API
 * ----------------------------------------------------------------------- */
void DesktopInitialize(void)
{
    if (GdiScreenW() <= 0 || GdiScreenH() <= 0) {
        g_ready = false;
        kprintf("[SHELL] No framebuffer; desktop shell disabled\n");
        return;
    }
    g_ready = true;
    g_basic_graphics = RecoveryBasicGraphics();
    if (g_basic_graphics) kprintf("[WM] Basic graphics enabled at boot\n");
    WmSetWorkArea(GdiVirtualRect());
    WmSetDesktop(shell_background, NULL, shell_secure_overlay);
    AppInit();
    load_theme();
    WallpaperInit();
    IconSetInit();
    kprintf("[SHELL] Desktop shell ready (%dx%d)\n", GdiScreenW(), GdiScreenH());
}

bool DesktopAvailable(void) { return g_ready; }

static UINT8 g_secure_keys[32];                 /* keys pressed while UAC's prompt showed, by scancode (+128: E0) */
static UINT8 g_secure_stale[32];                /* of those, the ones held when the prompt now showing opened */
static UINT8 g_transition_keys[32];             /* keys held during a pending protected transition */
static UINT32 g_secure_seen;                    /* (the prompt showing at the last key: ConsentSerial) */

bool DesktopOverlayCovers(GdiRect r)
{
    (void)r;
    return LogonActive() || ConsentActive();
}

/* Where Windows keeps each display's settings: ...\Video\{GUID}\0000 for the
 * first, 0001 for the second, ... (DefaultSettings.* and, for the others,
 * Attach.RelativeX/Y: the position next to the primary) */
#define VIDEO_KEY "Machine\\SYSTEM\\CurrentControlSet\\Control\\Video\\{NovaOS-Display}\\000"

static void video_key(int head, char *out, int n)
{
    ksnprintf(out, n, "%s%d", VIDEO_KEY, head);
}

void DesktopSaveHeadMode(int head, int w, int h)
{
    char key[96];
    video_key(head, key, sizeof(key));
    DisplayHeadSetDefaultMode(head, w, h);
    um_registry_set_dword(key, "DefaultSettings.XResolution", (UINT32)w);
    um_registry_set_dword(key, "DefaultSettings.YResolution", (UINT32)h);
    um_registry_set_dword(key, "DefaultSettings.BitsPerPel", 32);
}

void DesktopSaveDisplayMode(int w, int h) { DesktopSaveHeadMode(0, w, h); }

void DesktopRestoreDisplayMode(void)
{
    for (int head = 0; head < DisplayHeadCount(); head++) {
        char key[96];
        UINT32 w, h, x, y;
        video_key(head, key, sizeof(key));
        UINT32 dpi;
        if (um_registry_get_dword(key, "LogPixels", &dpi) && dpi != 96) {
            GdiSetMonitorDpi(head, (int)dpi);
            kprintf("[DISPLAY] Display %d: %u DPI for DPI-aware programs\n", head + 1, dpi);
        }
        if (head > 0 && um_registry_get_dword(key, "Attach.RelativeX", &x) &&
            um_registry_get_dword(key, "Attach.RelativeY", &y)) {
            GdiSetMonitorOrigin(head, (int)x, (int)y);
            kprintf("[DISPLAY] Display %d goes at (%d, %d)\n", head + 1, (int)x, (int)y);
        }
        if (!um_registry_get_dword(key, "DefaultSettings.XResolution", &w) ||
            !um_registry_get_dword(key, "DefaultSettings.YResolution", &h))
            continue;
        DisplayMode cur = DisplayHeadMode(head);
        if (cur.w == (int)w && cur.h == (int)h) { DisplayHeadSetDefaultMode(head, cur.w, cur.h); continue; }
        if (!DisplayHeadModeSupported(head, (int)w, (int)h)) {
            kprintf("[DISPLAY] The saved mode %ux%u is not available on display %d\n", w, h, head + 1);
            continue;
        }
        if (DisplayHeadSetMode(head, (int)w, (int)h)) {
            DisplayHeadSetDefaultMode(head, (int)w, (int)h);
            if (head == 0) kprintf("[DISPLAY] Restored the saved mode %ux%u\n", w, h);
            else kprintf("[DISPLAY] Restored the saved mode %ux%u on display %d\n", w, h, head + 1);
        }
    }
}

/* After a mode or layout change (under the desktop lock): the GDI reads
 * the screens again and the shell and the windows are laid out anew.
 * @ow, @oh, @os: the primary's logical size and the scale before. */
static void relayout(int ow, int oh, int os)
{
    WmGeometryFence(NULL);
    GdiDisplayChanged();
    WmSetWorkArea(GdiVirtualRect());
    WmDisplayChanged(ow, oh, os);
    WmInvalidateBackground();
}

bool DesktopSetHeadMode(int head, int w, int h)
{
    if (!g_ready) return false;
    DesktopLock();
    DisplayMode cur = DisplayHeadMode(head);
    if (cur.w == w && cur.h == h) { DesktopUnlock(); return true; }
    if (UmScanoutArmed() &&
        (!DisplayHeadModeSupported(head, w, h) || !UmScanoutQuiesce(UM_SCANOUT_TRANSITION_TRY))) {
        DesktopUnlock();
        return false;
    }
    int ow = GdiScreenW(), oh = GdiScreenH(), os = GdiScale();
    UmWmDisplayReset();
    WmCursorHide();
    bool ok = DisplayHeadSetMode(head, w, h);
    relayout(ow, oh, os);                     /* on failure the old mode is back */
    DesktopUnlock();
    if (ok) {
        DisplayMode m = DisplayCurrentMode();
        UmGuiDisplayChanged(m.w, m.h);        /* WM_DISPLAYCHANGE to programs */
    }
    kprintf("[SHELL] Display %d mode %dx%d %s (desktop %dx%d)\n", head + 1, w, h, ok ? "set" : "refused",
            GdiScreenW(), GdiScreenH());
    return ok;
}

bool DesktopSetDisplayMode(int w, int h) { return DesktopSetHeadMode(0, w, h); }

/* Desktop loop (under the desktop lock): monitors plugged in or unplugged
 * (a virtio GPU's outputs).  The desktop is laid out again: a new monitor
 * goes to the right of the others, the windows on one that went move to
 * the nearest one left (WmDisplayChanged keeps every window on a
 * monitor), and programs get WM_DISPLAYCHANGE. */
static void monitors_poll(void)
{
    UINT32 gone;
    int ow = GdiScreenW(), oh = GdiScreenH(), os = GdiScale(), before = GdiMonitorCount();
    if (!DisplayPoll(&gone)) return;
    UmWmDisplayReset();
    GdiCursorForget();                        /* (the screen it was on may be gone) */
    for (int i = GDI_MAX_MONITORS - 1; i > 0; i--)
        if (gone & (1u << i)) GdiForgetMonitor(i);
    WmCursorHide();
    relayout(ow, oh, os);
    DisplayMode m = DisplayCurrentMode();
    UmGuiDisplayChanged(m.w, m.h);            /* WM_DISPLAYCHANGE to programs */
    kprintf("[SHELL] Monitors: %d (were %d)\n", GdiMonitorCount(), before);
}

bool DesktopSetMonitorOrigin(int i, int x, int y, bool save)
{
    if (!g_ready || i <= 0 || i >= GdiMonitorCount()) return false;
    DesktopLock();
    int ow = GdiScreenW(), oh = GdiScreenH(), os = GdiScale();
    UmWmDisplayReset();
    WmCursorHide();
    GdiSetMonitorOrigin(i, x, y);
    relayout(ow, oh, os);
    GdiRect r = GdiMonitorRect(i);
    DesktopUnlock();
    if (save) {
        char key[96];
        video_key(i, key, sizeof(key));
        um_registry_set_dword(key, "Attach.RelativeX", (UINT32)r.x);
        um_registry_set_dword(key, "Attach.RelativeY", (UINT32)r.y);
        um_registry_set_dword(key, "Attach.ToDesktop", 1);
    }
    DisplayMode m = DisplayCurrentMode();
    UmGuiDisplayChanged(m.w, m.h);
    kprintf("[SHELL] Display %d at (%d, %d)%s\n", i + 1, r.x, r.y, r.x == x && r.y == y ? "" : " (moved to touch the others)");
    return r.x == x && r.y == y;
}

void DesktopSetMonitorDpi(int head, int dpi, bool save)
{
    DesktopLock();
    int before = GdiMonitorDpi(head);
    GdiSetMonitorDpi(head, dpi);
    int now = GdiMonitorDpi(head);
    if (now != before) UmWmDisplayReset();
    DesktopUnlock();
    if (save) {
        char key[96];
        video_key(head, key, sizeof(key));
        um_registry_set_dword(key, "LogPixels", (UINT32)(dpi >= 144 ? 192 : 96));
    }
    UmGuiDpiChanged();
    kprintf("[SHELL] Display %d: %d DPI for DPI-aware programs (asked for %d)\n", head + 1, now, dpi);
}

/* Pointer events go directly to the window manager. The Ring 3 shell owns
 * desktop hit testing and the dock, Start, tray, and context menus. */
static void desktop_press(int x, int y, bool dbl, bool delegate_press)
{
    WmMouseButton(x, y, dbl ? WM_MOUSE_DBLCLK : WM_MOUSE_DOWN, delegate_press);
}

static bool g_win_down, g_win_used;

/* ---- Touch screens ----
 *
 * The drivers post each contact that changed (INPUT_TOUCH, in slots) and
 * then the frame's end.  A contact belongs to the window it touched down
 * on: in a program's client area (WND.on_touch) the program gets it
 * (WM_POINTER* or WM_TOUCH, user32 decides); anywhere else the primary
 * contact (the first one down) works the mouse, its left button held
 * while it touches, so the dock, menus and the built-in apps work by
 * touch. */
static struct { bool changed, down; INT32 rx, ry; } g_tnew[TOUCH_MAX];
typedef struct { bool down, primary, prog; int win; int x, y; INT32 rx, ry; } TouchContact;
static TouchContact g_tc[TOUCH_MAX];

static void touch_frame(void)
{
    WmTouch out[TOUCH_MAX];
    int wins[TOUCH_MAX], n = 0;
    bool any_down = false;
    for (int s = 0; s < TOUCH_MAX; s++) if (g_tc[s].down) any_down = true;
    int sw = GdiScreenW(), sh = GdiScreenH();
    for (int s = 0; s < TOUCH_MAX; s++) {
        if (!g_tnew[s].changed) continue;
        g_tnew[s].changed = false;
        TouchContact *c = &g_tc[s];
        bool down = g_tnew[s].down;
        UINT8 flags;
        if (down) {
            c->rx = g_tnew[s].rx; c->ry = g_tnew[s].ry;
            c->x = (int)((INT64)c->rx * (sw - 1) / 65535);
            c->y = (int)((INT64)c->ry * (sh - 1) / 65535);
        }
        if (down && !c->down) {
            bool caption;
            WND *w = WmWindowAt(c->x, c->y, &caption);
            c->primary = !any_down;
            any_down = true;
            c->prog = w && !caption && w->on_touch && !w->disabled;
            c->win = c->prog ? w->id : 0;
            if (c->prog && !w->no_activate && (!w->active || !w->visible)) WmSetActive(w);
            flags = WM_TOUCH_DOWN;
        } else if (down) {
            flags = WM_TOUCH_MOVE;
        } else if (c->down) {
            flags = WM_TOUCH_UP;
        } else {
            continue;
        }
        c->down = down;
        if (c->primary) flags |= WM_TOUCH_PRIMARY;
        if (c->prog) {
            out[n].id = (UINT8)s; out[n].flags = flags; out[n].x = c->x; out[n].y = c->y;
            wins[n++] = c->win;
        } else if (c->primary) {                 /* the mouse, where it is */
            InputEvent m;
            memset(&m, 0, sizeof(m));
            m.type = INPUT_MOUSE;
            m.absolute = 1;
            m.dx = c->rx; m.dy = c->ry;
            m.buttons = down ? MOUSE_LEFT : 0;
            InputPost(&m);
        }
    }
    /* Each window gets its own contacts, in one call */
    for (int i = 0; i < n; i++) {
        if (!wins[i]) continue;
        WmTouch mine[TOUCH_MAX];
        int k = 0, win = wins[i];
        for (int j = i; j < n; j++) if (wins[j] == win) { mine[k++] = out[j]; wins[j] = 0; }
        WND *w = WmWindowById(win);
        if (w && w->on_touch) w->on_touch(w, mine, k);
    }
}

static void touch_event(const InputEvent *ev)
{
    if (ev->contact == TOUCH_FRAME) { touch_frame(); return; }
    if (ev->contact >= TOUCH_MAX) return;
    g_tnew[ev->contact].changed = true;
    g_tnew[ev->contact].down = ev->pressed != 0;
    if (ev->pressed) { g_tnew[ev->contact].rx = ev->dx; g_tnew[ev->contact].ry = ev->dy; }
}

/* Volume and power keys (USB consumer and system control, or PS/2 E0
 * codes) act system-wide, as Windows' shell makes them; the volume keys
 * still reach the focused program too (VK_VOLUME_*, WM_APPCOMMAND) */
static void system_key(const KeyEvent *k)
{
    if (!k->pressed || !k->extended) return;
    UINT32 l, r;
    bool mute;
    switch (k->scancode) {
    case KEY_VOL_UP: case KEY_VOL_DOWN: {
        AudioGetMaster(0, 0, &l, &r, &mute);
        INT32 v = (INT32)(l > r ? l : r) + (k->scancode == KEY_VOL_UP ? 1311 : -1311);   /* 2% a press */
        if (v < 0) v = 0;
        if (v > 65536) v = 65536;
        AudioSetMaster(0, 0, (UINT32)v, (UINT32)v, false);
        kprintf("[SHELL] Volume %d%%\n", (int)((v * 100 + 32768) / 65536));
        break;
    }
    case KEY_MUTE:
        AudioGetMaster(0, 0, &l, &r, &mute);
        AudioSetMaster(0, 0, l, r, !mute);
        kprintf("[SHELL] Volume %s\n", mute ? "unmuted" : "muted");
        break;
    case KEY_SLEEP:
        if (SleepSupported()) __atomic_store_n(&g_power_req, POWER_SLEEP, __ATOMIC_RELEASE);
        break;
    case KEY_POWER:
        kprintf("[SHELL] Power key pressed\n");
        __atomic_store_n(&g_power_req, POWER_SHUTDOWN, __ATOMIC_RELEASE);
        break;
    }
}

static void desktop_key(const KeyEvent *k)
{
    static bool held[256];
    int ki = (k->scancode & 0x7F) | (k->extended ? 0x80 : 0);
    bool repeat = k->pressed && held[ki];
    held[ki] = k->pressed;
    system_key(k);
    if (k->pressed && !k->extended && k->ctrl && k->alt &&
        (k->scancode == KEY_F9 || k->scancode == KEY_F10)) {
        if (repeat) return;
        if (k->scancode == KEY_F9) {
            kprintf("[PROF] Starting 5-second desktop sample (basic graphics %s)\n",
                    DesktopBasicGraphics() ? "on" : "off");
            ProfStart(0, 500);
        } else if (!RecoverySafeMode()) {
            g_basic_graphics = !g_basic_graphics;
            WmGeometryFence(NULL);
            if (g_basic_graphics) UmWmRolePoll(false);
            UmWmDisplayReset();
            WmInvalidateBackground();
            kprintf("[WM] Basic graphics %s\n", g_basic_graphics ? "enabled" : "disabled");
        }
        return;
    }
    bool win_key = k->extended && k->scancode == KEY_LWIN;
    if (win_key) {
        if (k->pressed) g_win_used = false;
        g_win_down = k->pressed;
        if (!k->pressed && !UmGuiHotkey(k->scancode, true, 0, false)) WmKey(k);
        return;
    }
    if (k->pressed && k->alt && k->scancode == KEY_TAB && !k->extended) {
        if (!UmGuiHotkey(k->scancode, false, 1 | (k->shift ? 4 : 0), repeat)) WmKey(k);
        return;
    }
    if (k->pressed && g_win_down && !k->extended && (k->ch == 'l' || k->ch == 'L')) {
        g_win_used = true;
        LogonLock();
        return;
    }
    if (k->pressed && g_win_down && k->extended &&
        (k->scancode == KEY_LEFT || k->scancode == KEY_RIGHT ||
         k->scancode == KEY_UP || k->scancode == KEY_DOWN)) {
        g_win_used = true;
        WmSnapKey(WmActiveWindow(), k->scancode);
        return;
    }
    if (k->pressed && g_win_down && !k->extended && (k->ch == 'd' || k->ch == 'D')) {
        g_win_used = true;
        WmShowDesktopToggle();
        return;
    }
    if (k->pressed && UmGuiHotkey(k->scancode, k->extended,
            (k->alt ? 1u : 0) | (k->ctrl ? 2u : 0) |
            (k->shift ? 4u : 0) | (g_win_down ? 8u : 0), repeat)) {
        if (g_win_down) g_win_used = true;
        return;
    }
    WmKey(k);
}

/* Window-manager + shell event loop (runs as the 'desktop' kernel thread).
 * Polls PS/2, moves the cursor with save-under, routes input, and
 * recomposites whenever something changed (or once per minute for the
 * clock). */
/* Raw Input (gamepad.h's PAD_RAW_MOUSE and PAD_RAW_KEYBOARD): each mouse
 * event as Windows' RAWMOUSE, with the buttons that went down or up as
 * RI_MOUSE_* flags and a wheel's turn; a turn of the horizontal wheel is
 * a block of its own (the two share usButtonData) */
static void raw_mouse(const InputEvent *ev)
{
    static UINT8 held;
    PadRawMouse m;
    memset(&m, 0, sizeof(m));
    m.flags = ev->absolute ? 1 : 0;                 /* MOUSE_MOVE_ABSOLUTE */
    m.x = ev->dx;
    m.y = ev->dy;
    UINT8 now = ev->buttons & 0x1F, changed = now ^ held;
    for (int b = 0; b < 5; b++)                     /* left, right, middle, back, forward: down 1, up 2 */
        if (changed & (1u << b)) m.button_flags |= (UINT16)((now & (1u << b) ? 1u : 2u) << (2 * b));
    held = now;
    m.raw_buttons = now;
    if (ev->dz) { m.button_flags |= 0x0400; m.button_data = (INT16)(ev->dz * 120); }   /* RI_MOUSE_WHEEL */
    if (m.flags || m.x || m.y || m.button_flags) PadRawInput(PAD_RAW_MOUSE, &m, sizeof(m));
    if (ev->dw) {
        memset(&m, 0, sizeof(m));
        m.button_flags = 0x0800;                    /* RI_MOUSE_HWHEEL */
        m.button_data = (INT16)(ev->dw * 120);
        m.raw_buttons = now;
        PadRawInput(PAD_RAW_MOUSE, &m, sizeof(m));
    }
}

/* ... and each key as RAWKEYBOARD, with the message a program's window
 * gets for it (um_gui.c's gui_key) */
static void raw_key(const InputEvent *ev, const KeyEvent *k)
{
    PadRawKey r;
    memset(&r, 0, sizeof(r));
    r.make = ev->scancode;
    r.flags = (UINT16)((ev->pressed ? 0 : 1) | (ev->extended ? 2 : 0));   /* RI_KEY_BREAK, RI_KEY_E0 */
    r.vkey = (UINT16)(UmScancodeToVk(ev->scancode, ev->extended) & 0xFF);
    bool sys = k && !k->altgr && ((k->alt && !k->ctrl) || r.vkey == 0x12 || r.vkey == 0x79);
    r.message = ev->pressed ? (sys ? 0x0104 : 0x0100) : (sys ? 0x0105 : 0x0101);
    PadRawInput(PAD_RAW_KEYBOARD, &r, sizeof(r));
}

/* Watchdog (called from the timer tick): when the desktop loop has not come
 * round for 3 seconds, log where its thread is, once per stall. */
static Thread *volatile g_desktop_kt;

void DesktopWatchdog(UINT64 now)
{
    static UINT64 reported;
    Thread *kt = g_desktop_kt;
    if (!kt || g_sleeping || now - g_desktop_beat < 300 || reported == g_desktop_beat) return;
    reported = g_desktop_beat;
    bkl_stall_check();
    extern char __text_end[];
    Thread *who[2] = { kt, DesktopLockOwner() };
    for (int i = 0; i < 2; i++) {
        Thread *th = who[i];
        if (!th || (i && th == kt)) continue;
        kprintf("[WATCHDOG] %s: '%s' (TID %llu, state %d); kernel return addresses:\n",
                i ? "the desktop lock is held by" : "the desktop has not responded for 3 s", th->name,
                (unsigned long long)th->tid, th->state);
        if (th->state == THREAD_WAITING && th->in_sleepers) {
            /* A timed sleep that did not end: whose timer, and when it was
             * due (a Hyper-V host showed the desktop asleep for 3 s) */
            UINT64 tsc = rdtsc(), armed = sched_timer_armed(th->sleep_cpu);
            kprintf("[WATCHDOG]   asleep on CPU %u (tick %s) until tick %llu, now %llu; its timer is armed %lld ms from now\n",
                    th->sleep_cpu, sched_tick_stopped(th->sleep_cpu) ? "stopped" : "running",
                    (unsigned long long)th->wake_tick, (unsigned long long)now,
                    g_tsc_per_tick ? (long long)(armed - tsc) / (long long)(g_tsc_per_tick / 10) : 0);
        }
        UINT64 *sp = (UINT64 *)(uintptr_t)th->context.rsp;
        UINT64 *top = (UINT64 *)((uintptr_t)th->kernel_stack + th->stack_size);
        for (int n = 0; sp < top && n < 24; sp++)
            if (*sp >= 0xffffffff80000000ull && *sp < (UINT64)(uintptr_t)__text_end) { kprintf("  %llx\n", *sp); n++; }
    }
}

void WmInputRun(void *arg)
{
    (void)arg;
    if (!g_ready) return;
    g_desktop_kt = sched_current();

    /* Started from the installation disc: offer to install */
    bool services = false;
    bool tracing = SetupDesktopTrace();
    if (SetupIsLive()) AppLaunch(APP_SETUP);
    else {
        /* Installed and started for the first time: the first-boot setup */
        bool welcome = WelcomeNeeded();
        if (tracing) kprintf("[DESKTOP TRACE] First-boot wizard required: %s\n", welcome ? "yes" : "no");
        if (welcome) WelcomeFirstBoot();
        /* The sign-in screen when an account must be chosen or its
         * password typed (logon.c); the automatic services start once an
         * account is signed in, running as it (services.c) */
        bool auto_signin = LogonStart();
        if (tracing)
            kprintf("[DESKTOP TRACE] Logon initialized: automatic %u, active %u, session %u\n",
                    (unsigned)auto_signin, (unsigned)LogonActive(), um_session_rid());
        services = true;
    }
    VirtioInputInit();                          /* touch screens (polled here) */
#ifdef NOVA_WM_SURFACES_ONLY
    if (!WmOrdinaryDesktop()) WmComposite();
#else
    WmComposite();
#endif
    WmCursorShow(GdiScreenW() / 2, GdiScreenH() / 2);

    bool   prev_left = false, prev_right = false, prev_mid = false;
    UINT8  prev_side = 0;
    UINT64 last_press = 0;
    int    last_px = -100, last_py = -100;
    UINT32 pen_serial = 0;                      /* the pen's last packet */
    bool   pen_near = false;                    /* ... said it was in range */

    bool   signed_in = false;                   /* the first sign-in happened */
    UINT64 last_frame_tick = 0;
    UINT64 trace_at = tracing ? sched_ticks() + 500 : 0;
    UINT64 graphics_start[DISPLAY_STATS];
    if (tracing) DisplayStats(graphics_start);
    bool trace_shell = false;
    bool trace_f10_down = false;
    for (;;) {
        g_desktop_beat = sched_ticks();
        /* The window system's lock; the file system's (which program
         * threads take around file access) only for what may use files */
        DesktopLockAlone();
        LogonPoll();
        ConsentPoll();                          /* (a program asking to run as administrator) */
        bool desktop_available = !SetupIsLive() && !RecoverySafeMode() && !LogonActive() && !UmScanoutProtecting();
        UmWmRolePoll(desktop_available && !DesktopBasicGraphics());
        UmDesktopShellPoll(desktop_available);
        UmSecureShellPoll();
        WmGeometryMaintain();
        if (services && LogonTakeFirstSignIn()) {
            signed_in = true;
            RamNode *svc = RamfsResolve(NULL, "\\Windows\\System32\\services.exe");
            if (!svc || !UmSpawnService(svc, "services /autostart", svc->parent))
                kprintf("[SVC] Cannot start services.exe: %s\n", svc ? "out of memory" : "not installed");
        }
        /* an update's first start counts as good once this loop answers
         * with someone signed in or the sign-in screen up (fs/update.h) */
        if (!SetupUsbDesktopTrace()) UpdateDesktopTurn(signed_in || LogonActive());
        ps2_poll();
        VirtioInputPoll();
        monitors_poll();
        if (DisplayTakeMoved()) {               /* (Hyper-V's video memory went elsewhere: hv_video.c) */
            UmWmDisplayReset();
            WmCursorHide();
            relayout(GdiScreenW(), GdiScreenH(), GdiScale());
        }
        power_poll();
        if (WallpaperChanged()) {
            WallpaperAdoptPending();
            WmInvalidateBackground();
        }

        InputEvent ev;
        bool input = InputPoll(&ev), files = input;
        if (files) FsLock();                    /* (a click may open a file) */
        for (; input; input = InputPoll(&ev)) {
            bool protecting = UmScanoutProtecting();
            if (ev.type == INPUT_KEY) {
                UINT32 kix = (UINT32)(ev.scancode & 0x7F) | (ev.extended ? 0x80u : 0);
                UINT8 bit = (UINT8)(1u << (kix % 8));
                if (protecting || (g_transition_keys[kix / 8] & bit)) {
                    KeyEvent discard;
                    (void)InputTranslateKey(&ev, &discard);
                    if (ev.pressed) g_transition_keys[kix / 8] |= bit;
                    else {
                        g_transition_keys[kix / 8] &= (UINT8)~bit;
                        g_secure_keys[kix / 8] &= (UINT8)~bit;
                        g_secure_stale[kix / 8] &= (UINT8)~bit;
                        if (ev.extended && ev.scancode == KEY_LWIN) g_win_down = false;
                    }
                    continue;
                }
            }
            if (protecting) {
                if (ev.type == INPUT_MOUSE) {
                    prev_left = (ev.buttons & MOUSE_LEFT) != 0;
                    prev_right = (ev.buttons & MOUSE_RIGHT) != 0;
                    prev_mid = (ev.buttons & MOUSE_MIDDLE) != 0;
                    prev_side = ev.buttons & (MOUSE_X1 | MOUSE_X2);
                }
                continue;
            }
            WmGeometryFence(NULL);
            if (ev.type == INPUT_MOUSE && LogonActive()) {
                raw_mouse(&ev);
                if (ev.absolute) WmCursorMoveAbs(ev.dx, ev.dy);
                else if (ev.dx || ev.dy) WmCursorMoveBy(ev.dx, ev.dy);
                int x = WmCursorX(), y = WmCursorY();
                WmMouseMovePhysical(x, y, false);
                WmSetButtons(ev.buttons & 0x1F);
                if (ev.dz) WmMouseOther(x, y, WM_MOUSE_WHEEL, ev.dz);
                if (ev.dw) WmMouseOther(x, y, WM_MOUSE_HWHEEL, ev.dw);
                bool left = (ev.buttons & MOUSE_LEFT) != 0;
                bool right = (ev.buttons & MOUSE_RIGHT) != 0;
                bool mid = (ev.buttons & MOUSE_MIDDLE) != 0;
                if (left && !prev_left) WmMouseButton(x, y, WM_MOUSE_DOWN, false);
                else if (!left && prev_left) WmMouseButton(x, y, WM_MOUSE_UP, false);
                if (right && !prev_right) WmMouseOther(x, y, WM_MOUSE_RDOWN, 0);
                else if (!right && prev_right) WmMouseOther(x, y, WM_MOUSE_RUP, 0);
                if (mid && !prev_mid) WmMouseOther(x, y, WM_MOUSE_MDOWN, 0);
                else if (!mid && prev_mid) WmMouseOther(x, y, WM_MOUSE_MUP, 0);
                prev_left = left;
                prev_right = right;
                prev_mid = mid;
                prev_side = ev.buttons & (MOUSE_X1 | MOUSE_X2);
            } else if (ev.type == INPUT_MOUSE && ConsentActive()) {   /* the consent surface owns its input */
                if (ev.absolute) WmCursorMoveAbs(ev.dx, ev.dy);
                else if (ev.dx || ev.dy) WmCursorMoveBy(ev.dx, ev.dy);
                bool left = (ev.buttons & MOUSE_LEFT) != 0;
                if (left && !prev_left) ConsentPress(WmCursorX(), WmCursorY());
                prev_left = left;
                prev_right = (ev.buttons & MOUSE_RIGHT) != 0;
                prev_mid = (ev.buttons & MOUSE_MIDDLE) != 0;
            } else if (ev.type == INPUT_MOUSE) {
                bool plain_left = !ev.from_pen && ev.buttons == MOUSE_LEFT &&
                                  !prev_right && !prev_mid && !prev_side && !ev.dz && !ev.dw;
                /* A standalone press can defer to the peer at the end of this record.
                 * The next input fences it before updating buttons or sending release. */
                bool plain_right = !ev.from_pen && ev.buttons == MOUSE_RIGHT &&
                                   !prev_left && !prev_mid && !prev_side && !ev.dz && !ev.dw;
                bool plain_release = !ev.from_pen && !ev.buttons &&
                                     !prev_right && !prev_mid && !prev_side && !ev.dz && !ev.dw;
                bool delegate_motion = plain_left && prev_left;
                raw_mouse(&ev);
                UmSetInputPen(ev.from_pen ? pen_serial : 0);    /* (programs get WM_POINTER* for a pen's) */
                if (ev.absolute) {
                    WmCursorMoveAbs(ev.dx, ev.dy);
                    WmMouseMovePhysical(WmCursorX(), WmCursorY(), delegate_motion);
                } else if (ev.dx || ev.dy) {
                    WmCursorMoveBy(ev.dx, ev.dy);
                    WmMouseMovePhysical(WmCursorX(), WmCursorY(), delegate_motion);
                }
                bool left = (ev.buttons & MOUSE_LEFT) != 0;
                bool right = (ev.buttons & MOUSE_RIGHT) != 0;
                bool mid = (ev.buttons & MOUSE_MIDDLE) != 0;
                int  x = WmCursorX(), y = WmCursorY();
                WmSetButtons(ev.buttons & 0x1F);
                if (ev.dz) WmMouseOther(x, y, WM_MOUSE_WHEEL, ev.dz);
                if (ev.dw) WmMouseOther(x, y, WM_MOUSE_HWHEEL, ev.dw);
                if (mid != prev_mid) WmMouseOther(x, y, mid ? WM_MOUSE_MDOWN : WM_MOUSE_MUP, 0);
                prev_mid = mid;
                UINT8 side = ev.buttons & (MOUSE_X1 | MOUSE_X2);
                for (int b = 0; b < 2; b++) {           /* back, forward */
                    UINT8 bit = b ? MOUSE_X2 : MOUSE_X1;
                    if ((side ^ prev_side) & bit) WmMouseOther(x, y, side & bit ? WM_MOUSE_XDOWN : WM_MOUSE_XUP, b + 1);
                }
                prev_side = side;
                if (left && !prev_left) {
                    UINT64 now = sched_ticks();
                    bool dbl = now - last_press <= 45 &&
                               x - last_px <= 4 && last_px - x <= 4 &&
                               y - last_py <= 4 && last_py - y <= 4;
                    last_press = dbl ? 0 : now;     /* no triple-click */
                    last_px = x; last_py = y;
                    desktop_press(x, y, dbl, plain_left);
                } else if (!left && prev_left) {
                    WmMouseButton(x, y, WM_MOUSE_UP, plain_release);
                }
                if (right && !prev_right && !left)
                    (void)WmMouseRightPress(x, y, plain_right);
                if (!right && prev_right) WmMouseOther(x, y, WM_MOUSE_RUP, 0);
                prev_left = left;
                prev_right = right;
                UmSetInputPen(0);
            } else if (ev.type == INPUT_TOUCH) {
                if (!LogonActive() && !ConsentActive()) touch_event(&ev);
            } else if (ev.type == INPUT_PEN) {
                pen_serial = TabletPacketIn(&ev);
                if (!ev.pressed && pen_near) {
                    /* out of range: no pointer motion comes, so the window it
                     * was over gets one more move, tagged, for WM_POINTERLEAVE */
                    UmSetInputPen(pen_serial);
                    WmMouseMove(WmCursorX(), WmCursorY());
                    UmSetInputPen(0);
                }
                pen_near = ev.pressed != 0;
            } else if (ev.type == INPUT_KEY) {
                KeyEvent k;
                bool key = InputTranslateKey(&ev, &k);
                if (tracing && key && k.scancode == KEY_F10) {
                    if (k.pressed && !trace_f10_down)
                        kprintf("[DESKTOP TRACE] F10: Ctrl %u, Alt %u, extended %u, sign-in %u, consent %u\n",
                                (unsigned)k.ctrl, (unsigned)k.alt, (unsigned)k.extended,
                                (unsigned)LogonActive(), (unsigned)ConsentActive());
                    trace_f10_down = k.pressed;
                }
                if (LogonActive()) {                    /* (the keyboard too) */
                    if (key && k.extended && k.scancode == KEY_LWIN && !k.pressed) g_win_down = false;   /* (Win+L's) */
                    if (key) { system_key(&k); WmKey(&k); }
                    continue;
                }
                /* (the secure desktop: only the dialog hears it, and a key
                 * pressed there is its until released, repeats too, so
                 * Alt+Y types no y once the dialog has gone and a held
                 * Alt+N or Enter does not answer the next one) */
                UINT32 kix = (UINT32)(ev.scancode & 0x7F) | (ev.extended ? 0x80u : 0);
                UINT8 bit = (UINT8)(1u << (kix % 8));
                bool held_here = (g_secure_keys[kix / 8] & bit) != 0, on = ConsentActive();
                if (on && ConsentSerial() != g_secure_seen) {   /* (a new prompt: keys held from the last one are not its) */
                    for (int i = 0; i < 32; i++) g_secure_stale[i] = g_secure_keys[i];
                    g_secure_seen = ConsentSerial();
                }
                if (on || held_here) {
                    bool stale = (g_secure_stale[kix / 8] & bit) != 0;
                    if (ev.pressed) g_secure_keys[kix / 8] |= bit;
                    else { g_secure_keys[kix / 8] &= (UINT8)~bit; g_secure_stale[kix / 8] &= (UINT8)~bit; }
                    if (key && k.extended && k.scancode == KEY_LWIN && !k.pressed) g_win_down = false;
                    if (key && !(stale && k.pressed)) ConsentKey(&k);   /* (no repeats of a key pressed before it opened) */
                    continue;
                }
                raw_key(&ev, key ? &k : NULL);
                if (key) desktop_key(&k);
            }
        }
        if (files) FsUnlock();

        WmTick();                               /* (takes the file-system lock as needed) */
        UmPoll();                               /* reclaim exited programs */
        NetworkPromptPoll();                    /* (the firewall: which network it is on) */
        UmUpdateForeground();                   /* (the active window's process) */
        KbdCurrent();                           /* follow a program's change to the keyboard layout */

#ifdef NOVA_WM_SCENE_TEST
        UmWmSceneMaintain();
#endif
#ifdef NOVA_WM_GL_PROBE
        if (!SetupIsLive() && !DesktopBasicGraphics() && !LogonActive() && !ConsentActive())
            UmScanoutGlPresenterCheck(um_session_rid());
#endif
#ifdef NOVA_WM_SCANOUT_DIAG
        if (!SetupIsLive() && !DesktopBasicGraphics() && !LogonActive() && !ConsentActive())
            UmScanoutDiagnosticRequest(um_session_rid());
#endif
        UINT64 now = sched_ticks();
        if (tracing && !trace_shell && UmDesktopShellVisible()) {
            trace_shell = true;
            kprintf("[DESKTOP TRACE] Desktop shell window is visible\n");
        }
        if (trace_at && now >= trace_at) {
            trace_at = 0;
            kprintf("[DESKTOP TRACE] After 5 s: %d windows, shell %u, Ring 3 frame accepted %u, pending draw %u, basic graphics %u\n",
                    WmWindowCount(), (unsigned)UmDesktopShellVisible(), (unsigned)UmWmDisplayActive(),
                    (unsigned)WmNeedsRedraw(), (unsigned)DesktopBasicGraphics());
            UINT64 stats[DISPLAY_STATS];
            DisplayStats(stats);
            kprintf("[DESKTOP GRAPHICS] after 5 s: output=%s CPU screen copy=%llu bytes, virtio upload=%llu bytes, virtio direct=%llu frames\n",
                    DisplayDriverName(),
                    (unsigned long long)(stats[DISPLAY_STAT_SCREEN] - graphics_start[DISPLAY_STAT_SCREEN]),
                    (unsigned long long)(stats[DISPLAY_STAT_TO_HOST_2D] - graphics_start[DISPLAY_STAT_TO_HOST_2D]),
                    (unsigned long long)(stats[DISPLAY_STAT_DIRECT_FRAMES] - graphics_start[DISPLAY_STAT_DIRECT_FRAMES]));
        }
        if (WmNeedsRedraw() && !UmWmDisplayActive() &&
            (!DesktopBasicGraphics() || now - last_frame_tick >= 4)
#ifdef NOVA_WM_SCENE_TEST
            && !UmWmSceneRecovery()
#endif
#ifdef NOVA_WM_SURFACES_ONLY
            && WmKernelCompositionAllowed()
#endif
        ) {
            /* Drawing needs only the desktop lock (built-in apps' painters
             * take the big one back, see WND.paint_lock_free): the other
             * CPUs keep entering the kernel meanwhile.  What draws from
             * files (icons, the desktop's files, Start, most built-in
             * apps' painters) takes the file-system lock itself, only for
             * that: a whole redraw takes 50-100 ms in QEMU without KVM,
             * which file services would otherwise wait out */
            bkl_release();
            WmComposite();              /* redraws the pointer too */
            last_frame_tick = now;
            bkl_acquire();
        }
        DesktopUnlockAlone();
        /* Sleep until the next tick (10 ms: input is collected at the
         * tick) instead of spinning.  Sleeping in the scheduler, not
         * halting the CPU, leaves the CPU to its idle thread, which takes
         * work from busy CPUs meanwhile. */
        sched_sleep_tick();
    }
}
