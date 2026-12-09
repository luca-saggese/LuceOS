/*
 * desktop.h — kernel window/input and display services.
 * Ordinary desktop UI is owned by the Ring 3 nova_shell.exe.
 */

#pragma once

#include "../include/types.h"
#include "../gdi/gdi.h"

/* Initialize the kernel window system services after WmInitialize() and
 * GdiInitialize(). */
void DesktopInitialize(void);

/* Render exactly one composited frame (wallpaper + windows + shell). */

/* Kernel input/WM event loop. Polls devices, routes input and services
 * protected transitions; ordinary desktop UI runs in Ring 3. */
void WmInputRun(void *arg);

/* Save drive C: and restart the PC */
void DesktopRestart(void);

/* Shut down, restart or sleep from any thread: the desktop loop saves
 * drive C: and does it (NtShutdownSystem, ExitWindowsEx, SetSuspendState).
 * POWER_SLEEP waits until the machine is awake again and returns whether
 * it slept; the others return at once. */
enum { POWER_NONE, POWER_SHUTDOWN, POWER_RESTART, POWER_SLEEP, POWER_HALT };
bool DesktopPowerRequest(int what);

/* Switch the screen to @w x @h (a mode the display driver lists) and lay
 * the desktop and its windows out again.  False: the mode is not
 * supported (nothing changed).  Takes the desktop lock. */
bool DesktopSetDisplayMode(int w, int h);
/* Make @w x @h the mode NovaOS returns to and boots in (saved in the
 * registry, where Windows keeps it: ...\Control\Video\...\DefaultSettings.*) */
void DesktopSaveDisplayMode(int w, int h);
/* At boot, before the desktop starts: switch every display to its saved
 * mode if the adapter has it, and place the other monitors where they
 * were arranged */
void DesktopRestoreDisplayMode(void);

/* The same for display @head (hal/display.h; 0 is the primary) */
bool DesktopSetHeadMode(int head, int w, int h);
void DesktopSaveHeadMode(int head, int w, int h);
/* Arrange: put monitor @i (>= 1) with its top left at (x, y) on the
 * virtual desktop (logical px; gdi.h GdiSetMonitorOrigin) and lay
 * everything out again; @save keeps it in the registry
 * (...\Video\{NovaOS-Display}\000N, Attach.RelativeX/Y).  False if it
 * had to go elsewhere (it would overlap, or touch no other monitor). */
bool DesktopSetMonitorOrigin(int i, int x, int y, bool save);
/* The DPI DPI-aware programs see on display @head: 96 or 192 (gdi.h
 * GdiSetMonitorDpi); programs get WM_NOVA_DPI, and user32 sends
 * WM_DPICHANGED to the windows whose DPI changed.  @save keeps it in the
 * registry (...\Video\{NovaOS-Display}\000N, LogPixels) for the next boot. */
void DesktopSetMonitorDpi(int head, int dpi, bool save);

/* Returns true if the window system has a usable framebuffer. */
bool DesktopAvailable(void);
/* Simple native composition, without the desktop's expensive frame effects. */
bool DesktopBasicGraphics(void);

/* A protected kernel surface (logon/consent) covers @r. Desktop lock. */
bool DesktopOverlayCovers(GdiRect r);

/* Wallpaper / colour themes (Settings > Personalization) */
int         DesktopThemeCount(void);
const char *DesktopThemeName(int i);
int         DesktopTheme(void);
bool        DesktopAurora(void);          /* native apps may adapt to the Aurora palette */
void        DesktopSetTheme(int i);
/* Draw the picture at C: path @path (a PNG, wallpaper.h) as the wallpaper:
 * the Aurora theme with it in place of the city */
void        DesktopSetPicture(const char *path);
/* A miniature of theme @i's wallpaper in @r */
void        DesktopDrawThemePreview(int i, GdiRect r);
