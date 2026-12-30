#include "voicefloat.h"
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static CRITICAL_SECTION g_llm_lock;
static int              g_llm_lock_init = 0;
static HINTERNET        g_sess_direct = NULL;
static HINTERNET        g_sess_proxy  = NULL;

static void ensure_lock(void) {
    if (!g_llm_lock_init) {
        InitializeCriticalSection(&g_llm_lock);
        g_llm_lock_init = 1;
    }
}

static double qpc_now_ms(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static int ends_with_ci_w(const wchar_t *str, const wchar_t *suffix) {
    if (!str || !suffix) return 0;
    size_t sl = wcslen(str);
    size_t xl = wcslen(suffix);
    if (xl > sl) return 0;
    return _wcsicmp(str + sl - xl, suffix) == 0;
}

/* Domestic China LLM endpoints bypass Clash/VPN proxy for ~0.3-0.5s latency */
static int is_domestic_host_w(const wchar_t *host) {
    if (!host || !*host) return 0;
    return ends_with_ci_w(host, L".cn") ||
           ends_with_ci_w(host, L".aliyuncs.com") ||
           ends_with_ci_w(host, L".deepseek.com") ||
           ends_with_ci_w(host, L".volces.com") ||
           ends_with_ci_w(host, L".baidubce.com") ||
           ends_with_ci_w(host, L".tencentcloudapi.com");
}

static HINTERNET get_session(int direct) {
    ensure_lock();
    EnterCriticalSection(&g_llm_lock);
    HINTERNET h = direct ? g_sess_direct : g_sess_proxy;
    if (!h) {
        if (direct) {
            h = WinHttpOpen(L"AuraMic/2.3",
                            WINHTTP_ACCESS_TYPE_NO_PROXY,
                            WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
            g_sess_direct = h;
        } else {
            h = WinHttpOpen(L"AuraMic/2.3",
                            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
            if (!h) {
                h = WinHttpOpen(L"AuraMic/2.3",
                                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
            }
            g_sess_proxy = h;
        }
    }
    LeaveCriticalSection(&g_llm_lock);
    return h;
}

void llm_polish_shutdown(void) {
    if (!g_llm_lock_init) return;
    EnterCriticalSection(&g_llm_lock);
    if (g_sess_direct) { WinHttpCloseHandle(g_sess_direct); g_sess_direct = NULL; }
    if (g_sess_proxy)  { WinHttpCloseHandle(g_sess_proxy);  g_sess_proxy  = NULL; }
    LeaveCriticalSection(&g_llm_lock);
}

static void json_escape_str(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 7 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
        else if (c == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else if (c == '\r') { out[j++] = '\\'; out[j++] = 'r'; }
        else if (c == '\t') { out[j++] = '\\'; out[j++] = 't'; }
        else if (c < 0x20)  { j += (size_t)snprintf(out + j, cap - j, "\\u%04x", c); }
        else { out[j++] = (char)c; }
    }
    out[j] = '\0';
}

static int append_cp_utf8(unsigned int cp, char *out, size_t *j, size_t cap) {
    if (cp < 0x80) {
        if (*j + 1 >= cap) return 0;
        out[(*j)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*j + 2 >= cap) return 0;
        out[(*j)++] = (char)(0xC0 | (cp >> 6));
        out[(*j)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        if (*j + 3 >= cap) return 0;
        out[(*j)++] = (char)(0xE0 | (cp >> 12));
        out[(*j)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*j)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        if (*j + 4 >= cap) return 0;
        out[(*j)++] = (char)(0xF0 | (cp >> 18));
        out[(*j)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*j)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*j)++] = (char)(0x80 | (cp & 0x3F));
    }
    return 1;
}

static const char *find_key_after(const char *start, const char *key) {
    if (!start || !key) return NULL;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t plen = strlen(pat);
    const char *scan = start;
    while ((scan = strstr(scan, pat)) != NULL) {
        const char *p = scan + plen;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == ':') return p + 1;
        scan += plen;
    }
    return NULL;
}

/* Parse OpenAI-compatible choices[0].message.content -> UTF-8 */
static int extract_choice_content(const char *json, char *out, size_t cap) {
    if (!json || !out || cap == 0) return 0;
    out[0] = '\0';

    const char *choices = find_key_after(json, "choices");
    const char *msg = choices ? find_key_after(choices, "message") : NULL;
    const char *p = msg ? find_key_after(msg, "content") : find_key_after(json, "content");
    if (!p) return 0;

    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return 0;
    p++;

    size_t j = 0;
    while (*p && *p != '"' && j + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[j++] = '\n';
            else if (*p == 'r') out[j++] = '\r';
            else if (*p == 't') out[j++] = '\t';
            else if (*p == '"' || *p == '\\' || *p == '/') out[j++] = *p;
            else if (*p == 'u' &&
                     isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
                     isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
                char hx[5] = { p[1], p[2], p[3], p[4], 0 };
                unsigned int cp = (unsigned int)strtoul(hx, NULL, 16);
                p += 4;
                /* Handle UTF-16 surrogate pair */
                if (cp >= 0xD800 && cp <= 0xDBFF &&
                    p[1] == '\\' && p[2] == 'u' &&
                    isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4]) &&
                    isxdigit((unsigned char)p[5]) && isxdigit((unsigned char)p[6])) {
                    char hx2[5] = { p[3], p[4], p[5], p[6], 0 };
                    unsigned int low = (unsigned int)strtoul(hx2, NULL, 16);
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        p += 6;
                    }
                }
                if (!append_cp_utf8(cp, out, &j, cap)) break;
            } else {
                out[j++] = *p;
            }
            p++;
        } else {
            out[j++] = *p++;
        }
    }
    out[j] = '\0';
    return j > 0;
}

static void trim_and_unquote_u8(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    size_t st = 0;
    while (st < n && (s[st] == ' ' || s[st] == '\t' || s[st] == '\r' || s[st] == '\n')) st++;
    while (n > st && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    if (st > 0) memmove(s, s + st, n - st);
    s[n - st] = '\0';
    n -= st;

    /* Strip stray wrapping ASCII quotes */
    if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) {
        memmove(s, s + 1, n - 2);
        s[n - 2] = '\0';
    }
}

static const char *get_system_prompt(const char *style) {
    if (style && strcmp(style, "light") == 0) {
        return "你是语音输入法的轻量整理器。仅去除明显口水词（呃、嗯、那个等）与结巴重复、补充准确标点，"
               "尽量保留原话用词与语气。严禁扩写、严禁回答用户问题、严禁添加任何解释或引号，只直接输出纯文本。";
    }
    if (style && strcmp(style, "concise") == 0) {
        return "你是语音输入法的书面精炼器。去除口水词、结巴与冗余重复，精炼合并啰嗦表达为紧凑自然的书面语，"
               "修正明显同音错别字并合理分段。严禁回答用户问题或补充原话没有的信息，只直接输出纯文本。";
    }
    return "你是语音输入法的极速文本整理器。请把用户的口语语音转写整理为自然流畅的书面表达："
           "去除口水词（呃、嗯、那个、就是说等）、删除结巴与无意义重复、顺通口语语序、修正明显同音错别字、补充准确标点与自然分段。"
           "严禁回答用户问题、严禁补充原话没有的信息、严禁添加任何解释或引号，只直接输出整理后的纯文本。";
}

static int starts_with_ci_ascii(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    size_t pl = strlen(prefix);
    return _strnicmp(s, prefix, pl) == 0;
}

static int contains_ci_ascii(const char *s, const char *sub) {
    if (!s || !sub || !*sub) return 0;
    size_t xl = strlen(sub);
    for (const char *p = s; *p; p++) {
        if (_strnicmp(p, sub, xl) == 0) return 1;
    }
    return 0;
}

static int do_polish_request(const vf_config_t *cfg, const wchar_t *host_w, const wchar_t *path_w,
                             INTERNET_PORT port, int is_https, int is_direct,
                             const char *in_u8, const char *extra_field,
                             int timeout_ms, DWORD *out_status,
                             char *out_u8, size_t out_cap, char *err_u8, size_t err_cap) {
    *out_status = 0;
    HINTERNET sess = get_session(is_direct);
    if (!sess) {
        if (err_u8) snprintf(err_u8, err_cap, "WinHTTP 会话初始化失败");
        return 0;
    }
    HINTERNET conn = WinHttpConnect(sess, host_w, port, 0);
    if (!conn) {
        if (err_u8) snprintf(err_u8, err_cap, "连接服务器失败 (%lu)", GetLastError());
        return 0;
    }
    HINTERNET req = WinHttpOpenRequest(conn, L"POST", path_w, NULL,
                                       WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        WinHttpCloseHandle(conn);
        if (err_u8) snprintf(err_u8, err_cap, "创建请求失败 (%lu)", GetLastError());
        return 0;
    }
    WinHttpSetTimeouts(req, 1200, 1500, 1500, timeout_ms);

    wchar_t key_w[320] = {0};
    MultiByteToWideChar(CP_UTF8, 0, cfg->llm_api_key, -1, key_w, 320);
    wchar_t hdrs[512];
    swprintf_s(hdrs, 512,
               L"Content-Type: application/json; charset=utf-8\r\n"
               L"Authorization: Bearer %s\r\n",
               key_w);
    SecureZeroMemory(key_w, sizeof(key_w));

    char esc_model[160], esc_sys[1024], esc_user[4096];
    json_escape_str(cfg->llm_model, esc_model, sizeof(esc_model));
    json_escape_str(get_system_prompt(cfg->llm_style), esc_sys, sizeof(esc_sys));
    json_escape_str(in_u8, esc_user, sizeof(esc_user));

    char *body = (char *)malloc(6144);
    if (!body) {
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        SecureZeroMemory(hdrs, sizeof(hdrs));
        return 0;
    }
    int body_len = snprintf(body, 6144,
        "{\"model\":\"%s\",\"temperature\":0.1,\"max_tokens\":512,\"stream\":false%s,"
        "\"messages\":[{\"role\":\"system\",\"content\":\"%s\"},{\"role\":\"user\",\"content\":\"%s\"}]}",
        esc_model, extra_field ? extra_field : "", esc_sys, esc_user);

    BOOL ok = WinHttpSendRequest(req, hdrs, (DWORD)-1, body, (DWORD)body_len, (DWORD)body_len, 0);
    SecureZeroMemory(hdrs, sizeof(hdrs));
    free(body);

    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    if (!ok) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        if (err_u8) {
            if (err == ERROR_WINHTTP_TIMEOUT) snprintf(err_u8, err_cap, "请求超时 (>%dms)", timeout_ms);
            else snprintf(err_u8, err_cap, "网络请求失败 (%lu)", err);
        }
        return 0;
    }

    DWORD status_code = 0, sz = sizeof(status_code);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sz, WINHTTP_NO_HEADER_INDEX);
    *out_status = status_code;

    char *resp = (char *)malloc(65536);
    size_t rlen = 0;
    if (resp) {
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0 && rlen + 1 < 65536) {
            DWORD to_read = avail;
            if (to_read > 65535 - (DWORD)rlen) to_read = 65535 - (DWORD)rlen;
            DWORD got = 0;
            if (!WinHttpReadData(req, resp + rlen, to_read, &got) || got == 0) break;
            rlen += got;
        }
        resp[rlen] = '\0';
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);

    if (status_code != 200) {
        if (err_u8) {
            if (status_code == 401 || status_code == 403)
                snprintf(err_u8, err_cap, "HTTP %lu：API Key 无效或无权限", status_code);
            else if (status_code == 404)
                snprintf(err_u8, err_cap, "HTTP 404：模型或接口地址不存在");
            else if (status_code == 429)
                snprintf(err_u8, err_cap, "HTTP 429：调用频率超限");
            else
                snprintf(err_u8, err_cap, "HTTP %lu 错误", status_code);
        }
        free(resp);
        return 0;
    }

    if (!resp || rlen == 0 || !extract_choice_content(resp, out_u8, out_cap)) {
        free(resp);
        if (err_u8) snprintf(err_u8, err_cap, "返回内容解析失败");
        return 0;
    }
    free(resp);
    return 1;
}

int llm_polish_text(const vf_config_t *cfg, const char *in_u8,
                    char *out_u8, size_t out_cap,
                    int *out_ms, char *err_u8, size_t err_cap) {
    if (out_ms) *out_ms = 0;
    if (out_u8 && out_cap > 0) out_u8[0] = '\0';
    if (err_u8 && err_cap > 0) err_u8[0] = '\0';

    if (!cfg || !in_u8 || !out_u8 || out_cap == 0) return 0;
    size_t in_len = strlen(in_u8);
    if (in_len < 6) {
        /* Short 1-word utterance: skip network call */
        return 0;
    }
    if (!cfg->llm_api_key[0]) {
        if (err_u8) snprintf(err_u8, err_cap, "未填写 API Key");
        return 0;
    }
    if (!cfg->llm_endpoint[0] || !cfg->llm_model[0]) {
        if (err_u8) snprintf(err_u8, err_cap, "接口地址或模型 ID 为空");
        return 0;
    }

    double t0 = qpc_now_ms();

    wchar_t url_w[512] = {0};
    if (MultiByteToWideChar(CP_UTF8, 0, cfg->llm_endpoint, -1, url_w, 512) <= 0) {
        if (err_u8) snprintf(err_u8, err_cap, "接口地址编码无效");
        return 0;
    }

    wchar_t host_w[256] = {0};
    wchar_t path_w[512] = {0};
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host_w;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path_w;
    uc.dwUrlPathLength = 512;
    if (!WinHttpCrackUrl(url_w, 0, 0, &uc)) {
        if (err_u8) snprintf(err_u8, err_cap, "接口地址格式错误");
        return 0;
    }
    if (!path_w[0]) wcscpy_s(path_w, 512, L"/");

    int is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    int is_direct = is_domestic_host_w(host_w);
    int timeout_ms = cfg->llm_timeout_ms;
    if (timeout_ms < 1000) timeout_ms = 3000;
    if (timeout_ms > 8000) timeout_ms = 8000;

    /* Optional thinking-mode bypass for newer hybrid-reasoning flash models */
    const char *extra = "";
    if (cfg->llm_disable_thinking) {
        if (starts_with_ci_ascii(cfg->llm_model, "glm-4.5") ||
            starts_with_ci_ascii(cfg->llm_model, "glm-4.6") ||
            starts_with_ci_ascii(cfg->llm_model, "glm-4.7") ||
            starts_with_ci_ascii(cfg->llm_model, "glm-5")) {
            extra = ",\"thinking\":{\"type\":\"disabled\"}";
        } else if (contains_ci_ascii(cfg->llm_model, "qwen") &&
                   ends_with_ci_w(host_w, L".aliyuncs.com")) {
            extra = ",\"enable_thinking\":false";
        }
    }

    DWORD status = 0;
    int ok = do_polish_request(cfg, host_w, path_w, uc.nPort, is_https, is_direct,
                               in_u8, extra, timeout_ms, &status, out_u8, out_cap, err_u8, err_cap);
    /* Auto-retry once without thinking parameter if server rejected it with HTTP 400 */
    if (!ok && status == 400 && extra[0] != '\0') {
        ok = do_polish_request(cfg, host_w, path_w, uc.nPort, is_https, is_direct,
                               in_u8, "", timeout_ms, &status, out_u8, out_cap, err_u8, err_cap);
    }

    int elapsed = (int)(qpc_now_ms() - t0);
    if (out_ms) *out_ms = elapsed;
    if (!ok) return 0;

    trim_and_unquote_u8(out_u8);
    size_t olen = strlen(out_u8);
    if (olen == 0) {
        if (err_u8) snprintf(err_u8, err_cap, "模型返回为空");
        return 0;
    }
    if (olen > in_len * 2 + 96) {
        out_u8[0] = '\0';
        if (err_u8) snprintf(err_u8, err_cap, "输出异常过长，已回退原文");
        return 0;
    }
    return 1;
}

/* ── Dynamic /models fetcher for OpenAI-compatible providers ───────────────── */
static void derive_models_url(const char *endpoint_u8, char *out, size_t cap) {
    char tmp[512];
    strncpy_s(tmp, sizeof(tmp), endpoint_u8 ? endpoint_u8 : "", _TRUNCATE);
    char *q = strchr(tmp, '?');
    if (q) *q = '\0';
    size_t n = strlen(tmp);
    while (n > 0 && (tmp[n - 1] == '/' || tmp[n - 1] == ' ' || tmp[n - 1] == '\t')) {
        tmp[--n] = '\0';
    }
    const char *s1 = "/chat/completions";
    const char *s2 = "/completions";
    const char *s3 = "/models";
    size_t l1 = strlen(s1), l2 = strlen(s2), l3 = strlen(s3);
    if (n >= l1 && _stricmp(tmp + n - l1, s1) == 0) {
        tmp[n - l1] = '\0';
        snprintf(out, cap, "%s/models", tmp);
    } else if (n >= l2 && _stricmp(tmp + n - l2, s2) == 0) {
        tmp[n - l2] = '\0';
        snprintf(out, cap, "%s/models", tmp);
    } else if (n >= l3 && _stricmp(tmp + n - l3, s3) == 0) {
        strncpy_s(out, cap, tmp, _TRUNCATE);
    } else {
        snprintf(out, cap, "%s/models", tmp);
    }
}

static int parse_models_json_array(const char *json, char *out_arr, size_t out_cap) {
    if (!json || !out_arr || out_cap < 4) return 0;
    const char *scan = find_key_after(json, "data");
    if (!scan) scan = json;

    char ids[200][128];
    int count = 0;

    const char *p = scan;
    while (count < 200 && (p = strstr(p, "\"id\"")) != NULL) {
        p += 4;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != ':') continue;
        p++;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '"') continue;
        p++;
        char id[128];
        size_t j = 0;
        while (*p && *p != '"' && j + 1 < sizeof(id)) {
            if (*p == '\\' && p[1]) { p++; id[j++] = *p++; }
            else id[j++] = *p++;
        }
        id[j] = '\0';
        if (id[0] == '\0') continue;

        /* Skip obvious non-chat embedding/rerank/audio-only models if list is huge? Keep all unique clean IDs. */
        int dup = 0;
        for (int k = 0; k < count; k++) {
            if (strcmp(ids[k], id) == 0) { dup = 1; break; }
        }
        if (!dup) {
            strcpy_s(ids[count++], sizeof(ids[0]), id);
        }
    }

    if (count == 0) return 0;
    size_t pos = 0;
    out_arr[pos++] = '[';
    for (int i = 0; i < count; i++) {
        char esc[280];
        json_escape_str(ids[i], esc, sizeof(esc));
        size_t need = strlen(esc) + 4;
        if (pos + need >= out_cap) break;
        if (i > 0) out_arr[pos++] = ',';
        out_arr[pos++] = '"';
        memcpy(out_arr + pos, esc, strlen(esc));
        pos += strlen(esc);
        out_arr[pos++] = '"';
    }
    out_arr[pos++] = ']';
    out_arr[pos] = '\0';
    return count;
}

int llm_fetch_models(const char *endpoint_u8, const char *api_key_u8,
                     char *out_json_array, size_t out_cap,
                     int *out_ms, char *err_u8, size_t err_cap) {
    if (out_ms) *out_ms = 0;
    if (out_json_array && out_cap > 2) strcpy_s(out_json_array, out_cap, "[]");
    if (err_u8 && err_cap > 0) err_u8[0] = '\0';

    if (!endpoint_u8 || !*endpoint_u8) {
        if (err_u8) snprintf(err_u8, err_cap, "接口地址为空");
        return 0;
    }
    if (!api_key_u8 || !*api_key_u8) {
        if (err_u8) snprintf(err_u8, err_cap, "请先填写 API Key");
        return 0;
    }

    double t0 = qpc_now_ms();
    char murl_u8[512];
    derive_models_url(endpoint_u8, murl_u8, sizeof(murl_u8));

    wchar_t url_w[512] = {0};
    if (MultiByteToWideChar(CP_UTF8, 0, murl_u8, -1, url_w, 512) <= 0) {
        if (err_u8) snprintf(err_u8, err_cap, "模型列表地址编码无效");
        return 0;
    }

    wchar_t host_w[256] = {0};
    wchar_t path_w[512] = {0};
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host_w;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path_w;
    uc.dwUrlPathLength = 512;
    if (!WinHttpCrackUrl(url_w, 0, 0, &uc)) {
        if (err_u8) snprintf(err_u8, err_cap, "模型列表地址格式错误");
        return 0;
    }
    if (!path_w[0]) wcscpy_s(path_w, 512, L"/models");

    int is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    int is_direct = is_domestic_host_w(host_w);

    HINTERNET sess = get_session(is_direct);
    if (!sess) {
        if (err_u8) snprintf(err_u8, err_cap, "WinHTTP 初始化失败");
        return 0;
    }
    HINTERNET conn = WinHttpConnect(sess, host_w, uc.nPort, 0);
    if (!conn) {
        if (err_u8) snprintf(err_u8, err_cap, "连接服务器失败 (%lu)", GetLastError());
        return 0;
    }
    HINTERNET req = WinHttpOpenRequest(conn, L"GET", path_w, NULL,
                                       WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        WinHttpCloseHandle(conn);
        if (err_u8) snprintf(err_u8, err_cap, "创建请求失败 (%lu)", GetLastError());
        return 0;
    }
    WinHttpSetTimeouts(req, 1500, 2000, 2000, 5000);

    wchar_t key_w[320] = {0};
    MultiByteToWideChar(CP_UTF8, 0, api_key_u8, -1, key_w, 320);
    wchar_t hdrs[512];
    swprintf_s(hdrs, 512, L"Authorization: Bearer %s\r\n", key_w);
    SecureZeroMemory(key_w, sizeof(key_w));

    BOOL ok = WinHttpSendRequest(req, hdrs, (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    SecureZeroMemory(hdrs, sizeof(hdrs));
    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    if (!ok) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        if (out_ms) *out_ms = (int)(qpc_now_ms() - t0);
        if (err_u8) snprintf(err_u8, err_cap, "拉取失败 (%lu)", err);
        return 0;
    }

    DWORD status_code = 0, sz = sizeof(status_code);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sz, WINHTTP_NO_HEADER_INDEX);

    size_t cap_resp = 262144;
    char *resp = (char *)malloc(cap_resp);
    size_t rlen = 0;
    if (resp) {
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0 && rlen + 1 < cap_resp) {
            DWORD to_read = avail;
            if (to_read > (DWORD)(cap_resp - 1 - rlen)) to_read = (DWORD)(cap_resp - 1 - rlen);
            DWORD got = 0;
            if (!WinHttpReadData(req, resp + rlen, to_read, &got) || got == 0) break;
            rlen += got;
        }
        resp[rlen] = '\0';
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    if (out_ms) *out_ms = (int)(qpc_now_ms() - t0);

    if (status_code == 404 || status_code == 405) {
        free(resp);
        if (err_u8) snprintf(err_u8, err_cap, "该接口未开放 /models 列表（已自动使用内置精选清单）");
        return 0;
    }
    if (status_code == 401 || status_code == 403) {
        free(resp);
        if (err_u8) snprintf(err_u8, err_cap, "HTTP %lu：API Key 无效或无权限", status_code);
        return 0;
    }
    if (status_code != 200) {
        free(resp);
        if (err_u8) snprintf(err_u8, err_cap, "HTTP %lu 错误", status_code);
        return 0;
    }

    int cnt = resp ? parse_models_json_array(resp, out_json_array, out_cap) : 0;
    free(resp);
    if (cnt <= 0) {
        if (err_u8) snprintf(err_u8, err_cap, "未解析到可用模型（已保留当前清单）");
        return 0;
    }
    return 1;
}
