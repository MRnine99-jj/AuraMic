#include "voicefloat.h"
#include "sherpa_c_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Dynamic sherpa-onnx C API function pointers ───────────────────────────── */
typedef const SherpaOnnxOfflineRecognizer *(*CreateRecFn)(const SherpaOnnxOfflineRecognizerConfig *);
typedef void (*DestroyRecFn)(const SherpaOnnxOfflineRecognizer *);
typedef const SherpaOnnxOfflineStream *(*CreateStreamFn)(const SherpaOnnxOfflineRecognizer *);
typedef void (*DestroyStreamFn)(const SherpaOnnxOfflineStream *);
typedef void (*AcceptOffFn)(const SherpaOnnxOfflineStream *, int32_t, const float *, int32_t);
typedef void (*DecodeOffFn)(const SherpaOnnxOfflineRecognizer *, const SherpaOnnxOfflineStream *);
typedef const SherpaOnnxOfflineRecognizerResult *(*GetResFn)(const SherpaOnnxOfflineStream *);
typedef void (*DestroyResFn)(const SherpaOnnxOfflineRecognizerResult *);

typedef const SherpaOnnxVoiceActivityDetector *(*CreateVadFn)(const SherpaOnnxVadModelConfig *, float);
typedef void (*DestroyVadFn)(const SherpaOnnxVoiceActivityDetector *);
typedef void (*VadAcceptFn)(const SherpaOnnxVoiceActivityDetector *, const float *, int32_t);
typedef int32_t (*VadEmptyFn)(const SherpaOnnxVoiceActivityDetector *);
typedef const SherpaOnnxSpeechSegment *(*VadFrontFn)(const SherpaOnnxVoiceActivityDetector *);
typedef void (*VadPopFn)(const SherpaOnnxVoiceActivityDetector *);
typedef void (*VadFlushFn)(const SherpaOnnxVoiceActivityDetector *);
typedef void (*VadResetFn)(const SherpaOnnxVoiceActivityDetector *);
typedef void (*DestroySegFn)(const SherpaOnnxSpeechSegment *);

typedef struct sherpa_api {
    HMODULE         dll;
    CreateRecFn     create_rec;
    DestroyRecFn    destroy_rec;
    CreateStreamFn  create_stream;
    DestroyStreamFn destroy_stream;
    AcceptOffFn     accept_off;
    DecodeOffFn     decode_off;
    GetResFn        get_res;
    DestroyResFn    destroy_res;
    CreateVadFn     create_vad;
    DestroyVadFn    destroy_vad;
    VadAcceptFn     vad_accept;
    VadEmptyFn      vad_empty;
    VadFrontFn      vad_front;
    VadPopFn        vad_pop;
    VadFlushFn      vad_flush;
    VadResetFn      vad_reset;
    DestroySegFn    destroy_seg;
} sherpa_api_t;

static sherpa_api_t g_api;
static const SherpaOnnxOfflineRecognizer *g_rec = NULL;
static const SherpaOnnxVoiceActivityDetector *g_vad = NULL;
static char g_active_provider[16] = "none";
static char g_active_engine[24] = "none";

static HANDLE      g_thread = NULL;
static HANDLE      g_wake_ev = NULL;
static _Atomic int g_shutdown = 0;
static _Atomic int g_reload_model = 0;
static _Atomic int g_reload_vad = 0;
static _Atomic int g_unload_model = 0;
static ULONGLONG   g_last_speech_ms = 0;

static int count_utf8_chars(const char *s) {
    int n = 0;
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p & 0xC0) != 0x80) n++;
    }
    return n;
}

/* ── Timing & file helpers ─────────────────────────────────────────────────── */
static double now_ms(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static int file_exists_u8(const char *path) {
    wchar_t w[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH * 2) <= 0) return 0;
    DWORD attr = GetFileAttributesW(w);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

static int dir_exists_u8(const char *path) {
    wchar_t w[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH * 2) <= 0) return 0;
    DWORD attr = GetFileAttributesW(w);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

/* ── Dynamic DLL loader with CUDA 12 PATH + libs/ search directory ─────────── */
static void prepend_path_dirs(const wchar_t *libs_dir) {
    wchar_t cuda_bin[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"CUDA_PATH", cuda_bin, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 8) {
        wcscat_s(cuda_bin, MAX_PATH, L"\\bin");
    } else {
        wcscpy_s(cuda_bin, MAX_PATH, L"C:\\Program Files\\NVIDIA GPU Computing Toolkit\\CUDA\\v12.3\\bin");
    }

    DWORD old_len = GetEnvironmentVariableW(L"PATH", NULL, 0);
    size_t new_len = (size_t)old_len + wcslen(libs_dir) + wcslen(cuda_bin) + 32;
    wchar_t *new_path = (wchar_t *)malloc(new_len * sizeof(wchar_t));
    wchar_t *old_path = (wchar_t *)malloc(((size_t)old_len + 2) * sizeof(wchar_t));
    if (new_path && old_path) {
        if (old_len > 0) GetEnvironmentVariableW(L"PATH", old_path, old_len + 1);
        else old_path[0] = L'\0';
        if (!wcsstr(old_path, libs_dir)) {
            _snwprintf_s(new_path, new_len, _TRUNCATE, L"%s;%s;%s", libs_dir, cuda_bin, old_path);
            SetEnvironmentVariableW(L"PATH", new_path);
        }
    }
    SetDllDirectoryW(libs_dir);
    free(old_path);
    free(new_path);
}

static int load_sherpa_dll(void) {
    if (g_api.dll) return 1;

    wchar_t pdir[MAX_PATH];
    vf_get_plugin_dir_w(pdir, MAX_PATH);
    if (!pdir[0]) {
        vf_log(0, "[asr] plugin_dir is empty");
        return 0;
    }

    wchar_t libs_dir[MAX_PATH];
    wchar_t dll_path[MAX_PATH];
    _snwprintf_s(libs_dir, MAX_PATH, _TRUNCATE, L"%s\\libs", pdir);
    _snwprintf_s(dll_path, MAX_PATH, _TRUNCATE, L"%s\\sherpa-onnx-c-api.dll", libs_dir);

    prepend_path_dirs(libs_dir);
    HMODULE h = LoadLibraryExW(dll_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) {
        vf_log(0, "[asr] LoadLibraryExW(sherpa-onnx-c-api.dll) failed err=%lu", GetLastError());
        return 0;
    }

    g_api.dll            = h;
    g_api.create_rec     = (CreateRecFn)GetProcAddress(h, "SherpaOnnxCreateOfflineRecognizer");
    g_api.destroy_rec    = (DestroyRecFn)GetProcAddress(h, "SherpaOnnxDestroyOfflineRecognizer");
    g_api.create_stream  = (CreateStreamFn)GetProcAddress(h, "SherpaOnnxCreateOfflineStream");
    g_api.destroy_stream = (DestroyStreamFn)GetProcAddress(h, "SherpaOnnxDestroyOfflineStream");
    g_api.accept_off     = (AcceptOffFn)GetProcAddress(h, "SherpaOnnxAcceptWaveformOffline");
    g_api.decode_off     = (DecodeOffFn)GetProcAddress(h, "SherpaOnnxDecodeOfflineStream");
    g_api.get_res        = (GetResFn)GetProcAddress(h, "SherpaOnnxGetOfflineStreamResult");
    g_api.destroy_res    = (DestroyResFn)GetProcAddress(h, "SherpaOnnxDestroyOfflineRecognizerResult");

    g_api.create_vad     = (CreateVadFn)GetProcAddress(h, "SherpaOnnxCreateVoiceActivityDetector");
    g_api.destroy_vad    = (DestroyVadFn)GetProcAddress(h, "SherpaOnnxDestroyVoiceActivityDetector");
    g_api.vad_accept     = (VadAcceptFn)GetProcAddress(h, "SherpaOnnxVoiceActivityDetectorAcceptWaveform");
    g_api.vad_empty      = (VadEmptyFn)GetProcAddress(h, "SherpaOnnxVoiceActivityDetectorEmpty");
    g_api.vad_front      = (VadFrontFn)GetProcAddress(h, "SherpaOnnxVoiceActivityDetectorFront");
    g_api.vad_pop        = (VadPopFn)GetProcAddress(h, "SherpaOnnxVoiceActivityDetectorPop");
    g_api.vad_flush      = (VadFlushFn)GetProcAddress(h, "SherpaOnnxVoiceActivityDetectorFlush");
    g_api.vad_reset      = (VadResetFn)GetProcAddress(h, "SherpaOnnxVoiceActivityDetectorReset");
    g_api.destroy_seg    = (DestroySegFn)GetProcAddress(h, "SherpaOnnxDestroySpeechSegment");

    if (!g_api.create_rec || !g_api.destroy_rec || !g_api.create_stream ||
        !g_api.destroy_stream || !g_api.accept_off || !g_api.decode_off ||
        !g_api.get_res || !g_api.destroy_res ||
        !g_api.create_vad || !g_api.destroy_vad || !g_api.vad_accept ||
        !g_api.vad_empty || !g_api.vad_front || !g_api.vad_pop ||
        !g_api.vad_flush || !g_api.vad_reset || !g_api.destroy_seg) {
        vf_log(0, "[asr] missing required sherpa-onnx C API exports");
        return 0;
    }

    vf_log(2, "[asr] loaded sherpa-onnx-c-api.dll successfully");
    return 1;
}

/* ── Model & VAD lifecycle ─────────────────────────────────────────────────── */
static void destroy_vad(void) {
    if (g_vad && g_api.destroy_vad) {
        g_api.destroy_vad(g_vad);
        g_vad = NULL;
    }
}

static void destroy_rec(void) {
    if (g_rec && g_api.destroy_rec) {
        g_api.destroy_rec(g_rec);
        g_rec = NULL;
    }
}

static int build_vad(const vf_config_t *cfg) {
    destroy_vad();
    if (!g_api.create_vad) return 0;

    char pdir_u8[MAX_PATH * 3];
    vf_get_plugin_dir_u8(pdir_u8, sizeof(pdir_u8));
    char vad_path[MAX_PATH * 3 + 64];
    snprintf(vad_path, sizeof(vad_path), "%s\\models\\silero_vad_v5.onnx", pdir_u8);

    SherpaOnnxVadModelConfig vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.silero_vad.model = vad_path;
    vcfg.silero_vad.threshold = cfg->vad_threshold;
    vcfg.silero_vad.min_silence_duration = (float)cfg->silence_ms / 1000.0f;
    vcfg.silero_vad.min_speech_duration = 0.25f;
    vcfg.silero_vad.window_size = 512;
    vcfg.silero_vad.max_speech_duration = (float)cfg->max_speech_sec;
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    vcfg.sample_rate = 16000;
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    vcfg.num_threads = 1;
    vcfg.provider = "cpu";

    g_vad = g_api.create_vad(&vcfg, 30.0f);
    if (!g_vad) {
        vf_log(0, "[asr] failed to create Silero VAD v5 (%s)", vad_path);
        return 0;
    }
    vf_log(2, "[asr] Silero VAD v5 ready (thr=%.2f silence=%.2fs minSpeech=0.25s maxSpeech=%.0fs)",
           vcfg.silero_vad.threshold, vcfg.silero_vad.min_silence_duration,
           vcfg.silero_vad.max_speech_duration);
    return 1;
}

static const char *map_funasr_lang(const char *lang) {
    if (!lang || !*lang || strcmp(lang, "auto") == 0) return "";
    if (strcmp(lang, "zh") == 0)  return "中文";
    if (strcmp(lang, "en") == 0)  return "英文";
    if (strcmp(lang, "yue") == 0) return "粤语";
    if (strcmp(lang, "ja") == 0)  return "日语";
    if (strcmp(lang, "ko") == 0)  return "韩语";
    return "中文";
}

static int try_create_engine(const char *engine, const char *prov, const vf_config_t *cfg) {
    char pdir_u8[MAX_PATH * 3];
    vf_get_plugin_dir_u8(pdir_u8, sizeof(pdir_u8));

    char fn_enc[MAX_PATH * 3 + 128];
    char fn_emb[MAX_PATH * 3 + 128];
    char fn_llm[MAX_PATH * 3 + 128];
    char fn_tok[MAX_PATH * 3 + 128];
    char sv_model[MAX_PATH * 3 + 128];
    char sv_tokens[MAX_PATH * 3 + 128];

    SherpaOnnxOfflineRecognizerConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.decoding_method = "greedy_search";
    rcfg.model_config.num_threads = (strcmp(prov, "cuda") == 0) ? 2 : 4;
    rcfg.model_config.debug = 0;
    rcfg.model_config.provider = prov;

    if (strcmp(engine, "funasr_nano") == 0) {
        snprintf(fn_enc, sizeof(fn_enc), "%s\\models\\funasr-nano\\encoder_adaptor.int8.onnx", pdir_u8);
        snprintf(fn_emb, sizeof(fn_emb), "%s\\models\\funasr-nano\\embedding.int8.onnx", pdir_u8);
        snprintf(fn_llm, sizeof(fn_llm), "%s\\models\\funasr-nano\\llm.int8.onnx", pdir_u8);
        snprintf(fn_tok, sizeof(fn_tok), "%s\\models\\funasr-nano\\Qwen3-0.6B", pdir_u8);
        if (!file_exists_u8(fn_enc) || !file_exists_u8(fn_emb) ||
            !file_exists_u8(fn_llm) || !dir_exists_u8(fn_tok)) {
            vf_log(1, "[asr] Fun-ASR-Nano model files missing under models\\funasr-nano");
            return 0;
        }
        rcfg.model_config.funasr_nano.encoder_adaptor = fn_enc;
        rcfg.model_config.funasr_nano.embedding = fn_emb;
        rcfg.model_config.funasr_nano.llm = fn_llm;
        rcfg.model_config.funasr_nano.tokenizer = fn_tok;
        rcfg.model_config.funasr_nano.system_prompt = "You are a helpful assistant.";
        rcfg.model_config.funasr_nano.user_prompt = "语音转写：";
        rcfg.model_config.funasr_nano.language = map_funasr_lang(cfg->language);
        rcfg.model_config.funasr_nano.itn = cfg->use_itn ? 1 : 0;
        rcfg.model_config.funasr_nano.max_new_tokens = 256;
        rcfg.model_config.funasr_nano.temperature = 1e-6f;
        rcfg.model_config.funasr_nano.top_p = 0.8f;
        rcfg.model_config.funasr_nano.seed = 42;
        if (cfg->hotwords[0]) {
            rcfg.model_config.funasr_nano.hotwords = cfg->hotwords;
        }
    } else {
        snprintf(sv_model, sizeof(sv_model), "%s\\models\\sense-voice\\model.onnx", pdir_u8);
        snprintf(sv_tokens, sizeof(sv_tokens), "%s\\models\\sense-voice\\tokens.txt", pdir_u8);
        if (!file_exists_u8(sv_model) || !file_exists_u8(sv_tokens)) {
            vf_log(1, "[asr] SenseVoice model files missing under models\\sense-voice");
            return 0;
        }
        rcfg.feat_config.sample_rate = 16000;
        rcfg.feat_config.feature_dim = 80;
        rcfg.model_config.sense_voice.model = sv_model;
        rcfg.model_config.sense_voice.language = cfg->language[0] ? cfg->language : "zh";
        rcfg.model_config.sense_voice.use_itn = cfg->use_itn ? 1 : 0;
        rcfg.model_config.tokens = sv_tokens;
    }

    double t0 = now_ms();
    g_rec = g_api.create_rec(&rcfg);
    double elapsed = now_ms() - t0;
    if (!g_rec) {
        vf_log(1, "[asr] create failed (engine=%s provider=%s)", engine, prov);
        return 0;
    }

    strcpy_s(g_active_provider, sizeof(g_active_provider), prov);
    strcpy_s(g_active_engine, sizeof(g_active_engine), engine);
    vf_log(2, "[asr] %s ready (provider=%s lang=%s itn=%d simp=%d load=%.0fms)",
           engine, prov, cfg->language, cfg->use_itn, cfg->force_simplified, elapsed);

    /* Tiny warmup decode so CUDA kernels are initialized before first utterance */
    float zeros[4800] = {0};
    const SherpaOnnxOfflineStream *ws = g_api.create_stream(g_rec);
    if (ws) {
        g_api.accept_off(ws, 16000, zeros, 4800);
        g_api.decode_off(g_rec, ws);
        const SherpaOnnxOfflineRecognizerResult *wr = g_api.get_res(ws);
        if (wr) g_api.destroy_res(wr);
        g_api.destroy_stream(ws);
    }
    return 1;
}

static int build_recognizer(const vf_config_t *cfg) {
    destroy_rec();
    if (!g_api.create_rec) return 0;

    vf_status_set_model(0, "loading", cfg->model_engine, NULL);

    const char *req_eng  = (cfg->model_engine[0] && strcmp(cfg->model_engine, "sense_voice") == 0)
                           ? "sense_voice" : "funasr_nano";
    const char *alt_eng  = (strcmp(req_eng, "funasr_nano") == 0) ? "sense_voice" : "funasr_nano";
    const char *req_prov = (cfg->provider[0] && strcmp(cfg->provider, "cpu") == 0) ? "cpu" : "cuda";

    /* Try requested engine on requested provider, then CPU fallback, then alternate engine */
    if (try_create_engine(req_eng, req_prov, cfg)) {
        vf_status_set_model(1, g_active_provider, g_active_engine, NULL);
        return 1;
    }
    if (strcmp(req_prov, "cuda") == 0 && try_create_engine(req_eng, "cpu", cfg)) {
        vf_status_set_model(1, g_active_provider, g_active_engine, NULL);
        return 1;
    }
    if (try_create_engine(alt_eng, req_prov, cfg)) {
        vf_status_set_model(1, g_active_provider, g_active_engine, NULL);
        return 1;
    }
    if (strcmp(req_prov, "cuda") == 0 && try_create_engine(alt_eng, "cpu", cfg)) {
        vf_status_set_model(1, g_active_provider, g_active_engine, NULL);
        return 1;
    }

    vf_status_set_model(0, "error", req_eng, "语音模型加载失败，请检查 voicefloat.log");
    return 0;
}

/* ── Text cleanup, Simplified Chinese conversion, and hallucination guards ── */
static int is_kana_or_hangul(wchar_t c) {
    return (c >= 0x3040 && c <= 0x30FF) || /* Hiragana & Katakana */
           (c >= 0x31F0 && c <= 0x31FF) || /* Katakana phonetic extensions */
           (c >= 0xFF66 && c <= 0xFF9F) || /* Halfwidth Katakana */
           (c >= 0xAC00 && c <= 0xD7AF);   /* Hangul syllables */
}

static int is_cjk_or_alnum(wchar_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) ||
           (c >= 0x3400 && c <= 0x4DBF) ||
           (c >= L'0' && c <= L'9') ||
           (c >= L'A' && c <= L'Z') ||
           (c >= L'a' && c <= L'z');
}

static void strip_control_tags_w(wchar_t *s) {
    /* Strip any <|...|> tags if emitted */
    wchar_t *r = s, *w = s;
    while (*r) {
        if (r[0] == L'<' && r[1] == L'|') {
            wchar_t *end = wcsstr(r + 2, L"|>");
            if (end) { r = end + 2; continue; }
        }
        *w++ = *r++;
    }
    *w = L'\0';
}

static void trim_repetition_loop_w(wchar_t *s) {
    /* Guard against LLM repetition loops (same 2..16 char block repeated >= 4x at tail) */
    size_t n = wcslen(s);
    for (size_t pat = 16; pat >= 1; pat--) {
        if (n < pat * 4) continue;
        size_t pos = n;
        int reps = 1;
        while (pos >= pat * 2 && wcsncmp(s + pos - pat, s + pos - pat * 2, pat) == 0) {
            pos -= pat;
            reps++;
        }
        if (reps >= 4) {
            s[pos] = L'\0';
            n = pos;
        }
    }
}

/* ── Local 0-latency oral filler & stutter cleaner (<1ms, pure UTF-16) ─────── */
static int is_stutter_char_w(wchar_t c) {
    static const wchar_t *STUTTER = L"我你他她它这那就但所因然而的了在有会把被跟和与也都更最再又却虽";
    return wcschr(STUTTER, c) != NULL;
}

static int is_laughter_char_w(wchar_t c) {
    return (c == L'哈' || c == L'嘿' || c == L'呵' || c == L'嘻');
}

static int is_clause_sep_w(wchar_t c) {
    return (c == L'，' || c == L'。' || c == L'！' || c == L'？' || c == L'；' ||
            c == L','  || c == L'.'  || c == L'!'  || c == L'?'  || c == L';');
}

static int is_soft_sep_w(wchar_t c) {
    return (c == L'，' || c == L'、' || c == L',' || c == L' ' || c == L'\t');
}

static int is_cjk_char_w(wchar_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF);
}

static int has_content_w(const wchar_t *s) {
    for (size_t i = 0; s[i]; i++) {
        if (is_cjk_or_alnum(s[i])) return 1;
    }
    return 0;
}

static void clean_oral_text_w(wchar_t *s) {
    if (!s || !*s) return;
    size_t orig_len = wcslen(s);
    if (orig_len < 2 || orig_len > 4096) return;

    wchar_t *backup = (wchar_t *)malloc((orig_len + 1) * sizeof(wchar_t));
    if (!backup) return;
    wcscpy(backup, s);

    /* Rule A & B: Collapse 3+ identical CJK chars (except laughter), and 2x stutter-only chars */
    size_t w = 0, i = 0, n = wcslen(s);
    while (i < n) {
        wchar_t c = s[i];
        size_t j = i + 1;
        while (j < n && s[j] == c) j++;
        size_t run = j - i;
        if (is_cjk_char_w(c) && !is_laughter_char_w(c)) {
            if (run >= 3) {
                s[w++] = c;
                i = j;
                continue;
            }
            if (run == 2 && is_stutter_char_w(c)) {
                s[w++] = c;
                i = j;
                continue;
            }
        }
        while (i < j) s[w++] = s[i++];
    }
    s[w] = L'\0';

    /* Rule C1: Curated 2-char stutter phrases repeated 2+ times (with optional soft separator) */
    static const wchar_t *PHRASE2[] = {
        L"就是", L"这个", L"那个", L"然后", L"所以", L"但是", L"因为", L"如果",
        L"其实", L"而且", L"我们", L"你们", L"他们", L"我的", L"你的", L"他的",
        L"我说", L"可能", L"应该", L"感觉", L"觉得", L"意思", NULL
    };
    n = wcslen(s);
    wchar_t *tmp = (wchar_t *)malloc((n + 4) * sizeof(wchar_t));
    if (tmp) {
        size_t r = 0, tw = 0;
        while (r < n) {
            int matched = 0;
            for (int p = 0; PHRASE2[p]; p++) {
                if (r + 2 <= n && wcsncmp(s + r, PHRASE2[p], 2) == 0) {
                    size_t next = r + 2;
                    int reps = 1;
                    while (1) {
                        size_t sep = next;
                        while (sep < n && is_soft_sep_w(s[sep])) sep++;
                        if (sep + 2 <= n && wcsncmp(s + sep, PHRASE2[p], 2) == 0) {
                            next = sep + 2;
                            reps++;
                        } else {
                            break;
                        }
                    }
                    if (reps >= 2) {
                        tmp[tw++] = PHRASE2[p][0];
                        tmp[tw++] = PHRASE2[p][1];
                        r = next;
                        matched = 1;
                        break;
                    }
                }
            }
            if (!matched) tmp[tw++] = s[r++];
        }
        tmp[tw] = L'\0';
        wcscpy(s, tmp);

        /* Rule C2: Any 3..6 char CJK/alnum block repeated 2+ times consecutively */
        n = wcslen(s);
        r = 0; tw = 0;
        while (r < n) {
            int collapsed = 0;
            for (size_t blk = 6; blk >= 3; blk--) {
                if (r + blk > n) continue;
                int all_word = 1;
                for (size_t k = 0; k < blk; k++) {
                    if (!is_cjk_or_alnum(s[r + k])) { all_word = 0; break; }
                }
                if (!all_word) continue;
                size_t next = r + blk;
                int reps = 1;
                while (1) {
                    size_t sep = next;
                    while (sep < n && is_soft_sep_w(s[sep])) sep++;
                    if (sep + blk <= n && wcsncmp(s + sep, s + r, blk) == 0) {
                        next = sep + blk;
                        reps++;
                    } else {
                        break;
                    }
                }
                if (reps >= 2) {
                    memcpy(tmp + tw, s + r, blk * sizeof(wchar_t));
                    tw += blk;
                    r = next;
                    collapsed = 1;
                    break;
                }
            }
            if (!collapsed) tmp[tw++] = s[r++];
        }
        tmp[tw] = L'\0';
        wcscpy(s, tmp);

        /* Rule D: Strip hesitation fillers at clause start when followed by soft sep */
        static const wchar_t *FILLERS[] = {
            L"那个就是说", L"那个就是", L"就是那个",
            L"怎么说呢", L"就是说", L"然后呢", L"那个啥",
            L"那个", L"呃", L"额", L"嗯", L"唔", L"嘶", NULL
        };
        n = wcslen(s);
        r = 0; tw = 0;
        int at_clause_start = 1;
        while (r < n) {
            if (at_clause_start) {
                int stripped = 0;
                for (int f = 0; FILLERS[f]; f++) {
                    size_t fl = wcslen(FILLERS[f]);
                    if (r + fl < n && wcsncmp(s + r, FILLERS[f], fl) == 0) {
                        size_t sep = r + fl;
                        if (is_soft_sep_w(s[sep])) {
                            while (sep < n && is_soft_sep_w(s[sep])) sep++;
                            /* Only strip if meaningful content remains after it */
                            if (sep < n && has_content_w(s + sep)) {
                                r = sep;
                                stripped = 1;
                                break;
                            }
                        }
                    }
                }
                if (stripped) continue;
            }
            wchar_t ch = s[r++];
            tmp[tw++] = ch;
            if (is_clause_sep_w(ch)) at_clause_start = 1;
            else if (!is_soft_sep_w(ch)) at_clause_start = 0;
        }
        tmp[tw] = L'\0';

        /* Rule E: Collapse repeated commas and trim leading stray punctuation */
        r = 0; tw = 0;
        while (tmp[r] == L'，' || tmp[r] == L'、' || tmp[r] == L'；' ||
               tmp[r] == L','  || tmp[r] == L';'  || tmp[r] == L' ' || tmp[r] == L'\t') {
            r++;
        }
        while (tmp[r]) {
            wchar_t ch = tmp[r++];
            if ((ch == L'，' || ch == L'、' || ch == L',') &&
                tw > 0 && (s[tw - 1] == L'，' || s[tw - 1] == L'、' || s[tw - 1] == L',')) {
                continue;
            }
            s[tw++] = ch;
        }
        s[tw] = L'\0';
        free(tmp);
    }

    if (!has_content_w(s)) {
        wcscpy(s, backup);
    }
    free(backup);
}

static int postprocess_text(const char *raw_u8, const vf_config_t *cfg, char *out_u8, size_t out_cap) {
    if (!raw_u8 || !*raw_u8 || !out_u8 || out_cap == 0) return 0;
    out_u8[0] = '\0';

    int wneeded = MultiByteToWideChar(CP_UTF8, 0, raw_u8, -1, NULL, 0);
    if (wneeded <= 1) return 0;
    wchar_t *wbuf = (wchar_t *)malloc((size_t)(wneeded + 4) * sizeof(wchar_t));
    if (!wbuf) return 0;
    MultiByteToWideChar(CP_UTF8, 0, raw_u8, -1, wbuf, wneeded);

    strip_control_tags_w(wbuf);
    trim_repetition_loop_w(wbuf);

    /* Trim whitespace */
    wchar_t *st = wbuf;
    while (*st == L' ' || *st == L'\t' || *st == L'\r' || *st == L'\n') st++;
    size_t len = wcslen(st);
    while (len > 0 && (st[len - 1] == L' ' || st[len - 1] == L'\t' ||
                       st[len - 1] == L'\r' || st[len - 1] == L'\n')) {
        st[--len] = L'\0';
    }
    if (len == 0) { free(wbuf); return 0; }

    /* Convert Traditional -> Simplified Chinese via Win32 LCMapStringEx when requested */
    wchar_t *final_w = st;
    wchar_t *simp = NULL;
    if (cfg->force_simplified) {
        int s_len = LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE, st, (int)len,
                                  NULL, 0, NULL, NULL, 0);
        if (s_len > 0) {
            simp = (wchar_t *)malloc((size_t)(s_len + 2) * sizeof(wchar_t));
            if (simp) {
                int got = LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE, st, (int)len,
                                        simp, s_len, NULL, NULL, 0);
                if (got > 0) {
                    simp[got] = L'\0';
                    final_w = simp;
                    len = (size_t)got;
                }
            }
        }
    }

    /* Count content classes */
    int cjk_alnum = 0, kana_hangul = 0;
    for (size_t i = 0; i < len; i++) {
        if (is_kana_or_hangul(final_w[i])) kana_hangul++;
        else if (is_cjk_or_alnum(final_w[i])) cjk_alnum++;
    }

    /* Reject lone punctuation or non-zh Kana/Hangul segments in zh mode */
    if (cjk_alnum == 0 && kana_hangul == 0) {
        free(simp);
        free(wbuf);
        return 0;
    }
    if (strcmp(cfg->language, "zh") == 0 && kana_hangul > 0) {
        if (kana_hangul >= 2 || kana_hangul >= cjk_alnum) {
            vf_log(2, "[asr] filtered non-zh Kana/Hangul segment (kana=%d cjk=%d)", kana_hangul, cjk_alnum);
            free(simp);
            free(wbuf);
            return 0;
        }
        /* Single stray Kana/Hangul inside a longer Chinese sentence: strip it cleanly */
        size_t wpos = 0;
        for (size_t i = 0; i < len; i++) {
            if (!is_kana_or_hangul(final_w[i])) {
                final_w[wpos++] = final_w[i];
            }
        }
        final_w[wpos] = L'\0';
        len = wpos;
        if (len == 0) {
            free(simp);
            free(wbuf);
            return 0;
        }
    }

    if (cfg->clean_oral) {
        clean_oral_text_w(final_w);
        len = wcslen(final_w);
        if (len == 0) {
            free(simp);
            free(wbuf);
            return 0;
        }
    }

    int ulen = WideCharToMultiByte(CP_UTF8, 0, final_w, (int)len, out_u8, (int)(out_cap - 1), NULL, NULL);
    free(simp);
    free(wbuf);
    if (ulen <= 0) return 0;
    out_u8[ulen] = '\0';
    return 1;
}

static void decode_and_inject_segment(const float *samples, int32_t n) {
    if (!g_rec || !samples || n < 3200) return; /* ignore <200ms blips */

    vf_config_t cfg;
    vf_config_get(&cfg);

    double t0 = now_ms();
    const SherpaOnnxOfflineStream *st = g_api.create_stream(g_rec);
    if (!st) return;
    g_api.accept_off(st, 16000, samples, n);
    g_api.decode_off(g_rec, st);
    const SherpaOnnxOfflineRecognizerResult *res = g_api.get_res(st);
    int lat_ms = (int)(now_ms() - t0);

    if (res && res->text) {
        char text_buf[2048];
        if (postprocess_text(res->text, &cfg, text_buf, sizeof(text_buf))) {
#ifdef VF_STANDALONE
            if (cfg.llm_polish && cfg.llm_api_key[0] && cfg.llm_endpoint[0] && cfg.llm_model[0]) {
                char polished[2048];
                char llm_err[256] = {0};
                int llm_ms = 0;
                if (llm_polish_text(&cfg, text_buf, polished, sizeof(polished),
                                    &llm_ms, llm_err, sizeof(llm_err)) && polished[0]) {
                    if (cfg.log_text) {
                        vf_log(2, "[llm] polished (%dms): %s -> %s", llm_ms, text_buf, polished);
                    } else {
                        vf_log(2, "[llm] polished (%dms): [%d 字] -> [%d 字]",
                               llm_ms, count_utf8_chars(text_buf), count_utf8_chars(polished));
                    }
                    strncpy_s(text_buf, sizeof(text_buf), polished, _TRUNCATE);
                    lat_ms += llm_ms;
                } else if (llm_err[0]) {
                    vf_log(1, "[llm] fallback to local (%dms): %s", llm_ms, llm_err);
                }
            }
#endif
            int is_uni = (strcmp(cfg.inject_mode, "unicode") == 0);
            if (cfg.log_text) {
                vf_log(2, "[asr] (%.2fs, %dms, %s/%s) -> %s",
                       (double)n / 16000.0, lat_ms, g_active_engine, g_active_provider, text_buf);
            } else {
                vf_log(2, "[asr] (%.2fs, %dms, %s/%s) -> [%d 字]",
                       (double)n / 16000.0, lat_ms, g_active_engine, g_active_provider,
                       count_utf8_chars(text_buf));
            }
            inject_text_utf8(text_buf, is_uni, cfg.restore_clipboard);
            vf_status_set_injected(text_buf, lat_ms);
        }
    }

    if (res) g_api.destroy_res(res);
    g_api.destroy_stream(st);
}

static void drain_vad_segments(void) {
    if (!g_vad) return;
    while (!g_api.vad_empty(g_vad)) {
        const SherpaOnnxSpeechSegment *seg = g_api.vad_front(g_vad);
        if (seg && seg->samples && seg->n > 0) {
            g_last_speech_ms = GetTickCount64();
            decode_and_inject_segment(seg->samples, seg->n);
        }
        if (seg) g_api.destroy_seg(seg);
        g_api.vad_pop(g_vad);
    }
}

/* ── Fractional linear resampler (src_rate -> 16000 Hz mono) ───────────────── */
typedef struct resampler {
    double pos;
    float  last_sample;
    int    has_last;
} resampler_t;

static void rs_reset(resampler_t *rs) {
    rs->pos = 0.0;
    rs->last_sample = 0.0f;
    rs->has_last = 0;
}

static void rs_feed_and_vad(resampler_t *rs, const float *in, uint32_t n, int src_rate,
                            float *acc512, int *acc_len) {
    if (n == 0) return;
    double step = (double)src_rate / 16000.0;
    if (step <= 0.1 || step > 24.0) step = 3.0;

    while (rs->pos < (double)n) {
        int i0 = (int)rs->pos;
        double frac = rs->pos - (double)i0;
        float s0 = (i0 < 0) ? (rs->has_last ? rs->last_sample : in[0]) : in[i0];
        float s1 = (i0 + 1 < (int)n) ? in[i0 + 1] : in[n - 1];
        float y = (float)((1.0 - frac) * s0 + frac * s1);

        acc512[(*acc_len)++] = y;
        if (*acc_len == 512) {
            g_api.vad_accept(g_vad, acc512, 512);
            *acc_len = 0;
            drain_vad_segments();
        }
        rs->pos += step;
    }

    rs->pos -= (double)n;
    rs->last_sample = in[n - 1];
    rs->has_last = 1;
}

static void unload_recognizer_to_standby(const vf_config_t *cfg, const char *reason) {
    destroy_rec();
    strcpy_s(g_active_provider, sizeof(g_active_provider), "standby");
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    vf_status_set_model(0, "standby", cfg ? cfg->model_engine : g_active_engine, NULL);
    vf_status_set_state(VF_STATE_IDLE);
    vf_log(2, "[asr] unloaded model (%s) -> standby", reason ? reason : "?");
}

/* ── Main ASR worker thread ────────────────────────────────────────────────── */
static DWORD WINAPI asr_thread_proc(LPVOID param) {
    (void)param;

    if (!load_sherpa_dll()) {
        vf_status_set_model(0, "error", "none", "无法加载 sherpa-onnx-c-api.dll，请检查 libs 目录");
        return 1;
    }

    vf_config_t cfg;
    vf_config_get(&cfg);
    if (!build_vad(&cfg)) {
        vf_status_set_model(0, "error", "none", "Silero VAD 模型加载失败");
    }
    if (strcmp(cfg.load_timing, "on_demand") != 0) {
        build_recognizer(&cfg);
    } else {
        vf_status_set_model(0, "standby", cfg.model_engine, NULL);
        vf_status_set_state(VF_STATE_IDLE);
    }

    int was_recording = 0;
    ULONGLONG last_activity_ms = GetTickCount64();
    ULONGLONG rec_start_ms = 0;
    ULONGLONG last_autostop_check_ms = 0;
    resampler_t rs;
    rs_reset(&rs);
    float acc512[512];
    int acc_len = 0;
    static float pull_buf[8192];

    while (!atomic_load(&g_shutdown)) {
        if (!vf_is_recording() && !was_recording) {
            if (atomic_exchange(&g_reload_vad, 0)) {
                vf_config_get(&cfg);
                build_vad(&cfg);
            }
            if (atomic_exchange(&g_reload_model, 0)) {
                atomic_store(&g_unload_model, 0);
                vf_config_get(&cfg);
                if (build_recognizer(&cfg)) last_activity_ms = GetTickCount64();
            }
            if (atomic_exchange(&g_unload_model, 0) && g_rec != NULL) {
                vf_config_get(&cfg);
                unload_recognizer_to_standby(&cfg, "manual");
            }
            vf_config_get(&cfg);
            if (cfg.idle_unload_min > 0 && g_rec != NULL) {
                ULONGLONG idle_ms = GetTickCount64() - last_activity_ms;
                if (idle_ms >= (ULONGLONG)cfg.idle_unload_min * 60000ULL) {
                    unload_recognizer_to_standby(&cfg, "idle_timeout");
                }
            }
        }

        int rec_now = vf_is_recording();

        if (rec_now && !was_recording) {
            was_recording = 1;
            rec_start_ms = GetTickCount64();
            g_last_speech_ms = 0;
            last_autostop_check_ms = rec_start_ms;
            last_activity_ms = rec_start_ms;
            rs_reset(&rs);
            acc_len = 0;
            if (!g_vad) {
                vf_config_get(&cfg);
                build_vad(&cfg);
            }
            if (!g_rec) {
                vf_config_get(&cfg);
                if (!build_recognizer(&cfg)) {
                    vf_set_recording(0, "model_load_failed");
                    was_recording = 0;
                    continue;
                }
                last_activity_ms = GetTickCount64();
                vf_status_set_state(VF_STATE_RECORDING);
            }
            g_api.vad_reset(g_vad);
        }

        if (was_recording) {
            int sr = vf_get_sample_rate();
            uint32_t got;
            while ((got = vf_ring_read(pull_buf, 8192)) > 0) {
                if (g_vad) rs_feed_and_vad(&rs, pull_buf, got, sr, acc512, &acc_len);
            }
            if (g_last_speech_ms > last_activity_ms) {
                last_activity_ms = g_last_speech_ms;
            }

            if (!rec_now) {
                if (g_vad) {
                    if (acc_len > 0) {
                        for (int i = acc_len; i < 512; i++) acc512[i] = 0.0f;
                        g_api.vad_accept(g_vad, acc512, 512);
                        acc_len = 0;
                    }
                    g_api.vad_flush(g_vad);
                    drain_vad_segments();
                    g_api.vad_reset(g_vad);
                }
                was_recording = 0;
                last_activity_ms = GetTickCount64();
                vf_status_set_state(g_rec ? VF_STATE_IDLE : VF_STATE_ERROR);
                continue;
            }

            ULONGLONG now_tick = GetTickCount64();
            if (now_tick - last_autostop_check_ms >= 1000) {
                last_autostop_check_ms = now_tick;
                vf_config_get(&cfg);
                if (cfg.auto_stop_min > 0) {
                    ULONGLONG ref_ms = (g_last_speech_ms > rec_start_ms) ? g_last_speech_ms : rec_start_ms;
                    if (now_tick - ref_ms >= (ULONGLONG)cfg.auto_stop_min * 60000ULL) {
                        vf_log(2, "[asr] auto-stop: no speech for %d min", cfg.auto_stop_min);
                        vf_set_recording(0, "auto_stop_silence");
                    }
                }
            }

            WaitForSingleObject(g_wake_ev, 15);
            continue;
        }

        vf_config_get(&cfg);
        DWORD wait_ms = (g_rec != NULL && cfg.idle_unload_min > 0) ? 5000 : INFINITE;
        WaitForSingleObject(g_wake_ev, wait_ms);
    }

    destroy_vad();
    destroy_rec();
    vf_log(2, "[asr] worker thread exited cleanly");
    return 0;
}

int asr_start(void) {
    if (g_thread) return 1;
    atomic_store(&g_shutdown, 0);
    g_wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_thread = CreateThread(NULL, 0, asr_thread_proc, NULL, 0, NULL);
    return g_thread != NULL;
}

void asr_wake(void) {
    if (g_wake_ev) SetEvent(g_wake_ev);
}

void asr_request_reload(void) {
    atomic_store(&g_reload_model, 1);
    atomic_store(&g_reload_vad, 1);
    asr_wake();
}

void asr_request_unload(void) {
    atomic_store(&g_unload_model, 1);
    asr_wake();
}

void asr_notify_config_changed(int need_model_reload, int need_vad_reload) {
    if (need_model_reload) atomic_store(&g_reload_model, 1);
    if (need_vad_reload)   atomic_store(&g_reload_vad, 1);
    asr_wake();
}

void asr_stop(void) {
    if (g_thread) {
        atomic_store(&g_shutdown, 1);
        asr_wake();
        WaitForSingleObject(g_thread, 5000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    if (g_wake_ev) {
        CloseHandle(g_wake_ev);
        g_wake_ev = NULL;
    }
}
