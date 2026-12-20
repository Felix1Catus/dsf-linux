/* DSFRemaster - window handling for native-resolution output while the game renders at a lower resolution.
 *
 * The game believes its client area is gameW x gameH. We keep that illusion at every client-space boundary
 * (GetClientRect, ScreenToClient, ClientToScreen, mouse messages, WM_SIZE) and map through the destination
 * rectangle the upscaled image occupies on screen. Screen-space APIs (GetCursorPos, SetCursorPos, ClipCursor)
 * stay real, so everything composes consistently. Hooks are installed in Driver.exe and DfEngine.dll imports. */
#include "common.h"
#include <windowsx.h>

HWND g_hwnd;
static Monitor s_mon;
static volatile int s_map;
static int s_borderless;
static WNDPROC s_gameProc;
static int s_subclassed;

static BOOL (WINAPI *o_GetClientRect)(HWND, LPRECT);
static BOOL (WINAPI *o_ScreenToClient)(HWND, LPPOINT);
static BOOL (WINAPI *o_ClientToScreen)(HWND, LPPOINT);
static BOOL (WINAPI *o_SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
static BOOL (WINAPI *o_MoveWindow)(HWND, int, int, int, int, BOOL);
static LONG (WINAPI *o_SetWindowLongA)(HWND, int, LONG);

int monitor_native(HMONITOR mon, Monitor *out) {
    MONITORINFOEXA mi; mi.cbSize = sizeof mi;
    if (!mon) mon = MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoA(mon, (MONITORINFO *)&mi)) return 0;
    DEVMODEA dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    /* registry mode = the desktop resolution, even while a fullscreen mode is active */
    if (!EnumDisplaySettingsA(mi.szDevice, ENUM_REGISTRY_SETTINGS, &dm) || !dm.dmPelsWidth) {
        dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return 0;
    }
    out->x = mi.rcMonitor.left; out->y = mi.rcMonitor.top;
    out->w = (int)dm.dmPelsWidth; out->h = (int)dm.dmPelsHeight;
    out->hz = dm.dmDisplayFrequency > 1 ? (int)dm.dmDisplayFrequency : 60;
    return out->w > 0 && out->h > 0;
}

static int mine(HWND h) { return s_map && h && h == g_hwnd && g_post.gameW; }

/* screen -> game client */
static void to_game(POINT *p) {
    int dw = g_post.dest.right - g_post.dest.left, dh = g_post.dest.bottom - g_post.dest.top;
    if (dw <= 0 || dh <= 0) return;
    p->x = MulDiv(p->x - s_mon.x - g_post.dest.left, (int)g_post.gameW, dw);
    p->y = MulDiv(p->y - s_mon.y - g_post.dest.top, (int)g_post.gameH, dh);
}
/* game client -> screen */
static void to_screen(POINT *p) {
    int dw = g_post.dest.right - g_post.dest.left, dh = g_post.dest.bottom - g_post.dest.top;
    if (!g_post.gameW || !g_post.gameH) return;
    p->x = MulDiv(p->x, dw, (int)g_post.gameW) + g_post.dest.left + s_mon.x;
    p->y = MulDiv(p->y, dh, (int)g_post.gameH) + g_post.dest.top + s_mon.y;
}

static BOOL WINAPI hk_GetClientRect(HWND h, LPRECT r) {
    if (mine(h) && r) { r->left = r->top = 0; r->right = (LONG)g_post.gameW; r->bottom = (LONG)g_post.gameH; return TRUE; }
    return o_GetClientRect(h, r);
}
static BOOL WINAPI hk_ScreenToClient(HWND h, LPPOINT p) {
    if (mine(h) && p) { to_game(p); return TRUE; }
    return o_ScreenToClient(h, p);
}
static BOOL WINAPI hk_ClientToScreen(HWND h, LPPOINT p) {
    if (mine(h) && p) { to_screen(p); return TRUE; }
    return o_ClientToScreen(h, p);
}
static BOOL WINAPI hk_SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT f) {
    if (mine(h) && s_borderless) {
        if (!(f & SWP_NOMOVE)) { x = s_mon.x; y = s_mon.y; }
        if (!(f & SWP_NOSIZE)) { cx = s_mon.w; cy = s_mon.h; }
    }
    return o_SetWindowPos(h, after, x, y, cx, cy, f);
}
static BOOL WINAPI hk_MoveWindow(HWND h, int x, int y, int cx, int cy, BOOL repaint) {
    if (mine(h) && s_borderless) { x = s_mon.x; y = s_mon.y; cx = s_mon.w; cy = s_mon.h; }
    return o_MoveWindow(h, x, y, cx, cy, repaint);
}
static LONG WINAPI hk_SetWindowLongA(HWND h, int idx, LONG v) {
    if (h && h == g_hwnd && s_subclassed && idx == GWL_WNDPROC) {
        LONG prev = (LONG)(LONG_PTR)s_gameProc; s_gameProc = (WNDPROC)(LONG_PTR)v; return prev;
    }
    if (mine(h) && s_borderless) {
        if (idx == GWL_STYLE) v = (v & WS_VISIBLE) | WS_POPUP;
        else if (idx == GWL_EXSTYLE) v &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
    }
    return o_SetWindowLongA(h, idx, v);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (mine(h)) {
        switch (m) {
        case WM_MOUSEMOVE: case WM_MOUSEHOVER:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK: {
            POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            o_ClientToScreen(h, &p);
            to_game(&p);
            l = MAKELPARAM((WORD)(short)p.x, (WORD)(short)p.y);
            break;
        }
        case WM_SIZE:
            if (w != SIZE_MINIMIZED) l = MAKELPARAM(g_post.gameW, g_post.gameH);
            break;
        }
    }
    return CallWindowProcA(s_gameProc, h, m, w, l);
}

void window_attach(HWND hwnd, int borderless, const Monitor *mon) {
    if (!hwnd) return;
    if (hwnd != g_hwnd) s_subclassed = 0;
    g_hwnd = hwnd; s_mon = *mon; s_borderless = borderless;
    if (!s_subclassed) {
        s_gameProc = (WNDPROC)(LONG_PTR)o_SetWindowLongA(hwnd, GWL_WNDPROC, (LONG)(LONG_PTR)wndproc);
        s_subclassed = s_gameProc != NULL;
        LOGI("Window %p subclassed (%s)", (void *)hwnd, s_subclassed ? "ok" : "failed");
    }
    if (borderless) {
        LONG st = GetWindowLongA(hwnd, GWL_STYLE);
        o_SetWindowLongA(hwnd, GWL_STYLE, (st & WS_VISIBLE) | WS_POPUP);
        LONG ex = GetWindowLongA(hwnd, GWL_EXSTYLE);
        o_SetWindowLongA(hwnd, GWL_EXSTYLE, ex & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE | WS_EX_TOPMOST));
        o_SetWindowPos(hwnd, HWND_NOTOPMOST, mon->x, mon->y, mon->w, mon->h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        LOGI("Borderless window at (%d,%d) %dx%d", mon->x, mon->y, mon->w, mon->h);
    }
}

void window_set_mapping(int active) { s_map = active; }

void window_install(HMODULE exe, HMODULE dfe) {
    HMODULE u = GetModuleHandleA("user32.dll");
    o_GetClientRect   = (void *)GetProcAddress(u, "GetClientRect");
    o_ScreenToClient  = (void *)GetProcAddress(u, "ScreenToClient");
    o_ClientToScreen  = (void *)GetProcAddress(u, "ClientToScreen");
    o_SetWindowPos    = (void *)GetProcAddress(u, "SetWindowPos");
    o_MoveWindow      = (void *)GetProcAddress(u, "MoveWindow");
    o_SetWindowLongA  = (void *)GetProcAddress(u, "SetWindowLongA");
    if (g_cfg.dispMode == DISP_OFF) return;
    HMODULE mods[2] = { exe, dfe };
    int n = 0;
    for (int i = 0; i < 2; i++) {
        if (!mods[i]) continue;
        void *dummy;
        n += iat_hook(mods[i], "user32.dll", "GetClientRect", 0, (void *)hk_GetClientRect, (dummy = NULL, &dummy));
        n += iat_hook(mods[i], "user32.dll", "ScreenToClient", 0, (void *)hk_ScreenToClient, (dummy = NULL, &dummy));
        n += iat_hook(mods[i], "user32.dll", "ClientToScreen", 0, (void *)hk_ClientToScreen, (dummy = NULL, &dummy));
        n += iat_hook(mods[i], "user32.dll", "SetWindowPos", 0, (void *)hk_SetWindowPos, (dummy = NULL, &dummy));
        n += iat_hook(mods[i], "user32.dll", "MoveWindow", 0, (void *)hk_MoveWindow, (dummy = NULL, &dummy));
        n += iat_hook(mods[i], "user32.dll", "SetWindowLongA", 0, (void *)hk_SetWindowLongA, (dummy = NULL, &dummy));
    }
    LOGI("Window hooks installed: %d import slots", n);
}
