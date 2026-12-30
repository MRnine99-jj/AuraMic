#include "voicefloat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <commctrl.h>
#ifdef VF_STANDALONE
#include <shellapi.h>
#include <objbase.h>
#endif

#define VF_UI_CLASS L"AuraMicVoiceFloatGlassWnd"
#define VF_STRIP_CLASS L"AuraMicResizeStrip"
#define WM_VF_UPDATE       (WM_APP + 1)
#define WM_VF_CONFIG       (WM_APP + 2)
#define WM_VF_RESET        (WM_APP + 3)
#define WM_VF_SHOW_PILL     (WM_APP + 4)
#define WM_VF_TRAY          (WM_APP + 5)
#define WM_VF_OPEN_SETTINGS (WM_APP + 6)
#define WM_VF_CLEANUP_MAIN (WM_APP + 77)
#define VF_MAIN_SUBCLASS_ID ((UINT_PTR)0x41555241)

#define ID_TIMER_ANIM 1001
#define VF_TRAY_UID   100

/* Context menu IDs */
#define IDM_TOGGLE        2001
#define IDM_MODE_TOGGLE   2002
#define IDM_MODE_PTT      2003
#define IDM_INJ_CLIP      2004
#define IDM_INJ_UNI       2005
#define IDM_PROV_CUDA     2006
#define IDM_PROV_CPU      2007
#define IDM_ENG_NANO      2010
#define IDM_ENG_SV        2011
#define IDM_RESET_POS     2008
#define IDM_HIDE_FLOAT    2009
#define IDM_OPEN_SETTINGS 2020
#define IDM_AUTOSTART     2021
#define IDM_QUIT          2022
#define IDM_UNLOAD_MODEL  2023
#define IDM_MIC_DEFAULT   2100
#define IDM_MIC_BASE      2101
#define IDM_MIC_MAX       2131
#define IDM_SCENE_MUSIC   2201
#define IDM_SCENE_QUIET   2202
#define IDM_SCENE_FAST    2203
#define IDM_SCENE_ZERO    2204
#define IDM_THEME_STARLIGHT 2210
#define IDM_THEME_MECHA     2211

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif

typedef struct ACCENT_POLICY {
    int   AccentState;
    int   AccentFlags;
    DWORD GradientColor;
    int   AnimationId;
} ACCENT_POLICY;

typedef struct WINDOWCOMPOSITIONATTRIBDATA {
    int    Attrib;
    PVOID  pvData;
    SIZE_T cbData;
} WINDOWCOMPOSITIONATTRIBDATA;

typedef BOOL (WINAPI *SetWindowCompositionAttribute_t)(HWND, WINDOWCOMPOSITIONATTRIBDATA *);

static HANDLE g_ui_thread = NULL;
static HANDLE g_ui_ready_ev = NULL;
static DWORD  g_ui_tid = 0;
static HWND   g_hwnd = NULL;

static int   g_is_dark = 1;
static int   g_dragging = 0;
static int   g_moved = 0;
static int   g_ptt_active = 0;
static POINT g_drag_start_pt;
static RECT  g_drag_start_rect;
static int   g_hover = 0;
static int   g_tracking_leave = 0;
static DWORD g_anim_tick = 0;
static char  g_backdrop_mode[32] = "none";
static HICON g_icon_big = NULL;
static HICON g_icon_small = NULL;
static HWND  g_main_hwnd_adjusted = NULL;
static HWND  g_pending_main_hwnd = NULL;
static HWND  g_strips[4] = { NULL, NULL, NULL, NULL };
static HHOOK g_init_hook = NULL;
static volatile LONG g_hook_done = 0;
static int   g_strip_class_reg = 0;
static int   g_icon_logged = 0;
#ifdef VF_STANDALONE
static UINT  g_wm_taskbar_created = 0;
static int   g_tray_added = 0;
static HWND  g_settings_hwnd_last = NULL;
static int   g_settings_stamp_count = 0;

/* Minimal COM definitions for SHGetPropertyStoreForWindow (zero extra MinGW deps) */
typedef struct VF_PKEY {
    GUID  fmtid;
    DWORD pid;
} VF_PKEY;

typedef struct VF_PV {
    WORD   vt;
    WORD   r1, r2, r3;
    LPWSTR pwszVal;
    void  *pad;
} VF_PV;

typedef struct VF_IPropertyStore VF_IPropertyStore;
typedef struct VF_IPropertyStoreVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(VF_IPropertyStore *, const GUID *, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(VF_IPropertyStore *);
    ULONG   (STDMETHODCALLTYPE *Release)(VF_IPropertyStore *);
    HRESULT (STDMETHODCALLTYPE *GetCount)(VF_IPropertyStore *, DWORD *);
    HRESULT (STDMETHODCALLTYPE *GetAt)(VF_IPropertyStore *, DWORD, VF_PKEY *);
    HRESULT (STDMETHODCALLTYPE *GetValue)(VF_IPropertyStore *, const VF_PKEY *, VF_PV *);
    HRESULT (STDMETHODCALLTYPE *SetValue)(VF_IPropertyStore *, const VF_PKEY *, const VF_PV *);
    HRESULT (STDMETHODCALLTYPE *Commit)(VF_IPropertyStore *);
} VF_IPropertyStoreVtbl;
struct VF_IPropertyStore {
    const VF_IPropertyStoreVtbl *lpVtbl;
};

typedef HRESULT (WINAPI *SHGetPropertyStoreForWindow_t)(HWND, const GUID *, void **);

static const GUID VF_IID_IPropertyStore =
    { 0x886D8EEB, 0x8CF2, 0x4446, { 0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99 } };
static const VF_PKEY VF_PKEY_AUM_RELAUNCH_ICON =
    { { 0x9F4C2855, 0x9F79, 0x4B39, { 0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3 } }, 3 };
static const VF_PKEY VF_PKEY_AUM_RELAUNCH_NAME =
    { { 0x9F4C2855, 0x9F79, 0x4B39, { 0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3 } }, 4 };
static const VF_PKEY VF_PKEY_AUM_ID =
    { { 0x9F4C2855, 0x9F79, 0x4B39, { 0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3 } }, 5 };

static void set_win_str_prop(VF_IPropertyStore *ps, const VF_PKEY *key, const wchar_t *val) {
    VF_PV pv;
    ZeroMemory(&pv, sizeof(pv));
    pv.vt = 31; /* VT_LPWSTR */
    pv.pwszVal = (LPWSTR)val;
    ps->lpVtbl->SetValue(ps, key, &pv);
}

static void apply_icon_to_hwnd(HWND hwnd);

static BOOL CALLBACK stamp_settings_icon_proc(HWND hwnd, LPARAM lParam) {
    (void)lParam;
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t cls[64] = {0};
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
    wchar_t title[256] = {0};
    GetWindowTextW(hwnd, title, 256);
    if (wcsstr(title, L"爱弥斯灵声") == NULL) return TRUE;

    if (hwnd != g_settings_hwnd_last) {
        g_settings_hwnd_last = hwnd;
        g_settings_stamp_count = 0;
    }
    if (g_settings_stamp_count >= 4) return FALSE;

    if (g_icon_big || g_icon_small) {
        apply_icon_to_hwnd(hwnd);
    }

    if (g_settings_stamp_count == 0) {
        HMODULE sh32 = GetModuleHandleW(L"shell32.dll");
        if (sh32) {
            SHGetPropertyStoreForWindow_t fn =
                (SHGetPropertyStoreForWindow_t)GetProcAddress(sh32, "SHGetPropertyStoreForWindow");
            if (fn) {
                VF_IPropertyStore *ps = NULL;
                if (SUCCEEDED(fn(hwnd, &VF_IID_IPropertyStore, (void **)&ps)) && ps) {
                    wchar_t app_dir[MAX_PATH] = {0};
                    wchar_t icon_res[MAX_PATH + 16] = {0};
                    vf_get_app_dir_w(app_dir, MAX_PATH);
                    wchar_t icon_file[MAX_PATH] = {0};
                    swprintf_s(icon_file, MAX_PATH, L"%s\\auramic-aemeath.ico", app_dir);
                    if (GetFileAttributesW(icon_file) != INVALID_FILE_ATTRIBUTES) {
                        swprintf_s(icon_res, MAX_PATH + 16, L"%s,0", icon_file);
                    } else {
                        swprintf_s(icon_res, MAX_PATH + 16, L"%s\\auramic.ico,0", app_dir);
                    }
                    set_win_str_prop(ps, &VF_PKEY_AUM_ID, L"AuraMic.Aemeath.Settings");
                    set_win_str_prop(ps, &VF_PKEY_AUM_RELAUNCH_ICON, icon_res);
                    set_win_str_prop(ps, &VF_PKEY_AUM_RELAUNCH_NAME, L"AuraMic");
                    ps->lpVtbl->Commit(ps);
                    ps->lpVtbl->Release(ps);
                    vf_log(2, "[ui] stamped AUMID + taskbar icon on settings hwnd=%p", hwnd);
                }
            }
        }
    }
    g_settings_stamp_count++;
    return FALSE;
}

static void sync_standalone_settings_icon(void) {
    EnumWindows(stamp_settings_icon_proc, 0);
}
#endif

/* ── Load redesigned AuraMic .ico for taskbar, Alt+Tab, and pill ───────────── */
static void load_auramic_icons(void) {
    if (g_icon_big || g_icon_small) return;
    wchar_t dir[MAX_PATH] = {0};
    wchar_t ico_path[MAX_PATH] = {0};
#ifdef VF_STANDALONE
    vf_get_app_dir_w(dir, MAX_PATH);
    if (dir[0]) {
        swprintf_s(ico_path, MAX_PATH, L"%s\\auramic-aemeath.ico", dir);
        if (GetFileAttributesW(ico_path) == INVALID_FILE_ATTRIBUTES) {
            swprintf_s(ico_path, MAX_PATH, L"%s\\auramic.ico", dir);
            if (GetFileAttributesW(ico_path) == INVALID_FILE_ATTRIBUTES) ico_path[0] = L'\0';
        }
    }
#endif
    if (!ico_path[0]) {
        vf_get_plugin_dir_w(dir, MAX_PATH);
        if (!dir[0]) return;
        swprintf_s(ico_path, MAX_PATH, L"%s\\auramic.ico", dir);
    }

    int cx_big = GetSystemMetrics(SM_CXICON);
    int cy_big = GetSystemMetrics(SM_CYICON);
    int cx_sm  = GetSystemMetrics(SM_CXSMICON);
    int cy_sm  = GetSystemMetrics(SM_CYSMICON);
    if (cx_big <= 0) cx_big = 32;
    if (cy_big <= 0) cy_big = 32;
    if (cx_sm <= 0)  cx_sm = 16;
    if (cy_sm <= 0)  cy_sm = 16;

    g_icon_big = (HICON)LoadImageW(NULL, ico_path, IMAGE_ICON, cx_big, cy_big, LR_LOADFROMFILE);
    g_icon_small = (HICON)LoadImageW(NULL, ico_path, IMAGE_ICON, cx_sm, cy_sm, LR_LOADFROMFILE);
    if (g_icon_big || g_icon_small) {
        vf_log(2, "[ui] loaded auramic.ico big=%p(%dx%d) small=%p(%dx%d)",
               g_icon_big, cx_big, cy_big, g_icon_small, cx_sm, cy_sm);
    } else {
        vf_log(1, "[ui] auramic.ico not loaded (err=%lu)", GetLastError());
    }
}

static void destroy_auramic_icons(void) {
    if (g_icon_big) { DestroyIcon(g_icon_big); g_icon_big = NULL; }
    if (g_icon_small) { DestroyIcon(g_icon_small); g_icon_small = NULL; }
}

static void apply_icon_to_hwnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (g_icon_big) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_icon_big);
    }
    if (g_icon_small) {
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_icon_small);
    }
}

/* Forward declaration for dpi_px / get_window_dpi */
static int dpi_px(int px, UINT dpi);
static UINT get_window_dpi(HWND hwnd);

/* ── System Light/Dark detection ───────────────────────────────────────────── */
static int detect_system_dark(void) {
    HKEY hKey = NULL;
    DWORD val = 0, sz = sizeof(val), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        if (RegQueryValueExW(hKey, L"AppsUseLightTheme", NULL, &type, (LPBYTE)&val, &sz) == ERROR_SUCCESS &&
            type == REG_DWORD) {
            RegCloseKey(hKey);
            return (val == 0) ? 1 : 0;
        }
        RegCloseKey(hKey);
    }
    return 1; /* default Dark if key missing */
}

static void apply_dwm_glass(HWND hwnd, int is_dark) {
    MARGINS m = { -1, -1, -1, -1 };
    DwmExtendFrameIntoClientArea(hwnd, &m);

    int corner = 2; /* DWMWCP_ROUND */
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    int dark_val = is_dark ? 1 : 0;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark_val, sizeof(dark_val));

    int backdrop = 3; /* DWMSBT_TRANSIENTWINDOW = Windows 11 Acrylic */
    HRESULT hr = DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
    if (SUCCEEDED(hr)) {
        strcpy_s(g_backdrop_mode, sizeof(g_backdrop_mode), "win11_acrylic");
        return;
    }

    /* Fallback: SetWindowCompositionAttribute (Windows 10 / older builds) */
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        SetWindowCompositionAttribute_t fn =
            (SetWindowCompositionAttribute_t)GetProcAddress(u32, "SetWindowCompositionAttribute");
        if (fn) {
            ACCENT_POLICY pol = { 0 };
            pol.AccentState = 4; /* ACCENT_ENABLE_ACRYLICBLURBEHIND */
            pol.AccentFlags = 2;
            pol.GradientColor = is_dark ? 0x661C1814 : 0x77FFFFFF; /* AABBGGRR */
            WINDOWCOMPOSITIONATTRIBDATA data = { 19, &pol, sizeof(pol) };
            if (fn(hwnd, &data)) {
                strcpy_s(g_backdrop_mode, sizeof(g_backdrop_mode), "wca_acrylic");
                return;
            }
        }
    }
    strcpy_s(g_backdrop_mode, sizeof(g_backdrop_mode), "fallback");
}

/* ── Main-thread transparent 8px perimeter resize strips for Main Window ───── */
static int detect_text_scale_factor(void) {
    HKEY hKey = NULL;
    DWORD val = 100, sz = sizeof(val), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Accessibility",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        if (RegQueryValueExW(hKey, L"TextScaleFactor", NULL, &type, (LPBYTE)&val, &sz) == ERROR_SUCCESS &&
            type == REG_DWORD && val >= 50 && val <= 300) {
            RegCloseKey(hKey);
            return (int)val;
        }
        RegCloseKey(hKey);
    }
    return 100;
}

static void layout_resize_strips(HWND parent) {
    if (!parent || !IsWindow(parent)) return;
    RECT rc;
    if (!GetClientRect(parent, &rc)) return;
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    int t = 8;
    if (cw <= t * 2 || ch <= t * 2) return;

    /* 0=Top, 1=Bottom, 2=Left, 3=Right */
    if (g_strips[0] && IsWindow(g_strips[0]))
        SetWindowPos(g_strips[0], HWND_TOP, 0, 0, cw, t, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (g_strips[1] && IsWindow(g_strips[1]))
        SetWindowPos(g_strips[1], HWND_TOP, 0, ch - t, cw, t, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (g_strips[2] && IsWindow(g_strips[2]))
        SetWindowPos(g_strips[2], HWND_TOP, 0, t, t, ch - t * 2, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (g_strips[3] && IsWindow(g_strips[3]))
        SetWindowPos(g_strips[3], HWND_TOP, cw - t, t, t, ch - t * 2, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void destroy_resize_strips(void) {
    for (int i = 0; i < 4; i++) {
        if (g_strips[i] && IsWindow(g_strips[i])) {
            DestroyWindow(g_strips[i]);
        }
        g_strips[i] = NULL;
    }
}

static UINT calc_resize_dir(HWND strip, int *out_cursor_kind) {
    HWND parent = GetParent(strip);
    if (!parent) { if (out_cursor_kind) *out_cursor_kind = 0; return 0; }
    RECT cr;
    GetClientRect(parent, &cr);
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(parent, &pt);

    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    int corner = 20;
    int left   = (pt.x < corner);
    int right  = (pt.x >= cw - corner);
    int top    = (pt.y < corner);
    int bottom = (pt.y >= ch - corner);

    int id = (int)(INT_PTR)GetWindowLongPtrW(strip, GWLP_USERDATA);
    if (id == 0) top = 1;
    else if (id == 1) bottom = 1;
    else if (id == 2) left = 1;
    else if (id == 3) right = 1;

    if (top && left)     { if (out_cursor_kind) *out_cursor_kind = 1; return WMSZ_TOPLEFT; }
    if (top && right)    { if (out_cursor_kind) *out_cursor_kind = 2; return WMSZ_TOPRIGHT; }
    if (bottom && left)  { if (out_cursor_kind) *out_cursor_kind = 2; return WMSZ_BOTTOMLEFT; }
    if (bottom && right) { if (out_cursor_kind) *out_cursor_kind = 1; return WMSZ_BOTTOMRIGHT; }
    if (left)            { if (out_cursor_kind) *out_cursor_kind = 3; return WMSZ_LEFT; }
    if (right)           { if (out_cursor_kind) *out_cursor_kind = 3; return WMSZ_RIGHT; }
    if (top)             { if (out_cursor_kind) *out_cursor_kind = 4; return WMSZ_TOP; }
    if (bottom)          { if (out_cursor_kind) *out_cursor_kind = 4; return WMSZ_BOTTOM; }
    if (out_cursor_kind) *out_cursor_kind = 0;
    return 0;
}

static LRESULT CALLBACK strip_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_SETCURSOR: {
            int kind = 0;
            calc_resize_dir(hwnd, &kind);
            LPCWSTR cur = IDC_ARROW;
            if (kind == 1) cur = IDC_SIZENWSE;
            else if (kind == 2) cur = IDC_SIZENESW;
            else if (kind == 3) cur = IDC_SIZEWE;
            else if (kind == 4) cur = IDC_SIZENS;
            SetCursor(LoadCursorW(NULL, cur));
            return TRUE;
        }

        case WM_LBUTTONDOWN: {
            HWND parent = GetParent(hwnd);
            UINT dir = calc_resize_dir(hwnd, NULL);
            if (parent && dir) {
                ReleaseCapture();
                SendMessageW(parent, WM_SYSCOMMAND, (WPARAM)(SC_SIZE | dir), 0);
            }
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static LRESULT CALLBACK main_subclass_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                           UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    (void)uIdSubclass;
    (void)dwRefData;
    switch (msg) {
        case WM_SIZE: {
            LRESULT r = DefSubclassProc(hwnd, msg, wParam, lParam);
            layout_resize_strips(hwnd);
            return r;
        }

        case WM_GETMINMAXINFO: {
            LRESULT r = DefSubclassProc(hwnd, msg, wParam, lParam);
            MINMAXINFO *mmi = (MINMAXINFO *)lParam;
            if (mmi) {
                UINT dpi = get_window_dpi(hwnd);
                int min_w = dpi_px(760, dpi);
                int min_h = dpi_px(570, dpi);
                if (mmi->ptMinTrackSize.x < min_w) mmi->ptMinTrackSize.x = min_w;
                if (mmi->ptMinTrackSize.y < min_h) mmi->ptMinTrackSize.y = min_h;
            }
            return r;
        }

        case WM_VF_CLEANUP_MAIN:
            destroy_resize_strips();
            RemoveWindowSubclass(hwnd, main_subclass_proc, VF_MAIN_SUBCLASS_ID);
            g_main_hwnd_adjusted = NULL;
            InterlockedExchange(&g_hook_done, 0);
            vf_log(2, "[ui] main resize strips cleaned up hwnd=%p", hwnd);
            return 0;

        case WM_NCDESTROY:
            destroy_resize_strips();
            RemoveWindowSubclass(hwnd, main_subclass_proc, VF_MAIN_SUBCLASS_ID);
            if (g_main_hwnd_adjusted == hwnd) g_main_hwnd_adjusted = NULL;
            InterlockedExchange(&g_hook_done, 0);
            break;

        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK main_thread_init_hook(int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0 && InterlockedCompareExchange(&g_hook_done, 1, 0) == 0) {
        HHOOK hk = g_init_hook;
        g_init_hook = NULL;
        if (hk) UnhookWindowsHookEx(hk);

        HWND parent = g_pending_main_hwnd;
        if (parent && IsWindow(parent)) {
            HINSTANCE hInst = GetModuleHandleW(NULL);
            if (!g_strip_class_reg) {
                WNDCLASSEXW wc;
                ZeroMemory(&wc, sizeof(wc));
                wc.cbSize = sizeof(wc);
                wc.lpfnWndProc = strip_wndproc;
                wc.hInstance = hInst;
                wc.hCursor = NULL;
                wc.hbrBackground = NULL;
                wc.lpszClassName = VF_STRIP_CLASS;
                if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
                    g_strip_class_reg = 1;
                }
            }

            if (g_strip_class_reg) {
                for (int i = 0; i < 4; i++) {
                    if (g_strips[i] && IsWindow(g_strips[i])) DestroyWindow(g_strips[i]);
                    HWND s = CreateWindowExW(0, VF_STRIP_CLASS, L"",
                                             WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                             0, 0, 8, 8, parent, NULL, hInst, NULL);
                    if (s) {
                        SetWindowLongPtrW(s, GWLP_USERDATA, (LONG_PTR)i);
                        g_strips[i] = s;
                    } else {
                        vf_log(1, "[ui] CreateWindowExW strip %d failed (err=%lu)", i, GetLastError());
                    }
                }
                SetWindowSubclass(parent, main_subclass_proc, VF_MAIN_SUBCLASS_ID, 0);
                layout_resize_strips(parent);
                vf_log(2, "[ui] main resize strips attached hwnd=%p (strips=%p,%p,%p,%p)",
                       parent, g_strips[0], g_strips[1], g_strips[2], g_strips[3]);
            }
        }
    }
    return CallNextHookEx(NULL, code, wParam, lParam);
}

/* ── Sync AuraMic title, icon, WS_THICKFRAME & DPI size on MicYou windows ──── */
static void adjust_main_window_once(HWND hwnd) {
    if (hwnd == g_main_hwnd_adjusted) return;
    g_main_hwnd_adjusted = hwnd;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    int added_thick = 0;
    if (!(style & WS_THICKFRAME)) {
        SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_THICKFRAME);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        added_thick = 1;
    }

    UINT dpi = get_window_dpi(hwnd);
    int text_scale = detect_text_scale_factor();
    RECT r;
    if (GetWindowRect(hwnd, &r)) {
        int cur_w = r.right - r.left;
        int cur_h = r.bottom - r.top;
        if ((dpi > 96 || text_scale > 100) && cur_w <= 1040 && cur_h <= 780) {
            int new_w = dpi_px(896, dpi);
            int new_h = dpi_px(672, dpi);
            if (new_w < 1120) new_w = 1120;
            if (new_h < 840) new_h = 840;
            int cx = (r.left + r.right) / 2;
            int cy = (r.top + r.bottom) / 2;

            HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi;
            ZeroMemory(&mi, sizeof(mi));
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hmon, &mi)) {
                int max_w = mi.rcWork.right - mi.rcWork.left - 32;
                int max_h = mi.rcWork.bottom - mi.rcWork.top - 32;
                if (new_w > max_w) new_w = max_w;
                if (new_h > max_h) new_h = max_h;
                int nx = cx - new_w / 2;
                int ny = cy - new_h / 2;
                if (nx < mi.rcWork.left + 8) nx = mi.rcWork.left + 8;
                if (ny < mi.rcWork.top + 8) ny = mi.rcWork.top + 8;
                if (nx + new_w > mi.rcWork.right - 8) nx = mi.rcWork.right - new_w - 8;
                if (ny + new_h > mi.rcWork.bottom - 8) ny = mi.rcWork.bottom - new_h - 8;
                SetWindowPos(hwnd, NULL, nx, ny, new_w, new_h,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            } else {
                SetWindowPos(hwnd, NULL, cx - new_w / 2, cy - new_h / 2, new_w, new_h,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            }
            vf_log(2, "[ui] main hwnd=%p dpi=%u textScale=%d scaled %dx%d -> %dx%d thickframe_added=%d",
                   hwnd, dpi, text_scale, cur_w, cur_h, new_w, new_h, added_thick);
        } else {
            vf_log(2, "[ui] main hwnd=%p dpi=%u textScale=%d kept %dx%d thickframe_added=%d",
                   hwnd, dpi, text_scale, cur_w, cur_h, added_thick);
        }
    }

    /* Install one-shot WH_GETMESSAGE hook onto main_hwnd's own thread to attach resize strips safely */
    DWORD main_tid = GetWindowThreadProcessId(hwnd, NULL);
    if (main_tid != 0 && !g_init_hook) {
        g_pending_main_hwnd = hwnd;
        InterlockedExchange(&g_hook_done, 0);
        g_init_hook = SetWindowsHookExW(WH_GETMESSAGE, main_thread_init_hook, NULL, main_tid);
        if (g_init_hook) {
            PostMessageW(hwnd, WM_NULL, 0, 0);
        } else {
            vf_log(1, "[ui] SetWindowsHookExW(WH_GETMESSAGE) failed (err=%lu)", GetLastError());
        }
    }
}

static BOOL CALLBACK enum_rename_proc(HWND hwnd, LPARAM lParam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != (DWORD)lParam) return TRUE;
    if (hwnd == g_hwnd) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    wchar_t cls[128] = {0};
    GetClassNameW(hwnd, cls, 127);
    if (wcscmp(cls, L"Tauri Window") != 0) return TRUE;

    /* Inject new AuraMic icon for taskbar & Alt+Tab */
    if (g_icon_big || g_icon_small) {
        apply_icon_to_hwnd(hwnd);
        if (!g_icon_logged) {
            g_icon_logged = 1;
            vf_log(2, "[ui] applied WM_SETICON to Tauri Window hwnd=%p", hwnd);
        }
    }

    wchar_t title[256] = {0};
    int len = GetWindowTextW(hwnd, title, 255);
    if (len <= 0) return TRUE;

    wchar_t lower[256];
    wcsncpy_s(lower, 256, title, _TRUNCATE);
    _wcslwr_s(lower, 256);

    wchar_t *hit = wcsstr(lower, L"micyou");
    if (hit) {
        size_t off = (size_t)(hit - lower);
        wchar_t next[256];
        wcsncpy_s(next, 256, title, off);
        wcscat_s(next, 256, L"AuraMic");
        wcscat_s(next, 256, title + off + 6);
        SetWindowTextW(hwnd, next);
        wcsncpy_s(lower, 256, next, _TRUNCATE);
        _wcslwr_s(lower, 256);
    }

    if (wcsstr(lower, L"auramic") != NULL) {
        adjust_main_window_once(hwnd);
    }
    return TRUE;
}

static void sync_auramic_window_titles(void) {
    EnumWindows(enum_rename_proc, (LPARAM)GetCurrentProcessId());
}

/* ── DPI & geometry helpers ────────────────────────────────────────────────── */
static int dpi_px(int px, UINT dpi) {
    return MulDiv(px, (int)dpi, 96);
}

static UINT get_window_dpi(HWND hwnd) {
    typedef UINT (WINAPI *GetDpiForWindow_t)(HWND);
    static GetDpiForWindow_t fn = NULL;
    static int resolved = 0;
    if (!resolved) {
        resolved = 1;
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32) fn = (GetDpiForWindow_t)GetProcAddress(u32, "GetDpiForWindow");
    }
    if (fn && hwnd) {
        UINT d = fn(hwnd);
        if (d > 0) return d;
    }
    HDC hdc = GetDC(NULL);
    UINT d = hdc ? (UINT)GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(NULL, hdc);
    return d ? d : 96;
}

static void clamp_to_virtual_screen(int *x, int *y, int w, int h) {
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return;
    if (*x < vx + 4) *x = vx + 4;
    if (*y < vy + 4) *y = vy + 4;
    if (*x + w > vx + vw - 4) *x = vx + vw - w - 4;
    if (*y + h > vy + vh - 4) *y = vy + vh - h - 4;
}

static void calc_default_pos(int w, int h, int *ox, int *oy) {
    RECT wa;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
        wa.left = 0; wa.top = 0;
        wa.right = GetSystemMetrics(SM_CXSCREEN);
        wa.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    *ox = wa.right - w - 28;
    *oy = wa.bottom - h - 24;
    clamp_to_virtual_screen(ox, oy, w, h);
}

static void utf8_to_wide_trunc(const char *u8, wchar_t *out, size_t cap, size_t max_chars) {
    if (!out || cap == 0) return;
    out[0] = L'\0';
    if (!u8 || !*u8) return;
    MultiByteToWideChar(CP_UTF8, 0, u8, -1, out, (int)cap);
    out[cap - 1] = L'\0';
    size_t n = wcslen(out);
    if (n > max_chars && max_chars > 2) {
        out[max_chars - 1] = L'…';
        out[max_chars] = L'\0';
    }
}

/* ── Software premultiplied ARGB compositing helpers ───────────────────────── */
static inline void blend_px(uint32_t *dst, uint8_t r, uint8_t g, uint8_t b, float a) {
    if (a <= 0.001f) return;
    if (a > 1.0f) a = 1.0f;
    uint32_t p = *dst;
    float da = ((p >> 24) & 0xFF) / 255.0f;
    float dr = ((p >> 16) & 0xFF) / 255.0f;
    float dg = ((p >> 8)  & 0xFF) / 255.0f;
    float db = ( p        & 0xFF) / 255.0f;

    float sr = (r / 255.0f) * a;
    float sg = (g / 255.0f) * a;
    float sb = (b / 255.0f) * a;

    float oa = a + da * (1.0f - a);
    float or_ = sr + dr * (1.0f - a);
    float og = sg + dg * (1.0f - a);
    float ob = sb + db * (1.0f - a);

    uint32_t A = (uint32_t)(oa * 255.0f + 0.5f);
    uint32_t R = (uint32_t)(or_ * 255.0f + 0.5f);
    uint32_t G = (uint32_t)(og * 255.0f + 0.5f);
    uint32_t B = (uint32_t)(ob * 255.0f + 0.5f);
    if (A > 255) A = 255;
    if (R > A) R = A;
    if (G > A) G = A;
    if (B > A) B = A;
    *dst = (A << 24) | (R << 16) | (G << 8) | B;
}

static inline float clampf01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static void draw_aa_circle(uint32_t *px, int w, int h, float cx, float cy, float rad,
                           uint8_t r, uint8_t g, uint8_t b, float a) {
    int x0 = (int)floorf(cx - rad - 1.5f);
    int x1 = (int)ceilf(cx + rad + 1.5f);
    int y0 = (int)floorf(cy - rad - 1.5f);
    int y1 = (int)ceilf(cy + rad + 1.5f);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= w) x1 = w - 1; if (y1 >= h) y1 = h - 1;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float dx = (x + 0.5f) - cx;
            float dy = (y + 0.5f) - cy;
            float d = sqrtf(dx * dx + dy * dy) - rad;
            float cov = clampf01(0.5f - d);
            if (cov > 0.0f) blend_px(&px[y * w + x], r, g, b, a * cov);
        }
    }
}

static void draw_aa_ring(uint32_t *px, int w, int h, float cx, float cy, float rad, float thick,
                         uint8_t r, uint8_t g, uint8_t b, float a) {
    int x0 = (int)floorf(cx - rad - thick - 1.5f);
    int x1 = (int)ceilf(cx + rad + thick + 1.5f);
    int y0 = (int)floorf(cy - rad - thick - 1.5f);
    int y1 = (int)ceilf(cy + rad + thick + 1.5f);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= w) x1 = w - 1; if (y1 >= h) y1 = h - 1;
    float half = thick * 0.5f;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float dx = (x + 0.5f) - cx;
            float dy = (y + 0.5f) - cy;
            float d = fabsf(sqrtf(dx * dx + dy * dy) - rad) - half;
            float cov = clampf01(0.5f - d);
            if (cov > 0.0f) blend_px(&px[y * w + x], r, g, b, a * cov);
        }
    }
}

static void draw_aa_rrect(uint32_t *px, int w, int h, float x0, float y0, float x1, float y1,
                          float rad, uint8_t r, uint8_t g, uint8_t b, float a) {
    float cx = (x0 + x1) * 0.5f;
    float cy = (y0 + y1) * 0.5f;
    float hw = (x1 - x0) * 0.5f - rad;
    float hh = (y1 - y0) * 0.5f - rad;
    int ix0 = (int)floorf(x0 - 1.5f), ix1 = (int)ceilf(x1 + 1.5f);
    int iy0 = (int)floorf(y0 - 1.5f), iy1 = (int)ceilf(y1 + 1.5f);
    if (ix0 < 0) ix0 = 0; if (iy0 < 0) iy0 = 0;
    if (ix1 >= w) ix1 = w - 1; if (iy1 >= h) iy1 = h - 1;
    for (int y = iy0; y <= iy1; y++) {
        for (int x = ix0; x <= ix1; x++) {
            float qx = fabsf((x + 0.5f) - cx) - hw;
            float qy = fabsf((y + 0.5f) - cy) - hh;
            float mx = qx > 0.0f ? qx : 0.0f;
            float my = qy > 0.0f ? qy : 0.0f;
            float mn = qx > qy ? qx : qy;
            float d = sqrtf(mx * mx + my * my) + (mn < 0.0f ? mn : 0.0f) - rad;
            float cov = clampf01(0.5f - d);
            if (cov > 0.0f) blend_px(&px[y * w + x], r, g, b, a * cov);
        }
    }
}

/* Draw anti-aliased vector microphone glyph inside badge */
static void draw_mic_glyph(uint32_t *px, int w, int h, float cx, float cy, float scale,
                           uint8_t r, uint8_t g, uint8_t b, float a) {
    /* Capsule head */
    draw_aa_rrect(px, w, h,
                  cx - 3.0f * scale, cy - 7.5f * scale,
                  cx + 3.0f * scale, cy + 1.5f * scale,
                  3.0f * scale, r, g, b, a);
    /* U-cradle lower arc */
    int x0 = (int)floorf(cx - 7.5f * scale), x1 = (int)ceilf(cx + 7.5f * scale);
    int y0 = (int)floorf(cy - 1.5f * scale), y1 = (int)ceilf(cy + 7.5f * scale);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= w) x1 = w - 1; if (y1 >= h) y1 = h - 1;
    float ar = 5.4f * scale, thick = 1.6f * scale;
    for (int y = y0; y <= y1; y++) {
        if (y + 0.5f < cy - 1.0f * scale) continue;
        for (int x = x0; x <= x1; x++) {
            float dx = (x + 0.5f) - cx;
            float dy = (y + 0.5f) - (cy - 1.0f * scale);
            float d = fabsf(sqrtf(dx * dx + dy * dy) - ar) - thick * 0.5f;
            float cov = clampf01(0.5f - d);
            if (cov > 0.0f) blend_px(&px[y * w + x], r, g, b, a * cov);
        }
    }
    /* Stem & base */
    draw_aa_rrect(px, w, h, cx - 0.8f * scale, cy + 4.3f * scale,
                  cx + 0.8f * scale, cy + 8.0f * scale, 0.5f * scale, r, g, b, a);
    draw_aa_rrect(px, w, h, cx - 3.6f * scale, cy + 7.2f * scale,
                  cx + 3.6f * scale, cy + 8.7f * scale, 0.7f * scale, r, g, b, a);
}

/* Render crisp anti-aliased text onto a scratch black DIB and composite alpha */
static void draw_text_argb(HDC target_dc, uint32_t *dst_px, int w, int h,
                           const wchar_t *text, HFONT font, RECT rc,
                           uint8_t tr, uint8_t tg, uint8_t tb, float ta) {
    if (!text || !*text) return;
    BITMAPINFO bmi;
    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HDC sdc = CreateCompatibleDC(target_dc);
    HBITMAP sbmp = CreateDIBSection(target_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!sdc || !sbmp || !bits) {
        if (sbmp) DeleteObject(sbmp);
        if (sdc) DeleteDC(sdc);
        return;
    }
    HBITMAP old_b = (HBITMAP)SelectObject(sdc, sbmp);
    HFONT old_f = (HFONT)SelectObject(sdc, font);

    memset(bits, 0, (size_t)w * (size_t)h * 4);
    SetBkMode(sdc, TRANSPARENT);
    SetTextColor(sdc, RGB(255, 255, 255));
    DrawTextW(sdc, text, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    GdiFlush();

    uint32_t *sp = (uint32_t *)bits;
    int rx0 = rc.left < 0 ? 0 : rc.left;
    int ry0 = rc.top < 0 ? 0 : rc.top;
    int rx1 = rc.right > w ? w : rc.right;
    int ry1 = rc.bottom > h ? h : rc.bottom;
    for (int y = ry0; y < ry1; y++) {
        for (int x = rx0; x < rx1; x++) {
            uint32_t c = sp[y * w + x];
            uint32_t cr = (c >> 16) & 0xFF;
            uint32_t cg = (c >> 8) & 0xFF;
            uint32_t cb = c & 0xFF;
            uint32_t lum = (cr * 30 + cg * 59 + cb * 11) / 100;
            if (lum > 0) {
                float cov = (lum / 255.0f) * ta;
                blend_px(&dst_px[y * w + x], tr, tg, tb, cov);
            }
        }
    }

    SelectObject(sdc, old_f);
    SelectObject(sdc, old_b);
    DeleteObject(sbmp);
    DeleteDC(sdc);
}

static void paint_glass_pill(HWND hwnd, HDC target_dc) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    UINT dpi = get_window_dpi(hwnd);
    int dark = g_is_dark;

    BITMAPINFO bmi;
    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HDC mem = CreateCompatibleDC(target_dc);
    HBITMAP bmp = CreateDIBSection(target_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!mem || !bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        return;
    }
    HBITMAP old_bmp = (HBITMAP)SelectObject(mem, bmp);
    uint32_t *px = (uint32_t *)bits;

    /* Start fully transparent so native Win11 Acrylic blur shines right through */
    memset(px, 0, (size_t)w * (size_t)h * 4);

    vf_status_t st;
    vf_config_t cfg;
    vf_status_get(&st);
    vf_config_get(&cfg);

    DWORD now = GetTickCount();
    int show_recent = (st.last_text[0] != '\0' && (now - (DWORD)st.last_text_tick) < 2800 &&
                       st.state == VF_STATE_IDLE);

    float op_mul = (float)cfg.float_opacity / 100.0f;
    if (op_mul < 0.4f) op_mul = 0.4f;
    if (op_mul > 1.0f) op_mul = 1.0f;

    /* Base glass tint (iOS 26 crisp sapphire glass in Dark, frosted porcelain in Light) */
    uint8_t tr = dark ? 12 : 246, tg = dark ? 17 : 250, tb = dark ? 28 : 255;
    float tint_a = (dark ? (g_hover ? 0.72f : 0.60f) : (g_hover ? 0.84f : 0.76f)) * op_mul;

    /* Accent color (iOS palette) */
    uint8_t ar = dark ? 74 : 0, ag = dark ? 168 : 122, ab = 255; /* iOS 26 Blue */
    uint8_t fg_r = dark ? 248 : 11,  fg_g = dark ? 250 : 16,  fg_b = dark ? 252 : 32;
    uint8_t sub_r = dark ? 196 : 62, sub_g = dark ? 208 : 74, sub_b = dark ? 227 : 96;
#ifdef VF_STANDALONE
    int is_mecha = (strcmp(cfg.theme_preset, "aemeath_mecha") == 0);
    if (is_mecha) {
        /* 爱弥斯 · 隧者兵装 (dark titanium + fusion amber-gold) */
        tr = 20; tg = 17; tb = 21;
        tint_a = (g_hover ? 0.78f : 0.68f) * op_mul;
        ar = 255; ag = 148; ab = 66;
        fg_r = 255; fg_g = 247; fg_b = 237;
        sub_r = 222; sub_g = 201; sub_b = 184;
    } else {
        /* 爱弥斯 · 星辉夜樱 (obsidian plum + sakura rose-pink) */
        tr = 18; tg = 13; tb = 28;
        tint_a = (g_hover ? 0.78f : 0.68f) * op_mul;
        ar = 255; ag = 122; ab = 182;
        fg_r = 250; fg_g = 245; fg_b = 255;
        sub_r = 226; sub_g = 200; sub_b = 220;
    }
#endif
    if (st.state == VF_STATE_LOADING) {
        ar = 255; ag = 186; ab = 52;
    } else if (st.state == VF_STATE_RECORDING) {
#ifdef VF_STANDALONE
        if (is_mecha) {
            ar = 255; ag = 78; ab = 66;
            tr = 58; tg = 18; tb = 16;
        } else {
            ar = 255; ag = 72; ab = 118;
            tr = 58; tg = 16; tb = 34;
        }
        tint_a = 0.74f * op_mul;
#else
        ar = 255; ag = 69; ab = 58; /* iOS Red */
        tr = dark ? 62 : 255; tg = dark ? 16 : 230; tb = dark ? 24 : 230;
        tint_a = (dark ? 0.68f : 0.80f) * op_mul;
#endif
    } else if (st.state == VF_STATE_RECOGNIZING) {
#ifdef VF_STANDALONE
        if (is_mecha) {
            ar = 251; ag = 191; ab = 36;
            tr = 46; tg = 32; tb = 14;
        } else {
            ar = 250; ag = 204; ab = 72;
            tr = 44; tg = 30; tb = 22;
        }
        tint_a = 0.74f * op_mul;
#else
        ar = 10; ag = 132; ab = 255; /* iOS Active Blue */
        tr = dark ? 14 : 228; tg = dark ? 34 : 242; tb = dark ? 68 : 255;
        tint_a = (dark ? 0.68f : 0.80f) * op_mul;
#endif
    } else if (st.state == VF_STATE_ERROR) {
        ar = 255; ag = 69; ab = 58;
    } else if (show_recent) {
#ifdef VF_STANDALONE
        if (is_mecha) { ar = 74; ag = 222; ab = 128; tr = 16; tg = 44; tb = 28; }
        else          { ar = 94; ag = 234; ab = 168; tr = 18; tg = 44; tb = 36; }
        tint_a = 0.72f * op_mul;
#else
        ar = 48; ag = 209; ab = 88; /* iOS Green */
        tr = dark ? 14 : 228; tg = dark ? 48 : 255; tb = dark ? 30 : 238;
        tint_a = (dark ? 0.66f : 0.78f) * op_mul;
#endif
    }

    /* Full glass tint + diagonal liquid specular sheen */
    for (int y = 0; y < h; y++) {
        float yf = (float)y / (float)(h > 1 ? h - 1 : 1);
        float sheen = 0.0f;
        if (yf < 0.45f) {
            float t = 1.0f - (yf / 0.45f);
            sheen = t * t * (dark ? 0.11f : 0.28f);
        }
        for (int x = 0; x < w; x++) {
            uint32_t *p = &px[y * w + x];
            blend_px(p, tr, tg, tb, tint_a);
            if (sheen > 0.002f) blend_px(p, 255, 255, 255, sheen);
        }
    }

    /* Crisp optical glass framing rims (top specular lip + subtle sides/bottom) */
    float top_rim_a = dark ? 0.34f : 0.85f;
    float edge_rim_a = dark ? 0.12f : 0.25f;
    for (int x = 0; x < w; x++) {
        blend_px(&px[x], 255, 255, 255, top_rim_a);
        blend_px(&px[(h - 1) * w + x], 255, 255, 255, edge_rim_a);
    }
    for (int y = 1; y < h - 1; y++) {
        blend_px(&px[y * w], 255, 255, 255, edge_rim_a);
        blend_px(&px[y * w + (w - 1)], 255, 255, 255, edge_rim_a);
    }

    /* Left circular mic badge */
    float cx = (float)dpi_px(25, dpi);
    float cy = h * 0.5f;
    float br = (float)dpi_px(14, dpi);

    if (st.state == VF_STATE_RECORDING) {
        float pulse = 1.0f + 0.14f * sinf((float)g_anim_tick * 0.55f);
        draw_aa_circle(px, w, h, cx, cy, br * pulse + dpi_px(2, dpi), ar, ag, ab, 0.28f);
        draw_aa_circle(px, w, h, cx, cy, br, ar, ag, ab, 0.96f);
        draw_mic_glyph(px, w, h, cx, cy, (float)dpi / 96.0f, 255, 255, 255, 1.0f);
    } else if (st.state == VF_STATE_RECOGNIZING || st.state == VF_STATE_LOADING || show_recent) {
        draw_aa_circle(px, w, h, cx, cy, br, ar, ag, ab, dark ? 0.88f : 0.92f);
        draw_mic_glyph(px, w, h, cx, cy, (float)dpi / 96.0f, 255, 255, 255, 1.0f);
    } else {
        draw_aa_circle(px, w, h, cx, cy, br,
                       dark ? 255 : 0, dark ? 255 : 122, dark ? 255 : 255,
                       dark ? 0.14f : 0.13f);
        draw_aa_ring(px, w, h, cx, cy, br, 1.1f,
                     dark ? 255 : 0, dark ? 255 : 122, dark ? 255 : 255,
                     dark ? 0.30f : 0.26f);
        draw_mic_glyph(px, w, h, cx, cy, (float)dpi / 96.0f, ar, ag, ab, 0.98f);
    }

    /* Animated audio level pill bar while recording */
    int tx = (int)(cx + br) + dpi_px(11, dpi);
    if (st.state == VF_STATE_RECORDING) {
        int bar_l = tx;
        int bar_r = w - dpi_px(16, dpi);
        int bar_w = bar_r - bar_l;
        if (bar_w > 12) {
            float lvl = st.level * 4.2f;
            if (lvl < 0.08f) lvl = 0.08f + 0.05f * (float)(g_anim_tick % 3);
            if (lvl > 1.0f) lvl = 1.0f;
            float by0 = (float)(h - dpi_px(7, dpi));
            float by1 = (float)(h - dpi_px(4, dpi));
            draw_aa_rrect(px, w, h, (float)bar_l, by0, (float)bar_r, by1, 1.5f,
                          dark ? 255 : 120, dark ? 255 : 30, dark ? 255 : 30, 0.18f);
            draw_aa_rrect(px, w, h, (float)bar_l, by0, (float)bar_l + bar_w * lvl, by1, 1.5f,
                          255, 86, 76, 0.92f);
        }
    }

    /* Text colors (already set per theme above) */

    wchar_t line1[64] = L"AuraMic";
    wchar_t line2[64] = L"";
    if (st.state == VF_STATE_LOADING) {
        wcscpy_s(line1, 64, L"加载模型…");
        wcscpy_s(line2, 64, strcmp(cfg.provider, "cpu") == 0 ? L"CPU 准备中" : L"RTX GPU 准备中");
    } else if (st.state == VF_STATE_RECORDING) {
        wcscpy_s(line1, 64, L"正在聆听…");
        int pct = (int)(st.level * 180.0f);
        if (pct > 100) pct = 100;
        swprintf_s(line2, 64, L"点击结束 · %d%%", pct);
    } else if (st.state == VF_STATE_RECOGNIZING) {
        wcscpy_s(line1, 64, L"识别上屏…");
        wcscpy_s(line2, 64, strcmp(st.active_provider, "cuda") == 0 ? L"GPU 推理中" : L"CPU 推理中");
    } else if (st.state == VF_STATE_ERROR) {
        wcscpy_s(line1, 64, L"模型异常");
        wcscpy_s(line2, 64, L"右键查看/重试");
    } else if (show_recent) {
        utf8_to_wide_trunc(st.last_text, line1, 64, 10);
        swprintf_s(line2, 64, L"已上屏 · %dms", st.last_latency_ms);
    } else {
        wcscpy_s(line1, 64, L"灵声语音");
        wchar_t hk[24];
        MultiByteToWideChar(CP_UTF8, 0, cfg.hotkey, -1, hk, 24);
        _wcsupr_s(hk, 24);
        const wchar_t *pv = (strcmp(st.active_provider, "cuda") == 0) ? L"GPU" :
                            (strcmp(st.active_provider, "cpu") == 0)  ? L"CPU" :
                            (strcmp(st.active_provider, "standby") == 0) ? L"休眠省内存" : L"待命";
        const wchar_t *eg = (strcmp(st.active_engine, "sense_voice") == 0) ? L"SV" :
                            (strcmp(st.active_engine, "funasr_nano") == 0) ? L"Nano" : L"";
        if (strcmp(st.active_provider, "standby") == 0) swprintf_s(line2, 64, L"休眠省内存 · %s", hk);
        else if (eg[0]) swprintf_s(line2, 64, L"%s·%s · %s", pv, eg, hk);
        else            swprintf_s(line2, 64, L"%s · %s", pv, hk);
    }

    HFONT f_main = CreateFontW(-dpi_px(13, dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HFONT f_sub  = CreateFontW(-dpi_px(10, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    RECT r1 = { tx, dpi_px(8, dpi),  w - dpi_px(14, dpi), dpi_px(27, dpi) };
    RECT r2 = { tx, dpi_px(26, dpi), w - dpi_px(14, dpi), h - dpi_px(6, dpi) };
    draw_text_argb(target_dc, px, w, h, line1, f_main, r1, fg_r, fg_g, fg_b, 0.99f);
    draw_text_argb(target_dc, px, w, h, line2, f_sub,  r2, sub_r, sub_g, sub_b, 0.90f);

    DeleteObject(f_main);
    DeleteObject(f_sub);

    GdiFlush();
    BitBlt(target_dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

static void show_context_menu(HWND hwnd, POINT pt) {
    HWND prev_fg = GetForegroundWindow();
    vf_config_t cfg;
    vf_config_get(&cfg);
    int rec = vf_is_recording();
    int is_ptt = (strcmp(cfg.trigger_mode, "push_to_talk") == 0);
    int is_uni = (strcmp(cfg.inject_mode, "unicode") == 0);
    int is_cpu = (strcmp(cfg.provider, "cpu") == 0);
    int is_sv  = (strcmp(cfg.model_engine, "sense_voice") == 0);

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, IDM_TOGGLE, rec ? L"停止语音输入" : L"开始语音输入");

#ifdef VF_STANDALONE
    HMENU scene_menu = CreatePopupMenu();
    if (scene_menu) {
        AppendMenuW(scene_menu, MF_STRING | (strcmp(cfg.scene_preset, "music_focus") == 0 ? MF_CHECKED : 0),
                    IDM_SCENE_MUSIC, L"音乐专注 (Broadcast + Nano GPU)");
        AppendMenuW(scene_menu, MF_STRING | (strcmp(cfg.scene_preset, "quiet_daily") == 0 ? MF_CHECKED : 0),
                    IDM_SCENE_QUIET, L"日常安静 (TSP207 + Nano GPU)");
        AppendMenuW(scene_menu, MF_STRING | (strcmp(cfg.scene_preset, "fast_low_gpu") == 0 ? MF_CHECKED : 0),
                    IDM_SCENE_FAST,  L"极速低占 (TSP207 + SenseVoice GPU)");
        AppendMenuW(scene_menu, MF_STRING | (strcmp(cfg.scene_preset, "zero_gpu") == 0 ? MF_CHECKED : 0),
                    IDM_SCENE_ZERO,  L"零显卡模式 (TSP207 + SenseVoice CPU)");
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)scene_menu, L"场景模式");
    }

    HMENU theme_menu = CreatePopupMenu();
    if (theme_menu) {
        int is_mecha_sel = (strcmp(cfg.theme_preset, "aemeath_mecha") == 0);
        AppendMenuW(theme_menu, MF_STRING | (!is_mecha_sel ? MF_CHECKED : 0),
                    IDM_THEME_STARLIGHT, L"星辉夜樱 (爱弥斯 · 暗粉星辉)");
        AppendMenuW(theme_menu, MF_STRING | (is_mecha_sel  ? MF_CHECKED : 0),
                    IDM_THEME_MECHA,     L"隧者兵装 (爱弥斯 · 暗金热熔)");
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)theme_menu, L"主题配色");
    }

    HMENU mic_menu = CreatePopupMenu();
    vf_mic_device_t devs[24];
    int ndev = 0;
    if (mic_menu) {
        int is_def_sel = (!cfg.mic_device_id[0] || strcmp(cfg.mic_device_id, "default") == 0);
        AppendMenuW(mic_menu, MF_STRING | (is_def_sel ? MF_CHECKED : 0),
                    IDM_MIC_DEFAULT, L"跟随系统默认麦克风");
        ndev = mic_enumerate_devices(devs, 24);
        if (ndev > 0) AppendMenuW(mic_menu, MF_SEPARATOR, 0, NULL);
        for (int i = 0; i < ndev && (IDM_MIC_BASE + i) <= IDM_MIC_MAX; i++) {
            wchar_t wname[160] = {0};
            MultiByteToWideChar(CP_UTF8, 0, devs[i].name, -1, wname, 140);
            if (devs[i].is_default) wcscat_s(wname, 160, L" (默认)");
            int checked = (!is_def_sel && strcmp(cfg.mic_device_id, devs[i].id) == 0);
            AppendMenuW(mic_menu, MF_STRING | (checked ? MF_CHECKED : 0),
                        (UINT)(IDM_MIC_BASE + i), wname);
        }
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)mic_menu, L"麦克风输入");
    }
#endif

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (!is_sv ? MF_CHECKED : 0), IDM_ENG_NANO, L"模型：Fun-ASR-Nano (高精度抗口音)");
    AppendMenuW(menu, MF_STRING | (is_sv  ? MF_CHECKED : 0), IDM_ENG_SV,   L"模型：SenseVoice (极速版)");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (!is_ptt ? MF_CHECKED : 0), IDM_MODE_TOGGLE, L"触发模式：按键/点击切换");
    AppendMenuW(menu, MF_STRING | (is_ptt  ? MF_CHECKED : 0), IDM_MODE_PTT,    L"触发模式：按住说话");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (!is_uni ? MF_CHECKED : 0), IDM_INJ_CLIP, L"上屏方式：剪贴板粘贴 (推荐)");
    AppendMenuW(menu, MF_STRING | (is_uni  ? MF_CHECKED : 0), IDM_INJ_UNI,  L"上屏方式：Unicode 逐字输入");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (!is_cpu ? MF_CHECKED : 0), IDM_PROV_CUDA, L"硬件加速：RTX GPU (CUDA)");
    AppendMenuW(menu, MF_STRING | (is_cpu  ? MF_CHECKED : 0), IDM_PROV_CPU,  L"硬件加速：CPU 兜底");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_RESET_POS,  L"重置悬浮窗位置");
    AppendMenuW(menu, MF_STRING, IDM_HIDE_FLOAT,
                cfg.show_float ? L"隐藏悬浮窗 (托盘可恢复)" : L"显示悬浮窗");

#ifdef VF_STANDALONE
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_UNLOAD_MODEL,  L"立即休眠释放内存");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_SETTINGS, L"打开设置面板...");
    AppendMenuW(menu, MF_STRING | (vf_get_autostart() ? MF_CHECKED : 0),
                IDM_AUTOSTART, L"开机自动启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_QUIT, L"退出 AuraMic");
#endif

    SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenuEx(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                      pt.x, pt.y, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (prev_fg && prev_fg != hwnd && IsWindow(prev_fg)) {
        SetForegroundWindow(prev_fg);
    }

#ifdef VF_STANDALONE
    if (cmd == IDM_MIC_DEFAULT) {
        strcpy_s(cfg.mic_device_id, sizeof(cfg.mic_device_id), "default");
        strcpy_s(cfg.mic_device_name, sizeof(cfg.mic_device_name), "系统默认");
        strcpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), "custom");
        vf_apply_full_config(&cfg);
        return;
    }
    if (cmd >= IDM_MIC_BASE && cmd <= IDM_MIC_MAX) {
        int idx = (int)(cmd - IDM_MIC_BASE);
        if (idx >= 0 && idx < ndev) {
            strncpy_s(cfg.mic_device_id, sizeof(cfg.mic_device_id), devs[idx].id, _TRUNCATE);
            strncpy_s(cfg.mic_device_name, sizeof(cfg.mic_device_name), devs[idx].name, _TRUNCATE);
            strcpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), "custom");
            vf_apply_full_config(&cfg);
        }
        return;
    }
#endif

    switch (cmd) {
        case IDM_TOGGLE:      vf_toggle_recording("float_menu"); break;
        case IDM_ENG_NANO:    vf_request_menu_config("modelEngine", "\"funasr_nano\""); break;
        case IDM_ENG_SV:      vf_request_menu_config("modelEngine", "\"sense_voice\""); break;
        case IDM_MODE_TOGGLE: vf_request_menu_config("triggerMode", "\"toggle\""); break;
        case IDM_MODE_PTT:    vf_request_menu_config("triggerMode", "\"push_to_talk\""); break;
        case IDM_INJ_CLIP:    vf_request_menu_config("injectMode", "\"clipboard\""); break;
        case IDM_INJ_UNI:     vf_request_menu_config("injectMode", "\"unicode\""); break;
        case IDM_PROV_CUDA:   vf_request_menu_config("provider", "\"cuda\""); break;
        case IDM_PROV_CPU:    vf_request_menu_config("provider", "\"cpu\""); break;
        case IDM_RESET_POS:   float_ui_reset_position(); break;
        case IDM_HIDE_FLOAT:  vf_request_menu_config("showFloat", cfg.show_float ? "false" : "true"); break;
#ifdef VF_STANDALONE
        case IDM_SCENE_MUSIC:   vf_apply_scene_preset("music_focus"); break;
        case IDM_SCENE_QUIET:   vf_apply_scene_preset("quiet_daily"); break;
        case IDM_SCENE_FAST:    vf_apply_scene_preset("fast_low_gpu"); break;
        case IDM_SCENE_ZERO:    vf_apply_scene_preset("zero_gpu"); break;
        case IDM_THEME_STARLIGHT: vf_apply_theme_preset("aemeath_starlight"); break;
        case IDM_THEME_MECHA:     vf_apply_theme_preset("aemeath_mecha"); break;
        case IDM_UNLOAD_MODEL:  asr_request_unload(); break;
        case IDM_OPEN_SETTINGS: settings_http_open_ui(); break;
        case IDM_AUTOSTART:     vf_set_autostart(!vf_get_autostart()); break;
        case IDM_QUIT:          vf_request_quit(); break;
#endif
        default: break;
    }
}

#ifdef VF_STANDALONE
static void tray_add_or_update(HWND hwnd) {
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = VF_TRAY_UID;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_VF_TRAY;
    nid.hIcon = g_icon_small ? g_icon_small : (g_icon_big ? g_icon_big : LoadIconW(NULL, IDI_APPLICATION));
    wcscpy_s(nid.szTip, 128, L"AuraMic · 爱弥斯灵声 (F8 说话)");
    if (Shell_NotifyIconW(g_tray_added ? NIM_MODIFY : NIM_ADD, &nid)) {
        g_tray_added = 1;
    }
}

static void tray_remove(HWND hwnd) {
    if (!g_tray_added) return;
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = VF_TRAY_UID;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_tray_added = 0;
}
#endif

static void apply_config_on_ui(HWND hwnd) {
    vf_config_t cfg;
    vf_config_get(&cfg);
#ifdef VF_STANDALONE
    g_is_dark = 1; /* Both Aemeath palettes are dark-mode */
#else
    g_is_dark = detect_system_dark();
#endif
    apply_dwm_glass(hwnd, g_is_dark);

    if (cfg.show_float) {
        ShowWindow(hwnd, SW_SHOWNA);
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else {
        ShowWindow(hwnd, SW_HIDE);
    }
    InvalidateRect(hwnd, NULL, FALSE);
}

static LRESULT CALLBACK pill_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_ERASEBKGND:
            return 1;

        case WM_SETTINGCHANGE:
            g_is_dark = detect_system_dark();
            apply_dwm_glass(hwnd, g_is_dark);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            paint_glass_pill(hwnd, hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_TIMER:
            if (wParam == ID_TIMER_ANIM) {
                g_anim_tick++;
#ifdef VF_STANDALONE
                if ((g_anim_tick % 5) == 1) {
                    sync_standalone_settings_icon();
                }
#else
                if ((g_anim_tick % 20) == 1) {
                    sync_auramic_window_titles();
                }
#endif
                vf_status_t st;
                vf_status_get(&st);
                DWORD now = GetTickCount();
                if (st.state == VF_STATE_RECORDING ||
                    st.state == VF_STATE_RECOGNIZING ||
                    st.state == VF_STATE_LOADING ||
                    (st.last_text[0] != '\0' && (now - (DWORD)st.last_text_tick) < 3200)) {
                    InvalidateRect(hwnd, NULL, FALSE);
                }
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (!g_tracking_leave) {
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                g_tracking_leave = 1;
                g_hover = 1;
                InvalidateRect(hwnd, NULL, FALSE);
            }
            if (g_dragging) {
                POINT cur;
                GetCursorPos(&cur);
                int dx = cur.x - g_drag_start_pt.x;
                int dy = cur.y - g_drag_start_pt.y;
                if (!g_moved && (abs(dx) > 5 || abs(dy) > 5)) {
                    g_moved = 1;
                    if (g_ptt_active) {
                        g_ptt_active = 0;
                        vf_set_recording(0, "float_drag_cancel");
                    }
                }
                if (g_moved) {
                    int w = g_drag_start_rect.right - g_drag_start_rect.left;
                    int h = g_drag_start_rect.bottom - g_drag_start_rect.top;
                    int nx = g_drag_start_rect.left + dx;
                    int ny = g_drag_start_rect.top + dy;
                    clamp_to_virtual_screen(&nx, &ny, w, h);
                    SetWindowPos(hwnd, HWND_TOPMOST, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                }
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            g_tracking_leave = 0;
            g_hover = 0;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;

        case WM_LBUTTONDOWN: {
            g_dragging = 1;
            g_moved = 0;
            GetCursorPos(&g_drag_start_pt);
            GetWindowRect(hwnd, &g_drag_start_rect);
            SetCapture(hwnd);

            vf_config_t cfg;
            vf_config_get(&cfg);
            if (strcmp(cfg.trigger_mode, "push_to_talk") == 0) {
                g_ptt_active = 1;
                vf_set_recording(1, "float_ptt_down");
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (g_dragging) {
                ReleaseCapture();
                g_dragging = 0;
                if (g_moved) {
                    RECT nr;
                    GetWindowRect(hwnd, &nr);
                    vf_config_update_pos(nr.left, nr.top);
                } else {
                    if (g_ptt_active) {
                        g_ptt_active = 0;
                        vf_set_recording(0, "float_ptt_up");
                    } else {
                        vf_toggle_recording("float_click");
                    }
                }
                g_moved = 0;
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            POINT pt;
            GetCursorPos(&pt);
            show_context_menu(hwnd, pt);
            return 0;
        }

        case WM_VF_UPDATE:
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;

        case WM_VF_CONFIG:
            apply_config_on_ui(hwnd);
            return 0;

        case WM_VF_RESET: {
            RECT r;
            GetWindowRect(hwnd, &r);
            int w = r.right - r.left, h = r.bottom - r.top;
            int x = 0, y = 0;
            calc_default_pos(w, h, &x, &y);
            SetWindowPos(hwnd, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
            vf_config_update_pos(x, y);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        case WM_VF_SHOW_PILL:
            vf_request_menu_config("showFloat", "true");
            ShowWindow(hwnd, SW_SHOWNA);
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;

#ifdef VF_STANDALONE
        case WM_VF_OPEN_SETTINGS:
            settings_http_open_ui();
            return 0;

        case WM_VF_TRAY:
            if (lParam == WM_LBUTTONUP) {
                vf_config_t c;
                vf_config_get(&c);
                vf_request_menu_config("showFloat", c.show_float ? "false" : "true");
            } else if (lParam == WM_LBUTTONDBLCLK) {
                settings_http_open_ui();
            } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                POINT pt;
                GetCursorPos(&pt);
                show_context_menu(hwnd, pt);
            }
            return 0;
#endif

        case WM_DESTROY:
#ifdef VF_STANDALONE
            tray_remove(hwnd);
#endif
            KillTimer(hwnd, ID_TIMER_ANIM);
            PostQuitMessage(0);
            return 0;

        default:
#ifdef VF_STANDALONE
            if (g_wm_taskbar_created && msg == g_wm_taskbar_created) {
                g_tray_added = 0;
                tray_add_or_update(hwnd);
                return 0;
            }
#endif
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static DWORD WINAPI ui_thread_proc(LPVOID param) {
    (void)param;
    g_ui_tid = GetCurrentThreadId();
#ifdef VF_STANDALONE
    HRESULT com_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
#endif
    HINSTANCE hInst = GetModuleHandleW(NULL);

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = pill_wndproc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = VF_UI_CLASS;
    RegisterClassExW(&wc);

    UINT dpi = get_window_dpi(NULL);
    int w = dpi_px(184, dpi);
    int h = dpi_px(50, dpi);

    vf_config_t cfg;
    vf_config_get(&cfg);
    int x = cfg.float_x;
    int y = cfg.float_y;
    if (x < -10000 || y < -10000 || (x == -1 && y == -1)) {
        calc_default_pos(w, h, &x, &y);
    } else {
        clamp_to_virtual_screen(&x, &y, w, h);
    }

    /* NO WS_EX_LAYERED and NO SetWindowRgn so native Win11 Acrylic + DWMWCP_ROUND works perfectly! */
    DWORD ex_style = WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    g_hwnd = CreateWindowExW(ex_style, VF_UI_CLASS, L"AuraMic 灵声",
                             WS_POPUP, x, y, w, h, NULL, NULL, hInst, NULL);
    if (!g_hwnd) {
        vf_log(0, "[ui] CreateWindowExW failed (err=%lu)", GetLastError());
        if (g_ui_ready_ev) SetEvent(g_ui_ready_ev);
        return 1;
    }

    load_auramic_icons();
    apply_icon_to_hwnd(g_hwnd);
    apply_config_on_ui(g_hwnd);
#ifdef VF_STANDALONE
    g_wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    tray_add_or_update(g_hwnd);
    vf_log(2, "[ui] standalone tray icon added");
#else
    sync_auramic_window_titles();
#endif
    SetTimer(g_hwnd, ID_TIMER_ANIM, 100, NULL);
    vf_log(2, "[ui] iOS 26 glass pill created hwnd=%p backdrop=%s theme=%s pos=(%d,%d) size=(%dx%d) show=%d",
           g_hwnd, g_backdrop_mode, g_is_dark ? "dark" : "light", x, y, w, h, cfg.show_float);

    if (g_ui_ready_ev) SetEvent(g_ui_ready_ev);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_hwnd = NULL;
    g_main_hwnd_adjusted = NULL;
    g_icon_logged = 0;
    destroy_auramic_icons();
    UnregisterClassW(VF_UI_CLASS, hInst);
#ifdef VF_STANDALONE
    if (SUCCEEDED(com_hr)) CoUninitialize();
#endif
    vf_log(2, "[ui] UI thread exited cleanly");
    return 0;
}

int float_ui_start(const vf_config_t *cfg) {
    (void)cfg;
    if (g_ui_thread) return 1;
    g_ui_ready_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_ui_thread = CreateThread(NULL, 0, ui_thread_proc, NULL, 0, NULL);
    if (!g_ui_thread) {
        CloseHandle(g_ui_ready_ev);
        g_ui_ready_ev = NULL;
        return 0;
    }
    WaitForSingleObject(g_ui_ready_ev, 3000);
    return g_hwnd != NULL;
}

void float_ui_apply_config(const vf_config_t *cfg) {
    (void)cfg;
    if (g_hwnd && IsWindow(g_hwnd)) PostMessageW(g_hwnd, WM_VF_CONFIG, 0, 0);
}

void float_ui_reset_position(void) {
    if (g_hwnd && IsWindow(g_hwnd)) PostMessageW(g_hwnd, WM_VF_RESET, 0, 0);
}

void float_ui_notify_update(void) {
    if (g_hwnd && IsWindow(g_hwnd)) PostMessageW(g_hwnd, WM_VF_UPDATE, 0, 0);
}

void float_ui_show_pill(void) {
    if (g_hwnd && IsWindow(g_hwnd)) PostMessageW(g_hwnd, WM_VF_SHOW_PILL, 0, 0);
}

void float_ui_stop(void) {
    if (g_init_hook) {
        UnhookWindowsHookEx(g_init_hook);
        g_init_hook = NULL;
    }
    if (g_main_hwnd_adjusted && IsWindow(g_main_hwnd_adjusted)) {
        DWORD_PTR res = 0;
        SendMessageTimeoutW(g_main_hwnd_adjusted, WM_VF_CLEANUP_MAIN, 0, 0,
                            SMTO_ABORTIFHUNG, 1500, &res);
    }
    if (g_hwnd && IsWindow(g_hwnd)) {
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    }
    if (g_ui_thread) {
        WaitForSingleObject(g_ui_thread, 2500);
        CloseHandle(g_ui_thread);
        g_ui_thread = NULL;
        g_ui_tid = 0;
    }
    if (g_ui_ready_ev) {
        CloseHandle(g_ui_ready_ev);
        g_ui_ready_ev = NULL;
    }
}
