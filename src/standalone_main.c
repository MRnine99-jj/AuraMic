#include "voicefloat.h"
#include <tlhelp32.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

#define WM_VF_SHOW_PILL     (WM_APP + 4)
#define WM_VF_OPEN_SETTINGS (WM_APP + 6)
#define VF_LOG_MAX          (1024 * 1024)

static wchar_t g_app_dir_w[MAX_PATH];
static wchar_t g_plugin_dir_w[MAX_PATH];
static char    g_plugin_dir_u8[MAX_PATH * 3];
static wchar_t g_log_path[MAX_PATH];

static CRITICAL_SECTION g_log_lock;
static int              g_log_lock_init = 0;
static FILE            *g_log_file = NULL;

static CRITICAL_SECTION g_cfg_lock;
static int              g_cfg_lock_init = 0;
static vf_config_t      g_cfg;
static vf_status_t      g_st;

static HANDLE g_quit_ev = NULL;
static HANDLE g_mutex = NULL;

/* ── Wait-free SPSC ring buffer ────────────────────────────────────────────── */
static float             g_ring[VF_RING_CAP];
static _Atomic uint32_t  g_ring_wp = 0;
static _Atomic uint32_t  g_ring_rp = 0;
static _Atomic int       g_recording = 0;
static _Atomic uint32_t  g_level_bits = 0;
static _Atomic int       g_sample_rate = 48000;
static _Atomic int       g_streaming = 0;

static void rotate_log_if_needed_locked(void) {
    if (!g_log_path[0]) return;
    wchar_t bak[MAX_PATH];
    swprintf_s(bak, MAX_PATH, L"%s.1", g_log_path);
    MoveFileExW(g_log_path, bak, MOVEFILE_REPLACE_EXISTING);
}

/* ── Logging ───────────────────────────────────────────────────────────────── */
void vf_log(int level, const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (g_log_lock_init) {
        EnterCriticalSection(&g_log_lock);
        if (g_log_file) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            const char *lv = (level == 0) ? "ERR" : (level == 1) ? "WRN" : "INF";
            fprintf(g_log_file, "[%04d-%02d-%02d %02d:%02d:%02d.%03d][%s] %s\n",
                    st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                    lv, msg);
            fflush(g_log_file);
            if (ftell(g_log_file) > VF_LOG_MAX) {
                fclose(g_log_file);
                g_log_file = NULL;
                rotate_log_if_needed_locked();
                g_log_file = _wfopen(g_log_path, L"a");
            }
        }
        LeaveCriticalSection(&g_log_lock);
    }
}

static void open_log_file(void) {
    if (!g_app_dir_w[0]) return;
    swprintf_s(g_log_path, MAX_PATH, L"%s\\auramic.log", g_app_dir_w);
    EnterCriticalSection(&g_log_lock);
    if (g_log_file) {
        fclose(g_log_file);
        g_log_file = NULL;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(g_log_path, GetFileExInfoStandard, &fad)) {
        ULARGE_INTEGER sz;
        sz.LowPart = fad.nFileSizeLow;
        sz.HighPart = fad.nFileSizeHigh;
        if (sz.QuadPart > (ULONGLONG)VF_LOG_MAX) {
            rotate_log_if_needed_locked();
        }
    }
    g_log_file = _wfopen(g_log_path, L"a");
    LeaveCriticalSection(&g_log_lock);
}

/* ── Minimal JSON parser/writer for auramic_config.json ────────────────────── */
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

static int jget_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return 0;
    p++;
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
            else out[j++] = *p;
            p++;
        } else {
            out[j++] = *p++;
        }
    }
    out[j] = '\0';
    return 1;
}

static int jget_bool(const char *json, const char *key, int *out) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return 0;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!strncmp(p, "true", 4))  { *out = 1; return 1; }
    if (!strncmp(p, "false", 5)) { *out = 0; return 1; }
    return 0;
}

static int jget_num(const char *json, const char *key, double *out) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return 0;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!(*p == '-' || *p == '.' || isdigit((unsigned char)*p))) return 0;
    *out = atof(p);
    return 1;
}

void vf_config_defaults(vf_config_t *cfg) {
    ZeroMemory(cfg, sizeof(*cfg));
    cfg->enabled           = 1;
    strcpy_s(cfg->hotkey, sizeof(cfg->hotkey), "f8");
    strcpy_s(cfg->trigger_mode, sizeof(cfg->trigger_mode), "toggle");
    strcpy_s(cfg->inject_mode, sizeof(cfg->inject_mode), "clipboard");
    cfg->restore_clipboard = 1;
    strcpy_s(cfg->model_engine, sizeof(cfg->model_engine), "funasr_nano");
    strcpy_s(cfg->provider, sizeof(cfg->provider), "cuda");
    strcpy_s(cfg->language, sizeof(cfg->language), "zh");
    cfg->force_simplified  = 1;
    cfg->use_itn           = 1;
    strcpy_s(cfg->hotwords, sizeof(cfg->hotwords),
             "Gemini,Claude,ChatGPT,GPT,SillyTavern,Antigravity,MicYou,AuraMic,DeepSeek,OpenAI,GitHub,Python,CUDA,GPU,CPU,API");
    strcpy_s(cfg->load_timing, sizeof(cfg->load_timing), "on_start");
    cfg->vad_threshold     = 0.45f;
    cfg->silence_ms        = 1000;
    cfg->max_speech_sec    = 15;
    cfg->show_float        = 1;
    cfg->float_x           = -1;
    cfg->float_y           = -1;
    cfg->float_opacity     = 94;
    cfg->sound_feedback    = 1;
    strcpy_s(cfg->mic_device_id, sizeof(cfg->mic_device_id), "default");
    strcpy_s(cfg->mic_device_name, sizeof(cfg->mic_device_name), "系统默认");
    strcpy_s(cfg->scene_preset, sizeof(cfg->scene_preset), "quiet_daily");
    strcpy_s(cfg->theme_preset, sizeof(cfg->theme_preset), "aemeath_starlight");
    cfg->auto_launch_broadcast = 1;
    cfg->idle_unload_min       = 5;
    cfg->clean_oral            = 1;
    cfg->llm_polish            = 0;
    strcpy_s(cfg->llm_preset, sizeof(cfg->llm_preset), "zhipu");
    strcpy_s(cfg->llm_profile_id, sizeof(cfg->llm_profile_id), "zhipu");
    strcpy_s(cfg->llm_endpoint, sizeof(cfg->llm_endpoint), "https://open.bigmodel.cn/api/paas/v4/chat/completions");
    strcpy_s(cfg->llm_model, sizeof(cfg->llm_model), "glm-4.7-flash");
    cfg->llm_api_key[0]        = '\0';
    strcpy_s(cfg->llm_style, sizeof(cfg->llm_style), "polish");
    cfg->llm_disable_thinking  = 1;
    cfg->llm_timeout_ms        = 3000;
    cfg->auto_stop_min         = 3;
    cfg->log_text              = 0;
}

static void save_config_disk(const vf_config_t *cfg) {
    if (!g_app_dir_w[0] || !cfg) return;
    wchar_t path[MAX_PATH], tmp[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\auramic_config.json", g_app_dir_w);
    swprintf_s(tmp, MAX_PATH, L"%s\\auramic_config.json.tmp", g_app_dir_w);

    char esc_hk[160], esc_hw[1200], esc_mid[320], esc_mname[320], esc_scene[80], esc_theme[80];
    char esc_lpre[64], esc_lpid[160], esc_lurl[600], esc_lmod[160], esc_lsty[64];
    char enc_lkey[1600], esc_lkey_enc[1800];
    ZeroMemory(enc_lkey, sizeof(enc_lkey));
    ZeroMemory(esc_lkey_enc, sizeof(esc_lkey_enc));
    if (cfg->llm_api_key[0]) {
        if (!vf_secret_protect(cfg->llm_api_key, enc_lkey, sizeof(enc_lkey))) {
            strncpy_s(enc_lkey, sizeof(enc_lkey), cfg->llm_api_key, _TRUNCATE);
        }
    }
    json_escape(cfg->hotkey, esc_hk, sizeof(esc_hk));
    json_escape(cfg->hotwords, esc_hw, sizeof(esc_hw));
    json_escape(cfg->mic_device_id, esc_mid, sizeof(esc_mid));
    json_escape(cfg->mic_device_name, esc_mname, sizeof(esc_mname));
    json_escape(cfg->scene_preset[0] ? cfg->scene_preset : "custom", esc_scene, sizeof(esc_scene));
    json_escape(cfg->theme_preset[0] ? cfg->theme_preset : "aemeath_starlight", esc_theme, sizeof(esc_theme));
    json_escape(cfg->llm_preset[0] ? cfg->llm_preset : "zhipu", esc_lpre, sizeof(esc_lpre));
    json_escape(cfg->llm_profile_id[0] ? cfg->llm_profile_id : "zhipu", esc_lpid, sizeof(esc_lpid));
    json_escape(cfg->llm_endpoint, esc_lurl, sizeof(esc_lurl));
    json_escape(cfg->llm_model, esc_lmod, sizeof(esc_lmod));
    json_escape(enc_lkey, esc_lkey_enc, sizeof(esc_lkey_enc));
    json_escape(cfg->llm_style[0] ? cfg->llm_style : "polish", esc_lsty, sizeof(esc_lsty));

    FILE *f = _wfopen(tmp, L"wb");
    if (!f) {
        SecureZeroMemory(enc_lkey, sizeof(enc_lkey));
        SecureZeroMemory(esc_lkey_enc, sizeof(esc_lkey_enc));
        return;
    }
    fprintf(f,
        "{\n"
        "  \"enabled\": %s,\n"
        "  \"hotkey\": \"%s\",\n"
        "  \"triggerMode\": \"%s\",\n"
        "  \"injectMode\": \"%s\",\n"
        "  \"restoreClipboard\": %s,\n"
        "  \"modelEngine\": \"%s\",\n"
        "  \"provider\": \"%s\",\n"
        "  \"language\": \"%s\",\n"
        "  \"forceSimplified\": %s,\n"
        "  \"useItn\": %s,\n"
        "  \"hotwords\": \"%s\",\n"
        "  \"vadThreshold\": %.2f,\n"
        "  \"silenceMs\": %d,\n"
        "  \"maxSpeechSec\": %d,\n"
        "  \"showFloat\": %s,\n"
        "  \"floatX\": %d,\n"
        "  \"floatY\": %d,\n"
        "  \"floatOpacity\": %d,\n"
        "  \"soundFeedback\": %s,\n"
        "  \"micDeviceId\": \"%s\",\n"
        "  \"micDeviceName\": \"%s\",\n"
        "  \"scenePreset\": \"%s\",\n"
        "  \"themePreset\": \"%s\",\n"
        "  \"autoLaunchBroadcast\": %s,\n"
        "  \"idleUnloadMin\": %d,\n"
        "  \"autoStopMin\": %d,\n"
        "  \"logText\": %s,\n"
        "  \"cleanOral\": %s,\n"
        "  \"llmPolish\": %s,\n"
        "  \"llmPreset\": \"%s\",\n"
        "  \"llmProfileId\": \"%s\",\n"
        "  \"llmEndpoint\": \"%s\",\n"
        "  \"llmModel\": \"%s\",\n"
        "  \"llmApiKey\": \"\",\n"
        "  \"llmApiKeyEnc\": \"%s\",\n"
        "  \"llmStyle\": \"%s\",\n"
        "  \"llmDisableThinking\": %s,\n"
        "  \"llmTimeoutMs\": %d\n"
        "}\n",
        cfg->enabled ? "true" : "false",
        esc_hk,
        cfg->trigger_mode,
        cfg->inject_mode,
        cfg->restore_clipboard ? "true" : "false",
        cfg->model_engine,
        cfg->provider,
        cfg->language,
        cfg->force_simplified ? "true" : "false",
        cfg->use_itn ? "true" : "false",
        esc_hw,
        cfg->vad_threshold,
        cfg->silence_ms,
        cfg->max_speech_sec,
        cfg->show_float ? "true" : "false",
        cfg->float_x,
        cfg->float_y,
        cfg->float_opacity,
        cfg->sound_feedback ? "true" : "false",
        esc_mid,
        esc_mname,
        esc_scene,
        esc_theme,
        cfg->auto_launch_broadcast ? "true" : "false",
        cfg->idle_unload_min,
        cfg->auto_stop_min,
        cfg->log_text ? "true" : "false",
        cfg->clean_oral ? "true" : "false",
        cfg->llm_polish ? "true" : "false",
        esc_lpre,
        esc_lpid,
        esc_lurl,
        esc_lmod,
        esc_lkey_enc,
        esc_lsty,
        cfg->llm_disable_thinking ? "true" : "false",
        cfg->llm_timeout_ms);
    fclose(f);
    SecureZeroMemory(enc_lkey, sizeof(enc_lkey));
    SecureZeroMemory(esc_lkey_enc, sizeof(esc_lkey_enc));
    MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
}

static void load_config_disk(vf_config_t *cfg) {
    vf_config_defaults(cfg);
    if (!g_app_dir_w[0]) return;
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\auramic_config.json", g_app_dir_w);

    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        save_config_disk(cfg);
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 65536) { fclose(f); return; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';

    double d = 0.0;
    jget_bool(buf, "enabled", &cfg->enabled);
    jget_str(buf, "hotkey", cfg->hotkey, sizeof(cfg->hotkey));
    jget_str(buf, "triggerMode", cfg->trigger_mode, sizeof(cfg->trigger_mode));
    jget_str(buf, "injectMode", cfg->inject_mode, sizeof(cfg->inject_mode));
    jget_bool(buf, "restoreClipboard", &cfg->restore_clipboard);
    jget_str(buf, "modelEngine", cfg->model_engine, sizeof(cfg->model_engine));
    jget_str(buf, "provider", cfg->provider, sizeof(cfg->provider));
    jget_str(buf, "language", cfg->language, sizeof(cfg->language));
    jget_bool(buf, "forceSimplified", &cfg->force_simplified);
    jget_bool(buf, "useItn", &cfg->use_itn);
    jget_str(buf, "hotwords", cfg->hotwords, sizeof(cfg->hotwords));
    if (jget_num(buf, "vadThreshold", &d)) cfg->vad_threshold = (float)d;
    if (jget_num(buf, "silenceMs", &d)) cfg->silence_ms = (int)(d + 0.5);
    if (jget_num(buf, "maxSpeechSec", &d)) cfg->max_speech_sec = (int)(d + 0.5);
    jget_bool(buf, "showFloat", &cfg->show_float);
    if (jget_num(buf, "floatX", &d)) cfg->float_x = (int)d;
    if (jget_num(buf, "floatY", &d)) cfg->float_y = (int)d;
    if (jget_num(buf, "floatOpacity", &d)) cfg->float_opacity = (int)d;
    jget_bool(buf, "soundFeedback", &cfg->sound_feedback);
    jget_str(buf, "micDeviceId", cfg->mic_device_id, sizeof(cfg->mic_device_id));
    jget_str(buf, "micDeviceName", cfg->mic_device_name, sizeof(cfg->mic_device_name));
    jget_str(buf, "scenePreset", cfg->scene_preset, sizeof(cfg->scene_preset));
    jget_str(buf, "themePreset", cfg->theme_preset, sizeof(cfg->theme_preset));
    jget_bool(buf, "autoLaunchBroadcast", &cfg->auto_launch_broadcast);
    if (jget_num(buf, "idleUnloadMin", &d)) cfg->idle_unload_min = (int)(d + 0.5);
    if (jget_num(buf, "autoStopMin", &d)) cfg->auto_stop_min = (int)(d + 0.5);
    jget_bool(buf, "logText", &cfg->log_text);
    jget_bool(buf, "cleanOral", &cfg->clean_oral);
    jget_bool(buf, "llmPolish", &cfg->llm_polish);
    jget_str(buf, "llmPreset", cfg->llm_preset, sizeof(cfg->llm_preset));
    jget_str(buf, "llmProfileId", cfg->llm_profile_id, sizeof(cfg->llm_profile_id));
    jget_str(buf, "llmEndpoint", cfg->llm_endpoint, sizeof(cfg->llm_endpoint));
    jget_str(buf, "llmModel", cfg->llm_model, sizeof(cfg->llm_model));
    char enc_tmp[1600];
    ZeroMemory(enc_tmp, sizeof(enc_tmp));
    int migrate_key = 0;
    if (jget_str(buf, "llmApiKeyEnc", enc_tmp, sizeof(enc_tmp)) && enc_tmp[0]) {
        vf_secret_unprotect(enc_tmp, cfg->llm_api_key, sizeof(cfg->llm_api_key));
    } else if (jget_str(buf, "llmApiKey", cfg->llm_api_key, sizeof(cfg->llm_api_key)) && cfg->llm_api_key[0]) {
        migrate_key = 1;
    }
    SecureZeroMemory(enc_tmp, sizeof(enc_tmp));
    jget_str(buf, "llmStyle", cfg->llm_style, sizeof(cfg->llm_style));
    jget_bool(buf, "llmDisableThinking", &cfg->llm_disable_thinking);
    if (jget_num(buf, "llmTimeoutMs", &d)) cfg->llm_timeout_ms = (int)(d + 0.5);
    free(buf);

    if (cfg->idle_unload_min < 0) cfg->idle_unload_min = 0;
    if (cfg->idle_unload_min > 60) cfg->idle_unload_min = 60;
    if (cfg->auto_stop_min < 0) cfg->auto_stop_min = 0;
    if (cfg->auto_stop_min > 60) cfg->auto_stop_min = 60;
    if (cfg->llm_timeout_ms < 1000) cfg->llm_timeout_ms = 3000;
    if (cfg->llm_timeout_ms > 8000) cfg->llm_timeout_ms = 8000;
    if (!cfg->llm_preset[0]) strcpy_s(cfg->llm_preset, sizeof(cfg->llm_preset), "zhipu");
    if (!cfg->llm_profile_id[0]) strncpy_s(cfg->llm_profile_id, sizeof(cfg->llm_profile_id), cfg->llm_preset, _TRUNCATE);
    if (!cfg->llm_endpoint[0]) strcpy_s(cfg->llm_endpoint, sizeof(cfg->llm_endpoint), "https://open.bigmodel.cn/api/paas/v4/chat/completions");
    if (!cfg->llm_model[0]) strcpy_s(cfg->llm_model, sizeof(cfg->llm_model), "glm-4.7-flash");
    if (!cfg->llm_style[0]) strcpy_s(cfg->llm_style, sizeof(cfg->llm_style), "polish");

    if (!cfg->hotkey[0]) strcpy_s(cfg->hotkey, sizeof(cfg->hotkey), "f8");
    if (!cfg->model_engine[0]) strcpy_s(cfg->model_engine, sizeof(cfg->model_engine), "funasr_nano");
    if (!cfg->provider[0]) strcpy_s(cfg->provider, sizeof(cfg->provider), "cuda");
    if (!cfg->language[0]) strcpy_s(cfg->language, sizeof(cfg->language), "zh");
    if (!cfg->mic_device_id[0]) strcpy_s(cfg->mic_device_id, sizeof(cfg->mic_device_id), "default");
    if (!cfg->scene_preset[0]) strcpy_s(cfg->scene_preset, sizeof(cfg->scene_preset), "quiet_daily");
    if (strcmp(cfg->theme_preset, "aemeath_starlight") != 0 && strcmp(cfg->theme_preset, "aemeath_mecha") != 0) {
        strcpy_s(cfg->theme_preset, sizeof(cfg->theme_preset), "aemeath_starlight");
    }
    if (migrate_key) {
        save_config_disk(cfg);
        vf_log(2, "[cfg] migrated legacy plaintext API key to DPAPI");
    }
}

/* ── Config & status APIs ──────────────────────────────────────────────────── */
void vf_config_get(vf_config_t *out) {
    EnterCriticalSection(&g_cfg_lock);
    *out = g_cfg;
    LeaveCriticalSection(&g_cfg_lock);
}

void vf_config_update_pos(int x, int y) {
    EnterCriticalSection(&g_cfg_lock);
    g_cfg.float_x = x;
    g_cfg.float_y = y;
    vf_config_t snap = g_cfg;
    LeaveCriticalSection(&g_cfg_lock);
    save_config_disk(&snap);
}

void vf_apply_full_config(const vf_config_t *new_cfg) {
    if (!new_cfg) return;
    EnterCriticalSection(&g_cfg_lock);
    vf_config_t old_cfg = g_cfg;
    g_cfg = *new_cfg;
    vf_config_t snap = g_cfg;
    LeaveCriticalSection(&g_cfg_lock);

    int need_model = (strcmp(old_cfg.model_engine, snap.model_engine) != 0) ||
                     (strcmp(old_cfg.provider, snap.provider) != 0) ||
                     (strcmp(old_cfg.language, snap.language) != 0) ||
                     (old_cfg.use_itn != snap.use_itn) ||
                     (strcmp(old_cfg.hotwords, snap.hotwords) != 0);
    int need_vad   = (old_cfg.vad_threshold != snap.vad_threshold) ||
                     (old_cfg.silence_ms != snap.silence_ms) ||
                     (old_cfg.max_speech_sec != snap.max_speech_sec);
    int need_mic   = (strcmp(old_cfg.mic_device_id, snap.mic_device_id) != 0);

    save_config_disk(&snap);
    if (!snap.enabled && vf_is_recording()) vf_set_recording(0, "disabled");
    hotkey_update_config(snap.hotkey, snap.trigger_mode, snap.sound_feedback);
    float_ui_apply_config(&snap);
    if (need_model || need_vad) asr_notify_config_changed(need_model, need_vad);
    else if (old_cfg.idle_unload_min != snap.idle_unload_min) asr_wake();
    if (need_mic) mic_capture_request_reopen();
    vf_log(2, "[cfg] saved engine=%s provider=%s mic='%s' hk=%s",
           snap.model_engine, snap.provider, snap.mic_device_name, snap.hotkey);
}

/* ── Scene preset helper ───────────────────────────────────────────────────── */
static int str_contains_ci_ascii(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static void find_mic_by_substr(const char *substr,
                               char *out_id, size_t id_cap,
                               char *out_name, size_t name_cap) {
    strcpy_s(out_id, id_cap, "default");
    strcpy_s(out_name, name_cap, "系统默认");
    vf_mic_device_t devs[24];
    int ndev = mic_enumerate_devices(devs, 24);
    for (int i = 0; i < ndev; i++) {
        if (str_contains_ci_ascii(devs[i].name, substr)) {
            strncpy_s(out_id, id_cap, devs[i].id, _TRUNCATE);
            strncpy_s(out_name, name_cap, devs[i].name, _TRUNCATE);
            return;
        }
    }
}

/* ── NVIDIA Broadcast silent auto-launch helper ────────────────────────────── */
static int is_process_running_w(const wchar_t *exe_name) {
    if (!exe_name || !*exe_name) return 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);
    int found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                found = 1;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

int vf_ensure_nvidia_broadcast(void) {
    if (is_process_running_w(L"NVIDIA Broadcast.exe")) {
        vf_log(2, "[broadcast] already running");
        return 1;
    }
    const wchar_t *dir = L"C:\\Program Files\\NVIDIA Corporation\\NVIDIA Broadcast";
    const wchar_t *exe = L"C:\\Program Files\\NVIDIA Corporation\\NVIDIA Broadcast\\NVIDIA Broadcast.exe";
    DWORD attr = GetFileAttributesW(exe);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        vf_log(1, "[broadcast] executable not found at default path");
        return 0;
    }

    wchar_t cmd[512];
    swprintf_s(cmd, 512, L"\"%s\" --process-start-args --launch-hidden", exe);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        vf_log(2, "[broadcast] launched silently (--launch-hidden)");
        return 1;
    }
    vf_log(1, "[broadcast] CreateProcessW failed (err=%lu)", GetLastError());
    return 0;
}

int vf_apply_theme_preset(const char *theme_id) {
    if (!theme_id || !*theme_id) return 0;
    if (strcmp(theme_id, "aemeath_starlight") != 0 && strcmp(theme_id, "aemeath_mecha") != 0) {
        vf_log(1, "[theme] unknown theme '%s'", theme_id);
        return 0;
    }
    vf_config_t cfg;
    vf_config_get(&cfg);
    strncpy_s(cfg.theme_preset, sizeof(cfg.theme_preset), theme_id, _TRUNCATE);
    vf_apply_full_config(&cfg);
    vf_log(2, "[theme] switched to '%s'", theme_id);
    return 1;
}

int vf_apply_scene_preset(const char *preset_id) {
    if (!preset_id || !*preset_id) return 0;

    vf_config_t cfg;
    vf_config_get(&cfg);

    const char *mic_key = NULL;
    if (!strcmp(preset_id, "music_focus")) {
        mic_key = "NVIDIA Broadcast";
        strcpy_s(cfg.model_engine, sizeof(cfg.model_engine), "funasr_nano");
        strcpy_s(cfg.provider, sizeof(cfg.provider), "cuda");
        strcpy_s(cfg.trigger_mode, sizeof(cfg.trigger_mode), "toggle");
        strcpy_s(cfg.language, sizeof(cfg.language), "zh");
        cfg.force_simplified = 1;
        cfg.use_itn          = 1;
        cfg.vad_threshold    = 0.55f;
        cfg.silence_ms       = 1000;
        cfg.max_speech_sec   = 15;
    } else if (!strcmp(preset_id, "quiet_daily")) {
        mic_key = "TSP207";
        strcpy_s(cfg.model_engine, sizeof(cfg.model_engine), "funasr_nano");
        strcpy_s(cfg.provider, sizeof(cfg.provider), "cuda");
        strcpy_s(cfg.trigger_mode, sizeof(cfg.trigger_mode), "toggle");
        strcpy_s(cfg.language, sizeof(cfg.language), "zh");
        cfg.force_simplified = 1;
        cfg.use_itn          = 1;
        cfg.vad_threshold    = 0.42f;
        cfg.silence_ms       = 950;
        cfg.max_speech_sec   = 15;
    } else if (!strcmp(preset_id, "fast_low_gpu")) {
        mic_key = "TSP207";
        strcpy_s(cfg.model_engine, sizeof(cfg.model_engine), "sense_voice");
        strcpy_s(cfg.provider, sizeof(cfg.provider), "cuda");
        strcpy_s(cfg.trigger_mode, sizeof(cfg.trigger_mode), "toggle");
        strcpy_s(cfg.language, sizeof(cfg.language), "zh");
        cfg.force_simplified = 1;
        cfg.use_itn          = 1;
        cfg.vad_threshold    = 0.45f;
        cfg.silence_ms       = 750;
        cfg.max_speech_sec   = 12;
    } else if (!strcmp(preset_id, "zero_gpu")) {
        mic_key = "TSP207";
        strcpy_s(cfg.model_engine, sizeof(cfg.model_engine), "sense_voice");
        strcpy_s(cfg.provider, sizeof(cfg.provider), "cpu");
        strcpy_s(cfg.trigger_mode, sizeof(cfg.trigger_mode), "toggle");
        strcpy_s(cfg.language, sizeof(cfg.language), "zh");
        cfg.force_simplified = 1;
        cfg.use_itn          = 1;
        cfg.vad_threshold    = 0.45f;
        cfg.silence_ms       = 850;
        cfg.max_speech_sec   = 12;
    } else {
        vf_log(1, "[scene] unknown preset '%s'", preset_id);
        return 0;
    }

    find_mic_by_substr(mic_key, cfg.mic_device_id, sizeof(cfg.mic_device_id),
                       cfg.mic_device_name, sizeof(cfg.mic_device_name));
    strncpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), preset_id, _TRUNCATE);
    vf_apply_full_config(&cfg);
    vf_log(2, "[scene] switched to '%s' (mic='%s', engine=%s/%s, vad=%.2f)",
           preset_id, cfg.mic_device_name, cfg.model_engine, cfg.provider, cfg.vad_threshold);
    if (!strcmp(preset_id, "music_focus") && cfg.auto_launch_broadcast) {
        vf_ensure_nvidia_broadcast();
    }
    return 1;
}

void vf_request_menu_config(const char *key, const char *value_json) {
    if (!key || !value_json) return;
    char unq[256] = {0};
    const char *p = value_json;
    while (*p && isspace((unsigned char)*p)) p++;
    size_t n = strlen(p);
    while (n > 0 && isspace((unsigned char)p[n - 1])) n--;
    if (n >= 2 && p[0] == '"' && p[n - 1] == '"') {
        size_t j = 0;
        for (size_t i = 1; i + 1 < n && j + 1 < sizeof(unq); i++) {
            if (p[i] == '\\' && i + 2 < n) i++;
            unq[j++] = p[i];
        }
        unq[j] = '\0';
    } else {
        if (n >= sizeof(unq)) n = sizeof(unq) - 1;
        memcpy(unq, p, n);
        unq[n] = '\0';
    }

    vf_config_t cfg;
    vf_config_get(&cfg);
    if (!strcmp(key, "triggerMode")) strncpy_s(cfg.trigger_mode, sizeof(cfg.trigger_mode), unq, _TRUNCATE);
    else if (!strcmp(key, "injectMode")) strncpy_s(cfg.inject_mode, sizeof(cfg.inject_mode), unq, _TRUNCATE);
    else if (!strcmp(key, "provider")) {
        strncpy_s(cfg.provider, sizeof(cfg.provider), unq, _TRUNCATE);
        strcpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), "custom");
    }
    else if (!strcmp(key, "modelEngine")) {
        strncpy_s(cfg.model_engine, sizeof(cfg.model_engine), unq, _TRUNCATE);
        strcpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), "custom");
    }
    else if (!strcmp(key, "showFloat")) cfg.show_float = (strcmp(unq, "false") != 0);
    else if (!strcmp(key, "micDeviceId")) {
        strncpy_s(cfg.mic_device_id, sizeof(cfg.mic_device_id), unq, _TRUNCATE);
        strcpy_s(cfg.scene_preset, sizeof(cfg.scene_preset), "custom");
    }
    else if (!strcmp(key, "micDeviceName")) strncpy_s(cfg.mic_device_name, sizeof(cfg.mic_device_name), unq, _TRUNCATE);
    vf_apply_full_config(&cfg);
}

void vf_config_request_save(const char *key, const char *value_json) {
    vf_request_menu_config(key, value_json);
}

void vf_request_toggle_ui(int show_float) {
    vf_request_menu_config("showFloat", show_float ? "true" : "false");
}

void vf_status_get(vf_status_t *out) {
    EnterCriticalSection(&g_cfg_lock);
    *out = g_st;
    out->recording = atomic_load_explicit(&g_recording, memory_order_relaxed);
    out->streaming = atomic_load_explicit(&g_streaming, memory_order_relaxed);
    out->sample_rate = atomic_load_explicit(&g_sample_rate, memory_order_relaxed);
    uint32_t bits = atomic_load_explicit(&g_level_bits, memory_order_relaxed);
    memcpy(&out->level, &bits, sizeof(float));
    LeaveCriticalSection(&g_cfg_lock);
}

void vf_status_set_state(vf_state_t st) {
    EnterCriticalSection(&g_cfg_lock);
    g_st.state = (int)st;
    LeaveCriticalSection(&g_cfg_lock);
    float_ui_notify_update();
}

void vf_status_set_model(int ready, const char *active_provider, const char *active_engine, const char *err_msg) {
    EnterCriticalSection(&g_cfg_lock);
    g_st.model_ready = ready;
    if (active_provider) strncpy_s(g_st.active_provider, sizeof(g_st.active_provider), active_provider, _TRUNCATE);
    if (active_engine) strncpy_s(g_st.active_engine, sizeof(g_st.active_engine), active_engine, _TRUNCATE);
    if (err_msg) strncpy_s(g_st.error_msg, sizeof(g_st.error_msg), err_msg, _TRUNCATE);
    else if (ready) g_st.error_msg[0] = '\0';
    if (ready) {
        if (!atomic_load(&g_recording)) g_st.state = VF_STATE_IDLE;
    } else if (err_msg && *err_msg) {
        g_st.state = VF_STATE_ERROR;
    } else {
        g_st.state = VF_STATE_LOADING;
    }
    LeaveCriticalSection(&g_cfg_lock);
    float_ui_notify_update();
}

void vf_status_set_injected(const char *text, int latency_ms) {
    EnterCriticalSection(&g_cfg_lock);
    if (text) strncpy_s(g_st.last_text, sizeof(g_st.last_text), text, _TRUNCATE);
    g_st.last_text_tick = (int64_t)GetTickCount();
    g_st.last_latency_ms = latency_ms;
    g_st.total_injected++;
    LeaveCriticalSection(&g_cfg_lock);
    float_ui_notify_update();
}

void vf_status_set_error(const char *err_msg) {
    EnterCriticalSection(&g_cfg_lock);
    if (err_msg) strncpy_s(g_st.error_msg, sizeof(g_st.error_msg), err_msg, _TRUNCATE);
    g_st.state = VF_STATE_ERROR;
    LeaveCriticalSection(&g_cfg_lock);
    float_ui_notify_update();
}

void vf_status_set_active_mic(const char *name) {
    EnterCriticalSection(&g_cfg_lock);
    if (name) strncpy_s(g_st.active_mic, sizeof(g_st.active_mic), name, _TRUNCATE);
    LeaveCriticalSection(&g_cfg_lock);
}

int vf_get_sample_rate(void) {
    int sr = atomic_load_explicit(&g_sample_rate, memory_order_relaxed);
    return (sr >= 8000 && sr <= 192000) ? sr : 48000;
}

void vf_set_sample_rate(int sr) {
    if (sr >= 8000 && sr <= 192000) atomic_store_explicit(&g_sample_rate, sr, memory_order_relaxed);
}

void vf_set_streaming(int streaming) {
    atomic_store_explicit(&g_streaming, streaming ? 1 : 0, memory_order_relaxed);
}

void vf_set_level(float peak) {
    float prev_lvl = vf_get_level();
    float next_lvl = (peak > prev_lvl) ? peak : (prev_lvl * 0.72f + peak * 0.28f);
    uint32_t bits = 0;
    memcpy(&bits, &next_lvl, sizeof(float));
    atomic_store_explicit(&g_level_bits, bits, memory_order_relaxed);
}

void vf_get_plugin_dir_w(wchar_t *out, size_t cap) {
    wcsncpy_s(out, cap, g_plugin_dir_w, _TRUNCATE);
}

void vf_get_plugin_dir_u8(char *out, size_t cap) {
    strncpy_s(out, cap, g_plugin_dir_u8, _TRUNCATE);
}

void vf_get_app_dir_w(wchar_t *out, size_t cap) {
    wcsncpy_s(out, cap, g_app_dir_w, _TRUNCATE);
}

/* ── Auto-start registry helper ────────────────────────────────────────────── */
int vf_get_autostart(void) {
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_READ, &hKey) != ERROR_SUCCESS) return 0;
    DWORD sz = 0, type = 0;
    LONG r = RegQueryValueExW(hKey, L"AuraMic", NULL, &type, NULL, &sz);
    RegCloseKey(hKey);
    return (r == ERROR_SUCCESS && type == REG_SZ && sz > 2);
}

void vf_set_autostart(int enable) {
    HKEY hKey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) return;
    if (enable) {
        wchar_t exe[MAX_PATH] = {0};
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        wchar_t val[MAX_PATH + 4];
        swprintf_s(val, MAX_PATH + 4, L"\"%s\"", exe);
        RegSetValueExW(hKey, L"AuraMic", 0, REG_SZ,
                       (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
        vf_log(2, "[cfg] autostart enabled");
    } else {
        RegDeleteValueW(hKey, L"AuraMic");
        vf_log(2, "[cfg] autostart disabled");
    }
    RegCloseKey(hKey);
}

void vf_request_quit(void) {
    if (g_quit_ev) SetEvent(g_quit_ev);
}

/* ── Recording control ─────────────────────────────────────────────────────── */
int vf_is_recording(void) {
    return atomic_load_explicit(&g_recording, memory_order_relaxed);
}

float vf_get_level(void) {
    uint32_t bits = atomic_load_explicit(&g_level_bits, memory_order_relaxed);
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(float));
    return v;
}

void vf_set_recording(int active, const char *reason) {
    vf_config_t cfg;
    vf_config_get(&cfg);
    if (active && !cfg.enabled) {
        vf_log(2, "[ctrl] ignore start (%s): disabled", reason ? reason : "?");
        return;
    }

    int prev = atomic_exchange_explicit(&g_recording, active ? 1 : 0, memory_order_seq_cst);
    if (prev == (active ? 1 : 0)) return;

    if (active) {
        vf_ring_reset();
        inject_reset_spacing();
        vf_status_set_state(VF_STATE_RECORDING);
        hotkey_play_cue(1);
        vf_log(2, "[ctrl] recording STARTED (%s)", reason ? reason : "?");
    } else {
        uint32_t z = 0;
        atomic_store_explicit(&g_level_bits, z, memory_order_relaxed);
        vf_status_set_state(VF_STATE_RECOGNIZING);
        hotkey_play_cue(0);
        vf_log(2, "[ctrl] recording STOPPED (%s), flushing tail...", reason ? reason : "?");
    }
    mic_capture_wake();
    asr_wake();
    float_ui_notify_update();
}

void vf_toggle_recording(const char *reason) {
    vf_set_recording(!vf_is_recording(), reason);
}

/* ── Wait-free SPSC ring buffer ────────────────────────────────────────────── */
void vf_ring_reset(void) {
    atomic_store_explicit(&g_ring_wp, 0, memory_order_release);
    atomic_store_explicit(&g_ring_rp, 0, memory_order_release);
}

uint32_t vf_ring_available(void) {
    uint32_t wp = atomic_load_explicit(&g_ring_wp, memory_order_acquire);
    uint32_t rp = atomic_load_explicit(&g_ring_rp, memory_order_acquire);
    return wp - rp;
}

void vf_ring_write(const float *mono, uint32_t count) {
    if (!mono || count == 0) return;
    uint32_t wp = atomic_load_explicit(&g_ring_wp, memory_order_relaxed);
    uint32_t rp = atomic_load_explicit(&g_ring_rp, memory_order_acquire);
    uint32_t free_space = VF_RING_CAP - (wp - rp);
    if (count > free_space) count = free_space;
    if (count == 0) return;

    uint32_t idx = wp & VF_RING_MASK;
    uint32_t first = VF_RING_CAP - idx;
    if (first > count) first = count;
    memcpy(&g_ring[idx], mono, first * sizeof(float));
    if (count > first) memcpy(&g_ring[0], mono + first, (count - first) * sizeof(float));
    atomic_store_explicit(&g_ring_wp, wp + count, memory_order_release);
}

uint32_t vf_ring_read(float *out, uint32_t max_count) {
    if (!out || max_count == 0) return 0;
    uint32_t wp = atomic_load_explicit(&g_ring_wp, memory_order_acquire);
    uint32_t rp = atomic_load_explicit(&g_ring_rp, memory_order_relaxed);
    uint32_t avail = wp - rp;
    if (avail == 0) return 0;
    uint32_t n = (avail < max_count) ? avail : max_count;

    uint32_t idx = rp & VF_RING_MASK;
    uint32_t first = VF_RING_CAP - idx;
    if (first > n) first = n;
    memcpy(out, &g_ring[idx], first * sizeof(float));
    if (n > first) memcpy(out + first, &g_ring[0], (n - first) * sizeof(float));
    atomic_store_explicit(&g_ring_rp, rp + n, memory_order_release);
    return n;
}

/* ── Shared runtime directory resolver (0 duplicate GB!) ───────────────────── */
static int dll_exists_in(const wchar_t *dir) {
    wchar_t p[MAX_PATH];
    swprintf_s(p, MAX_PATH, L"%s\\libs\\sherpa-onnx-c-api.dll", dir);
    DWORD a = GetFileAttributesW(p);
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
}

static void resolve_dirs(void) {
    GetModuleFileNameW(NULL, g_app_dir_w, MAX_PATH);
    wchar_t *slash = wcsrchr(g_app_dir_w, L'\\');
    if (slash) *slash = L'\0';

    if (dll_exists_in(g_app_dir_w)) {
        wcsncpy_s(g_plugin_dir_w, MAX_PATH, g_app_dir_w, _TRUNCATE);
    } else if (dll_exists_in(L"T:\\OpenTools\\MicYou-Data\\plugins\\local.voicefloat")) {
        wcsncpy_s(g_plugin_dir_w, MAX_PATH, L"T:\\OpenTools\\MicYou-Data\\plugins\\local.voicefloat", _TRUNCATE);
    } else {
        wchar_t appdata[MAX_PATH] = {0};
        if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH) > 0) {
            wchar_t cand[MAX_PATH];
            swprintf_s(cand, MAX_PATH, L"%s\\micyou\\plugins\\local.voicefloat", appdata);
            if (dll_exists_in(cand)) {
                wcsncpy_s(g_plugin_dir_w, MAX_PATH, cand, _TRUNCATE);
            }
        }
        if (!g_plugin_dir_w[0]) {
            wcsncpy_s(g_plugin_dir_w, MAX_PATH, g_app_dir_w, _TRUNCATE);
        }
    }
    WideCharToMultiByte(CP_UTF8, 0, g_plugin_dir_w, -1, g_plugin_dir_u8, sizeof(g_plugin_dir_u8), NULL, NULL);
}

static void enable_per_monitor_dpi(void) {
    typedef BOOL (WINAPI *SetCtxFn)(HANDLE);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        SetCtxFn fn = (SetCtxFn)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (fn) {
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4 */
            fn((HANDLE)(INT_PTR)-4);
        }
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nCmdShow) {
    (void)hInst; (void)hPrev; (void)lpCmdLine; (void)nCmdShow;

    g_mutex = CreateMutexW(NULL, FALSE, L"Local\\AuraMicStandaloneV2");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"AuraMicVoiceFloatGlassWnd", NULL);
        if (existing) {
            if (lpCmdLine && wcsstr(lpCmdLine, L"--settings"))
                PostMessageW(existing, WM_VF_OPEN_SETTINGS, 0, 0);
            else
                PostMessageW(existing, WM_VF_SHOW_PILL, 0, 0);
        }
        if (g_mutex) CloseHandle(g_mutex);
        return 0;
    }

    enable_per_monitor_dpi();
    InitializeCriticalSection(&g_log_lock); g_log_lock_init = 1;
    InitializeCriticalSection(&g_cfg_lock); g_cfg_lock_init = 1;

    resolve_dirs();
    open_log_file();
    vf_log(2, "=== AuraMic Standalone v%s starting (runtime=%s) ===", VF_APP_VERSION, g_plugin_dir_u8);

    ZeroMemory(&g_st, sizeof(g_st));
    g_st.state = VF_STATE_LOADING;
    strcpy_s(g_st.active_provider, sizeof(g_st.active_provider), "init");
    strcpy_s(g_st.active_engine, sizeof(g_st.active_engine), "init");
    g_st.sample_rate = 48000;

    vf_config_t cfg;
    load_config_disk(&cfg);
    EnterCriticalSection(&g_cfg_lock);
    g_cfg = cfg;
    LeaveCriticalSection(&g_cfg_lock);

    if (!strcmp(cfg.scene_preset, "music_focus") && cfg.auto_launch_broadcast) {
        vf_ensure_nvidia_broadcast();
    }

    g_quit_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    vf_ring_reset();
    atomic_store(&g_recording, 0);

    asr_start();
    mic_capture_start();
    settings_http_start();
    hotkey_start(&cfg);
    float_ui_start(&cfg);
    if (lpCmdLine && wcsstr(lpCmdLine, L"--settings")) {
        settings_http_open_ui();
    }

    WaitForSingleObject(g_quit_ev, INFINITE);

    vf_log(2, "=== AuraMic Standalone stopping ===");
    atomic_store(&g_recording, 0);
    hotkey_stop();
    float_ui_stop();
    mic_capture_stop();
    settings_http_stop();
    asr_stop();
    llm_polish_shutdown();

    if (g_quit_ev) CloseHandle(g_quit_ev);
    EnterCriticalSection(&g_log_lock);
    if (g_log_file) { fclose(g_log_file); g_log_file = NULL; }
    LeaveCriticalSection(&g_log_lock);
    if (g_mutex) CloseHandle(g_mutex);
    return 0;
}
