/*
 * Windows Spatial Audio (ISpatialAudioClient / Dolby Atmos Home Theater & Headphones)
 * 3D Dynamic Object + 7.1.4 Static Bed Bridge for BioShock 1 & 2 Remastered.
 *
 * Key architecture & standards guarantees:
 * - MMCSS "Pro Audio" scheduling + SSE FTZ/DAZ denormal protection
 * - Automatic stream recovery on AUDCLNT_E_DEVICE_INVALIDATED / SPTLAUDCLNT_E_RESOURCES_INVALIDATED
 *   with immediate native FMOD unmuting during teardown/reconnect
 * - ISpatialAudioObject::IsActive checks + clean SetEndOfStream teardown
 * - Thread-safe pending_reset (zero cross-thread races between FMOD/game thread & Atmos thread)
 * - 30 ms dynamic & overflow priming (above FMOD's 21.3 ms 1024-sample quantum) + 64-sample fade-in
 * - 2nd-order Butterworth 350 Hz HPF overhead ambience (Home Theater only; auto-0 on Headphones)
 * - Linked 8-ch ear bed limiter + linked 4-ch overhead limiter + C1-continuous soft_clip
 * - Unit-sphere Home Theater object positioning + below-floor elevation clamp (el >= -0.25)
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
#if defined(__SSE__) || defined(_M_IX86_FP) || defined(_M_X64)
#include <xmmintrin.h>
#endif
#include "spatial_atmos.h"

static const GUID kCLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID kIID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID kIID_ISpatialAudioClient  = { 0xBBF8E066, 0xAAAA, 0x49BE, { 0x9A, 0x4D, 0xFD, 0x2A, 0x85, 0x8E, 0xA2, 0x7F } };
static const GUID kIID_ISpatialAudioObjectRenderStream = { 0xBAB5F473, 0xB423, 0x477B, { 0x85, 0xF5, 0xB5, 0xA3, 0x32, 0xA0, 0x41, 0x53 } };

#define ATMOS_RING_FRAMES 8192
#define ATMOS_RING_MASK   (ATMOS_RING_FRAMES - 1)
#define BED_CAPACITY      32768
#define BED_MASK          (BED_CAPACITY - 1)
#define ATMOS_BED_IN_CH   8
#define ATMOS_BED_CH      12
#define ATMOS_MAX_RENDER  2048
#define SPTL_E_RESOURCES_INVALIDATED ((HRESULT)0x88890105L)

/* C1-continuous soft-knee limiter (exact value & unit slope at +/-knee, zero step-cliff pop). */
static inline float atmos_soft_clip(float x, float knee, float ceil_v)
{
    float span = ceil_v - knee;
    if (!isfinite(x)) return 0.0f;
    if (span <= 1e-5f) return x > ceil_v ? ceil_v : (x < -ceil_v ? -ceil_v : x);
    if (x > knee)  return knee + span * tanhf((x - knee) / span);
    if (x < -knee) return -knee + span * tanhf((x + knee) / span);
    return x;
}

static inline int atmos_is_invalidation(HRESULT hr)
{
    return hr == AUDCLNT_E_DEVICE_INVALIDATED ||
           hr == AUDCLNT_E_RESOURCES_INVALIDATED ||
           hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
           hr == SPTL_E_RESOURCES_INVALIDATED;
}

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
    float azimuth, elevation, radius;
    float speaker_gain[ATMOS_BED_CH];
    unsigned silent_frames;
    float dry_gain;
    int cur_init;
    int pan_init;
    int primed;
    LONG waiting_wr;
    int wait_ticks;
    int had_partial;
    volatile LONG generation, rendered_generation, rendered_ms;
    volatile LONG pending_reset;
    float last_s;
    int need_fadein;
} AtmosObjBuf;

typedef struct {
    float ring[BED_CAPACITY * ATMOS_BED_IN_CH];
    volatile LONG wr;
    volatile LONG rd;
    int primed;
    LONG under, over, played;
    float peak, center, fill;
} AtmosBedBuf;

static AtmosBedBuf g_beds[ATMOS_MAX_BEDS];
static float g_bed_last[ATMOS_BED_CH];
static int g_bed_fadein[ATMOS_BED_CH];
static float g_bed_lim_env;
static float g_top_lim_env;
static LONG g_stat_obj_mid_under;
static LONG g_stat_obj_tail;
static DWORD g_stat_last_ms;
/* 2nd-order Butterworth 350 Hz HPF state (double precision, Transposed Direct Form II). */
static double g_top_hpf_z1[4], g_top_hpf_z2[4];
static volatile float g_height_gain = 0.65f;
static volatile float g_dyn_gain_lin = 1.0f;
static volatile float g_bed_gain_lin = 1.0f;
static volatile float g_turn_smooth_ms = 0.0f; /* 0 = auto (25ms HP / 65ms HT) */
static AtmosObjBuf g_objs[ATMOS_MAX_VOICES];

static float g_center_fill;
void atmos_set_center_fill(float gain)
{
    g_center_fill = fminf(0.6f, fmaxf(0.0f, gain));
}

void atmos_set_height_gain(float gain)
{
    if (!isfinite(gain)) return;
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 2.0f) gain = 2.0f;
    g_height_gain = gain;
}

void atmos_set_dyn_gain_db(float db)
{
    if (!isfinite(db)) return;
    if (db < -12.0f) db = -12.0f;
    if (db > 12.0f) db = 12.0f;
    g_dyn_gain_lin = powf(10.0f, db / 20.0f);
}

void atmos_set_bed_gain_db(float db)
{
    if (!isfinite(db)) return;
    if (db < -12.0f) db = -12.0f;
    if (db > 12.0f) db = 12.0f;
    g_bed_gain_lin = powf(10.0f, db / 20.0f);
}

void atmos_set_turn_smooth_ms(float ms)
{
    if (!isfinite(ms) || ms <= 0.0f) { g_turn_smooth_ms = 0.0f; return; }
    if (ms < 10.0f) ms = 10.0f;
    if (ms > 150.0f) ms = 150.0f;
    g_turn_smooth_ms = ms;
}

static volatile int g_active;
static volatile int g_stop;
static volatile int g_max_dyn;
static volatile int g_output_mode = ATMOS_MODE_AUTO;
static volatile int g_is_headphones = 0;
static int g_sr = 48000;

void atmos_set_output_mode(int mode)
{
    if (mode != ATMOS_MODE_HOME_THEATER && mode != ATMOS_MODE_HEADPHONES)
        mode = ATMOS_MODE_AUTO;
    g_output_mode = mode;
}

int atmos_is_headphones(void) { return g_is_headphones; }
static atmos_log_fn g_log;
static HANDLE g_thread;
static HANDLE g_init_ev;

static void alog(const char *fmt, ...)
{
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
    AtmosBedBuf *b;
    if (!g_active || !interleaved || frames == 0 || nch <= 0) return;

    b = &g_beds[0];
    wr = b->wr;
    for (f = 0; f < frames; f++) {
        unsigned idx = (unsigned)(wr & BED_MASK) * ATMOS_BED_IN_CH;
        const float *src = interleaved + (size_t)f * (size_t)nch;
        int c;
        for (c = 0; c < ATMOS_BED_IN_CH; c++) {
            float v = (c < nch) ? src[c] : 0.0f;
            b->ring[idx + c] = isfinite(v) ? v : 0.0f;
        }
        wr++;
    }
    InterlockedExchange(&b->wr, wr);
}

int atmos_obj_pending(int slot)
{
    return slot >= 0 && slot < ATMOS_MAX_VOICES && g_objs[slot].wr != g_objs[slot].rd;
}

void atmos_reset_obj(int slot)
{
    AtmosObjBuf *o;
    if (slot < 0 || slot >= ATMOS_MAX_VOICES) return;
    o = &g_objs[slot];
    InterlockedIncrement(&o->generation);
    InterlockedExchange(&o->rendered_ms, 0);
    o->pos_valid = 0;
    o->silent_frames = 0;
    o->dry_gain = -1.0f;
    InterlockedExchange(&o->rd, o->wr);
    /* Defer render-thread state reset atomically so we never race atmos_thread. */
    InterlockedExchange(&o->pending_reset, 1);
}

/* FMOD supplies dual-mono speaker feeds for the isolated mono sources.
   Keep the original path audible until an output block has been accepted. */
void atmos_mix_source(int slot, const float *in, float *out, unsigned len,
                      int inch, int outch, float x, float y, float z, int valid,
                      float gain, float *current, float *send)
{
    AtmosObjBuf *o = &g_objs[slot];
    float radius, horizontal, elevation, lift = 0.0f;
    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) { x = 0.0f; y = 0.0f; z = -1.0f; valid = 0; }
    if (!isfinite(gain) || gain < 0.0f) gain = 0.0f;
    radius = sqrtf(x * x + y * y + z * z);
    horizontal = sqrtf(x * x + z * z);
    elevation = radius > 0.001f ? y / radius : 0.0f;
    if (!g_is_headphones) {
        /* Home Theater: clamp below-floor negative elevation (prevents south-pole rear flips)
           and apply smooth elevation lift above ~6 deg so flat floors stay ear-level while
           balconies, turrets, and cameras lift cleanly into up-firing ceiling drivers. */
        if (elevation < -0.25f && horizontal > 0.001f) {
            float dn = -0.25f;
            float scale = radius * sqrtf(fmaxf(0.0f, 1.0f - dn * dn)) / horizontal;
            x *= scale; z *= scale; y = radius * dn;
            elevation = dn;
        } else if (elevation > 0.10f && horizontal > 0.001f) {
            float t = fminf(1.0f, (elevation - 0.10f) / 0.58f);
            float s = t * t * (3.0f - 2.0f * t);
            float up = elevation + (0.96f - elevation) * (0.55f * s);
            float scale = radius * sqrtf(fmaxf(0.0f, 1.0f - up * up)) / horizontal;
            x *= scale; z *= scale; y = radius * up;
            elevation = up;
        }
        lift = fminf(1.0f, fmaxf(0.0f, (elevation - 0.25f) / 0.50f));
        lift = lift * lift * (3.0f - 2.0f * lift);
    }
    if (!valid || radius < 0.001f) { x = 0.0f; y = 0.0f; z = -1.0f; }
    float target = gain * (1.0f + 0.15f * lift);
    DWORD stamp = (DWORD)o->rendered_ms;
    int live = stamp && GetTickCount() - stamp <= 55 && o->rendered_generation == o->generation;
    float direct = live ? 0.08f : 0.70f;
    float cg = isfinite(*current) ? *current : 0.0f;
    float sg = isfinite(*send) ? *send : 0.70f;
    int audible = 0;
    float send_gain = o->dry_gain < 0.0f ? gain : o->dry_gain;
    LONG wr = o->wr;
    /* Avoid overwriting a pending burst while a stream is stalled. */
    int room = len <= ATMOS_RING_FRAMES && (unsigned)(wr - o->rd) <= ATMOS_RING_FRAMES - len;
    if (!room) direct = 0.70f;
    for (unsigned n = 0; n < len; n++) {
        float raw = in[(size_t)n * (size_t)inch];
        float sample = isfinite(raw) ? raw : 0.0f;
        cg += (target - cg) * (target > cg ? 0.03f : 0.006f);
        sg += (direct - sg) * (direct > sg ? 0.015f : 0.003f);
        float v = atmos_soft_clip(sample * cg, 0.84f, 0.96f);
        if (fabsf(v) > 1e-7f) audible = 1;
        if (room) o->ring[((unsigned)wr + n) & ATMOS_RING_MASK] = v;
        float *p = out + (size_t)n * (size_t)outch;
        /* The dry path must follow the same envelope as the object when
           an FMOD event category changes level between callbacks. */
        send_gain += (gain - send_gain) * 0.008f;
        p[0] = p[1] = sample * send_gain * sg;
        for (int c = 2; c < outch; c++) p[c] = 0.0f;
    }
    /* Preserve short silent gaps in loops rather than joining unrelated
       waveforms. Stop feeding idle groups after the tail drains. */
    int keep_gap = o->pos_valid && o->silent_frames < 2048;
    if (audible) o->silent_frames = 0;
    else if (o->silent_frames < 2048) o->silent_frames += len;
    if (room && (audible || keep_gap)) {
        o->sx = x; o->sy = y; o->sz = z; o->pos_valid = 1;
        InterlockedExchange(&o->wr, wr + (LONG)len);
    }
    o->dry_gain = send_gain;
    *current = cg;
    *send = sg;
}

typedef HANDLE (WINAPI *AvSetMmFn)(LPCWSTR, LPDWORD);
typedef BOOL   (WINAPI *AvRevMmFn)(HANDLE);

static void reset_render_state(void)
{
    int i;
    memset(g_bed_last, 0, sizeof g_bed_last);
    for (i = 0; i < ATMOS_BED_CH; i++) g_bed_fadein[i] = 1;
    g_bed_lim_env = 0.0f;
    g_top_lim_env = 0.0f;
    memset(g_top_hpf_z1, 0, sizeof g_top_hpf_z1);
    memset(g_top_hpf_z2, 0, sizeof g_top_hpf_z2);
    for (i = 0; i < ATMOS_MAX_BEDS; i++) {
        InterlockedExchange(&g_beds[i].rd, g_beds[i].wr);
        g_beds[i].primed = 0;
        g_beds[i].fill = 0.0f;
    }
    for (i = 0; i < ATMOS_MAX_VOICES; i++) {
        InterlockedExchange(&g_objs[i].rendered_ms, 0);
        InterlockedExchange(&g_objs[i].rd, g_objs[i].wr);
        InterlockedExchange(&g_objs[i].pending_reset, 1);
    }
}

static DWORD WINAPI atmos_thread(LPVOID unused)
{
    HRESULT com_hr;
    HMODULE avrt = NULL;
    HANDLE mmcss = NULL;
    AvRevMmFn pAvRev = NULL;
    int ever_active = 0;
    int reconnect_count = 0;
    double hpf_b0, hpf_b1, hpf_b2, hpf_a1, hpf_a2;

    (void)unused;

#if defined(__SSE__) || defined(_M_IX86_FP) || defined(_M_X64)
    /* Eliminate x86/x64 denormal stalls in IIR filters on the real-time audio thread. */
    _mm_setcsr(_mm_getcsr() | 0x8040u);
#endif

    avrt = LoadLibraryW(L"avrt.dll");
    if (avrt) {
        AvSetMmFn pAvSet = (AvSetMmFn)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW");
        pAvRev = (AvRevMmFn)GetProcAddress(avrt, "AvRevertMmThreadCharacteristics");
        if (pAvSet) {
            DWORD task_idx = 0;
            mmcss = pAvSet(L"Pro Audio", &task_idx);
        }
    }

    /* Exact 2nd-order Butterworth 350 Hz HPF coefficients for the active mix sample rate. */
    {
        double sr = (double)(g_sr > 8000 ? g_sr : 48000);
        double k = tan(3.14159265358979323846 * 350.0 / sr);
        double k2 = k * k;
        double sq2k = 1.4142135623730950488 * k;
        double norm = 1.0 / (1.0 + sq2k + k2);
        hpf_b0 = norm;
        hpf_b1 = -2.0 * norm;
        hpf_b2 = norm;
        hpf_a1 = 2.0 * (k2 - 1.0) * norm;
        hpf_a2 = (1.0 - sq2k + k2) * norm;
    }

    com_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
        alog("[SpatialAtmos] CoInitializeEx failed: 0x%08lx", (unsigned long)com_hr);
        SetEvent(g_init_ev);
        if (mmcss && pAvRev) pAvRev(mmcss);
        if (avrt) FreeLibrary(avrt);
        return 0;
    }

    while (!g_stop) {
        HRESULT hr;
        IMMDeviceEnumerator *enm = NULL;
        IMMDevice *dev = NULL;
        ISpatialAudioClient *sac = NULL;
        ISpatialAudioObjectRenderStream *stream = NULL;
        ISpatialAudioObject *bed_obj[ATMOS_BED_CH];
        ISpatialAudioObject *dyn_obj[ATMOS_MAX_DYN];
        int dyn_idle[ATMOS_MAX_DYN];
        unsigned peak_extra = 0, extra_frames = 0;
        unsigned center_fallback = 0;
        float center_peak = 0.0f;
        HANDLE ev = NULL;
        UINT32 max_dyn = 0;
        AudioObjectType static_mask = AudioObjectType_None;
        AudioObjectType want_mask = AudioObjectType_None;
        WAVEFORMATEX wfx;
        SpatialAudioObjectRenderStreamActivationParams params;
        PROPVARIANT pv;
        int c, i;
        int first_tick_logged = 0;
        int consecutive_err = 0;
        int need_reconnect = 0;

        memset(bed_obj, 0, sizeof bed_obj);
        memset(dyn_obj, 0, sizeof dyn_obj);
        memset(dyn_idle, 0, sizeof dyn_idle);

        hr = CoCreateInstance(&kCLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                              &kIID_IMMDeviceEnumerator, (void **)&enm);
        if (FAILED(hr) || !enm) {
            if (!ever_active) alog("[SpatialAtmos] IMMDeviceEnumerator failed: 0x%08lx", (unsigned long)hr);
            goto session_end;
        }

        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(enm, eRender, eMultimedia, &dev);
        if (FAILED(hr) || !dev) {
            hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(enm, eRender, eConsole, &dev);
        }
        if (FAILED(hr) || !dev) {
            if (!ever_active) alog("[SpatialAtmos] GetDefaultAudioEndpoint failed: 0x%08lx", (unsigned long)hr);
            goto session_end;
        }

        hr = IMMDevice_Activate(dev, &kIID_ISpatialAudioClient, CLSCTX_INPROC_SERVER, NULL, (void **)&sac);
        if (FAILED(hr) || !sac) {
            if (!ever_active) alog("[SpatialAtmos] Activate(ISpatialAudioClient) failed: 0x%08lx", (unsigned long)hr);
            goto session_end;
        }

        hr = ISpatialAudioClient_GetMaxDynamicObjectCount(sac, &max_dyn);
        if (FAILED(hr) || max_dyn == 0) {
            if (!ever_active) {
                alog("[SpatialAtmos] Spatial Sound / Dolby Atmos not active on default device (maxDyn=%u, hr=0x%08lx); falling back to normal FMOD output",
                     (unsigned)max_dyn, (unsigned long)hr);
            }
            goto session_end;
        }
        if (max_dyn > ATMOS_MAX_DYN) max_dyn = ATMOS_MAX_DYN;

        ISpatialAudioClient_GetNativeStaticObjectTypeMask(sac, &static_mask);
        {
            int detected_hp = (max_dyn >= 64) || (((unsigned)static_mask & 0x3C000u) != 0);
            g_is_headphones = (g_output_mode == ATMOS_MODE_HEADPHONES) ||
                              (g_output_mode == ATMOS_MODE_AUTO && detected_hp);
        }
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
        if (hr != S_OK) {
            if (!ever_active) {
                alog("[SpatialAtmos] 32-bit float %lu Hz mono not supported (hr=0x%08lx); falling back",
                     (unsigned long)wfx.nSamplesPerSec, (unsigned long)hr);
            }
            goto session_end;
        }

        ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!ev) goto session_end;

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
            if (!ever_active) alog("[SpatialAtmos] ActivateSpatialAudioStream failed: 0x%08lx", (unsigned long)hr);
            goto session_end;
        }

        hr = ISpatialAudioObjectRenderStream_Start(stream);
        if (FAILED(hr)) {
            if (!ever_active) alog("[SpatialAtmos] Stream Start failed: 0x%08lx", (unsigned long)hr);
            goto session_end;
        }

        reset_render_state();
        g_max_dyn = (int)max_dyn;
        g_active = 1;
        ever_active = 1;
        alog("[ok] [SpatialAtmos] %s! mode=%s (cfg=%d) staticMask=0x%x, maxDynObjects=%u, rate=%lu Hz, mmcss=%d",
             reconnect_count ? "Recovered" : "Active",
             g_is_headphones ? "Headphones (Dolby Atmos for Headphones)" : "HomeTheater",
             g_output_mode, (unsigned)want_mask, (unsigned)max_dyn,
             (unsigned long)wfx.nSamplesPerSec, mmcss ? 1 : 0);
        SetEvent(g_init_ev);

        while (!g_stop) {
            DWORD w = WaitForSingleObject(ev, 50);
            UINT32 avail_dyn = 0, frames = 0;
            if (w != WAIT_OBJECT_0) continue;

            hr = ISpatialAudioObjectRenderStream_BeginUpdatingAudioObjects(stream, &avail_dyn, &frames);
            if (FAILED(hr)) {
                for (i = 0; i < ATMOS_MAX_VOICES; i++) InterlockedExchange(&g_objs[i].rendered_ms, 0);
                if (atmos_is_invalidation(hr) || ++consecutive_err >= 10) {
                    alog("[SpatialAtmos] Stream invalidated (hr=0x%08lx); unmuting FMOD & reconnecting...", (unsigned long)hr);
                    need_reconnect = 1;
                    break;
                }
                continue;
            }
            consecutive_err = 0;
            if (!first_tick_logged) {
                first_tick_logged = 1;
                alog("[SpatialAtmos] first tick: avail_dyn=%u frames=%u", (unsigned)avail_dyn, (unsigned)frames);
            }
            if (frames == 0 || frames > ATMOS_MAX_RENDER) {
                ISpatialAudioObjectRenderStream_EndUpdatingAudioObjects(stream);
                continue;
            }

            LONG generation[ATMOS_MAX_VOICES] = {0};
            unsigned char accepted[ATMOS_MAX_VOICES] = {0};
            float bed_gain = g_bed_gain_lin;
            float dyn_gain = g_dyn_gain_lin;

            /* 1. Static 7.1.4 bed (sums FMOD master + overflow voices with linked limiting) */
            {
                LONG rd[ATMOS_MAX_BEDS];
                UINT32 copy[ATMOS_MAX_BEDS];
                float fill_start[ATMOS_MAX_BEDS];
                UINT32 maxc = 0;
                int bi;
                for (bi = 0; bi < ATMOS_MAX_BEDS; bi++) {
                    LONG wr = g_beds[bi].wr;
                    LONG avail;
                    rd[bi] = g_beds[bi].rd;
                    avail = wr - rd[bi];
                    int starting = !g_beds[bi].primed;
                    if (starting) {
                        if (avail >= 1920) {
                            g_beds[bi].primed = 1;
                            for (c = 0; c < ATMOS_BED_CH; c++) g_bed_fadein[c] = 1;
                        } else {
                            avail = 0;
                        }
                    }
                    if (avail > (starting ? 4096 : 6144)) {
                        rd[bi] = wr - 2400;
                        avail = 2400;
                        g_beds[bi].over++;
                        for (c = 0; c < ATMOS_BED_CH; c++) g_bed_fadein[c] = 1;
                    }
                    if (g_beds[bi].primed && avail < (LONG)frames) g_beds[bi].under++;
                    if (avail == 0) g_beds[bi].primed = 0;
                    copy[bi] = (avail > 0) ? ((UINT32)avail < frames ? (UINT32)avail : frames) : 0;
                    AtmosBedBuf *bed = &g_beds[bi];
                    fill_start[bi] = bed->fill;
                    float eff_center_fill = g_is_headphones ? 0.0f : g_center_fill;
                    if (eff_center_fill > 0.0f && copy[bi]) {
                        float mid = 0.0f, side = 0.0f, fc = 0.0f;
                        for (UINT32 f = 0; f < copy[bi]; f++) {
                            const float *p = &bed->ring[((rd[bi] + (LONG)f) & BED_MASK) * 8];
                            mid += (p[0] + p[1]) * (p[0] + p[1]);
                            side += (p[0] - p[1]) * (p[0] - p[1]);
                            fc += p[2] * p[2];
                        }
                        float target = fc < 1e-8f ? eff_center_fill * fmaxf(0.0f, (mid - side) / (mid + side + 1e-9f)) : 0.0f;
                        bed->fill += (target - bed->fill) * (target > bed->fill ? 0.12f : 0.35f);
                    } else {
                        bed->fill = 0.0f;
                    }
                    bed->played += copy[bi];
                    if (copy[bi] > maxc) maxc = copy[bi];
                }

                /* Excess mono voices share the existing static 7.1.4 bed with the same 30 ms
                   priming, 64-sample fade-in, exponential fade-out, and smooth pan ramping. */
                static float extra[ATMOS_BED_CH][ATMOS_MAX_RENDER];
                static float vbuf[ATMOS_MAX_RENDER];

                UINT32 extra_len = 0, voices = 0;
                for (int j = (int)max_dyn; j < ATMOS_MAX_VOICES; j++) {
                    AtmosObjBuf *o = &g_objs[j];
                    if (InterlockedExchange(&o->pending_reset, 0)) {
                        o->cur_init = 0;
                        o->pan_init = 0;
                        o->primed = 0;
                        o->waiting_wr = o->wr;
                        o->wait_ticks = 0;
                        o->need_fadein = 1;
                        o->had_partial = 0;
                        o->last_s = 0.0f;
                        memset(o->speaker_gain, 0, sizeof o->speaker_gain);
                    }
                    generation[j] = o->generation;
                    LONG rd_j = o->rd, wr_j = o->wr;
                    LONG initial_rd = rd_j;
                    LONG avail = wr_j - rd_j;
                    if (!o->primed) {
                        if (avail >= 1440) {
                            o->primed = 1;
                            o->need_fadein = 1;
                            o->wait_ticks = 0;
                        } else if (avail > 0 && wr_j == o->waiting_wr) {
                            if (++o->wait_ticks >= 3) {
                                o->primed = 1;
                                o->need_fadein = 1;
                                o->wait_ticks = 0;
                            } else {
                                avail = 0;
                            }
                        } else {
                            o->waiting_wr = wr_j;
                            o->wait_ticks = 0;
                            avail = 0;
                        }
                    }
                    if (avail > (ATMOS_RING_FRAMES / 2)) {
                        rd_j = wr_j - 1920;
                        avail = wr_j - rd_j;
                        o->need_fadein = 1;
                    }
                    UINT32 count = (avail > 0) ? ((UINT32)avail < frames ? (UINT32)avail : frames) : 0;
                    if (count == 0 && fabsf(o->last_s) < 1e-5f) {
                        o->last_s = 0.0f;
                        o->primed = 0;
                        o->pan_init = 0;
                        o->need_fadein = 1;
                        continue;
                    }
                    UINT32 f;
                    for (f = 0; f < count; f++) {
                        vbuf[f] = o->ring[(rd_j + (LONG)f) & ATMOS_RING_MASK];
                    }
                    if (count > 0 && o->need_fadein) {
                        UINT32 fi = count < 64 ? count : 64;
                        for (f = 0; f < fi; f++) vbuf[f] *= (float)(f + 1) / (float)fi;
                        o->need_fadein = 0;
                    }
                    if (count > 0) o->last_s = vbuf[count - 1];
                    if (count < frames) {
                        float lv = o->last_s;
                        for (f = count; f < frames; f++) {
                            lv *= 0.94f;
                            vbuf[f] = lv;
                        }
                        o->last_s = lv;
                        o->need_fadein = 1;
                        if (count == 0 && fabsf(lv) < 1e-5f) {
                            o->last_s = 0.0f;
                            o->primed = 0;
                            o->pan_init = 0;
                        }
                    }
                    float x = o->sx, y = o->sy, z = o->sz;
                    float gains[ATMOS_BED_CH] = {
                        -0.5f * x - 0.866f * z, 0.5f * x - 0.866f * z, 0.0f, 0.0f,
                        0.707f * (-x + z), 0.707f * (x + z), -x, x,
                        0.5f * (-x - z) + 0.707f * y, 0.5f * (x - z) + 0.707f * y,
                        0.5f * (-x + z) + 0.707f * y, 0.5f * (x + z) + 0.707f * y
                    };
                    if (j >= ATMOS_POSITIONAL_VOICES && z < -0.001f) {
                        float blend = fminf(1.0f, fmaxf(0.0f, (0.60f - (fabsf(x) + fabsf(y)) / -z) * 2.5f));
                        for (c = 0; c < ATMOS_BED_CH; c++) gains[c] *= 1.0f - blend;
                        gains[2] = -z * blend;
                    }
                    float power = 0.0f;
                    for (c = 0; c < ATMOS_BED_CH; c++) {
                        float a = fmaxf(gains[c], 0.0f);
                        if (c >= 8) a *= fminf(1.0f, fmaxf(0.0f, y * 2.0f));
                        if (!(want_mask & BED_TYPES[c]) && c != 2) a = 0.0f;
                        gains[c] = a * a * a;
                        power += gains[c] * gains[c];
                    }
                    float scale = 1.0f / sqrtf(power + 1e-10f);
                    float inv_frames = 1.0f / (float)frames;
                    for (c = 0; c < ATMOS_BED_CH; c++) {
                        if (frames > extra_len) memset(extra[c] + extra_len, 0, (frames - extra_len) * sizeof(float));
                        float tgt_g = gains[c] * scale;
                        float cur_g = o->pan_init ? o->speaker_gain[c] : tgt_g;
                        if (cur_g < 1e-5f && tgt_g < 1e-5f) {
                            o->speaker_gain[c] = 0.0f;
                            continue;
                        }
                        float dg = (tgt_g - cur_g) * inv_frames;
                        float g = cur_g;
                        for (f = 0; f < frames; f++) {
                            g += dg;
                            extra[c][f] += g * vbuf[f];
                        }
                        o->speaker_gain[c] = tgt_g;
                    }
                    o->pan_init = 1;
                    if (frames > extra_len) extra_len = frames;
                    if (count > 0 && generation[j] == o->generation) {
                        InterlockedCompareExchange(&o->rd, rd_j + (LONG)count, initial_rd);
                        accepted[j] = 1;
                    }
                    voices++;
                    extra_frames += count;
                }
                if (voices > peak_extra) peak_extra = voices;
                if (extra_len > maxc) maxc = extra_len;

                static float bed_ear[ATMOS_BED_IN_CH][ATMOS_MAX_RENDER];
                static float bed_top[4][ATMOS_MAX_RENDER];
                float *bed_dst[ATMOS_BED_CH] = {0};
                int center_ready = 0;

                for (int pass = 0; pass < ATMOS_BED_CH; pass++) {
                    c = pass == 0 ? 2 : (pass < 3 ? pass - 1 : pass);
                    BYTE *buf = NULL;
                    UINT32 blen = 0;
                    if (!(want_mask & BED_TYPES[c])) continue;
                    if (bed_obj[c]) {
                        BOOL is_act = FALSE;
                        if (FAILED(ISpatialAudioObject_IsActive(bed_obj[c], &is_act)) || !is_act) {
                            ISpatialAudioObject_Release(bed_obj[c]);
                            bed_obj[c] = NULL;
                        }
                    }
                    if (!bed_obj[c]) {
                        if (FAILED(ISpatialAudioObjectRenderStream_ActivateSpatialAudioObject(stream, BED_TYPES[c], &bed_obj[c])))
                            continue;
                    }
                    if (FAILED(ISpatialAudioObject_GetBuffer(bed_obj[c], &buf, &blen)) ||
                        !buf || blen < frames * sizeof(float)) {
                        ISpatialAudioObject_Release(bed_obj[c]);
                        bed_obj[c] = NULL;
                        continue;
                    }
                    if (c == 2) center_ready = 1;
                    bed_dst[c] = (float *)buf;
                }

                /* Ear-level 8-ch sum + linked peak-envelope limiter + C1 soft clip */
                for (c = 0; c < ATMOS_BED_IN_CH; c++) {
                    if (!bed_dst[c]) continue;
                    for (UINT32 f = 0; f < maxc; f++) {
                        float v = 0.0f;
                        for (bi = 0; bi < ATMOS_MAX_BEDS; bi++) {
                            if (f < copy[bi]) {
                                AtmosBedBuf *b = &g_beds[bi];
                                float sample = b->ring[((rd[bi] + (LONG)f) & BED_MASK) * ATMOS_BED_IN_CH + c];
                                v += sample;
                                if (!center_ready && c < 2)
                                    v += 0.70710678f * b->ring[((rd[bi] + (LONG)f) & BED_MASK) * 8 + 2];
                                if (c == 2 && (b->fill || fill_start[bi])) {
                                    const float *p = &b->ring[((rd[bi] + (LONG)f) & BED_MASK) * 8];
                                    float gain = fill_start[bi] + (b->fill - fill_start[bi]) * (float)(f + 1) / (float)copy[bi];
                                    v += (p[0] + p[1]) * 0.5f * gain;
                                }
                                float level = fabsf(sample);
                                if (level > b->peak) b->peak = level;
                                if (c == 2 && level > b->center) b->center = level;
                            }
                        }
                        v *= 0.92f * bed_gain;
                        if (f < extra_len) {
                            v += extra[c][f] * dyn_gain;
                            if (!center_ready && c < 2) v += 0.70710678f * extra[2][f] * dyn_gain;
                        }
                        bed_ear[c][f] = v;
                    }
                }
                for (UINT32 f = 0; f < maxc; f++) {
                    float pk = 0.0f;
                    for (c = 0; c < ATMOS_BED_IN_CH; c++) {
                        if (!bed_dst[c]) continue;
                        float av = fabsf(bed_ear[c][f]);
                        if (av > pk) pk = av;
                    }
                    g_bed_lim_env += (pk - g_bed_lim_env) * (pk > g_bed_lim_env ? 0.06f : 0.0003f);
                    float lg = (g_bed_lim_env > 0.86f) ? (0.86f / g_bed_lim_env) : 1.0f;
                    for (c = 0; c < ATMOS_BED_IN_CH; c++) {
                        if (bed_dst[c]) bed_dst[c][f] = atmos_soft_clip(bed_ear[c][f] * lg, 0.88f, 0.98f);
                    }
                }

                /* Overhead 4-ch 2nd-order Butterworth 350 Hz HPF ambience + linked 4-ch limiter */
                for (int t = 0; t < 4; t++) {
                    c = ATMOS_BED_IN_CH + t;
                    if (!bed_dst[c]) continue;
                    double z1 = g_top_hpf_z1[t], z2 = g_top_hpf_z2[t];
                    float eff_height = g_is_headphones ? 0.0f : g_height_gain;
                    for (UINT32 f = 0; f < maxc; f++) {
                        double s = 0.0;
                        for (bi = 0; bi < ATMOS_MAX_BEDS; bi++) {
                            if (f < copy[bi]) {
                                unsigned idx = ((unsigned)((rd[bi] + (LONG)f) & BED_MASK)) * ATMOS_BED_IN_CH;
                                if (t == 0)      s += (double)g_beds[bi].ring[idx + 0] * 0.12 + (double)g_beds[bi].ring[idx + 6] * 0.88;
                                else if (t == 1) s += (double)g_beds[bi].ring[idx + 1] * 0.12 + (double)g_beds[bi].ring[idx + 7] * 0.88;
                                else if (t == 2) s += (double)g_beds[bi].ring[idx + 4] * 0.12 + (double)g_beds[bi].ring[idx + 6] * 0.88;
                                else             s += (double)g_beds[bi].ring[idx + 5] * 0.12 + (double)g_beds[bi].ring[idx + 7] * 0.88;
                            }
                        }
                        double hp = hpf_b0 * s + z1;
                        z1 = hpf_b1 * s - hpf_a1 * hp + z2;
                        z2 = hpf_b2 * s - hpf_a2 * hp;
                        if (fabs(z1) < 1e-24) z1 = 0.0;
                        if (fabs(z2) < 1e-24) z2 = 0.0;
                        float tv = (float)hp * eff_height * 0.22f * bed_gain;
                        if (f < extra_len) tv += extra[c][f] * dyn_gain;
                        bed_top[t][f] = tv;
                    }
                    g_top_hpf_z1[t] = z1;
                    g_top_hpf_z2[t] = z2;
                }
                for (UINT32 f = 0; f < maxc; f++) {
                    float pk = 0.0f;
                    for (int t = 0; t < 4; t++) {
                        if (!bed_dst[ATMOS_BED_IN_CH + t]) continue;
                        float av = fabsf(bed_top[t][f]);
                        if (av > pk) pk = av;
                    }
                    g_top_lim_env += (pk - g_top_lim_env) * (pk > g_top_lim_env ? 0.05f : 0.0002f);
                    float lg = (g_top_lim_env > 0.78f) ? (0.78f / g_top_lim_env) : 1.0f;
                    for (int t = 0; t < 4; t++) {
                        if (bed_dst[ATMOS_BED_IN_CH + t])
                            bed_dst[ATMOS_BED_IN_CH + t][f] = atmos_soft_clip(bed_top[t][f] * lg, 0.80f, 0.94f);
                    }
                }

                /* Smooth fade-in / exponential fade-out edge protection on all 12 static bed channels */
                for (c = 0; c < ATMOS_BED_CH; c++) {
                    float *dst = bed_dst[c];
                    UINT32 f;
                    if (!dst) continue;
                    if (maxc > 0 && g_bed_fadein[c]) {
                        UINT32 fi = maxc < 64 ? maxc : 64;
                        for (f = 0; f < fi; f++) dst[f] *= (float)(f + 1) / (float)fi;
                        g_bed_fadein[c] = 0;
                    }
                    if (c == 2) {
                        for (f = 0; f < maxc; f++) center_peak = fmaxf(center_peak, fabsf(dst[f]));
                    }
                    if (maxc > 0) g_bed_last[c] = dst[maxc - 1];
                    if (maxc < frames) {
                        float lv = g_bed_last[c];
                        for (f = maxc; f < frames; f++) {
                            lv *= 0.94f;
                            dst[f] = lv;
                        }
                        g_bed_last[c] = fabsf(lv) < 1e-6f ? 0.0f : lv;
                        g_bed_fadein[c] = 1;
                    }
                }
                if (!center_ready) center_fallback++;
                for (bi = 0; bi < ATMOS_MAX_BEDS; bi++) {
                    if (copy[bi] > 0) InterlockedExchange(&g_beds[bi].rd, rd[bi] + (LONG)copy[bi]);
                }
            }

            /* 2. Dynamic 3D Atmos objects (with vertical height!) */
            for (i = 0; i < (int)max_dyn; i++) {
                AtmosObjBuf *o = &g_objs[i];
                if (InterlockedExchange(&o->pending_reset, 0)) {
                    o->cur_init = 0;
                    o->pan_init = 0;
                    o->primed = 0;
                    o->waiting_wr = o->wr;
                    o->wait_ticks = 0;
                    o->need_fadein = 1;
                    o->had_partial = 0;
                    o->last_s = 0.0f;
                }
                generation[i] = o->generation;
                int positioned = 0;
                LONG rd_i = o->rd;
                LONG wr_i = o->wr;
                LONG avail = wr_i - rd_i;
                if (!o->primed) {
                    /* 30 ms (1440 samples) sits cleanly above FMOD's 21.3 ms (1024-sample)
                       burst period; wait 3 ticks (30 ms) before early-priming short one-shots. */
                    if (avail >= 1440) {
                        o->primed = 1;
                        o->need_fadein = 1;
                        o->wait_ticks = 0;
                    } else if (avail > 0 && wr_i == o->waiting_wr) {
                        if (++o->wait_ticks >= 3) {
                            o->primed = 1;
                            o->need_fadein = 1;
                            o->wait_ticks = 0;
                        } else {
                            avail = 0;
                        }
                    } else {
                        o->waiting_wr = wr_i;
                        o->wait_ticks = 0;
                        avail = 0;
                    }
                }
                if (avail > (ATMOS_RING_FRAMES / 2)) {
                    rd_i = wr_i - 1920;
                    avail = wr_i - rd_i;
                    o->need_fadein = 1;
                }
                if (dyn_obj[i] && o->primed) {
                    if (o->had_partial) {
                        if (avail > 0) { g_stat_obj_mid_under++; o->had_partial = 0; }
                        else if (dyn_idle[i] >= 2) { g_stat_obj_tail++; o->had_partial = 0; }
                    }
                    if (avail > 0 && avail < (LONG)frames) o->had_partial = 1;
                }

                /* Verify previously acquired dynamic object wasn't revoked by Windows. */
                if (dyn_obj[i]) {
                    BOOL is_act = FALSE;
                    if (FAILED(ISpatialAudioObject_IsActive(dyn_obj[i], &is_act)) || !is_act) {
                        ISpatialAudioObject_Release(dyn_obj[i]);
                        dyn_obj[i] = NULL;
                        dyn_idle[i] = 0;
                    }
                }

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
                        float h = hypotf(tx, tz);
                        float r = hypotf(h, ty);
                        float az = h > 0.001f ? atan2f(tx, -tz) : o->azimuth;
                        float el = atan2f(ty, h);
                        if (!o->cur_init) {
                            o->azimuth = az; o->elevation = el; o->radius = r;
                            o->cur_init = 1;
                        } else {
                            float dt = (float)frames / (float)g_sr;
                            float tau = g_turn_smooth_ms > 0.0f
                                ? (g_turn_smooth_ms * 0.001f)
                                : (g_is_headphones ? 0.025f : 0.065f);
                            float alpha = 1.0f - expf(-dt / tau);
                            float delta = remainderf(az - o->azimuth, 6.283185307f);
                            float limit = (g_is_headphones ? 48.0f : 24.0f) * dt;
                            o->azimuth += fminf(limit, fmaxf(-limit, delta * alpha));
                            o->elevation += (el - o->elevation) * alpha;
                            o->radius += (r - o->radius) * alpha;
                        }
                        /* Home Theater: keep objects on unit sphere (r = 1.0) for crisp perimeter
                           placement; Headphones: preserve natural spherical radius. */
                        float eff_r = g_is_headphones ? fmaxf(o->radius, 0.4f) : 1.0f;
                        float plane = eff_r * cosf(o->elevation);
                        positioned = SUCCEEDED(ISpatialAudioObject_SetPosition(dyn_obj[i],
                            plane * sinf(o->azimuth), eff_r * sinf(o->elevation), -plane * cosf(o->azimuth)));
                    } else {
                        ISpatialAudioObject_SetPosition(dyn_obj[i], 0.0f, 0.0f, -1.0f);
                    }
                    /* ISpatialAudioObject::SetVolume strictly requires [0.0, 1.0]. */
                    if (FAILED(ISpatialAudioObject_SetVolume(dyn_obj[i], 1.0f))) positioned = 0;

                    if (SUCCEEDED(ISpatialAudioObject_GetBuffer(dyn_obj[i], &buf, &blen)) && buf && blen >= frames * sizeof(float)) {
                        float *dst = (float *)buf;
                        UINT32 f;
                        for (f = 0; f < copy; f++) {
                            float s = o->ring[(rd_i + (LONG)f) & ATMOS_RING_MASK] * dyn_gain;
                            dst[f] = atmos_soft_clip(s, 0.86f, 0.96f);
                        }
                        if (copy > 0 && o->need_fadein) {
                            UINT32 fi = copy < 64 ? copy : 64;
                            for (f = 0; f < fi; f++) dst[f] *= (float)(f + 1) / (float)fi;
                            o->need_fadein = 0;
                        }
                        if (copy > 0) o->last_s = dst[copy - 1];
                        if (copy < frames) {
                            float lv = o->last_s;
                            for (f = copy; f < frames; f++) {
                                lv *= 0.94f;
                                dst[f] = lv;
                            }
                            o->last_s = fabsf(lv) < 1e-6f ? 0.0f : lv;
                            o->need_fadein = 1;
                            if (!copy && fabsf(o->last_s) < 1e-5f) o->primed = 0;
                        }
                        if (copy > 0 && generation[i] == o->generation) {
                            InterlockedExchange(&o->rd, rd_i + (LONG)copy);
                            if (positioned) accepted[i] = 1;
                        }
                    } else {
                        /* Immediately release broken/revoked dynamic object so it re-acquires next tick. */
                        ISpatialAudioObject_Release(dyn_obj[i]);
                        dyn_obj[i] = NULL;
                        dyn_idle[i] = 0;
                        continue;
                    }

                    if (dyn_idle[i] > 50) {
                        ISpatialAudioObject_SetEndOfStream(dyn_obj[i], 0);
                        ISpatialAudioObject_Release(dyn_obj[i]);
                        dyn_obj[i] = NULL;
                        dyn_idle[i] = 0;
                        o->cur_init = 0;
                        o->pos_valid = 0;
                        o->primed = 0;
                        o->had_partial = 0;
                    }
                }
            }

            hr = ISpatialAudioObjectRenderStream_EndUpdatingAudioObjects(stream);
            if (FAILED(hr)) {
                memset(accepted, 0, sizeof accepted);
                for (i = 0; i < ATMOS_MAX_VOICES; i++) InterlockedExchange(&g_objs[i].rendered_ms, 0);
                if (atmos_is_invalidation(hr)) {
                    alog("[SpatialAtmos] EndUpdatingAudioObjects invalidated (hr=0x%08lx); reconnecting...", (unsigned long)hr);
                    need_reconnect = 1;
                    break;
                }
            }
            {
                DWORD now = GetTickCount();
                for (i = 0; i < ATMOS_MAX_VOICES; i++) {
                    if (!accepted[i]) continue;
                    g_objs[i].rendered_generation = generation[i];
                    InterlockedExchange(&g_objs[i].rendered_ms, (LONG)now);
                }
                if (now - g_stat_last_ms >= 5000) {
                    g_stat_last_ms = now;
                    for (int bi = 0; bi < ATMOS_MAX_BEDS; bi++) {
                        AtmosBedBuf *b = &g_beds[bi];
                        if (b->played || b->under || b->over)
                            alog("[SpatialAtmos] bed[%d] frames=%ld peak=%.4f center=%.4f fill=%.3f queue_ms=%.1f under=%ld over=%ld",
                                 bi, b->played, b->peak, b->center, b->fill, (b->wr - b->rd) / (g_sr / 1000.0), b->under, b->over);
                        b->played = b->under = b->over = 0;
                        b->center = b->peak = 0.0f;
                    }
                    alog("[SpatialAtmos] center_output_peak=%.4f center_fallback_blocks=%u", center_peak, center_fallback);
                    center_peak = 0.0f;
                    center_fallback = 0;
                    if (peak_extra) alog("[SpatialAtmos] fallback_peak=%u voice_frames=%u", peak_extra, extra_frames);
                    peak_extra = extra_frames = 0;
                    if (g_stat_obj_mid_under || g_stat_obj_tail)
                        alog("[SpatialAtmos] obj_mid_under=%ld obj_tail=%ld", g_stat_obj_mid_under, g_stat_obj_tail);
                    g_stat_obj_mid_under = 0;
                    g_stat_obj_tail = 0;
                }
            }
        }

        g_active = 0;
        for (c = 0; c < ATMOS_BED_CH; c++) {
            if (bed_obj[c]) {
                ISpatialAudioObject_SetEndOfStream(bed_obj[c], 0);
                ISpatialAudioObject_Release(bed_obj[c]);
                bed_obj[c] = NULL;
            }
        }
        for (i = 0; i < ATMOS_MAX_DYN; i++) {
            if (dyn_obj[i]) {
                ISpatialAudioObject_SetEndOfStream(dyn_obj[i], 0);
                ISpatialAudioObject_Release(dyn_obj[i]);
                dyn_obj[i] = NULL;
            }
        }
        ISpatialAudioObjectRenderStream_Stop(stream);

    session_end:
        g_active = 0;
        for (c = 0; c < ATMOS_BED_CH; c++) if (bed_obj[c]) ISpatialAudioObject_Release(bed_obj[c]);
        for (i = 0; i < ATMOS_MAX_DYN; i++) if (dyn_obj[i]) ISpatialAudioObject_Release(dyn_obj[i]);
        if (stream) ISpatialAudioObjectRenderStream_Release(stream);
        if (sac) ISpatialAudioClient_Release(sac);
        if (dev) IMMDevice_Release(dev);
        if (enm) IMMDeviceEnumerator_Release(enm);
        if (ev) CloseHandle(ev);

        if (!ever_active) {
            SetEvent(g_init_ev);
            break;
        }
        if (g_stop || !need_reconnect) break;
        reconnect_count++;
        for (i = 0; i < 50 && !g_stop; i++) Sleep(10);
    }

    SetEvent(g_init_ev);
    if (SUCCEEDED(com_hr)) CoUninitialize();
    if (mmcss && pAvRev) pAvRev(mmcss);
    if (avrt) FreeLibrary(avrt);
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
    memset(g_beds, 0, sizeof g_beds);
    memset(g_bed_last, 0, sizeof g_bed_last);
    memset(g_bed_fadein, 0, sizeof g_bed_fadein);
    memset(g_top_hpf_z1, 0, sizeof g_top_hpf_z1);
    memset(g_top_hpf_z2, 0, sizeof g_top_hpf_z2);
    g_bed_lim_env = 0.0f;
    g_top_lim_env = 0.0f;
    g_stat_obj_mid_under = 0;
    g_stat_obj_tail = 0;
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
    WaitForSingleObject(g_thread, 1500);
    CloseHandle(g_thread);
    g_thread = NULL;
    if (g_init_ev) { CloseHandle(g_init_ev); g_init_ev = NULL; }
    g_active = 0;
}

int atmos_is_active(void) { return g_active; }
int atmos_max_dyn(void) { return g_max_dyn; }
