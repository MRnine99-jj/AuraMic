#include "voicefloat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

static int g_last_was_alnum = 0;

void inject_reset_spacing(void) {
    g_last_was_alnum = 0;
}

static int is_ascii_alnum_w(wchar_t c) {
    return (c >= L'0' && c <= L'9') ||
           (c >= L'A' && c <= L'Z') ||
           (c >= L'a' && c <= L'z');
}

static void send_ctrl_v(void) {
    INPUT inputs[4];
    ZeroMemory(inputs, sizeof(inputs));

    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_CONTROL;
    inputs[0].ki.wScan = (WORD)MapVirtualKeyW(VK_CONTROL, MAPVK_VK_TO_VSC);

    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = 'V';
    inputs[1].ki.wScan = (WORD)MapVirtualKeyW('V', MAPVK_VK_TO_VSC);

    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = 'V';
    inputs[2].ki.wScan = (WORD)MapVirtualKeyW('V', MAPVK_VK_TO_VSC);
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_CONTROL;
    inputs[3].ki.wScan = (WORD)MapVirtualKeyW(VK_CONTROL, MAPVK_VK_TO_VSC);
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

    UINT sent = SendInput(4, inputs, sizeof(INPUT));
    if (sent != 4) {
        vf_log(1, "[inject] SendInput(Ctrl+V) sent %u/4 events (err=%lu)", sent, GetLastError());
    }
}

static int open_clipboard_retry(void) {
    for (int i = 0; i < 12; i++) {
        if (OpenClipboard(NULL)) return 1;
        Sleep(10);
    }
    return 0;
}

static int inject_clipboard_w(const wchar_t *text, size_t wlen, int restore_clipboard) {
    wchar_t *saved_text = NULL;
    size_t saved_chars = 0;

    if (!open_clipboard_retry()) {
        vf_log(1, "[inject] OpenClipboard failed (err=%lu)", GetLastError());
        return 0;
    }

    if (restore_clipboard && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE hOld = GetClipboardData(CF_UNICODETEXT);
        if (hOld) {
            const wchar_t *pOld = (const wchar_t *)GlobalLock(hOld);
            if (pOld) {
                saved_chars = wcslen(pOld);
                saved_text = (wchar_t *)malloc((saved_chars + 1) * sizeof(wchar_t));
                if (saved_text) {
                    memcpy(saved_text, pOld, (saved_chars + 1) * sizeof(wchar_t));
                }
                GlobalUnlock(hOld);
            }
        }
    }

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (wlen + 1) * sizeof(wchar_t));
    if (!hMem) {
        CloseClipboard();
        free(saved_text);
        return 0;
    }
    wchar_t *dst = (wchar_t *)GlobalLock(hMem);
    if (!dst) {
        GlobalFree(hMem);
        CloseClipboard();
        free(saved_text);
        return 0;
    }
    memcpy(dst, text, wlen * sizeof(wchar_t));
    dst[wlen] = L'\0';
    GlobalUnlock(hMem);

    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        GlobalFree(hMem);
        CloseClipboard();
        free(saved_text);
        vf_log(1, "[inject] SetClipboardData failed (err=%lu)", GetLastError());
        return 0;
    }
    DWORD seq_after_set = GetClipboardSequenceNumber();
    CloseClipboard();

    send_ctrl_v();

    if (restore_clipboard) {
        Sleep(140);
        if (GetClipboardSequenceNumber() == seq_after_set) {
            if (open_clipboard_retry()) {
                EmptyClipboard();
                if (saved_text) {
                    HGLOBAL hRestore = GlobalAlloc(GMEM_MOVEABLE, (saved_chars + 1) * sizeof(wchar_t));
                    if (hRestore) {
                        wchar_t *rd = (wchar_t *)GlobalLock(hRestore);
                        if (rd) {
                            memcpy(rd, saved_text, (saved_chars + 1) * sizeof(wchar_t));
                            GlobalUnlock(hRestore);
                            if (!SetClipboardData(CF_UNICODETEXT, hRestore)) {
                                GlobalFree(hRestore);
                            }
                        } else {
                            GlobalFree(hRestore);
                        }
                    }
                }
                CloseClipboard();
            }
        }
    }

    free(saved_text);
    return 1;
}

static int inject_unicode_w(const wchar_t *text, size_t wlen) {
    /* Batched SendInput with KEYEVENTF_UNICODE for Electron/Chromium reliability */
    const size_t BATCH = 32;
    INPUT batch[64];

    size_t i = 0;
    while (i < wlen) {
        size_t count = 0;
        while (i < wlen && count < BATCH) {
            wchar_t ch = text[i++];
            INPUT *d = &batch[count * 2];
            INPUT *u = &batch[count * 2 + 1];
            ZeroMemory(d, sizeof(INPUT));
            ZeroMemory(u, sizeof(INPUT));
            d->type = INPUT_KEYBOARD;
            d->ki.wScan = (WORD)ch;
            d->ki.dwFlags = KEYEVENTF_UNICODE;
            u->type = INPUT_KEYBOARD;
            u->ki.wScan = (WORD)ch;
            u->ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            count++;
        }
        if (count > 0) {
            SendInput((UINT)(count * 2), batch, sizeof(INPUT));
            if (i < wlen) Sleep(4);
        }
    }
    return 1;
}

int inject_text_utf8(const char *utf8_text, int mode_unicode, int restore_clipboard) {
    if (!utf8_text || !*utf8_text) return 0;

    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8_text, -1, NULL, 0);
    if (needed <= 1) return 0;

    wchar_t *raw = (wchar_t *)malloc((size_t)(needed + 2) * sizeof(wchar_t));
    if (!raw) return 0;

    int written = MultiByteToWideChar(CP_UTF8, 0, utf8_text, -1, raw + 1, needed);
    if (written <= 1) {
        free(raw);
        return 0;
    }

    wchar_t *start = raw + 1;
    size_t wlen = (size_t)(written - 1);

    /* Trim leading/trailing whitespace */
    while (wlen > 0 && iswspace(*start)) { start++; wlen--; }
    while (wlen > 0 && iswspace(start[wlen - 1])) { wlen--; }
    start[wlen] = L'\0';
    if (wlen == 0) {
        free(raw);
        return 0;
    }

    /* Smart ASCII word boundary space between consecutive segments */
    if (g_last_was_alnum && is_ascii_alnum_w(start[0])) {
        start--;
        *start = L' ';
        wlen++;
    }
    g_last_was_alnum = is_ascii_alnum_w(start[wlen - 1]);

    /* Wait briefly for any physically held hotkey modifiers to lift */
    hotkey_release_wait(150);

    int ok = 0;
    if (mode_unicode) {
        ok = inject_unicode_w(start, wlen);
    } else {
        ok = inject_clipboard_w(start, wlen, restore_clipboard);
        if (!ok) {
            vf_log(1, "[inject] clipboard failed, falling back to unicode SendInput");
            ok = inject_unicode_w(start, wlen);
        }
    }

    free(raw);
    return ok;
}
