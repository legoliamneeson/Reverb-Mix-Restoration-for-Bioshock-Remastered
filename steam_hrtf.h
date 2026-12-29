#ifndef STEAM_HRTF_H
#define STEAM_HRTF_H

/*
 * steam_hrtf.h — Shared, header-only, C & C++ compatible Valve Steam Audio 4.8.1
 * Binaural 3D HRTF engine (dynamically loads phonon.dll, works on x86 and x64!).
 *
 * Uses Steam Audio's measured MIT KEMAR HRTF (IPL_HRTFTYPE_DEFAULT) or an
 * optional user-supplied SOFA file (IPL_HRTFTYPE_SOFA) with bilinear HRTF
 * interpolation (IPL_HRTFINTERPOLATION_BILINEAR), zero-latency aligned 256-frame
 * direct block processing (with arbitrary frame-size FIFO fallback), thread-safe
 * voice reset, spherical head-turn smoothing, NaN/Inf poisoning guards, and
 * calibrated MIT KEMAR diffuse-field air-shelf + linked stereo headroom limiting.
 *
 * Coordinate convention: right-handed (+X right, +Y up, -Z front) — identical
 * to Windows Spatial Audio / Dolby Atmos!
 */

#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STEAM_HRTF_FRAME_SIZE 256
#define STEAM_HRTF_VERSION    ((4u << 16) | (8u << 8) | 1u) /* 4.8.1 */

/* C1-continuous soft-knee limiter (exact value & unit slope at +/-knee, zero cliff pop). */
static inline float steam_hrtf_soft_clip(float x, float knee, float ceil_v) {
    float span = ceil_v - knee;
    if (!isfinite(x)) return 0.0f;
    if (span <= 1e-5f) return x > ceil_v ? ceil_v : (x < -ceil_v ? -ceil_v : x);
    if (x > knee)  return knee + span * tanhf((x - knee) / span);
    if (x < -knee) return -knee + span * tanhf((x + knee) / span);
    return x;
}

typedef void *ShIplContext;
typedef void *ShIplHRTF;
typedef void *ShIplBinaural;

typedef struct { float x, y, z; } ShVec3;

typedef struct {
    uint32_t version;
    void    *logCallback;
    void    *allocateCallback;
    void    *freeCallback;
    int      simdLevel;
    uint32_t flags;
} ShContextSettings;

typedef struct {
    int samplingRate;
    int frameSize;
} ShAudioSettings;

typedef struct {
    int            type;         /* 0 = DEFAULT (MIT KEMAR), 1 = SOFA */
    const char    *sofaFileName;
    const uint8_t *sofaData;
    int            sofaDataSize;
    float          volume;
    int            normType;     /* 0 = NONE, 1 = RMS */
} ShHrtfSettings;

typedef struct {
    ShIplHRTF hrtf;
} ShBinauralSettings;

typedef struct {
    ShVec3    direction;
    int       interpolation; /* 0 = NEAREST, 1 = BILINEAR */
    float     spatialBlend;
    ShIplHRTF hrtf;
    float    *peakDelays;
} ShBinauralParams;

typedef struct {
    int     numChannels;
    int     numSamples;
    float **data;
} ShAudioBuffer;

#if defined(_WIN32)
#define SH_IPLCALL __stdcall
#else
#define SH_IPLCALL
#endif

typedef int  (SH_IPLCALL *ShFnContextCreate)(ShContextSettings *, ShIplContext *);
typedef void (SH_IPLCALL *ShFnContextRelease)(ShIplContext *);
typedef int  (SH_IPLCALL *ShFnHrtfCreate)(ShIplContext, ShAudioSettings *, ShHrtfSettings *, ShIplHRTF *);
typedef void (SH_IPLCALL *ShFnHrtfRelease)(ShIplHRTF *);
typedef int  (SH_IPLCALL *ShFnBinCreate)(ShIplContext, ShAudioSettings *, ShBinauralSettings *, ShIplBinaural *);
typedef void (SH_IPLCALL *ShFnBinRelease)(ShIplBinaural *);
typedef void (SH_IPLCALL *ShFnBinReset)(ShIplBinaural);
typedef int  (SH_IPLCALL *ShFnBinApply)(ShIplBinaural, ShBinauralParams *, ShAudioBuffer *, ShAudioBuffer *);

static inline FARPROC sh_get_proc(HMODULE dll, const char *plain, const char *x86_decorated) {
    FARPROC p = GetProcAddress(dll, plain);
    if (!p && x86_decorated) p = GetProcAddress(dll, x86_decorated);
    return p;
}

typedef struct SteamHrtfEngine {
    HMODULE            dll;
    ShIplContext       ctx;
    ShIplHRTF          hrtf;
    int                sample_rate;
    int                frame_size;
    int                using_sofa;
    float              turn_smooth_ms;
    ShFnContextCreate  pContextCreate;
    ShFnContextRelease pContextRelease;
    ShFnHrtfCreate     pHrtfCreate;
    ShFnHrtfRelease    pHrtfRelease;
    ShFnBinCreate      pBinCreate;
    ShFnBinRelease     pBinRelease;
    ShFnBinReset       pBinReset;
    ShFnBinApply       pBinApply;
} SteamHrtfEngine;

typedef struct SteamHrtfVoice {
    ShIplBinaural fx;
    float         in_fifo[STEAM_HRTF_FRAME_SIZE];
    float         out_l[STEAM_HRTF_FRAME_SIZE];
    float         out_r[STEAM_HRTF_FRAME_SIZE];
    int           in_fill;
    int           out_rd;
    int           out_avail;
    volatile LONG reset_pending;
    int           need_fadein;
    int           dir_init;
    float         smooth_az;
    float         smooth_el;
    float         smooth_blend;
} SteamHrtfVoice;

typedef struct SteamHrtfMaster {
    float lp_l;
    float lp_r;
    float lim_env;
    float shelf_alpha;
    int   air_shelf_on;
} SteamHrtfMaster;

static inline void steam_hrtf_master_init(SteamHrtfMaster *m, int sample_rate, int air_shelf_on) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
    if (sample_rate < 8000 || sample_rate > 96000) sample_rate = 48000;
    /* Exact 1st-order LPF coefficient at 4.5 kHz for calibrated +1.8 dB MIT KEMAR pinna air-shelf. */
    m->shelf_alpha = 1.0f - expf(-6.283185307f * 4500.0f / (float)sample_rate);
    m->air_shelf_on = air_shelf_on;
}

static inline void steam_hrtf_master_process(SteamHrtfMaster *m, float *interleaved, unsigned frames, int ch) {
    float lpl, lpr, env, a;
    int shelf;
    unsigned i;
    if (!m || !interleaved || frames == 0 || ch < 2) return;
    lpl = isfinite(m->lp_l) ? m->lp_l : 0.0f;
    lpr = isfinite(m->lp_r) ? m->lp_r : 0.0f;
    env = isfinite(m->lim_env) ? m->lim_env : 0.0f;
    a = m->shelf_alpha;
    shelf = m->air_shelf_on;
    for (i = 0; i < frames; ++i) {
        float *p = interleaved + (size_t)i * (size_t)ch;
        float l = isfinite(p[0]) ? p[0] : 0.0f;
        float r = isfinite(p[1]) ? p[1] : 0.0f;
        if (shelf) {
            lpl += a * (l - lpl);
            lpr += a * (r - lpr);
            if (fabsf(lpl) < 1e-20f) lpl = 0.0f;
            if (fabsf(lpr) < 1e-20f) lpr = 0.0f;
            l += 0.22f * (l - lpl);
            r += 0.22f * (r - lpr);
        }
        {
            float pk = fabsf(l);
            float pr = fabsf(r);
            if (pr > pk) pk = pr;
            env += (pk - env) * (pk > env ? 0.04f : 0.00025f);
            if (env > 0.85f) {
                float g = 0.85f / env;
                l *= g;
                r *= g;
            }
        }
        p[0] = steam_hrtf_soft_clip(l, 0.88f, 0.98f);
        p[1] = steam_hrtf_soft_clip(r, 0.88f, 0.98f);
    }
    m->lp_l = lpl;
    m->lp_r = lpr;
    m->lim_env = env;
}

static inline int steam_hrtf_init(SteamHrtfEngine *eng, const wchar_t *dll_dir, int sample_rate, const char *sofa_path) {
    if (!eng) return 0;
    memset(eng, 0, sizeof(*eng));
    if (sample_rate < 8000 || sample_rate > 96000) sample_rate = 48000;
    eng->sample_rate = sample_rate;
    eng->frame_size = STEAM_HRTF_FRAME_SIZE;
    eng->turn_smooth_ms = 20.0f;

    wchar_t path[MAX_PATH];
    HMODULE dll = NULL;
    if (dll_dir && dll_dir[0]) {
        wcsncpy(path, dll_dir, MAX_PATH - 16);
        path[MAX_PATH - 16] = L'\0';
        size_t len = wcslen(path);
        if (len > 0 && path[len - 1] != L'\\' && path[len - 1] != L'/') wcscat(path, L"\\");
        wcscat(path, L"phonon.dll");
        dll = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!dll) dll = LoadLibraryW(L"phonon.dll");
    if (!dll) return 0;

    eng->dll             = dll;
    eng->pContextCreate  = (ShFnContextCreate) sh_get_proc(dll, "iplContextCreate",         "_iplContextCreate@8");
    eng->pContextRelease = (ShFnContextRelease)sh_get_proc(dll, "iplContextRelease",        "_iplContextRelease@4");
    eng->pHrtfCreate     = (ShFnHrtfCreate)    sh_get_proc(dll, "iplHRTFCreate",            "_iplHRTFCreate@16");
    eng->pHrtfRelease    = (ShFnHrtfRelease)   sh_get_proc(dll, "iplHRTFRelease",           "_iplHRTFRelease@4");
    eng->pBinCreate      = (ShFnBinCreate)     sh_get_proc(dll, "iplBinauralEffectCreate",  "_iplBinauralEffectCreate@16");
    eng->pBinRelease     = (ShFnBinRelease)    sh_get_proc(dll, "iplBinauralEffectRelease", "_iplBinauralEffectRelease@4");
    eng->pBinReset       = (ShFnBinReset)      sh_get_proc(dll, "iplBinauralEffectReset",   "_iplBinauralEffectReset@4");
    eng->pBinApply       = (ShFnBinApply)      sh_get_proc(dll, "iplBinauralEffectApply",   "_iplBinauralEffectApply@16");

    if (!eng->pContextCreate || !eng->pContextRelease || !eng->pHrtfCreate || !eng->pHrtfRelease ||
        !eng->pBinCreate || !eng->pBinRelease || !eng->pBinReset || !eng->pBinApply) {
        FreeLibrary(dll);
        memset(eng, 0, sizeof(*eng));
        return 0;
    }

    ShContextSettings ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.version = STEAM_HRTF_VERSION;
    ccfg.simdLevel = 3; /* IPL_SIMDLEVEL_AVX2 (Steam Audio auto-caps to CPU support & avoids AVX512 throttling) */
    if (eng->pContextCreate(&ccfg, &eng->ctx) != 0 || !eng->ctx) {
        ccfg.simdLevel = 1; /* Fallback to SSE4 if an older build rejects AVX2 */
        if (eng->pContextCreate(&ccfg, &eng->ctx) != 0 || !eng->ctx) {
            FreeLibrary(dll);
            memset(eng, 0, sizeof(*eng));
            return 0;
        }
    }

    ShAudioSettings acfg;
    acfg.samplingRate = eng->sample_rate;
    acfg.frameSize = eng->frame_size;

    ShHrtfSettings hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.volume = 0.72f; /* Linear factor (-2.85 dB headroom) prevents bass clipping in shared WASAPI mixer */
    hcfg.normType = 1;   /* IPL_HRTFNORMTYPE_RMS only for custom SOFA files */
    if (sofa_path && sofa_path[0]) {
        hcfg.type = 1; /* IPL_HRTFTYPE_SOFA */
        hcfg.sofaFileName = sofa_path;
        if (eng->pHrtfCreate(eng->ctx, &acfg, &hcfg, &eng->hrtf) == 0 && eng->hrtf) {
            eng->using_sofa = 1;
            return 1;
        }
    }
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.type = 0;       /* IPL_HRTFTYPE_DEFAULT (MIT KEMAR — already calibrated, no RMS boost!) */
    hcfg.volume = 0.72f;
    hcfg.normType = 0;   /* IPL_HRTFNORMTYPE_NONE */
    if (eng->pHrtfCreate(eng->ctx, &acfg, &hcfg, &eng->hrtf) != 0 || !eng->hrtf) {
        eng->pContextRelease(&eng->ctx);
        FreeLibrary(dll);
        memset(eng, 0, sizeof(*eng));
        return 0;
    }
    return 1;
}

static inline void steam_hrtf_shutdown(SteamHrtfEngine *eng) {
    if (!eng) return;
    if (eng->hrtf && eng->pHrtfRelease) eng->pHrtfRelease(&eng->hrtf);
    if (eng->ctx && eng->pContextRelease) eng->pContextRelease(&eng->ctx);
    /* Keep phonon.dll loaded in-process so other modules never lose it */
    memset(eng, 0, sizeof(*eng));
}

static inline int steam_hrtf_voice_init(SteamHrtfEngine *eng, SteamHrtfVoice *v) {
    if (!eng || !eng->ctx || !eng->hrtf || !v) return 0;
    memset(v, 0, sizeof(*v));
    ShAudioSettings acfg;
    acfg.samplingRate = eng->sample_rate;
    acfg.frameSize = eng->frame_size;
    ShBinauralSettings bcfg;
    bcfg.hrtf = eng->hrtf;
    if (eng->pBinCreate(eng->ctx, &acfg, &bcfg, &v->fx) != 0 || !v->fx) {
        v->fx = NULL;
        return 0;
    }
    return 1;
}

/* Thread-safe reset request from game/control thread; executed on audio thread before next block. */
static inline void steam_hrtf_voice_request_reset(SteamHrtfVoice *v) {
    if (!v) return;
    InterlockedExchange(&v->reset_pending, 1);
}

static inline void steam_hrtf_voice_reset(SteamHrtfEngine *eng, SteamHrtfVoice *v) {
    if (!eng || !v) return;
    if (v->fx && eng->pBinReset) eng->pBinReset(v->fx);
    v->in_fill = 0;
    v->out_rd = 0;
    v->out_avail = 0;
    v->dir_init = 0;
    v->smooth_az = 0.0f;
    v->smooth_el = 0.0f;
    v->smooth_blend = 0.0f;
    v->need_fadein = 1;
    memset(v->in_fifo, 0, sizeof(v->in_fifo));
    memset(v->out_l, 0, sizeof(v->out_l));
    memset(v->out_r, 0, sizeof(v->out_r));
}

static inline void steam_hrtf_voice_destroy(SteamHrtfEngine *eng, SteamHrtfVoice *v) {
    if (!eng || !v) return;
    if (v->fx && eng->pBinRelease) eng->pBinRelease(&v->fx);
    memset(v, 0, sizeof(*v));
}

static inline void steam_hrtf_apply_block(SteamHrtfEngine *eng, SteamHrtfVoice *v, ShBinauralParams *bp) {
    float *in_ptrs[1]  = { v->in_fifo };
    float *out_ptrs[2] = { v->out_l, v->out_r };
    ShAudioBuffer in_buf  = { 1, STEAM_HRTF_FRAME_SIZE, in_ptrs };
    ShAudioBuffer out_buf = { 2, STEAM_HRTF_FRAME_SIZE, out_ptrs };
    int bad = 0;
    unsigned k;
    eng->pBinApply(v->fx, bp, &in_buf, &out_buf);
    for (k = 0; k < STEAM_HRTF_FRAME_SIZE; ++k) {
        if (!isfinite(v->out_l[k]) || !isfinite(v->out_r[k])) {
            bad = 1;
            break;
        }
    }
    if (bad) {
        /* Auto-recover if Steam Audio's internal FFT/overlap-add state is ever poisoned. */
        if (eng->pBinReset) eng->pBinReset(v->fx);
        memset(v->out_l, 0, sizeof(v->out_l));
        memset(v->out_r, 0, sizeof(v->out_r));
        v->need_fadein = 1;
    }
}

/*
 * Process arbitrary `frames` of mono input through Steam Audio's measured binaural HRTF
 * and accumulate (or overwrite if `accumulate == 0`) into interleaved stereo `out_lr` (`frames * 2`).
 * `dir_x, dir_y, dir_z` is the direction from listener -> source in (+X right, +Y up, -Z front).
 * Uses a zero-latency direct 256-frame fast path when aligned (FMOD 256/512/1024 blocks) and
 * falls back to an internal FIFO for arbitrary sizes.
 */
static inline void steam_hrtf_voice_process(
    SteamHrtfEngine *eng,
    SteamHrtfVoice  *v,
    const float     *mono_in,
    float           *out_lr,
    unsigned         frames,
    float            dir_x,
    float            dir_y,
    float            dir_z,
    float            spatial_blend,
    float            gain,
    int              accumulate)
{
    float len, h, az, el, tau, dt, alpha, plane;
    unsigned i = 0;
    ShBinauralParams bp;

    if (!eng || !eng->hrtf || !v || !v->fx || !mono_in || !out_lr || frames == 0) return;

    if (InterlockedExchange(&v->reset_pending, 0)) {
        steam_hrtf_voice_reset(eng, v);
    }

    if (!isfinite(spatial_blend)) spatial_blend = 0.0f;
    if (spatial_blend < 0.0f) spatial_blend = 0.0f;
    else if (spatial_blend > 1.0f) spatial_blend = 1.0f;

    if (!isfinite(gain) || gain < 0.0f) gain = 0.0f;
    else if (gain > 4.0f) gain = 4.0f;

    if (!isfinite(dir_x) || !isfinite(dir_y) || !isfinite(dir_z)) {
        dir_x = 0.0f; dir_y = 0.0f; dir_z = -1.0f;
    }
    len = sqrtf(dir_x * dir_x + dir_y * dir_y + dir_z * dir_z);
    if (len > 1e-5f) {
        dir_x /= len; dir_y /= len; dir_z /= len;
    } else {
        dir_x = 0.0f; dir_y = 0.0f; dir_z = -1.0f;
    }

    /* Spherical direction & spatialBlend smoothing: fast turns travel smoothly around the head,
       never cutting through the origin, while newly activated voices snap immediately. */
    h = hypotf(dir_x, dir_z);
    az = (h > 1e-4f) ? atan2f(dir_x, -dir_z) : v->smooth_az;
    el = atan2f(dir_y, h);
    if (!v->dir_init || (v->smooth_blend <= 0.01f && spatial_blend > 0.01f)) {
        v->smooth_az = az;
        v->smooth_el = el;
        v->smooth_blend = spatial_blend;
        v->dir_init = 1;
    } else {
        tau = (eng->turn_smooth_ms >= 5.0f && eng->turn_smooth_ms <= 150.0f)
            ? (eng->turn_smooth_ms * 0.001f) : 0.020f;
        dt = (float)frames / (float)(eng->sample_rate > 8000 ? eng->sample_rate : 48000);
        alpha = 1.0f - expf(-dt / tau);
        v->smooth_az += remainderf(az - v->smooth_az, 6.283185307f) * alpha;
        v->smooth_el += (el - v->smooth_el) * alpha;
        v->smooth_blend += (spatial_blend - v->smooth_blend) * alpha;
    }
    plane = cosf(v->smooth_el);
    bp.direction.x = plane * sinf(v->smooth_az);
    bp.direction.y = sinf(v->smooth_el);
    bp.direction.z = -plane * cosf(v->smooth_az);
    bp.interpolation = 1; /* IPL_HRTFINTERPOLATION_BILINEAR */
    bp.spatialBlend = v->smooth_blend;
    bp.hrtf = eng->hrtf;
    bp.peakDelays = NULL;

    /* Zero-latency aligned 256-frame fast path (used 100% of the time for FMOD 256/512/1024 blocks). */
    while (i + STEAM_HRTF_FRAME_SIZE <= frames && v->in_fill == 0 && v->out_avail == 0) {
        unsigned k;
        for (k = 0; k < STEAM_HRTF_FRAME_SIZE; ++k) {
            float x = mono_in[i + k];
            v->in_fifo[k] = (isfinite(x) && fabsf(x) >= 1e-20f) ? x : 0.0f;
        }
        steam_hrtf_apply_block(eng, v, &bp);
        if (v->need_fadein) {
            for (k = 0; k < 32; ++k) {
                float ramp = (float)(k + 1) / 32.0f;
                v->out_l[k] *= ramp;
                v->out_r[k] *= ramp;
            }
            v->need_fadein = 0;
        }
        for (k = 0; k < STEAM_HRTF_FRAME_SIZE; ++k) {
            float l = v->out_l[k] * gain;
            float r = v->out_r[k] * gain;
            if (accumulate) {
                out_lr[(i + k) * 2 + 0] += l;
                out_lr[(i + k) * 2 + 1] += r;
            } else {
                out_lr[(i + k) * 2 + 0] = l;
                out_lr[(i + k) * 2 + 1] = r;
            }
        }
        i += STEAM_HRTF_FRAME_SIZE;
    }

    /* Arbitrary unaligned frame-size FIFO fallback. */
    for (; i < frames; ++i) {
        float x = mono_in[i];
        v->in_fifo[v->in_fill++] = (isfinite(x) && fabsf(x) >= 1e-20f) ? x : 0.0f;
        if (v->in_fill == STEAM_HRTF_FRAME_SIZE) {
            steam_hrtf_apply_block(eng, v, &bp);
            if (v->need_fadein) {
                unsigned k;
                for (k = 0; k < 32; ++k) {
                    float ramp = (float)(k + 1) / 32.0f;
                    v->out_l[k] *= ramp;
                    v->out_r[k] *= ramp;
                }
                v->need_fadein = 0;
            }
            v->in_fill = 0;
            v->out_rd = 0;
            v->out_avail = STEAM_HRTF_FRAME_SIZE;
        }
        {
            float l = 0.0f, r = 0.0f;
            if (v->out_avail > 0) {
                l = v->out_l[v->out_rd] * gain;
                r = v->out_r[v->out_rd] * gain;
                v->out_rd++;
                v->out_avail--;
            }
            if (accumulate) {
                out_lr[i * 2 + 0] += l;
                out_lr[i * 2 + 1] += r;
            } else {
                out_lr[i * 2 + 0] = l;
                out_lr[i * 2 + 1] = r;
            }
        }
    }
}

#ifdef __cplusplus
}
#endif

#endif /* STEAM_HRTF_H */
