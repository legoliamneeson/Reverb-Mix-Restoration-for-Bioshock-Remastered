/*
 * Windows Spatial Audio (ISpatialAudioClient / Dolby Atmos for Home Theater)
 * 3D Dynamic Object + 7.1 Static Bed Bridge for BioShock Remastered.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <objbase.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <spatialaudioclient.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include "spatial_atmos.h"

static const GUID kCLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID kIID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID kIID_ISpatialAudioClient  = { 0xBBF8E066, 0xAAAA, 0x49BE, { 0x9A, 0x4D, 0xFD, 0x2A, 0x85, 0x8E, 0xA2, 0x7F } };
static const GUID kIID_ISpatialAudioObjectRenderStream = { 0xBAB5F473, 0xB423, 0x477B, { 0x85, 0xF5, 0xB5, 0xA3, 0x32, 0xA0, 0x41, 0x53 } };

#define ATMOS_RING_FRAMES 8192
#define ATMOS_RING_MASK   (ATMOS_RING_FRAMES - 1)
#define ATMOS_BED_IN_CH   8
#define ATMOS_BED_CH      12
#define ATMOS_TOP_DLY     1024
#define ATMOS_TOP_MASK    (ATMOS_TOP_DLY - 1)

static const AudioObjectType BED_TYPES[ATMOS_BED_CH] = {
    AudioObjectType_FrontLeft,
    AudioObjectType_FrontRight,
    AudioObjectType_FrontCenter,
    AudioObjectType_LowFrequency,
    AudioObjectType_BackLeft,
    AudioObjectType_BackRight,
    AudioObjectType_SideLeft,
    AudioObjectType_SideRight,
    AudioObjectType_TopFrontLeft,
    AudioObjectType_TopFrontRight,
    AudioObjectType_TopBackLeft,
    AudioObjectType_TopBackRight
};

typedef struct {
    float ring[ATMOS_RING_FRAMES];
    volatile LONG wr;
    volatile LONG rd;
    volatile float sx, sy, sz;
    volatile int pos_valid;
    float cur_sx, cur_sy, cur_sz;
    int cur_init;
    int primed;
    float last_s;
    int need_fadein;
} AtmosObjBuf;

static float g_bed_ring[ATMOS_RING_FRAMES * ATMOS_BED_IN_CH];
static volatile LONG g_bed_wr, g_bed_rd;
static int g_bed_primed;
static float g_bed_last[ATMOS_BED_CH];
static int g_bed_fadein[ATMOS_BED_CH];
static LONG g_stat_bed_under, g_stat_bed_over, g_stat_obj_under;
static DWORD g_stat_last_ms;
static float g_top_dly[4][ATMOS_TOP_DLY];
static int g_top_wp[4];
static float g_top_hpf_x1[4], g_top_hpf_y1[4];
static AtmosObjBuf g_objs[ATMOS_MAX_DYN];

static volatile int g_active;
static volatile int g_stop;
static volatile int g_max_dyn;
static int g_sr = 48000;
static atmos_log_fn g_log;
static HANDLE g_thread;
static HANDLE g_init_ev;

static void alog(const char *fmt, ...)
{
    /* Forward simple formatted string through audio_fix logf_ */
    char buf[512];
    va_list ap;
    if (!g_log) return;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof buf - 1, fmt, ap);
    buf[sizeof buf - 1] = 0;
    va_end(ap);
    g_log("%s", buf);
}

void atmos_push_bed(const float *interleaved, unsigned frames, int nch)
{
    unsigned f;
    LONG wr;
    if (!g_active || !interleaved || frames == 0 || nch <= 0) return;
    wr = g_bed_wr;
    for (f = 0; f < frames; f++) {
        unsigned idx = (unsigned)(wr & ATMOS_RING_MASK) * ATMOS_BED_IN_CH;
        const float *src = interleaved + (size_t)f * (size_t)nch;
        int c;
        for (c = 0; c < ATMOS_BED_IN_CH; c++) {
            g_bed_ring[idx + c] = (c < nch) ? src[c] : 0.0f;
        }
        wr++;
    }
    InterlockedExchange(&g_bed_wr, wr);
}

void atmos_push_obj(int slot, const float *in, unsigned frames, int stride,
                    float sx, float sy, float sz, int valid)
{
    AtmosObjBuf *o;
    unsigned f;
    LONG wr;
    if (!g_active || slot < 0 || slot >= g_max_dyn || !in || frames == 0 || stride <= 0) return;
    o = &g_objs[slot];
    if (valid) {
        o->sx = sx; o->sy = sy; o->sz = sz;
        o->pos_valid = 1;
    }
    wr = o->wr;
    for (f = 0; f < frames; f++) {
        o->ring[wr & ATMOS_RING_MASK] = in[(size_t)f * (size_t)stride];
        wr++;
    }
    InterlockedExchange(&o->wr, wr);
}

static DWORD WINAPI atmos_thread(LPVOID unused)
{
    HRESULT hr;
    IMMDeviceEnumerator *enm = NULL;
    IMMDevice *dev = NULL;
    ISpatialAudioClient *sac = NULL;
    ISpatialAudioObjectRenderStream *stream = NULL;
    ISpatialAudioObject *bed_obj[ATMOS_BED_CH];
    ISpatialAudioObject *dyn_obj[ATMOS_MAX_DYN];
    int dyn_idle[ATMOS_MAX_DYN];
    HANDLE ev = NULL;
    UINT32 max_dyn = 0;
    AudioObjectType static_mask = AudioObjectType_None;
    AudioObjectType want_mask = AudioObjectType_None;
    WAVEFORMATEX wfx;
    SpatialAudioObjectRenderStreamActivationParams params;
    PROPVARIANT pv;
    int c, i;

    (void)unused;
    memset(bed_obj, 0, sizeof bed_obj);
    memset(dyn_obj, 0, sizeof dyn_obj);
    memset(dyn_idle, 0, sizeof dyn_idle);

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        alog("[SpatialAtmos] CoInitializeEx failed: 0x%08lx", (unsigned long)hr);
        SetEvent(g_init_ev);
        return 0;
    }

    hr = CoCreateInstance(&kCLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &kIID_IMMDeviceEnumerator, (void **)&enm);
    if (FAILED(hr) || !enm) {
        alog("[SpatialAtmos] IMMDeviceEnumerator failed: 0x%08lx", (unsigned long)hr);
        goto fail;
    }

    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(enm, eRender, eConsole, &dev);
    if (FAILED(hr) || !dev) {
        alog("[SpatialAtmos] GetDefaultAudioEndpoint failed: 0x%08lx", (unsigned long)hr);
        goto fail;
    }

    hr = IMMDevice_Activate(dev, &kIID_ISpatialAudioClient, CLSCTX_INPROC_SERVER, NULL, (void **)&sac);
    if (FAILED(hr) || !sac) {
        alog("[SpatialAtmos] Activate(ISpatialAudioClient) failed: 0x%08lx", (unsigned long)hr);
        goto fail;
    }

    hr = ISpatialAudioClient_GetMaxDynamicObjectCount(sac, &max_dyn);
    if (FAILED(hr) || max_dyn == 0) {
        alog("[SpatialAtmos] Spatial Sound / Dolby Atmos not active on default device (maxDyn=%u, hr=0x%08lx); falling back to normal FMOD output",
             (unsigned)max_dyn, (unsigned long)hr);
        goto fail;
    }
    if (max_dyn > ATMOS_MAX_DYN) max_dyn = ATMOS_MAX_DYN;

    ISpatialAudioClient_GetNativeStaticObjectTypeMask(sac, &static_mask);
    for (c = 0; c < ATMOS_BED_CH; c++) {
        if (static_mask & BED_TYPES[c]) want_mask |= BED_TYPES[c];
    }
    if (want_mask == AudioObjectType_None) {
        want_mask = AudioObjectType_FrontLeft | AudioObjectType_FrontRight;
    }

    memset(&wfx, 0, sizeof wfx);
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = 1;
    wfx.nSamplesPerSec = (DWORD)(g_sr > 8000 ? g_sr : 48000);
    wfx.wBitsPerSample = 32;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * 4;

    hr = ISpatialAudioClient_IsAudioObjectFormatSupported(sac, &wfx);
    if (FAILED(hr)) {
        alog("[SpatialAtmos] 32-bit float %lu Hz mono not supported (hr=0x%08lx); falling back",
             (unsigned long)wfx.nSamplesPerSec, (unsigned long)hr);
        goto fail;
    }

    ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ev) goto fail;

    memset(&params, 0, sizeof params);
    params.ObjectFormat = &wfx;
    params.StaticObjectTypeMask = want_mask;
    params.MinDynamicObjectCount = 0;
    params.MaxDynamicObjectCount = max_dyn;
    params.Category = AudioCategory_GameEffects;
    params.EventHandle = ev;
    params.NotifyObject = NULL;

    PropVariantInit(&pv);
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof params;
    pv.blob.pBlobData = (BYTE *)&params;

    hr = ISpatialAudioClient_ActivateSpatialAudioStream(sac, &pv, &kIID_ISpatialAudioObjectRenderStream, (void **)&stream);
    if (FAILED(hr) || !stream) {
        alog("[SpatialAtmos] ActivateSpatialAudioStream failed: 0x%08lx", (unsigned long)hr);
        goto fail;
    }

    hr = ISpatialAudioObjectRenderStream_Start(stream);
    if (FAILED(hr)) {
        alog("[SpatialAtmos] Stream Start failed: 0x%08lx", (unsigned long)hr);
        goto fail;
    }

    g_max_dyn = (int)max_dyn;
    g_active = 1;
    alog("[ok] [SpatialAtmos] Active! staticMask=0x%x, maxDynObjects=%u, rate=%lu Hz",
         (unsigned)want_mask, (unsigned)max_dyn, (unsigned long)wfx.nSamplesPerSec);
    SetEvent(g_init_ev);

    /* Activate static bed objects inside first update loop */
    while (!g_stop) {
        DWORD w = WaitForSingleObject(ev, 50);
        UINT32 avail_dyn = 0, frames = 0;
        if (w != WAIT_OBJECT_0) continue;

        hr = ISpatialAudioObjectRenderStream_BeginUpdatingAudioObjects(stream, &avail_dyn, &frames);
        if (FAILED(hr)) continue;

        /* 1. Static 7.1.4 bed (8 ear-level channels + 4 decorrelated HPF overhead height channels) */
        {
            static const int TOP_DLY_SAMPS[4] = { 528, 672, 768, 912 }; /* ~11, 14, 16, 19 ms @ 48 kHz */
            LONG rd = g_bed_rd;
            LONG wr = g_bed_wr;
            LONG avail = wr - rd;
            if (!g_bed_primed) {
                if (avail >= 1920) g_bed_primed = 1;
                else avail = 0;
            }
            if (avail > (ATMOS_RING_FRAMES / 2)) {
                rd = wr - 2048;
                avail = wr - rd;
                g_stat_bed_over++;
                for (c = 0; c < ATMOS_BED_CH; c++) g_bed_fadein[c] = 1;
            }
            if (g_bed_primed && avail < (LONG)frames) g_stat_bed_under++;
            UINT32 copy = (avail > 0) ? ((UINT32)avail < frames ? (UINT32)avail : frames) : 0;

            for (c = 0; c < ATMOS_BED_CH; c++) {
                BYTE *buf = NULL;
                UINT32 blen = 0;
                if (!(want_mask & BED_TYPES[c])) continue;
                if (!bed_obj[c]) {
                    if (FAILED(ISpatialAudioObjectRenderStream_ActivateSpatialAudioObject(stream, BED_TYPES[c], &bed_obj[c])))
                        continue;
                }
                if (SUCCEEDED(ISpatialAudioObject_GetBuffer(bed_obj[c], &buf, &blen)) && buf) {
                    float *dst = (float *)buf;
                    UINT32 f;
                    if (c < ATMOS_BED_IN_CH) {
                        for (f = 0; f < copy; f++) {
                            dst[f] = g_bed_ring[((unsigned)((rd + (LONG)f) & ATMOS_RING_MASK)) * ATMOS_BED_IN_CH + c];
                        }
                    } else {
                        /* Overhead height bed channel (t=0..3: TFL, TFR, TBL, TBR):
                           HPF (~280 Hz) + decorrelation delay + -11 dB (0.28) diffuse ambience/reverb */
                        int t = c - ATMOS_BED_IN_CH;
                        int dly = TOP_DLY_SAMPS[t];
                        int wp = g_top_wp[t];
                        float x1 = g_top_hpf_x1[t], y1 = g_top_hpf_y1[t];
                        for (f = 0; f < copy; f++) {
                            unsigned idx = ((unsigned)((rd + (LONG)f) & ATMOS_RING_MASK)) * ATMOS_BED_IN_CH;
                            float s = 0.0f;
                            if (t == 0)      s = g_bed_ring[idx + 0] + 0.35f * g_bed_ring[idx + 6]; /* FL + SL */
                            else if (t == 1) s = g_bed_ring[idx + 1] + 0.35f * g_bed_ring[idx + 7]; /* FR + SR */
                            else if (t == 2) s = g_bed_ring[idx + 4] + 0.50f * g_bed_ring[idx + 6]; /* BL + SL */
                            else             s = g_bed_ring[idx + 5] + 0.50f * g_bed_ring[idx + 7]; /* BR + SR */
                            /* 1st-order HPF (~260 Hz @ 48 kHz: alpha = 0.967) + 0.55 gain for up-firing Atmos height speakers */
                            float hp = 0.967f * (y1 + s - x1);
                            x1 = s; y1 = hp;
                            g_top_dly[t][wp] = hp;
                            dst[f] = g_top_dly[t][(wp - dly) & ATMOS_TOP_MASK] * 0.55f;
                            wp = (wp + 1) & ATMOS_TOP_MASK;
                        }
                        g_top_wp[t] = wp;
                        g_top_hpf_x1[t] = x1;
                        g_top_hpf_y1[t] = y1;
                    }
                    if (copy > 0 && g_bed_fadein[c]) {
                        UINT32 fi = copy < 64 ? copy : 64;
                        for (f = 0; f < fi; f++) dst[f] *= (float)f / (float)fi;
                        g_bed_fadein[c] = 0;
                    }
                    if (copy > 0) g_bed_last[c] = dst[copy - 1];
                    if (copy < frames) {
                        /* Click-free exponential decay to 0 instead of hard step */
                        float lv = g_bed_last[c];
                        for (f = copy; f < frames; f++) {
                            lv *= 0.94f;
                            dst[f] = lv;
                        }
                        g_bed_last[c] = lv;
                        g_bed_fadein[c] = 1;
                    }
                }
            }
            if (copy > 0) InterlockedExchange(&g_bed_rd, rd + (LONG)copy);
        }

        /* 2. Dynamic 3D Atmos objects (with vertical height!) */
        for (i = 0; i < (int)max_dyn; i++) {
            AtmosObjBuf *o = &g_objs[i];
            LONG rd = o->rd;
            LONG wr = o->wr;
            LONG avail = wr - rd;
            if (avail > (ATMOS_RING_FRAMES / 2)) {
                rd = wr - 1536;
                avail = wr - rd;
                o->need_fadein = 1;
            }
            if (dyn_obj[i] && avail > 0 && avail < (LONG)frames) g_stat_obj_under++;

            if (avail > 0) {
                dyn_idle[i] = 0;
                if (!dyn_obj[i] && avail_dyn > 0) {
                    if (SUCCEEDED(ISpatialAudioObjectRenderStream_ActivateSpatialAudioObject(stream, AudioObjectType_Dynamic, &dyn_obj[i]))) {
                        avail_dyn--;
                    }
                }
            } else if (dyn_obj[i]) {
                dyn_idle[i]++;
            }

            if (dyn_obj[i]) {
                BYTE *buf = NULL;
                UINT32 blen = 0;
                UINT32 copy = (avail > 0) ? ((UINT32)avail < frames ? (UINT32)avail : frames) : 0;

                if (o->pos_valid) {
                    float tx = o->sx, ty = o->sy, tz = o->sz;
                    if (!o->cur_init) {
                        o->cur_sx = tx; o->cur_sy = ty; o->cur_sz = tz;
                        o->cur_init = 1;
                    } else {
                        /* Smooth exponential slew (~30ms) so panning glides across speakers */
                        o->cur_sx += (tx - o->cur_sx) * 0.25f;
                        o->cur_sy += (ty - o->cur_sy) * 0.25f;
                        o->cur_sz += (tz - o->cur_sz) * 0.25f;
                    }
                    ISpatialAudioObject_SetPosition(dyn_obj[i], o->cur_sx, o->cur_sy, o->cur_sz);
                } else {
                    ISpatialAudioObject_SetPosition(dyn_obj[i], 0.0f, 0.0f, -2.5f);
                }
                ISpatialAudioObject_SetVolume(dyn_obj[i], 1.0f);

                if (SUCCEEDED(ISpatialAudioObject_GetBuffer(dyn_obj[i], &buf, &blen)) && buf) {
                    float *dst = (float *)buf;
                    UINT32 f;
                    for (f = 0; f < copy; f++) {
                        dst[f] = o->ring[(rd + (LONG)f) & ATMOS_RING_MASK];
                    }
                    if (copy > 0 && o->need_fadein) {
                        UINT32 fi = copy < 64 ? copy : 64;
                        for (f = 0; f < fi; f++) dst[f] *= (float)f / (float)fi;
                        o->need_fadein = 0;
                    }
                    if (copy > 0) o->last_s = dst[copy - 1];
                    if (copy < frames) {
                        float lv = o->last_s;
                        for (f = copy; f < frames; f++) {
                            lv *= 0.94f;
                            dst[f] = lv;
                        }
                        o->last_s = lv;
                        o->need_fadein = 1;
                    }
                }
                if (copy > 0) InterlockedExchange(&o->rd, rd + (LONG)copy);

                if (dyn_idle[i] > 40) {
                    ISpatialAudioObject_SetEndOfStream(dyn_obj[i], 0);
                    ISpatialAudioObject_Release(dyn_obj[i]);
                    dyn_obj[i] = NULL;
                    dyn_idle[i] = 0;
                    o->cur_init = 0;
                    o->pos_valid = 0;
                    o->primed = 0;
                }
            }
        }

        ISpatialAudioObjectRenderStream_EndUpdatingAudioObjects(stream);
        {
            DWORD now = GetTickCount();
            if (now - g_stat_last_ms >= 5000) {
                g_stat_last_ms = now;
                if (g_stat_bed_under || g_stat_bed_over || g_stat_obj_under) {
                    alog("[SpatialAtmos] stats (5s): bed_under=%ld bed_over=%ld obj_under=%ld",
                         (long)g_stat_bed_under, (long)g_stat_bed_over, (long)g_stat_obj_under);
                    g_stat_bed_under = g_stat_bed_over = g_stat_obj_under = 0;
                }
            }
        }
    }

    ISpatialAudioObjectRenderStream_Stop(stream);

fail:
    g_active = 0;
    for (c = 0; c < ATMOS_BED_CH; c++) if (bed_obj[c]) ISpatialAudioObject_Release(bed_obj[c]);
    for (i = 0; i < ATMOS_MAX_DYN; i++) if (dyn_obj[i]) ISpatialAudioObject_Release(dyn_obj[i]);
    if (stream) ISpatialAudioObjectRenderStream_Release(stream);
    if (sac) ISpatialAudioClient_Release(sac);
    if (dev) IMMDevice_Release(dev);
    if (enm) IMMDeviceEnumerator_Release(enm);
    if (ev) CloseHandle(ev);
    SetEvent(g_init_ev);
    CoUninitialize();
    return 0;
}

int atmos_start(int sample_rate, atmos_log_fn log_fn)
{
    if (g_thread) return g_active;
    g_sr = sample_rate > 8000 ? sample_rate : 48000;
    g_log = log_fn;
    g_stop = 0;
    g_active = 0;
    g_max_dyn = 0;
    g_bed_wr = g_bed_rd = 0;
    memset(g_objs, 0, sizeof g_objs);
    g_init_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_thread = CreateThread(NULL, 0, atmos_thread, NULL, 0, NULL);
    if (g_thread) {
        SetThreadPriority(g_thread, THREAD_PRIORITY_TIME_CRITICAL);
        WaitForSingleObject(g_init_ev, 1500);
    }
    return g_active;
}

void atmos_stop(void)
{
    if (!g_thread) return;
    g_stop = 1;
    WaitForSingleObject(g_thread, 1000);
    CloseHandle(g_thread);
    g_thread = NULL;
    if (g_init_ev) { CloseHandle(g_init_ev); g_init_ev = NULL; }
    g_active = 0;
}

int atmos_is_active(void) { return g_active; }
int atmos_max_dyn(void) { return g_max_dyn; }
