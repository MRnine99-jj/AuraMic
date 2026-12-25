#define COBJMACROS
#include "voicefloat.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Explicit GUID / PROPERTYKEY constants (avoids INITGUID linker mismatches on Zig/MinGW) */
static const CLSID VF_CLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
static const IID VF_IID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
static const IID VF_IID_IAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 }
};
static const IID VF_IID_IAudioCaptureClient = {
    0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 }
};
static const GUID VF_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};
static const GUID VF_KSDATAFORMAT_SUBTYPE_PCM = {
    0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};
static const PROPERTYKEY VF_PKEY_Device_FriendlyName = {
    { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14
};

#ifndef WAVE_FORMAT_EXTENSIBLE
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE
#endif
#ifndef WAVE_FORMAT_IEEE_FLOAT
#define WAVE_FORMAT_IEEE_FLOAT 0x0003
#endif
#ifndef WAVE_FORMAT_PCM
#define WAVE_FORMAT_PCM 0x0001
#endif

static HANDLE       g_mic_thread = NULL;
static HANDLE       g_mic_wake_ev = NULL;
static _Atomic int  g_mic_stop = 0;
static _Atomic int  g_mic_reopen = 0;

static void wide_to_u8(const wchar_t *w, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!w || !*w) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) out[0] = '\0';
    out[cap - 1] = '\0';
}

static void get_device_friendly_name(IMMDevice *dev, char *out, size_t cap) {
    if (!out || cap == 0) return;
    strcpy_s(out, cap, "未知麦克风");
    if (!dev) return;
    IPropertyStore *props = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &props)) && props) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(IPropertyStore_GetValue(props, &VF_PKEY_Device_FriendlyName, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                wide_to_u8(pv.pwszVal, out, cap);
            }
            PropVariantClear(&pv);
        }
        IPropertyStore_Release(props);
    }
}

int mic_enumerate_devices(vf_mic_device_t *out, int max_count) {
    if (!out || max_count <= 0) return 0;

    HRESULT hr_co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int need_uninit = SUCCEEDED(hr_co);

    int count = 0;
    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = CoCreateInstance(&VF_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                  &VF_IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr) || !en) {
        if (need_uninit) CoUninitialize();
        return 0;
    }

    char def_id[128] = {0};
    IMMDevice *def_dev = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &def_dev)) && def_dev) {
        LPWSTR wid = NULL;
        if (SUCCEEDED(IMMDevice_GetId(def_dev, &wid)) && wid) {
            wide_to_u8(wid, def_id, sizeof(def_id));
            CoTaskMemFree(wid);
        }
        IMMDevice_Release(def_dev);
    }

    IMMDeviceCollection *col = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT n = 0;
        if (SUCCEEDED(IMMDeviceCollection_GetCount(col, &n))) {
            for (UINT i = 0; i < n && count < max_count; i++) {
                IMMDevice *dev = NULL;
                if (SUCCEEDED(IMMDeviceCollection_Item(col, i, &dev)) && dev) {
                    ZeroMemory(&out[count], sizeof(out[count]));
                    LPWSTR wid = NULL;
                    if (SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
                        wide_to_u8(wid, out[count].id, sizeof(out[count].id));
                        CoTaskMemFree(wid);
                    }
                    get_device_friendly_name(dev, out[count].name, sizeof(out[count].name));
                    out[count].is_default = (def_id[0] && strcmp(def_id, out[count].id) == 0) ? 1 : 0;
                    IMMDevice_Release(dev);
                    if (out[count].id[0]) count++;
                }
            }
        }
        IMMDeviceCollection_Release(col);
    }

    IMMDeviceEnumerator_Release(en);
    if (need_uninit) CoUninitialize();
    return count;
}

typedef enum sample_fmt {
    SFMT_UNKNOWN = 0,
    SFMT_F32     = 1,
    SFMT_S16     = 2,
    SFMT_S32     = 3
} sample_fmt_t;

static sample_fmt_t detect_sample_format(const WAVEFORMATEX *wf) {
    if (!wf) return SFMT_UNKNOWN;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) {
        return SFMT_F32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        if (wf->wBitsPerSample == 16) return SFMT_S16;
        if (wf->wBitsPerSample == 32) return SFMT_S32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *wfe = (const WAVEFORMATEXTENSIBLE *)wf;
        if (IsEqualGUID(&wfe->SubFormat, &VF_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wf->wBitsPerSample == 32) {
            return SFMT_F32;
        }
        if (IsEqualGUID(&wfe->SubFormat, &VF_KSDATAFORMAT_SUBTYPE_PCM)) {
            if (wf->wBitsPerSample == 16) return SFMT_S16;
            if (wf->wBitsPerSample == 32) return SFMT_S32;
        }
    }
    return SFMT_UNKNOWN;
}

static void push_audio_packet(const BYTE *data, UINT32 frames, DWORD flags,
                              int channels, sample_fmt_t fmt, float *mono_scratch, size_t scratch_cap) {
    if (frames == 0 || channels <= 0) return;

    UINT32 off = 0;
    float peak = 0.0f;
    float inv_ch = 1.0f / (float)channels;

    while (off < frames) {
        UINT32 chunk = frames - off;
        if (chunk > (UINT32)scratch_cap) chunk = (UINT32)scratch_cap;

        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
            memset(mono_scratch, 0, chunk * sizeof(float));
        } else if (fmt == SFMT_F32) {
            const float *src = ((const float *)data) + (size_t)off * channels;
            for (UINT32 i = 0; i < chunk; i++) {
                float sum = 0.0f;
                for (int c = 0; c < channels; c++) sum += src[i * channels + c];
                float s = sum * inv_ch;
                mono_scratch[i] = s;
                float a = s < 0.0f ? -s : s;
                if (a > peak) peak = a;
            }
        } else if (fmt == SFMT_S16) {
            const int16_t *src = ((const int16_t *)data) + (size_t)off * channels;
            for (UINT32 i = 0; i < chunk; i++) {
                float sum = 0.0f;
                for (int c = 0; c < channels; c++) sum += (float)src[i * channels + c] / 32768.0f;
                float s = sum * inv_ch;
                mono_scratch[i] = s;
                float a = s < 0.0f ? -s : s;
                if (a > peak) peak = a;
            }
        } else if (fmt == SFMT_S32) {
            const int32_t *src = ((const int32_t *)data) + (size_t)off * channels;
            for (UINT32 i = 0; i < chunk; i++) {
                float sum = 0.0f;
                for (int c = 0; c < channels; c++) sum += (float)src[i * channels + c] / 2147483648.0f;
                float s = sum * inv_ch;
                mono_scratch[i] = s;
                float a = s < 0.0f ? -s : s;
                if (a > peak) peak = a;
            }
        } else {
            return;
        }

        vf_ring_write(mono_scratch, chunk);
        off += chunk;
    }

    vf_set_level(peak);
    asr_wake();
}

static void run_capture_session(IMMDeviceEnumerator *en) {
    vf_config_t cfg;
    vf_config_get(&cfg);

    IMMDevice *dev = NULL;
    HRESULT hr = E_FAIL;
    int used_fallback = 0;

    if (cfg.mic_device_id[0] && strcmp(cfg.mic_device_id, "default") != 0) {
        wchar_t wid[256] = {0};
        if (MultiByteToWideChar(CP_UTF8, 0, cfg.mic_device_id, -1, wid, 256) > 0) {
            hr = IMMDeviceEnumerator_GetDevice(en, wid, &dev);
            if (FAILED(hr) || !dev) {
                vf_log(1, "[mic] configured device '%s' unavailable (hr=0x%08lX), falling back to default",
                       cfg.mic_device_name, (unsigned long)hr);
                dev = NULL;
                used_fallback = 1;
            }
        }
    }
    if (!dev) {
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &dev);
    }
    if (FAILED(hr) || !dev) {
        vf_log(0, "[mic] no active capture device available (hr=0x%08lX)", (unsigned long)hr);
        vf_status_set_active_mic("无可用麦克风");
        Sleep(250);
        return;
    }

    char dev_name[128] = {0};
    get_device_friendly_name(dev, dev_name, sizeof(dev_name));
    vf_status_set_active_mic(dev_name);

    IAudioClient *client = NULL;
    hr = IMMDevice_Activate(dev, &VF_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    if (FAILED(hr) || !client) {
        vf_log(0, "[mic] IAudioClient activate failed on '%s' (hr=0x%08lX)", dev_name, (unsigned long)hr);
        IMMDevice_Release(dev);
        Sleep(250);
        return;
    }

    WAVEFORMATEX *wf = NULL;
    hr = IAudioClient_GetMixFormat(client, &wf);
    if (FAILED(hr) || !wf) {
        vf_log(0, "[mic] GetMixFormat failed on '%s' (hr=0x%08lX)", dev_name, (unsigned long)hr);
        IAudioClient_Release(client);
        IMMDevice_Release(dev);
        Sleep(250);
        return;
    }

    sample_fmt_t fmt = detect_sample_format(wf);
    int sr = (int)wf->nSamplesPerSec;
    int ch = (int)wf->nChannels;
    int bits = (int)wf->wBitsPerSample;

    if (fmt == SFMT_UNKNOWN || ch < 1 || ch > 8 || sr < 8000 || sr > 192000) {
        vf_log(0, "[mic] unsupported mix format tag=0x%X sr=%d ch=%d bits=%d on '%s'",
               wf->wFormatTag, sr, ch, bits, dev_name);
        CoTaskMemFree(wf);
        IAudioClient_Release(client);
        IMMDevice_Release(dev);
        Sleep(250);
        return;
    }

    HANDLE cap_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!cap_ev) {
        CoTaskMemFree(wf);
        IAudioClient_Release(client);
        IMMDevice_Release(dev);
        return;
    }

    /* 20ms shared-mode event-driven buffer (low latency, safe for Broadcast & USB mics) */
    hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                 200000, 0, wf, NULL);
    if (FAILED(hr)) {
        /* Fallback with 50ms buffer for stricter drivers */
        hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                     500000, 0, wf, NULL);
    }
    if (FAILED(hr)) {
        vf_log(0, "[mic] IAudioClient Initialize failed on '%s' (hr=0x%08lX)", dev_name, (unsigned long)hr);
        CloseHandle(cap_ev);
        CoTaskMemFree(wf);
        IAudioClient_Release(client);
        IMMDevice_Release(dev);
        Sleep(250);
        return;
    }

    hr = IAudioClient_SetEventHandle(client, cap_ev);
    if (FAILED(hr)) {
        vf_log(0, "[mic] SetEventHandle failed (hr=0x%08lX)", (unsigned long)hr);
        CloseHandle(cap_ev);
        CoTaskMemFree(wf);
        IAudioClient_Release(client);
        IMMDevice_Release(dev);
        return;
    }

    IAudioCaptureClient *cap = NULL;
    hr = IAudioClient_GetService(client, &VF_IID_IAudioCaptureClient, (void **)&cap);
    if (FAILED(hr) || !cap) {
        vf_log(0, "[mic] GetService(IAudioCaptureClient) failed (hr=0x%08lX)", (unsigned long)hr);
        CloseHandle(cap_ev);
        CoTaskMemFree(wf);
        IAudioClient_Release(client);
        IMMDevice_Release(dev);
        return;
    }

    vf_set_sample_rate(sr);
    vf_set_streaming(1);

    hr = IAudioClient_Start(client);
    if (FAILED(hr)) {
        vf_log(0, "[mic] IAudioClient Start failed (hr=0x%08lX)", (unsigned long)hr);
        vf_set_streaming(0);
        IAudioCaptureClient_Release(cap);
        CloseHandle(cap_ev);
        CoTaskMemFree(wf);
        IAudioClient_Release(client);
        IMMDevice_Release(dev);
        return;
    }

    vf_log(2, "[mic] WASAPI capture opened: %s (%dHz %dch %dbit%s)",
           dev_name, sr, ch, bits, used_fallback ? ", fallback=default" : "");

    float mono_scratch[2048];
    uint64_t total_frames = 0;
    HANDLE waits[2] = { cap_ev, g_mic_wake_ev };

    while (vf_is_recording() && !atomic_load(&g_mic_stop) && !atomic_load(&g_mic_reopen)) {
        WaitForMultipleObjects(2, waits, FALSE, 100);
        for (;;) {
            UINT32 pkt_frames = 0;
            HRESULT qhr = IAudioCaptureClient_GetNextPacketSize(cap, &pkt_frames);
            if (FAILED(qhr)) {
                vf_log(1, "[mic] GetNextPacketSize lost device (hr=0x%08lX)", (unsigned long)qhr);
                atomic_store(&g_mic_reopen, 1);
                break;
            }
            if (pkt_frames == 0) break;

            BYTE *buf = NULL;
            UINT32 got = 0;
            DWORD flags = 0;
            HRESULT ghr = IAudioCaptureClient_GetBuffer(cap, &buf, &got, &flags, NULL, NULL);
            if (FAILED(ghr)) {
                vf_log(1, "[mic] GetBuffer error (hr=0x%08lX)", (unsigned long)ghr);
                atomic_store(&g_mic_reopen, 1);
                break;
            }
            if (got > 0) {
                push_audio_packet(buf, got, flags, ch, fmt, mono_scratch, 2048);
                total_frames += got;
            }
            IAudioCaptureClient_ReleaseBuffer(cap, got);
        }
    }

    /* Drain any last queued packet cleanly before stopping */
    for (int k = 0; k < 4; k++) {
        UINT32 pkt = 0;
        if (FAILED(IAudioCaptureClient_GetNextPacketSize(cap, &pkt)) || pkt == 0) break;
        BYTE *buf = NULL;
        UINT32 got = 0;
        DWORD flags = 0;
        if (SUCCEEDED(IAudioCaptureClient_GetBuffer(cap, &buf, &got, &flags, NULL, NULL))) {
            if (got > 0) {
                push_audio_packet(buf, got, flags, ch, fmt, mono_scratch, 2048);
                total_frames += got;
            }
            IAudioCaptureClient_ReleaseBuffer(cap, got);
        } else {
            break;
        }
    }

    IAudioClient_Stop(client);
    vf_set_streaming(0);
    vf_set_level(0.0f);

    IAudioCaptureClient_Release(cap);
    CloseHandle(cap_ev);
    CoTaskMemFree(wf);
    IAudioClient_Release(client);
    IMMDevice_Release(dev);

    vf_log(2, "[mic] WASAPI capture closed (frames=%llu)", (unsigned long long)total_frames);
}

static DWORD WINAPI mic_worker_proc(LPVOID param) {
    (void)param;
    HRESULT hr_co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int need_uninit = SUCCEEDED(hr_co);

    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = CoCreateInstance(&VF_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                  &VF_IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr) || !en) {
        vf_log(0, "[mic] CoCreateInstance(MMDeviceEnumerator) failed (hr=0x%08lX)", (unsigned long)hr);
        if (need_uninit) CoUninitialize();
        return 1;
    }

    /* Log initial active microphones once on startup for easy troubleshooting */
    vf_mic_device_t devs[16];
    int ndev = mic_enumerate_devices(devs, 16);
    vf_log(2, "[mic] WASAPI worker ready (%d active capture devices)", ndev);
    for (int i = 0; i < ndev; i++) {
        vf_log(2, "[mic]   [%d] %s%s", i, devs[i].name, devs[i].is_default ? " (default)" : "");
    }

    while (!atomic_load(&g_mic_stop)) {
        if (!vf_is_recording()) {
            /* 0% CPU & 0% NVIDIA Broadcast GPU compute while idle (no open WASAPI handle!) */
            WaitForSingleObject(g_mic_wake_ev, 500);
            continue;
        }
        atomic_store(&g_mic_reopen, 0);
        run_capture_session(en);
        if (!atomic_load(&g_mic_stop) && vf_is_recording() && atomic_load(&g_mic_reopen)) {
            Sleep(150);
        }
    }

    IMMDeviceEnumerator_Release(en);
    if (need_uninit) CoUninitialize();
    vf_log(2, "[mic] WASAPI worker exited cleanly");
    return 0;
}

int mic_capture_start(void) {
    if (g_mic_thread) return 1;
    atomic_store(&g_mic_stop, 0);
    atomic_store(&g_mic_reopen, 0);
    g_mic_wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_mic_wake_ev) return 0;
    g_mic_thread = CreateThread(NULL, 0, mic_worker_proc, NULL, 0, NULL);
    if (!g_mic_thread) {
        CloseHandle(g_mic_wake_ev);
        g_mic_wake_ev = NULL;
        return 0;
    }
    return 1;
}

void mic_capture_wake(void) {
    if (g_mic_wake_ev) SetEvent(g_mic_wake_ev);
}

void mic_capture_request_reopen(void) {
    atomic_store(&g_mic_reopen, 1);
    mic_capture_wake();
}

void mic_capture_stop(void) {
    atomic_store(&g_mic_stop, 1);
    mic_capture_wake();
    if (g_mic_thread) {
        WaitForSingleObject(g_mic_thread, 3000);
        CloseHandle(g_mic_thread);
        g_mic_thread = NULL;
    }
    if (g_mic_wake_ev) {
        CloseHandle(g_mic_wake_ev);
        g_mic_wake_ev = NULL;
    }
}
