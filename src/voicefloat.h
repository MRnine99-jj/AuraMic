#ifndef VOICEFLOAT_H
#define VOICEFLOAT_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <stdint.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VF_PLUGIN_ID      "local.voicefloat"
#define VF_PLUGIN_VERSION "1.2.1"
#define VF_APP_VERSION    "2.5.0"

/* SPSC ring buffer capacity (floats, power of 2): 2M ~= 43.7s at 48kHz */
#define VF_RING_CAP  (1u << 21)
#define VF_RING_MASK (VF_RING_CAP - 1u)

typedef enum vf_state {
    VF_STATE_LOADING     = 0,
    VF_STATE_IDLE        = 1,
    VF_STATE_RECORDING   = 2,
    VF_STATE_RECOGNIZING = 3,
    VF_STATE_ERROR       = 4
} vf_state_t;

typedef struct vf_config {
    int   enabled;
    char  hotkey[64];
    char  trigger_mode[24];   /* "toggle" | "push_to_talk" */
    char  inject_mode[24];    /* "clipboard" | "unicode" */
    int   restore_clipboard;
    char  model_engine[24];   /* "funasr_nano" | "sense_voice" */
    char  provider[16];       /* "cuda" | "cpu" */
    char  language[16];       /* "zh" | "auto" | "en" | "ja" | "ko" | "yue" */
    int   force_simplified;   /* convert Traditional Chinese -> Simplified Chinese */
    int   use_itn;
    char  hotwords[512];      /* comma-separated UTF-8 hotwords for Fun-ASR-Nano */
    char  load_timing[24];    /* "on_start" | "on_demand" */
    float vad_threshold;
    int   silence_ms;
    int   max_speech_sec;
    int   show_float;
    int   float_x;
    int   float_y;
    int   float_opacity;      /* 40..100 */
    int   sound_feedback;
    char  mic_device_id[128];   /* "default" or WASAPI endpoint ID */
    char  mic_device_name[128]; /* display name (UTF-8) */
    char  scene_preset[32];     /* "music_focus" | "quiet_daily" | "fast_low_gpu" | "zero_gpu" | "custom" */
    char  theme_preset[32];     /* "aemeath_starlight" | "aemeath_mecha" */
    int   auto_launch_broadcast;/* auto-launch NVIDIA Broadcast silently on music_focus */
    int   idle_unload_min;      /* 0 = never unload, else auto-unload ASR after N idle minutes */
    int   clean_oral;           /* local 0-latency oral filler & stutter cleaner */
    int   llm_polish;           /* optional domestic direct-connect LLM polish */
    char  llm_preset[24];       /* "zhipu" | "aliyun" | "siliconflow" | "deepseek" | "custom" */
    char  llm_profile_id[64];   /* active saved profile ID */
    char  llm_endpoint[256];    /* OpenAI-compatible chat/completions URL */
    char  llm_model[64];        /* model ID e.g. glm-4.7-flash, qwen-turbo */
    char  llm_api_key[256];     /* API bearer key (never logged) */
    char  llm_style[24];        /* "polish" | "light" | "concise" */
    int   llm_disable_thinking; /* send thinking disabled when supported for low latency */
    int   llm_timeout_ms;       /* receive timeout in ms (1000..8000) */
    int   auto_stop_min;        /* 0=off, auto-stop recording after N min without speech */
    int   log_text;             /* 1=log recognized text, 0=log only length */
} vf_config_t;

typedef struct vf_mic_device {
    char id[128];
    char name[128];
    int  is_default;
} vf_mic_device_t;

typedef struct vf_status {
    int      state;
    int      model_ready;
    int      recording;
    int      streaming;
    int      sample_rate;
    float    level;
    char     active_provider[16];
    char     active_engine[24];
    char     active_mic[128];
    char     last_text[512];
    int64_t  last_text_tick;
    int      last_latency_ms;
    int      total_injected;
    char     error_msg[256];
} vf_status_t;

/* Shared logging (safe from any thread; writes to plugin log file, queues host log) */
void vf_log(int level, const char *fmt, ...);

/* Config & status accessors */
void vf_config_defaults(vf_config_t *cfg);
void vf_config_get(vf_config_t *out);
void vf_config_update_pos(int x, int y);
void vf_config_request_save(const char *key, const char *value_json);
void vf_status_get(vf_status_t *out);
void vf_status_set_state(vf_state_t st);
void vf_status_set_model(int ready, const char *active_provider, const char *active_engine, const char *err_msg);
void vf_status_set_injected(const char *text, int latency_ms);
void vf_status_set_error(const char *err_msg);
int  vf_get_sample_rate(void);
void vf_get_plugin_dir_w(wchar_t *out, size_t cap);
void vf_get_plugin_dir_u8(char *out, size_t cap);

/* Recording control (thread-safe; never calls host API directly) */
void vf_set_recording(int active, const char *reason);
void vf_toggle_recording(const char *reason);
int  vf_is_recording(void);
float vf_get_level(void);

/* Wait-free SPSC ring buffer (DSP producer -> ASR consumer) */
void     vf_ring_reset(void);
void     vf_ring_write(const float *mono, uint32_t count);
uint32_t vf_ring_read(float *out, uint32_t max_count);
uint32_t vf_ring_available(void);

/* Module: asr_engine.c */
int  asr_start(void);
void asr_stop(void);
void asr_wake(void);
void asr_request_reload(void);
void asr_request_unload(void);
void asr_notify_config_changed(int need_model_reload, int need_vad_reload);

/* Module: llm_polish.c (standalone WinHTTP domestic direct-connect polish) */
int  llm_polish_text(const vf_config_t *cfg, const char *in_u8,
                     char *out_u8, size_t out_cap,
                     int *out_ms, char *err_u8, size_t err_cap);
int  llm_fetch_models(const char *endpoint_u8, const char *api_key_u8,
                      char *out_json_array, size_t out_cap,
                      int *out_ms, char *err_u8, size_t err_cap);
void llm_polish_shutdown(void);

/* Module: inject.c */
void inject_reset_spacing(void);
int  inject_text_utf8(const char *utf8_text, int mode_unicode, int restore_clipboard);

/* Module: hotkey.c */
int  hotkey_start(const vf_config_t *cfg);
void hotkey_stop(void);
int  hotkey_update_config(const char *hotkey_str, const char *trigger_mode, int sound_feedback);
int  hotkey_validate(const char *hotkey_str, char *err_out, size_t err_cap);
void hotkey_play_cue(int is_start);
void hotkey_release_wait(uint32_t max_ms);

/* Module: float_ui.c */
int  float_ui_start(const vf_config_t *cfg);
void float_ui_stop(void);
void float_ui_apply_config(const vf_config_t *cfg);
void float_ui_reset_position(void);
void float_ui_notify_update(void);

/* Host-thread helper for menu actions (queued to timer tick) */
void vf_request_toggle_ui(int show_float);
void vf_request_menu_config(const char *key, const char *value_json);

/* Standalone desktop mode helpers (implemented in standalone_main.c) */
void vf_set_sample_rate(int sr);
void vf_set_streaming(int streaming);
void vf_set_level(float peak);
void vf_status_set_active_mic(const char *name);
void vf_apply_full_config(const vf_config_t *new_cfg);
int  vf_apply_scene_preset(const char *preset_id);
int  vf_apply_theme_preset(const char *theme_id);
int  vf_ensure_nvidia_broadcast(void);
int  vf_get_autostart(void);
void vf_set_autostart(int enable);
void vf_request_quit(void);
void vf_get_app_dir_w(wchar_t *out, size_t cap);
void float_ui_show_pill(void);

/* Module: mic_capture.c (standalone WASAPI on-demand capture) */
int  mic_enumerate_devices(vf_mic_device_t *out, int max_count);
int  mic_capture_start(void);
void mic_capture_stop(void);
void mic_capture_wake(void);
void mic_capture_request_reopen(void);

/* Module: settings_http.c (standalone loopback-only settings server) */
int  settings_http_start(void);
void settings_http_stop(void);
void settings_http_open_ui(void);
int  settings_http_get_port(void);
void settings_http_get_token(char *out, size_t cap);

/* Module: secure_store.c (standalone Windows DPAPI secret storage) */
int   vf_secret_protect(const char *plain, char *out, size_t cap);
int   vf_secret_unprotect(const char *stored, char *out, size_t cap);
char *vf_secret_transform_json_keys(const char *json, int protect);

#ifdef __cplusplus
}
#endif

#endif /* VOICEFLOAT_H */
