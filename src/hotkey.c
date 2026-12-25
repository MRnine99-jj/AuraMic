#include "voicefloat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <mmsystem.h>

#pragma comment(lib, "winmm.lib")

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct parsed_hotkey {
    int valid;
    int need_ctrl;
    int need_alt;
    int need_shift;
    int need_win;
    int need_lctrl;
    int need_rctrl;
    int need_lalt;
    int need_ralt;
    int need_lshift;
    int need_rshift;
    int need_lwin;
    int need_rwin;
    int main_vk;        /* 0 if pure-modifier or mouse */
    int mouse_btn;      /* 0=none, 1=mouse4(XBUTTON1), 2=mouse5(XBUTTON2) */
    int is_pure_mod;    /* 1 if >=2 modifiers and no main key */
    char raw[64];
} parsed_hotkey_t;

static CRITICAL_SECTION g_hk_lock;
static int              g_hk_lock_init = 0;
static parsed_hotkey_t  g_combo;
static int              g_mode_ptt = 0;
static int              g_sound_enabled = 1;

static HANDLE           g_hk_thread = NULL;
static DWORD            g_hk_tid = 0;
static HANDLE           g_hk_ready_ev = NULL;
static HHOOK            g_kb_hook = NULL;
static HHOOK            g_ms_hook = NULL;

/* Hook-thread-local state */
static int              g_combo_active = 0;
static int              g_swallowed_vk = 0;
static int              g_swallowed_mouse = 0;

/* In-memory WAV chimes */
static uint8_t         *g_wav_start = NULL;
static uint8_t         *g_wav_stop = NULL;

static void build_chime_wav(uint8_t **out_buf, double f1, double f2) {
    const uint32_t sr = 24000;
    const uint32_t dur_ms = 120;
    const uint32_t n = sr * dur_ms / 1000;
    const uint32_t data_bytes = n * 2;
    const uint32_t total = 44 + data_bytes;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return;

    memcpy(buf + 0,  "RIFF", 4);
    uint32_t riff_sz = total - 8;
    memcpy(buf + 4,  &riff_sz, 4);
    memcpy(buf + 8,  "WAVEfmt ", 8);
    uint32_t fmt_sz = 16;
    uint16_t audio_fmt = 1, ch = 1, align = 2, bits = 16;
    uint32_t byte_rate = sr * 2;
    memcpy(buf + 16, &fmt_sz, 4);
    memcpy(buf + 20, &audio_fmt, 2);
    memcpy(buf + 22, &ch, 2);
    memcpy(buf + 24, &sr, 4);
    memcpy(buf + 28, &byte_rate, 4);
    memcpy(buf + 32, &align, 2);
    memcpy(buf + 34, &bits, 2);
    memcpy(buf + 36, "data", 4);
    memcpy(buf + 40, &data_bytes, 4);

    int16_t *pcm = (int16_t *)(buf + 44);
    double phase = 0.0;
    for (uint32_t i = 0; i < n; i++) {
        double t = (double)i / (double)(n - 1);
        double freq = (t < 0.45) ? f1 : f2;
        double env = sin(t * M_PI);
        env = env * env;
        phase += 2.0 * M_PI * freq / (double)sr;
        double val = sin(phase) * env * 0.22 * 32767.0;
        if (val > 32767.0) val = 32767.0;
        if (val < -32768.0) val = -32768.0;
        pcm[i] = (int16_t)val;
    }
    *out_buf = buf;
}

void hotkey_play_cue(int is_start) {
    if (!g_sound_enabled) return;
    uint8_t *wav = is_start ? g_wav_start : g_wav_stop;
    if (wav) {
        PlaySoundW((LPCWSTR)wav, NULL, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }
}

void hotkey_release_wait(uint32_t max_ms) {
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < max_ms) {
        int held = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ||
                    (GetAsyncKeyState(VK_MENU)    & 0x8000) ||
                    (GetAsyncKeyState(VK_SHIFT)   & 0x8000) ||
                    (GetAsyncKeyState(VK_LWIN)    & 0x8000) ||
                    (GetAsyncKeyState(VK_RWIN)    & 0x8000));
        if (!held) break;
        Sleep(10);
    }
}

static void trim_lower(char *s) {
    /* trim leading/trailing space and lowercase in place */
    size_t len = strlen(s);
    size_t st = 0;
    while (st < len && isspace((unsigned char)s[st])) st++;
    while (len > st && isspace((unsigned char)s[len - 1])) len--;
    size_t out = 0;
    for (size_t i = st; i < len; i++) {
        s[out++] = (char)tolower((unsigned char)s[i]);
    }
    s[out] = '\0';
}

static int parse_hotkey_internal(const char *str, parsed_hotkey_t *out, char *err_out, size_t err_cap) {
    ZeroMemory(out, sizeof(*out));
    if (!str || !*str) {
        if (err_out) snprintf(err_out, err_cap, "快捷键不能为空");
        return 0;
    }
    strncpy(out->raw, str, sizeof(out->raw) - 1);

    char buf[128];
    strncpy(buf, str, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    int mod_count = 0;
    int distinct_mods = 0;

    char *ctx = NULL;
    char *tok = strtok_s(buf, "+", &ctx);
    while (tok) {
        trim_lower(tok);
        if (!*tok) {
            tok = strtok_s(NULL, "+", &ctx);
            continue;
        }
        if      (!strcmp(tok, "ctrl") || !strcmp(tok, "control")) { out->need_ctrl = 1; mod_count++; }
        else if (!strcmp(tok, "lctrl"))  { out->need_lctrl = 1; mod_count++; }
        else if (!strcmp(tok, "rctrl"))  { out->need_rctrl = 1; mod_count++; }
        else if (!strcmp(tok, "alt"))    { out->need_alt = 1; mod_count++; }
        else if (!strcmp(tok, "lalt"))   { out->need_lalt = 1; mod_count++; }
        else if (!strcmp(tok, "ralt"))   { out->need_ralt = 1; mod_count++; }
        else if (!strcmp(tok, "shift"))  { out->need_shift = 1; mod_count++; }
        else if (!strcmp(tok, "lshift")) { out->need_lshift = 1; mod_count++; }
        else if (!strcmp(tok, "rshift")) { out->need_rshift = 1; mod_count++; }
        else if (!strcmp(tok, "win") || !strcmp(tok, "meta") || !strcmp(tok, "cmd")) { out->need_win = 1; mod_count++; }
        else if (!strcmp(tok, "lwin"))   { out->need_lwin = 1; mod_count++; }
        else if (!strcmp(tok, "rwin"))   { out->need_rwin = 1; mod_count++; }
        else if (!strcmp(tok, "mouse4") || !strcmp(tok, "xbutton1") || !strcmp(tok, "x1") || !strcmp(tok, "back")) {
            out->mouse_btn = 1;
        }
        else if (!strcmp(tok, "mouse5") || !strcmp(tok, "xbutton2") || !strcmp(tok, "x2") || !strcmp(tok, "forward")) {
            out->mouse_btn = 2;
        }
        else if (tok[0] == 'f' && isdigit((unsigned char)tok[1])) {
            int fnum = atoi(tok + 1);
            if (fnum < 1 || fnum > 24) {
                if (err_out) snprintf(err_out, err_cap, "不支持的 F 键: %s", tok);
                return 0;
            }
            out->main_vk = VK_F1 + (fnum - 1);
        }
        else if (strlen(tok) == 1 && tok[0] >= 'a' && tok[0] <= 'z') {
            out->main_vk = (int)toupper((unsigned char)tok[0]);
        }
        else if (strlen(tok) == 1 && tok[0] >= '0' && tok[0] <= '9') {
            out->main_vk = (int)tok[0];
        }
        else if (!strcmp(tok, "space"))     out->main_vk = VK_SPACE;
        else if (!strcmp(tok, "tab"))       out->main_vk = VK_TAB;
        else if (!strcmp(tok, "enter"))     out->main_vk = VK_RETURN;
        else if (!strcmp(tok, "esc"))       out->main_vk = VK_ESCAPE;
        else if (!strcmp(tok, "insert"))    out->main_vk = VK_INSERT;
        else if (!strcmp(tok, "delete"))    out->main_vk = VK_DELETE;
        else if (!strcmp(tok, "home"))      out->main_vk = VK_HOME;
        else if (!strcmp(tok, "end"))       out->main_vk = VK_END;
        else if (!strcmp(tok, "pageup"))    out->main_vk = VK_PRIOR;
        else if (!strcmp(tok, "pagedown"))  out->main_vk = VK_NEXT;
        else if (!strcmp(tok, "pause"))     out->main_vk = VK_PAUSE;
        else if (!strcmp(tok, "capslock"))  out->main_vk = VK_CAPITAL;
        else if (!strcmp(tok, "backquote") || !strcmp(tok, "`")) out->main_vk = VK_OEM_3;
        else if (!strcmp(tok, "minus") || !strcmp(tok, "-"))     out->main_vk = VK_OEM_MINUS;
        else if (!strcmp(tok, "equal") || !strcmp(tok, "="))     out->main_vk = VK_OEM_PLUS;
        else if (!strcmp(tok, "semicolon") || !strcmp(tok, ";")) out->main_vk = VK_OEM_1;
        else if (!strcmp(tok, "quote") || !strcmp(tok, "'"))     out->main_vk = VK_OEM_7;
        else if (!strcmp(tok, "comma") || !strcmp(tok, ","))     out->main_vk = VK_OEM_COMMA;
        else if (!strcmp(tok, "period") || !strcmp(tok, "."))    out->main_vk = VK_OEM_PERIOD;
        else if (!strcmp(tok, "slash") || !strcmp(tok, "/"))     out->main_vk = VK_OEM_2;
        else if (!strcmp(tok, "backslash") || !strcmp(tok, "\\")) out->main_vk = VK_OEM_5;
        else if (!strcmp(tok, "bracketleft") || !strcmp(tok, "[")) out->main_vk = VK_OEM_4;
        else if (!strcmp(tok, "bracketright") || !strcmp(tok, "]")) out->main_vk = VK_OEM_6;
        else {
            if (err_out) snprintf(err_out, err_cap, "无法识别的按键: %s", tok);
            return 0;
        }
        tok = strtok_s(NULL, "+", &ctx);
    }

    distinct_mods = out->need_ctrl + out->need_lctrl + out->need_rctrl +
                    out->need_alt  + out->need_lalt  + out->need_ralt  +
                    out->need_shift+ out->need_lshift+ out->need_rshift+
                    out->need_win  + out->need_lwin  + out->need_rwin;

    if (out->main_vk == 0 && out->mouse_btn == 0) {
        if (distinct_mods >= 2) {
            out->is_pure_mod = 1;
            out->valid = 1;
            return 1;
        }
        if (err_out) snprintf(err_out, err_cap, "纯修饰键组合至少需要两个修饰键");
        return 0;
    }

    /* Bare key safety check: only F1-F24 and mouse4/mouse5 allowed without modifiers */
    if (distinct_mods == 0 && out->mouse_btn == 0) {
        if (!(out->main_vk >= VK_F1 && out->main_vk <= VK_F24) &&
            out->main_vk != VK_PAUSE && out->main_vk != VK_INSERT) {
            if (err_out) snprintf(err_out, err_cap, "普通按键必须搭配修饰键（单独使用仅支持 F1-F24 / Mouse4 / Mouse5 / Pause / Insert）");
            return 0;
        }
    }

    (void)mod_count;
    out->valid = 1;
    return 1;
}

int hotkey_validate(const char *hotkey_str, char *err_out, size_t err_cap) {
    parsed_hotkey_t tmp;
    return parse_hotkey_internal(hotkey_str, &tmp, err_out, err_cap);
}

static int key_down_async(int vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static int mods_match(const parsed_hotkey_t *c, int extra_vk_down) {
    int lctrl  = key_down_async(VK_LCONTROL) || extra_vk_down == VK_LCONTROL;
    int rctrl  = key_down_async(VK_RCONTROL) || extra_vk_down == VK_RCONTROL;
    int lalt   = key_down_async(VK_LMENU)    || extra_vk_down == VK_LMENU;
    int ralt   = key_down_async(VK_RMENU)    || extra_vk_down == VK_RMENU;
    int lshift = key_down_async(VK_LSHIFT)   || extra_vk_down == VK_LSHIFT;
    int rshift = key_down_async(VK_RSHIFT)   || extra_vk_down == VK_RSHIFT;
    int lwin   = key_down_async(VK_LWIN)     || extra_vk_down == VK_LWIN;
    int rwin   = key_down_async(VK_RWIN)     || extra_vk_down == VK_RWIN;

    if (c->need_lctrl && !lctrl) return 0;
    if (c->need_rctrl && !rctrl) return 0;
    if (c->need_ctrl && !(lctrl || rctrl)) return 0;

    if (c->need_lalt && !lalt) return 0;
    if (c->need_ralt && !ralt) return 0;
    if (c->need_alt && !(lalt || ralt)) return 0;

    if (c->need_lshift && !lshift) return 0;
    if (c->need_rshift && !rshift) return 0;
    if (c->need_shift && !(lshift || rshift)) return 0;

    if (c->need_lwin && !lwin) return 0;
    if (c->need_rwin && !rwin) return 0;
    if (c->need_win && !(lwin || rwin)) return 0;

    return 1;
}

static int is_mod_vk(int vk) {
    return vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL ||
           vk == VK_LMENU    || vk == VK_RMENU    || vk == VK_MENU    ||
           vk == VK_LSHIFT   || vk == VK_RSHIFT   || vk == VK_SHIFT   ||
           vk == VK_LWIN     || vk == VK_RWIN;
}

static int mod_belongs_to_combo(const parsed_hotkey_t *c, int vk) {
    if (vk == VK_LCONTROL) return c->need_lctrl || c->need_ctrl;
    if (vk == VK_RCONTROL) return c->need_rctrl || c->need_ctrl;
    if (vk == VK_LMENU)    return c->need_lalt  || c->need_alt;
    if (vk == VK_RMENU)    return c->need_ralt  || c->need_alt;
    if (vk == VK_LSHIFT)   return c->need_lshift|| c->need_shift;
    if (vk == VK_RSHIFT)   return c->need_rshift|| c->need_shift;
    if (vk == VK_LWIN)     return c->need_lwin  || c->need_win;
    if (vk == VK_RWIN)     return c->need_rwin  || c->need_win;
    return 0;
}

static void on_combo_down(int ptt) {
    if (ptt) {
        vf_set_recording(1, "hotkey_ptt_down");
    } else {
        vf_toggle_recording("hotkey_toggle");
    }
}

static void on_combo_up(int ptt) {
    if (ptt) {
        vf_set_recording(0, "hotkey_ptt_up");
    }
}

static LRESULT CALLBACK kb_hook_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        KBDLLHOOKSTRUCT *kb = (KBDLLHOOKSTRUCT *)lParam;
        /* Ignore injected keys (e.g. our own SendInput Ctrl+V) */
        if ((kb->flags & LLKHF_INJECTED) == 0) {
            int vk = (int)kb->vkCode;
            int is_down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            int is_up   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);

            parsed_hotkey_t c;
            int ptt = 0;
            EnterCriticalSection(&g_hk_lock);
            c = g_combo;
            ptt = g_mode_ptt;
            LeaveCriticalSection(&g_hk_lock);

            if (c.valid && c.mouse_btn == 0) {
                if (c.is_pure_mod) {
                    if (is_down && is_mod_vk(vk) && mod_belongs_to_combo(&c, vk)) {
                        if (!g_combo_active && mods_match(&c, vk)) {
                            g_combo_active = 1;
                            on_combo_down(ptt);
                        }
                    } else if (is_up && is_mod_vk(vk) && mod_belongs_to_combo(&c, vk)) {
                        if (g_combo_active) {
                            g_combo_active = 0;
                            on_combo_up(ptt);
                        }
                    }
                } else {
                    if (is_down && vk == c.main_vk) {
                        if (g_swallowed_vk == vk) {
                            return 1; /* swallow auto-repeat */
                        }
                        if (mods_match(&c, 0)) {
                            g_combo_active = 1;
                            g_swallowed_vk = vk;
                            on_combo_down(ptt);
                            return 1;
                        }
                    } else if (is_up && vk == g_swallowed_vk) {
                        g_swallowed_vk = 0;
                        if (g_combo_active) {
                            g_combo_active = 0;
                            on_combo_up(ptt);
                        }
                        return 1;
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_kb_hook, nCode, wParam, lParam);
}

static LRESULT CALLBACK ms_hook_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        MSLLHOOKSTRUCT *ms = (MSLLHOOKSTRUCT *)lParam;
        if ((ms->flags & LLMHF_INJECTED) == 0 && (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP)) {
            int btn = (HIWORD(ms->mouseData) == XBUTTON1) ? 1 : ((HIWORD(ms->mouseData) == XBUTTON2) ? 2 : 0);
            int is_down = (wParam == WM_XBUTTONDOWN);

            parsed_hotkey_t c;
            int ptt = 0;
            EnterCriticalSection(&g_hk_lock);
            c = g_combo;
            ptt = g_mode_ptt;
            LeaveCriticalSection(&g_hk_lock);

            if (c.valid && c.mouse_btn == btn) {
                if (is_down && mods_match(&c, 0)) {
                    if (!g_combo_active) {
                        g_combo_active = 1;
                        g_swallowed_mouse = btn;
                        on_combo_down(ptt);
                    }
                    return 1;
                } else if (!is_down && g_swallowed_mouse == btn) {
                    g_swallowed_mouse = 0;
                    if (g_combo_active) {
                        g_combo_active = 0;
                        on_combo_up(ptt);
                    }
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(g_ms_hook, nCode, wParam, lParam);
}

static DWORD WINAPI hotkey_thread_proc(LPVOID param) {
    (void)param;
    g_hk_tid = GetCurrentThreadId();
    MSG msg;
    PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);

    HINSTANCE hInst = GetModuleHandleW(NULL);
    g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, kb_hook_proc, hInst, 0);
    g_ms_hook = SetWindowsHookExW(WH_MOUSE_LL, ms_hook_proc, hInst, 0);
    if (!g_kb_hook) {
        vf_log(0, "[hotkey] SetWindowsHookExW(WH_KEYBOARD_LL) failed (err=%lu)", GetLastError());
    }
    if (!g_ms_hook) {
        vf_log(1, "[hotkey] SetWindowsHookExW(WH_MOUSE_LL) failed (err=%lu)", GetLastError());
    }
    vf_log(2, "[hotkey] hook thread started (kb=%p ms=%p)", g_kb_hook, g_ms_hook);

    if (g_hk_ready_ev) SetEvent(g_hk_ready_ev);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_kb_hook) { UnhookWindowsHookEx(g_kb_hook); g_kb_hook = NULL; }
    if (g_ms_hook) { UnhookWindowsHookEx(g_ms_hook); g_ms_hook = NULL; }
    g_combo_active = 0;
    g_swallowed_vk = 0;
    g_swallowed_mouse = 0;
    vf_log(2, "[hotkey] hook thread exited cleanly");
    return 0;
}

int hotkey_start(const vf_config_t *cfg) {
    if (!g_hk_lock_init) {
        InitializeCriticalSection(&g_hk_lock);
        g_hk_lock_init = 1;
    }
    if (!g_wav_start) build_chime_wav(&g_wav_start, 520.0, 780.0);
    if (!g_wav_stop)  build_chime_wav(&g_wav_stop,  680.0, 440.0);

    hotkey_update_config(cfg->hotkey, cfg->trigger_mode, cfg->sound_feedback);

    if (g_hk_thread) return 1;
    g_hk_ready_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_hk_thread = CreateThread(NULL, 0, hotkey_thread_proc, NULL, 0, NULL);
    if (!g_hk_thread) {
        CloseHandle(g_hk_ready_ev);
        g_hk_ready_ev = NULL;
        return 0;
    }
    WaitForSingleObject(g_hk_ready_ev, 2000);
    return 1;
}

int hotkey_update_config(const char *hotkey_str, const char *trigger_mode, int sound_feedback) {
    parsed_hotkey_t parsed;
    char err[128] = {0};
    int ok = parse_hotkey_internal(hotkey_str, &parsed, err, sizeof(err));

    EnterCriticalSection(&g_hk_lock);
    g_sound_enabled = sound_feedback ? 1 : 0;
    g_mode_ptt = (trigger_mode && strcmp(trigger_mode, "push_to_talk") == 0) ? 1 : 0;
    if (ok) {
        g_combo = parsed;
    } else if (!g_combo.valid) {
        parse_hotkey_internal("f8", &g_combo, NULL, 0);
    }
    LeaveCriticalSection(&g_hk_lock);

    if (!ok) {
        vf_log(1, "[hotkey] invalid hotkey '%s': %s (keeping '%s')", hotkey_str, err, g_combo.raw);
    }
    return ok;
}

void hotkey_stop(void) {
    if (g_hk_thread) {
        if (g_hk_tid) PostThreadMessageW(g_hk_tid, WM_QUIT, 0, 0);
        WaitForSingleObject(g_hk_thread, 2500);
        CloseHandle(g_hk_thread);
        g_hk_thread = NULL;
        g_hk_tid = 0;
    }
    if (g_hk_ready_ev) {
        CloseHandle(g_hk_ready_ev);
        g_hk_ready_ev = NULL;
    }
    free(g_wav_start); g_wav_start = NULL;
    free(g_wav_stop);  g_wav_stop = NULL;
}
