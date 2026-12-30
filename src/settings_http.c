/* WinSock2 MUST be included before windows.h / voicefloat.h */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "voicefloat.h"
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef BOOLEAN (WINAPI *RtlGenRandom_t)(PVOID, ULONG);

static HANDLE      g_http_thread = NULL;
static _Atomic int g_http_stop = 0;
static SOCKET      g_listen_sock = INVALID_SOCKET;
static int         g_port = 0;
static char        g_token[40] = {0};

static vf_mic_device_t g_dev_cache[24];
static int             g_dev_count = 0;
static ULONGLONG       g_dev_tick = 0;

/* ── Cryptographic random 32-hex session token ─────────────────────────────── */
static void generate_token(void) {
    unsigned char buf[16];
    int ok = 0;
    HMODULE adv = GetModuleHandleW(L"advapi32.dll");
    if (adv) {
        RtlGenRandom_t fn = (RtlGenRandom_t)GetProcAddress(adv, "SystemFunction036");
        if (fn && fn(buf, sizeof(buf))) ok = 1;
    }
    if (!ok) {
        LARGE_INTEGER pc;
        QueryPerformanceCounter(&pc);
        DWORD tick = GetTickCount();
        DWORD pid = GetCurrentProcessId();
        unsigned long long s = ((unsigned long long)pc.QuadPart) ^ ((unsigned long long)tick << 17) ^ ((unsigned long long)pid << 33);
        for (int i = 0; i < 16; i++) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = (unsigned char)(s >> 32);
        }
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        g_token[i * 2]     = hex[(buf[i] >> 4) & 0xF];
        g_token[i * 2 + 1] = hex[buf[i] & 0xF];
    }
    g_token[32] = '\0';
}

/* ── Minimal JSON helpers ──────────────────────────────────────────────────── */
static void json_escape(const char *in, char *out, size_t cap) {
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

static const char *json_find_key_colon(const char *json, const char *key) {
    if (!json || !key) return NULL;
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t plen = strlen(pat);
    const char *scan = json;
    while ((scan = strstr(scan, pat)) != NULL) {
        const char *p = scan + plen;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == ':') return p + 1;
        scan += plen;
    }
    return NULL;
}

static int json_get_string(const char *json, const char *key, char *out, size_t cap) {
    if (!json || !key || !out || cap == 0) return 0;
    const char *p = json_find_key_colon(json, key);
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
            else if (*p == 'u' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
                     isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
                char hx[5] = { p[1], p[2], p[3], p[4], 0 };
                unsigned int cp = (unsigned int)strtoul(hx, NULL, 16);
                p += 4;
                if (cp < 0x80) {
                    out[j++] = (char)cp;
                } else if (cp < 0x800 && j + 2 < cap) {
                    out[j++] = (char)(0xC0 | (cp >> 6));
                    out[j++] = (char)(0x80 | (cp & 0x3F));
                } else if (j + 3 < cap) {
                    out[j++] = (char)(0xE0 | (cp >> 12));
                    out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[j++] = (char)(0x80 | (cp & 0x3F));
                }
            } else {
                out[j++] = *p;
            }
            p++;
        } else {
            out[j++] = *p++;
        }
    }
    out[j] = '\0';
    return 1;
}

static int json_get_bool(const char *json, const char *key, int *out) {
    if (!json || !key || !out) return 0;
    const char *p = json_find_key_colon(json, key);
    if (!p) return 0;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!strncmp(p, "true", 4))  { *out = 1; return 1; }
    if (!strncmp(p, "false", 5)) { *out = 0; return 1; }
    return 0;
}

static int json_get_double(const char *json, const char *key, double *out) {
    if (!json || !key || !out) return 0;
    const char *p = json_find_key_colon(json, key);
    if (!p) return 0;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!(*p == '-' || *p == '.' || isdigit((unsigned char)*p))) return 0;
    *out = atof(p);
    return 1;
}

/* ── HTTP response helpers ─────────────────────────────────────────────────── */
static void send_all(SOCKET s, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, (int)(len - sent), 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void send_response(SOCKET s, const char *status, const char *ctype, const char *body, size_t body_len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Connection: close\r\n\r\n",
        status, ctype, body_len);
    if (hlen > 0) send_all(s, hdr, (size_t)hlen);
    if (body && body_len > 0) send_all(s, body, body_len);
}

static int header_matches_token(const char *hdr_block) {
    const char *p = hdr_block;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        if (line_len == 0) break;
        if (line_len > 16 && _strnicmp(p, "X-AuraMic-Token:", 16) == 0) {
            const char *v = p + 16;
            while (v < p + line_len && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)((p + line_len) - v);
            while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
            if (vlen == strlen(g_token) && memcmp(v, g_token, vlen) == 0) return 1;
        }
        if (!eol) break;
        p = eol + 2;
    }
    return 0;
}

static void format_last_probe_json(char *buf, size_t cap, const vf_config_t *cfg, const vf_status_t *st) {
    char esc_hk[160], esc_text[1200], esc_err[600], esc_amic[320];
    json_escape(cfg->hotkey, esc_hk, sizeof(esc_hk));
    json_escape(st->last_text, esc_text, sizeof(esc_text));
    json_escape(st->error_msg, esc_err, sizeof(esc_err));
    json_escape(st->active_mic, esc_amic, sizeof(esc_amic));

    const char *st_name = (st->state == VF_STATE_LOADING)     ? "loading" :
                          (st->state == VF_STATE_IDLE)        ? "idle" :
                          (st->state == VF_STATE_RECORDING)   ? "recording" :
                          (st->state == VF_STATE_RECOGNIZING) ? "recognizing" : "error";

    snprintf(buf, cap,
        "{"
        "\"state\":\"%s\","
        "\"modelReady\":%s,"
        "\"activeProvider\":\"%s\","
        "\"modelEngine\":\"%s\","
        "\"activeMic\":\"%s\","
        "\"recording\":%s,"
        "\"streaming\":%s,"
        "\"sampleRate\":%d,"
        "\"level\":%.5f,"
        "\"hotkey\":\"%s\","
        "\"lastText\":\"%s\","
        "\"lastLatencyMs\":%d,"
        "\"totalInjected\":%d,"
        "\"error\":\"%s\""
        "}",
        st_name,
        st->model_ready ? "true" : "false",
        st->active_provider,
        st->active_engine[0] ? st->active_engine : cfg->model_engine,
        esc_amic,
        st->recording ? "true" : "false",
        st->streaming ? "true" : "false",
        st->sample_rate,
        st->level,
        esc_hk,
        esc_text,
        st->last_latency_ms,
        st->total_injected,
        esc_err);
}

static void build_status_json(char *buf, size_t cap) {
    vf_config_t cfg;
    vf_status_t st;
    vf_config_get(&cfg);
    vf_status_get(&st);

    char esc_scene[80], esc_theme[80], probe_json[3072];
    json_escape(cfg.scene_preset[0] ? cfg.scene_preset : "custom", esc_scene, sizeof(esc_scene));
    json_escape(cfg.theme_preset[0] ? cfg.theme_preset : "aemeath_starlight", esc_theme, sizeof(esc_theme));
    format_last_probe_json(probe_json, sizeof(probe_json), &cfg, &st);

    snprintf(buf, cap,
        "{"
        "\"scenePreset\":\"%s\","
        "\"themePreset\":\"%s\","
        "\"llmPolish\":%s,"
        "\"autoStopMin\":%d,"
        "\"lastProbe\":%s"
        "}",
        esc_scene,
        esc_theme,
        cfg.llm_polish ? "true" : "false",
        cfg.auto_stop_min,
        probe_json);
}

static void build_config_json(char *buf, size_t cap, int force_refresh) {
    vf_config_t cfg;
    vf_status_t st;
    vf_config_get(&cfg);
    vf_status_get(&st);

    char esc_hk[160], esc_hw[1200], esc_mid[320], esc_mname[320], esc_scene[80], esc_theme[80];
    char esc_lpre[64], esc_lpid[160], esc_lurl[600], esc_lmod[160], esc_lkey[600], esc_lsty[64];
    char probe_json[3072];
    json_escape(cfg.hotkey, esc_hk, sizeof(esc_hk));
    json_escape(cfg.hotwords, esc_hw, sizeof(esc_hw));
    json_escape(cfg.mic_device_id, esc_mid, sizeof(esc_mid));
    json_escape(cfg.mic_device_name, esc_mname, sizeof(esc_mname));
    json_escape(cfg.scene_preset[0] ? cfg.scene_preset : "custom", esc_scene, sizeof(esc_scene));
    json_escape(cfg.theme_preset[0] ? cfg.theme_preset : "aemeath_starlight", esc_theme, sizeof(esc_theme));
    json_escape(cfg.llm_preset[0] ? cfg.llm_preset : "zhipu", esc_lpre, sizeof(esc_lpre));
    json_escape(cfg.llm_profile_id[0] ? cfg.llm_profile_id : "zhipu", esc_lpid, sizeof(esc_lpid));
    json_escape(cfg.llm_endpoint, esc_lurl, sizeof(esc_lurl));
    json_escape(cfg.llm_model, esc_lmod, sizeof(esc_lmod));
    json_escape(cfg.llm_api_key, esc_lkey, sizeof(esc_lkey));
    json_escape(cfg.llm_style[0] ? cfg.llm_style : "polish", esc_lsty, sizeof(esc_lsty));
    format_last_probe_json(probe_json, sizeof(probe_json), &cfg, &st);

    ULONGLONG now_tick = GetTickCount64();
    if (force_refresh || g_dev_tick == 0 || (now_tick - g_dev_tick) >= 10000ULL) {
        g_dev_count = mic_enumerate_devices(g_dev_cache, 24);
        g_dev_tick = now_tick;
    }
    char devs_json[8192];
    size_t dj = 0;
    devs_json[dj++] = '[';
    for (int i = 0; i < g_dev_count; i++) {
        char eid[320], ename[320];
        json_escape(g_dev_cache[i].id, eid, sizeof(eid));
        json_escape(g_dev_cache[i].name, ename, sizeof(ename));
        if (i > 0 && dj + 2 < sizeof(devs_json)) devs_json[dj++] = ',';
        int n = snprintf(devs_json + dj, sizeof(devs_json) - dj,
                         "{\"id\":\"%s\",\"name\":\"%s\",\"isDefault\":%s}",
                         eid, ename, g_dev_cache[i].is_default ? "true" : "false");
        if (n < 0 || (size_t)n >= sizeof(devs_json) - dj) break;
        dj += (size_t)n;
    }
    if (dj + 2 < sizeof(devs_json)) devs_json[dj++] = ']';
    devs_json[dj] = '\0';

    snprintf(buf, cap,
        "{"
        "\"enabled\":%s,"
        "\"hotkey\":\"%s\","
        "\"modelEngine\":\"%s\","
        "\"triggerMode\":\"%s\","
        "\"injectMode\":\"%s\","
        "\"restoreClipboard\":%s,"
        "\"provider\":\"%s\","
        "\"language\":\"%s\","
        "\"forceSimplified\":%s,"
        "\"useItn\":%s,"
        "\"hotwords\":\"%s\","
        "\"vadThreshold\":%.2f,"
        "\"silenceMs\":%d,"
        "\"maxSpeechSec\":%d,"
        "\"showFloat\":%s,"
        "\"floatOpacity\":%d,"
        "\"soundFeedback\":%s,"
        "\"micDeviceId\":\"%s\","
        "\"micDeviceName\":\"%s\","
        "\"scenePreset\":\"%s\","
        "\"themePreset\":\"%s\","
        "\"autoLaunchBroadcast\":%s,"
        "\"idleUnloadMin\":%d,"
        "\"autoStopMin\":%d,"
        "\"logText\":%s,"
        "\"cleanOral\":%s,"
        "\"llmPolish\":%s,"
        "\"llmPreset\":\"%s\","
        "\"llmProfileId\":\"%s\","
        "\"llmEndpoint\":\"%s\","
        "\"llmModel\":\"%s\","
        "\"llmApiKey\":\"%s\","
        "\"llmStyle\":\"%s\","
        "\"llmDisableThinking\":%s,"
        "\"llmTimeoutMs\":%d,"
        "\"autostart\":%s,"
        "\"devices\":%s,"
        "\"lastProbe\":%s"
        "}",
        cfg.enabled ? "true" : "false",
        esc_hk,
        cfg.model_engine,
        cfg.trigger_mode,
        cfg.inject_mode,
        cfg.restore_clipboard ? "true" : "false",
        cfg.provider,
        cfg.language,
        cfg.force_simplified ? "true" : "false",
        cfg.use_itn ? "true" : "false",
        esc_hw,
        cfg.vad_threshold,
        cfg.silence_ms,
        cfg.max_speech_sec,
        cfg.show_float ? "true" : "false",
        cfg.float_opacity,
        cfg.sound_feedback ? "true" : "false",
        esc_mid,
        esc_mname,
        esc_scene,
        esc_theme,
        cfg.auto_launch_broadcast ? "true" : "false",
        cfg.idle_unload_min,
        cfg.auto_stop_min,
        cfg.log_text ? "true" : "false",
        cfg.clean_oral ? "true" : "false",
        cfg.llm_polish ? "true" : "false",
        esc_lpre,
        esc_lpid,
        esc_lurl,
        esc_lmod,
        esc_lkey,
        esc_lsty,
        cfg.llm_disable_thinking ? "true" : "false",
        cfg.llm_timeout_ms,
        vf_get_autostart() ? "true" : "false",
        devs_json,
        probe_json);
}

static void handle_post_config(const char *body) {
    vf_config_t cfg;
    vf_config_get(&cfg);
    int b = 0;
    double d = 0.0;
    char s[512];

    if (json_get_bool(body, "enabled", &b)) cfg.enabled = b;
    if (json_get_string(body, "hotkey", s, sizeof(s)) && s[0]) strncpy_s(cfg.hotkey, sizeof(cfg.hotkey), s, _TRUNCATE);
    if (json_get_string(body, "modelEngine", s, sizeof(s)) && s[0]) strncpy_s(cfg.model_engine, sizeof(cfg.model_engine), s, _TRUNCATE);
    if (json_get_string(body, "triggerMode", s, sizeof(s)) && s[0]) strncpy_s(cfg.trigger_mode, sizeof(cfg.trigger_mode), s, _TRUNCATE);
    if (json_get_string(body, "injectMode", s, sizeof(s)) && s[0]) strncpy_s(cfg.inject_mode, sizeof(cfg.inject_mode), s, _TRUNCATE);
    if (json_get_bool(body, "restoreClipboard", &b)) cfg.restore_clipboard = b;
    if (json_get_string(body, "provider", s, sizeof(s)) && s[0]) strncpy_s(cfg.provider, sizeof(cfg.provider), s, _TRUNCATE);
    if (json_get_string(body, "language", s, sizeof(s)) && s[0]) strncpy_s(cfg.language, sizeof(cfg.language), s, _TRUNCATE);
    if (json_get_bool(body, "forceSimplified", &b)) cfg.force_simplified = b;
    if (json_get_bool(body, "useItn", &b)) cfg.use_itn = b;
    if (json_get_string(body, "hotwords", s, sizeof(s))) strncpy_s(cfg.hotwords, sizeof(cfg.hotwords), s, _TRUNCATE);
    if (json_get_double(body, "vadThreshold", &d)) cfg.vad_threshold = (float)d;
    if (json_get_double(body, "silenceMs", &d)) cfg.silence_ms = (int)(d + 0.5);
    if (json_get_double(body, "maxSpeechSec", &d)) cfg.max_speech_sec = (int)(d + 0.5);
    if (json_get_bool(body, "showFloat", &b)) cfg.show_float = b;
    if (json_get_double(body, "floatOpacity", &d)) cfg.float_opacity = (int)(d + 0.5);
    if (json_get_bool(body, "soundFeedback", &b)) cfg.sound_feedback = b;
    if (json_get_string(body, "micDeviceId", s, sizeof(s)) && s[0]) strncpy_s(cfg.mic_device_id, sizeof(cfg.mic_device_id), s, _TRUNCATE);
    if (json_get_string(body, "micDeviceName", s, sizeof(s))) strncpy_s(cfg.mic_device_name, sizeof(cfg.mic_device_name), s, _TRUNCATE);
    if (json_get_string(body, "scenePreset", s, sizeof(s)) && s[0]) {
        strncpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), s, _TRUNCATE);
    } else {
        strcpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), "custom");
    }
    if (json_get_string(body, "themePreset", s, sizeof(s)) &&
        (!strcmp(s, "aemeath_starlight") || !strcmp(s, "aemeath_mecha"))) {
        strncpy_s(cfg.theme_preset, sizeof(cfg.theme_preset), s, _TRUNCATE);
    }
    if (json_get_bool(body, "autoLaunchBroadcast", &b)) cfg.auto_launch_broadcast = b;
    if (json_get_double(body, "idleUnloadMin", &d)) cfg.idle_unload_min = (int)(d + 0.5);
    if (json_get_double(body, "autoStopMin", &d)) cfg.auto_stop_min = (int)(d + 0.5);
    if (json_get_bool(body, "logText", &b)) cfg.log_text = b;
    if (json_get_bool(body, "cleanOral", &b)) cfg.clean_oral = b;
    if (json_get_bool(body, "llmPolish", &b)) cfg.llm_polish = b;
    if (json_get_string(body, "llmPreset", s, sizeof(s)) && s[0]) strncpy_s(cfg.llm_preset, sizeof(cfg.llm_preset), s, _TRUNCATE);
    if (json_get_string(body, "llmProfileId", s, sizeof(s)) && s[0]) strncpy_s(cfg.llm_profile_id, sizeof(cfg.llm_profile_id), s, _TRUNCATE);
    if (json_get_string(body, "llmEndpoint", s, sizeof(s)) && s[0]) strncpy_s(cfg.llm_endpoint, sizeof(cfg.llm_endpoint), s, _TRUNCATE);
    if (json_get_string(body, "llmModel", s, sizeof(s)) && s[0]) strncpy_s(cfg.llm_model, sizeof(cfg.llm_model), s, _TRUNCATE);
    if (json_get_string(body, "llmApiKey", s, sizeof(s))) strncpy_s(cfg.llm_api_key, sizeof(cfg.llm_api_key), s, _TRUNCATE);
    if (json_get_string(body, "llmStyle", s, sizeof(s)) && s[0]) strncpy_s(cfg.llm_style, sizeof(cfg.llm_style), s, _TRUNCATE);
    if (json_get_bool(body, "llmDisableThinking", &b)) cfg.llm_disable_thinking = b;
    if (json_get_double(body, "llmTimeoutMs", &d)) cfg.llm_timeout_ms = (int)(d + 0.5);
    if (json_get_bool(body, "autostart", &b)) vf_set_autostart(b);

    if (cfg.idle_unload_min < 0) cfg.idle_unload_min = 0;
    if (cfg.idle_unload_min > 60) cfg.idle_unload_min = 60;
    if (cfg.auto_stop_min < 0) cfg.auto_stop_min = 0;
    if (cfg.auto_stop_min > 60) cfg.auto_stop_min = 60;
    if (cfg.llm_timeout_ms < 1000) cfg.llm_timeout_ms = 3000;
    if (cfg.llm_timeout_ms > 8000) cfg.llm_timeout_ms = 8000;

    if (cfg.vad_threshold < 0.1f) cfg.vad_threshold = 0.1f;
    if (cfg.vad_threshold > 0.9f) cfg.vad_threshold = 0.9f;
    if (cfg.silence_ms < 200) cfg.silence_ms = 200;
    if (cfg.silence_ms > 3000) cfg.silence_ms = 3000;
    if (cfg.max_speech_sec < 5) cfg.max_speech_sec = 5;
    if (cfg.max_speech_sec > 30) cfg.max_speech_sec = 30;
    if (cfg.float_opacity < 40) cfg.float_opacity = 40;
    if (cfg.float_opacity > 100) cfg.float_opacity = 100;

    vf_apply_full_config(&cfg);
}

static void serve_app_file(SOCKET s, const wchar_t *filename, const char *ctype) {
    wchar_t app_dir[MAX_PATH] = {0};
    vf_get_app_dir_w(app_dir, MAX_PATH);
    wchar_t path[MAX_PATH] = {0};
    swprintf_s(path, MAX_PATH, L"%s\\%s", app_dir, filename);

    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        const char *msg = "Not Found";
        send_response(s, "404 Not Found", "text/plain", msg, strlen(msg));
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4 * 1024 * 1024) {
        fclose(f);
        const char *msg = "Invalid file size";
        send_response(s, "500 Internal Server Error", "text/plain", msg, strlen(msg));
        return;
    }
    char *buf = (char *)malloc((size_t)sz);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);

    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-cache\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Connection: close\r\n\r\n",
        ctype, got);
    if (hlen > 0) send_all(s, hdr, (size_t)hlen);
    if (got > 0) send_all(s, buf, got);
    free(buf);
}

static void handle_get_html(SOCKET s) {
    wchar_t app_dir[MAX_PATH] = {0};
    vf_get_app_dir_w(app_dir, MAX_PATH);
    wchar_t path[MAX_PATH] = {0};
    swprintf_s(path, MAX_PATH, L"%s\\panel.html", app_dir);

    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        const char *msg = "panel.html not found";
        send_response(s, "404 Not Found", "text/plain; charset=utf-8", msg, strlen(msg));
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 2 * 1024 * 1024) {
        fclose(f);
        const char *msg = "invalid panel.html size";
        send_response(s, "500 Internal Server Error", "text/plain; charset=utf-8", msg, strlen(msg));
        return;
    }
    char *html = (char *)malloc((size_t)sz + 1);
    if (!html) { fclose(f); return; }
    size_t got = fread(html, 1, (size_t)sz, f);
    fclose(f);
    html[got] = '\0';

    char inject[160];
    snprintf(inject, sizeof(inject), "<script>window.__AURAMIC_TOKEN=\"%s\";</script>", g_token);

    const char *head = strstr(html, "<head>");
    if (head) {
        size_t pos = (size_t)(head - html) + 6;
        size_t out_len = got + strlen(inject);
        char *out = (char *)malloc(out_len + 1);
        if (out) {
            memcpy(out, html, pos);
            memcpy(out + pos, inject, strlen(inject));
            memcpy(out + pos + strlen(inject), html + pos, got - pos);
            out[out_len] = '\0';
            send_response(s, "200 OK", "text/html; charset=utf-8", out, out_len);
            free(out);
            free(html);
            return;
        }
    }
    send_response(s, "200 OK", "text/html; charset=utf-8", html, got);
    free(html);
}

static int has_plaintext_api_key(const char *json) {
    static const char *KEY = "\"apiKey\"";
    size_t klen = strlen(KEY);
    const char *scan = json;
    while (scan && (scan = strstr(scan, KEY)) != NULL) {
        const char *p = scan + klen;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == ':') {
            p++;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '"' && p[1] != '"' && strncmp(p + 1, "dpapi:", 6) != 0) {
                return 1;
            }
        }
        scan += klen;
    }
    return 0;
}

static void migrate_profiles_file(void) {
    wchar_t app_dir[MAX_PATH] = {0};
    vf_get_app_dir_w(app_dir, MAX_PATH);
    wchar_t path[MAX_PATH] = {0}, tmp[MAX_PATH] = {0};
    swprintf_s(path, MAX_PATH, L"%s\\llm_profiles.json", app_dir);
    swprintf_s(tmp, MAX_PATH, L"%s\\llm_profiles.json.tmp", app_dir);

    FILE *f = _wfopen(path, L"rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 262144) { fclose(f); return; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';

    if (has_plaintext_api_key(buf)) {
        char *enc = vf_secret_transform_json_keys(buf, 1);
        if (enc) {
            FILE *wf = _wfopen(tmp, L"wb");
            if (wf) {
                fwrite(enc, 1, strlen(enc), wf);
                fclose(wf);
                MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
                vf_log(2, "[http] migrated llm_profiles.json plaintext API keys to DPAPI");
            }
            SecureZeroMemory(enc, strlen(enc));
            free(enc);
        }
    }
    SecureZeroMemory(buf, got);
    free(buf);
}

static void handle_get_llm_profiles(SOCKET s) {
    wchar_t app_dir[MAX_PATH] = {0};
    vf_get_app_dir_w(app_dir, MAX_PATH);
    wchar_t path[MAX_PATH] = {0};
    swprintf_s(path, MAX_PATH, L"%s\\llm_profiles.json", app_dir);

    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        const char *empty = "[]";
        send_response(s, "200 OK", "application/json; charset=utf-8", empty, strlen(empty));
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 262144) {
        fclose(f);
        const char *empty = "[]";
        send_response(s, "200 OK", "application/json; charset=utf-8", empty, strlen(empty));
        return;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';

    char *plain = vf_secret_transform_json_keys(buf, 0);
    if (plain) {
        send_response(s, "200 OK", "application/json; charset=utf-8", plain, strlen(plain));
        SecureZeroMemory(plain, strlen(plain));
        free(plain);
    } else {
        send_response(s, "200 OK", "application/json; charset=utf-8", buf, got);
    }
    SecureZeroMemory(buf, got);
    free(buf);
}

static void handle_post_llm_profiles(SOCKET s, const char *body) {
    const char *p = body ? body : "";
    while (*p && isspace((unsigned char)*p)) p++;
    size_t len = strlen(p);
    if (len == 0 || len > 131072 || (*p != '[' && *p != '{')) {
        const char *bad = "{\"ok\":false,\"error\":\"invalid json\"}";
        send_response(s, "400 Bad Request", "application/json", bad, strlen(bad));
        return;
    }
    wchar_t app_dir[MAX_PATH] = {0};
    vf_get_app_dir_w(app_dir, MAX_PATH);
    wchar_t path[MAX_PATH] = {0}, tmp[MAX_PATH] = {0};
    swprintf_s(path, MAX_PATH, L"%s\\llm_profiles.json", app_dir);
    swprintf_s(tmp, MAX_PATH, L"%s\\llm_profiles.json.tmp", app_dir);

    char *enc = vf_secret_transform_json_keys(p, 1);
    const char *to_write = enc ? enc : p;
    size_t wlen = strlen(to_write);

    FILE *f = _wfopen(tmp, L"wb");
    if (!f) {
        if (enc) { SecureZeroMemory(enc, wlen); free(enc); }
        const char *err = "{\"ok\":false,\"error\":\"write failed\"}";
        send_response(s, "500 Internal Server Error", "application/json", err, strlen(err));
        return;
    }
    fwrite(to_write, 1, wlen, f);
    fclose(f);
    if (enc) { SecureZeroMemory(enc, wlen); free(enc); }
    MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
    const char *ok = "{\"ok\":true}";
    send_response(s, "200 OK", "application/json", ok, strlen(ok));
}

static void handle_client(SOCKET c) {
    DWORD tv = 3000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));

    const int req_cap = 131072;
    char *req = (char *)malloc((size_t)req_cap);
    if (!req) { closesocket(c); return; }
    int total = 0;
    while (total < req_cap - 1) {
        int n = recv(c, req + total, req_cap - 1 - total, 0);
        if (n <= 0) break;
        total += n;
        req[total] = '\0';
        char *hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) {
            int content_len = 0;
            const char *cl = req;
            while (cl < hdr_end) {
                if (_strnicmp(cl, "Content-Length:", 15) == 0) {
                    content_len = atoi(cl + 15);
                    break;
                }
                const char *nl = strstr(cl, "\r\n");
                if (!nl) break;
                cl = nl + 2;
            }
            int body_got = total - (int)((hdr_end + 4) - req);
            if (body_got >= content_len) break;
        }
    }
    if (total <= 0) { free(req); closesocket(c); return; }
    req[total] = '\0';

    char method[16] = {0}, target[512] = {0};
    if (sscanf(req, "%15s %511s", method, target) != 2) {
        free(req);
        closesocket(c);
        return;
    }

    char *hdr_end = strstr(req, "\r\n\r\n");
    const char *body = hdr_end ? (hdr_end + 4) : "";

    if (!strcmp(method, "GET") && (!strcmp(target, "/") || strncmp(target, "/?", 2) == 0)) {
        char expect[64];
        snprintf(expect, sizeof(expect), "token=%s", g_token);
        if (!strstr(target, expect)) {
            const char *msg = "Forbidden";
            send_response(c, "403 Forbidden", "text/plain", msg, strlen(msg));
            free(req);
            closesocket(c);
            return;
        }
        handle_get_html(c);
        free(req);
        closesocket(c);
        return;
    }

    if (!strcmp(method, "GET") &&
        (!strcmp(target, "/favicon.ico") || strncmp(target, "/favicon.ico?", 13) == 0)) {
        serve_app_file(c, L"auramic.ico", "image/x-icon");
        free(req);
        closesocket(c);
        return;
    }
    if (!strcmp(method, "GET") &&
        (!strcmp(target, "/icon.png") || strncmp(target, "/icon.png?", 10) == 0)) {
        serve_app_file(c, L"auramic-icon-256.png", "image/png");
        free(req);
        closesocket(c);
        return;
    }
    if (!strcmp(method, "GET") &&
        (!strcmp(target, "/manifest.webmanifest") || strncmp(target, "/manifest.webmanifest?", 21) == 0)) {
        const char *mf =
            "{\"name\":\"AuraMic 爱弥斯灵声\",\"short_name\":\"AuraMic\","
            "\"display\":\"standalone\",\"icons\":[{\"src\":\"/icon.png?v=220\","
            "\"sizes\":\"256x256\",\"type\":\"image/png\"}]}";
        send_response(c, "200 OK", "application/manifest+json; charset=utf-8", mf, strlen(mf));
        free(req);
        closesocket(c);
        return;
    }

    if (strncmp(target, "/api/", 5) == 0) {
        if (!header_matches_token(req)) {
            const char *msg = "{\"ok\":false,\"error\":\"forbidden\"}";
            send_response(c, "403 Forbidden", "application/json", msg, strlen(msg));
            free(req);
            closesocket(c);
            return;
        }

        if (!strcmp(method, "GET") &&
            (!strcmp(target, "/api/status") || strncmp(target, "/api/status?", 12) == 0)) {
            char *json = (char *)malloc(4096);
            if (json) {
                build_status_json(json, 4096);
                send_response(c, "200 OK", "application/json; charset=utf-8", json, strlen(json));
                free(json);
            }
        } else if (!strcmp(method, "GET") &&
                   (!strcmp(target, "/api/config") || strncmp(target, "/api/config?", 12) == 0)) {
            int force_refresh = (strstr(target, "refresh=1") != NULL);
            char *json = (char *)malloc(16384);
            if (json) {
                build_config_json(json, 16384, force_refresh);
                send_response(c, "200 OK", "application/json; charset=utf-8", json, strlen(json));
                free(json);
            }
        } else if (!strcmp(method, "POST") &&
                   (!strcmp(target, "/api/config") || strncmp(target, "/api/config?", 12) == 0)) {
            handle_post_config(body);
            char *json = (char *)malloc(16384);
            if (json) {
                build_config_json(json, 16384, 0);
                send_response(c, "200 OK", "application/json; charset=utf-8", json, strlen(json));
                free(json);
            }
        } else if (!strcmp(method, "GET") && !strcmp(target, "/api/llm-profiles")) {
            handle_get_llm_profiles(c);
        } else if (!strcmp(method, "POST") && !strcmp(target, "/api/llm-profiles")) {
            handle_post_llm_profiles(c, body);
        } else if (!strcmp(method, "POST") && !strcmp(target, "/api/action")) {
            char act[64] = {0};
            json_get_string(body, "action", act, sizeof(act));
            if (!strcmp(act, "preset")) {
                char preset[64] = {0};
                json_get_string(body, "preset", preset, sizeof(preset));
                if (vf_apply_scene_preset(preset)) {
                    char *json = (char *)malloc(16384);
                    if (json) {
                        build_config_json(json, 16384, 0);
                        send_response(c, "200 OK", "application/json; charset=utf-8", json, strlen(json));
                        free(json);
                    }
                } else {
                    const char *bad = "{\"ok\":false,\"error\":\"unknown preset\"}";
                    send_response(c, "400 Bad Request", "application/json", bad, strlen(bad));
                }
            } else if (!strcmp(act, "theme")) {
                char theme[64] = {0};
                json_get_string(body, "theme", theme, sizeof(theme));
                if (vf_apply_theme_preset(theme)) {
                    char *json = (char *)malloc(16384);
                    if (json) {
                        build_config_json(json, 16384, 0);
                        send_response(c, "200 OK", "application/json; charset=utf-8", json, strlen(json));
                        free(json);
                    }
                } else {
                    const char *bad = "{\"ok\":false,\"error\":\"unknown theme\"}";
                    send_response(c, "400 Bad Request", "application/json", bad, strlen(bad));
                }
            } else if (!strcmp(act, "fetch_models")) {
                vf_config_t cur;
                vf_config_get(&cur);
                char ep[512] = {0}, key[512] = {0};
                if (!json_get_string(body, "llmEndpoint", ep, sizeof(ep)) || !ep[0])
                    strncpy_s(ep, sizeof(ep), cur.llm_endpoint, _TRUNCATE);
                if (!json_get_string(body, "llmApiKey", key, sizeof(key)))
                    strncpy_s(key, sizeof(key), cur.llm_api_key, _TRUNCATE);
                char *arr = (char *)malloc(32768);
                char *resp = (char *)malloc(36864);
                char err_txt[256] = {0};
                int ms = 0;
                if (arr && resp) {
                    int ok = llm_fetch_models(ep, key, arr, 32768, &ms, err_txt, sizeof(err_txt));
                    char esc_e[512];
                    json_escape(err_txt, esc_e, sizeof(esc_e));
                    snprintf(resp, 36864,
                             "{\"ok\":%s,\"models\":%s,\"latencyMs\":%d,\"error\":\"%s\"}",
                             ok ? "true" : "false", arr, ms, esc_e);
                    send_response(c, "200 OK", "application/json; charset=utf-8", resp, strlen(resp));
                }
                free(arr);
                free(resp);
            } else if (!strcmp(act, "test_llm")) {
                vf_config_t test_cfg;
                vf_config_get(&test_cfg);
                char ts[512];
                int tb = 0;
                double td = 0.0;
                if (json_get_string(body, "llmEndpoint", ts, sizeof(ts)) && ts[0])
                    strncpy_s(test_cfg.llm_endpoint, sizeof(test_cfg.llm_endpoint), ts, _TRUNCATE);
                if (json_get_string(body, "llmModel", ts, sizeof(ts)) && ts[0])
                    strncpy_s(test_cfg.llm_model, sizeof(test_cfg.llm_model), ts, _TRUNCATE);
                if (json_get_string(body, "llmApiKey", ts, sizeof(ts)))
                    strncpy_s(test_cfg.llm_api_key, sizeof(test_cfg.llm_api_key), ts, _TRUNCATE);
                if (json_get_string(body, "llmStyle", ts, sizeof(ts)) && ts[0])
                    strncpy_s(test_cfg.llm_style, sizeof(test_cfg.llm_style), ts, _TRUNCATE);
                if (json_get_bool(body, "llmDisableThinking", &tb))
                    test_cfg.llm_disable_thinking = tb;
                if (json_get_double(body, "llmTimeoutMs", &td)) {
                    test_cfg.llm_timeout_ms = (int)(td + 0.5);
                    if (test_cfg.llm_timeout_ms < 1000) test_cfg.llm_timeout_ms = 3000;
                    if (test_cfg.llm_timeout_ms > 8000) test_cfg.llm_timeout_ms = 8000;
                }
                char sample[1024] = "呃，那个就是说，我我明天可能要去去公司开个会，然后然后把那个PPT发给你";
                char custom_in[1024] = {0};
                if (json_get_string(body, "text", custom_in, sizeof(custom_in)) && custom_in[0]) {
                    strncpy_s(sample, sizeof(sample), custom_in, _TRUNCATE);
                }
                char out_txt[2048] = {0}, err_txt[256] = {0};
                int ms = 0;
                int ok = llm_polish_text(&test_cfg, sample, out_txt, sizeof(out_txt),
                                         &ms, err_txt, sizeof(err_txt));
                char esc_in[1536], esc_out[2048], esc_e[512], resp[4608];
                json_escape(sample, esc_in, sizeof(esc_in));
                json_escape(out_txt, esc_out, sizeof(esc_out));
                json_escape(err_txt, esc_e, sizeof(esc_e));
                snprintf(resp, sizeof(resp),
                         "{\"ok\":%s,\"input\":\"%s\",\"output\":\"%s\",\"latencyMs\":%d,\"error\":\"%s\"}",
                         ok ? "true" : "false", esc_in, esc_out, ms, esc_e);
                send_response(c, "200 OK", "application/json; charset=utf-8", resp, strlen(resp));
            } else {
                if (!strcmp(act, "toggle")) vf_toggle_recording("panel_btn");
                else if (!strcmp(act, "show_float")) vf_request_menu_config("showFloat", "true");
                else if (!strcmp(act, "reset_pos")) float_ui_reset_position();
                else if (!strcmp(act, "reload_model")) asr_request_reload();
                else if (!strcmp(act, "unload_model")) asr_request_unload();
                else if (!strcmp(act, "quit")) vf_request_quit();
                const char *ok = "{\"ok\":true}";
                send_response(c, "200 OK", "application/json", ok, strlen(ok));
            }
        } else {
            const char *nf = "{\"ok\":false,\"error\":\"not found\"}";
            send_response(c, "404 Not Found", "application/json", nf, strlen(nf));
        }
        free(req);
        closesocket(c);
        return;
    }

    const char *nf = "Not Found";
    send_response(c, "404 Not Found", "text/plain", nf, strlen(nf));
    free(req);
    closesocket(c);
}

static DWORD WINAPI http_thread_proc(LPVOID param) {
    (void)param;
    while (!atomic_load(&g_http_stop)) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(g_listen_sock, &fds);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        int r = select(0, &fds, NULL, NULL, &tv);
        if (r > 0 && FD_ISSET(g_listen_sock, &fds)) {
            SOCKET c = accept(g_listen_sock, NULL, NULL);
            if (c != INVALID_SOCKET) handle_client(c);
        }
    }
    vf_log(2, "[http] settings server exited cleanly");
    return 0;
}

int settings_http_start(void) {
    if (g_http_thread) return 1;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        vf_log(0, "[http] WSAStartup failed");
        return 0;
    }
    generate_token();

    g_listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen_sock == INVALID_SOCKET) {
        vf_log(0, "[http] socket() failed");
        WSACleanup();
        return 0;
    }

    struct sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(g_listen_sock, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(g_listen_sock, 8) == SOCKET_ERROR) {
        vf_log(0, "[http] bind/listen failed (err=%d)", WSAGetLastError());
        closesocket(g_listen_sock);
        g_listen_sock = INVALID_SOCKET;
        WSACleanup();
        return 0;
    }

    int len = sizeof(addr);
    if (getsockname(g_listen_sock, (struct sockaddr *)&addr, &len) == 0) {
        g_port = ntohs(addr.sin_port);
    }

    atomic_store(&g_http_stop, 0);
    g_http_thread = CreateThread(NULL, 0, http_thread_proc, NULL, 0, NULL);
    if (!g_http_thread) {
        closesocket(g_listen_sock);
        g_listen_sock = INVALID_SOCKET;
        WSACleanup();
        return 0;
    }
    vf_log(2, "[http] settings server listening on http://127.0.0.1:%d/", g_port);
    migrate_profiles_file();
    return 1;
}

void settings_http_stop(void) {
    atomic_store(&g_http_stop, 1);
    if (g_http_thread) {
        WaitForSingleObject(g_http_thread, 2500);
        CloseHandle(g_http_thread);
        g_http_thread = NULL;
    }
    if (g_listen_sock != INVALID_SOCKET) {
        closesocket(g_listen_sock);
        g_listen_sock = INVALID_SOCKET;
    }
    WSACleanup();
}

int settings_http_get_port(void) { return g_port; }

void settings_http_get_token(char *out, size_t cap) {
    if (out && cap > 0) strncpy_s(out, cap, g_token, _TRUNCATE);
}

static BOOL CALLBACK find_existing_settings_proc(HWND hwnd, LPARAM lParam) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t cls[64] = {0};
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
    wchar_t title[256] = {0};
    GetWindowTextW(hwnd, title, 256);
    if (wcsstr(title, L"爱弥斯灵声") != NULL ||
        (wcsstr(title, L"AuraMic") != NULL && wcsstr(title, L"设置") != NULL)) {
        *(HWND *)lParam = hwnd;
        return FALSE;
    }
    return TRUE;
}

void settings_http_open_ui(void) {
    if (g_port <= 0) return;

    HWND existing = NULL;
    EnumWindows(find_existing_settings_proc, (LPARAM)&existing);
    if (existing && IsWindow(existing)) {
        ShowWindow(existing, SW_RESTORE);
        SetForegroundWindow(existing);
        vf_log(2, "[http] focused existing standalone settings window hwnd=%p", existing);
        return;
    }

    wchar_t tok_w[64] = {0};
    MultiByteToWideChar(CP_UTF8, 0, g_token, -1, tok_w, 64);

    wchar_t url[256];
    swprintf_s(url, 256, L"http://127.0.0.1:%d/?token=%s", g_port, tok_w);

    const wchar_t *edges[2] = {
        L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
        L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe"
    };
    const wchar_t *edge_exe = NULL;
    for (int i = 0; i < 2; i++) {
        DWORD attr = GetFileAttributesW(edges[i]);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            edge_exe = edges[i];
            break;
        }
    }

    if (edge_exe) {
        wchar_t app_dir[MAX_PATH] = {0};
        vf_get_app_dir_w(app_dir, MAX_PATH);
        wchar_t prof_dir[MAX_PATH] = {0};
        swprintf_s(prof_dir, MAX_PATH, L"%s\\edge-ui-profile", app_dir);

        wchar_t cmd[1024];
        swprintf_s(cmd, 1024,
                   L"\"%s\" --app=\"%s\" --window-size=620,680 --disable-extensions --no-first-run --user-data-dir=\"%s\"",
                   edge_exe, url, prof_dir);

        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof(si));
        ZeroMemory(&pi, sizeof(pi));
        si.cb = sizeof(si);
        if (CreateProcessW(edge_exe, cmd, NULL, NULL, FALSE, 0, NULL, app_dir, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            vf_log(2, "[http] opened Edge standalone settings window");
            return;
        }
    }

    ShellExecuteW(NULL, L"open", url, NULL, NULL, SW_SHOWNORMAL);
    vf_log(2, "[http] opened settings URL via default browser");
}
