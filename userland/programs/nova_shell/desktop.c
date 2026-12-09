/* Nova's desktop lifetime and canonical USER32 shell window. */
#include <windows.h>
#include <string.h>
#include "wallpaper.h"
#include "dock.h"
#include "start.h"
#include "desktop_icons.h"
#include "task_switcher.h"

enum { OPEN_FILE_EXPLORER_HOTKEY = 0x4e45 };
static BOOL files_hotkey_registered;

static void release_files_hotkey(HWND desktop)
{
    if (!files_hotkey_registered) return;
    UnregisterHotKey(desktop, OPEN_FILE_EXPLORER_HOTKEY);
    files_hotkey_registered = FALSE;
}

static void refresh_desktop(HWND desktop)
{
    ExplorerWallpaperRefresh(desktop);
    if (IsWindowVisible(desktop)) {
        if (!files_hotkey_registered)
            files_hotkey_registered = RegisterHotKey(desktop, OPEN_FILE_EXPLORER_HOTKEY,
                                                      MOD_WIN | MOD_NOREPEAT, 'E');
    } else {
        release_files_hotkey(desktop);
    }
    ExplorerDesktopIconsRefresh(desktop);
    ExplorerDockRefresh(desktop, ExplorerStartToggle);
    ExplorerStartRefresh(desktop);
    ExplorerTaskSwitcherRefresh(desktop);
}

static LRESULT CALLBACK ShellWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_HOTKEY && wp == OPEN_FILE_EXPLORER_HOTKEY) {
        if (files_hotkey_registered && IsWindowVisible(hwnd)) ExplorerDesktopOpenFiles();
        return 0;
    }
    if (msg == WM_HOTKEY && ExplorerStartHotkey(hwnd, wp)) return 0;
    if ((msg == WM_COMMAND || msg == WM_DRAWITEM) &&
        NovaWorkspaceControlMessage(hwnd, msg, wp, lp)) return TRUE;
    if (ExplorerTaskSwitcherMessage(hwnd, msg, wp)) return 0;
    if (msg == WM_PAINT && ExplorerWallpaperPaint(hwnd)) return 0;
    if (msg == WM_TIMER && wp == EXPLORER_DESKTOP_ICONS_TIMER) {
        ExplorerDesktopIconsTick(hwnd);
        return 0;
    }
    if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) &&
        ExplorerDesktopIconsClick(hwnd, msg, lp)) return 0;
    if (msg == WM_CONTEXTMENU && ExplorerDesktopContextMenu(hwnd, (HWND)wp, lp)) return 0;
    if ((msg == WM_MEASUREITEM || msg == WM_DRAWITEM) &&
        ExplorerDesktopMenuMessage(hwnd, msg, lp)) return TRUE;
    if (msg == WM_DISPLAYCHANGE || msg == WM_SETTINGCHANGE) {
        refresh_desktop(hwnd);
        return 0;
    }
    if (msg == WM_SHOWWINDOW && !wp) {
        release_files_hotkey(hwnd);
        ExplorerTaskSwitcherRelease(hwnd);
    }
    if (msg == WM_DESTROY) {
        release_files_hotkey(hwnd);
        ExplorerTaskSwitcherRelease(hwnd);
        ExplorerDesktopIconsRelease(hwnd);
        ExplorerStartRelease(hwnd);
        ExplorerDockRelease();
        ExplorerWallpaperRelease();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

#ifdef NOVA_SHELL_RING3
static BOOL decode_hex(const char *text, unsigned length, DWORD *value)
{
    DWORD decoded = 0;
    for (unsigned i = 0; i < length; ++i) {
        unsigned char c = text[i];
        if (c >= '0' && c <= '9') decoded = (decoded << 4) | (c - '0');
        else if (c >= 'a' && c <= 'f') decoded = (decoded << 4) | (c - 'a' + 10);
        else return FALSE;
    }
    *value = decoded;
    return TRUE;
}

static int informational_error(const char *code, const char *details)
{
    DWORD status;
    if (strlen(code) != 8 || !decode_hex(code, 8, &status)) return 1;
    WCHAR message[512];
    DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS,
                                  GetModuleHandleW(L"ntdll.dll"), status, 0,
                                  message, ARRAYSIZE(message), NULL);
    if (!length)
        length = (DWORD)wsprintfW(message, L"System error 0x%08lX.", (unsigned long)status);
    if (details) {
        size_t chars = strlen(details);
        if (chars % 4 || chars / 4 >= ARRAYSIZE(message) - length - 2) return 1;
        if (chars) {
            message[length++] = L'\n';
            message[length++] = L'\n';
            for (size_t i = 0; i < chars; i += 4) {
                DWORD ch;
                if (!decode_hex(details + i, 4, &ch)) return 1;
                message[length++] = ch ? (WCHAR)ch : L' ';
            }
            message[length] = 0;
        }
    }
    MessageBoxW(NULL, message, L"System Process - System Error", MB_OK | MB_ICONERROR);
    return 0;
}

int main(int argc, char **argv)
{
    extern int NovaSecureLogonMain(void);
    if (argc > 1 && !strcmp(argv[1], "--secure-logon")) return NovaSecureLogonMain();
    if (argc >= 3 && !strcmp(argv[1], "--informational-error"))
        return informational_error(argv[2], argc >= 4 ? argv[3] : NULL);
    HINSTANCE instance = GetModuleHandleW(NULL);
#else
int main(void)
{
    HINSTANCE instance = GetModuleHandleW(NULL);
#endif
    WNDCLASSW window_class = {
        .style = CS_DBLCLKS,
        .lpfnWndProc = ShellWindowProc,
        .hInstance = instance,
        .lpszClassName = L"NovaExplorerDesktop",
    };
    if (!RegisterClassW(&window_class)) return 1;

    /* The root owns shell lifetime while visible shell surfaces are migrated. */
    HWND root = CreateWindowExW(WS_EX_NOACTIVATE, window_class.lpszClassName, L"Program Manager",
                                WS_POPUP, 0, 0, 1, 1, NULL, NULL, instance, NULL);
    if (!root) return 1;
    if (!SetShellWindow(root)) {
        DestroyWindow(root);
        return 1;
    }

    refresh_desktop(root);
    MSG msg;
    BOOL result;
    while ((result = GetMessageW(&msg, NULL, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return result < 0 ? 1 : (int)msg.wParam;
}
