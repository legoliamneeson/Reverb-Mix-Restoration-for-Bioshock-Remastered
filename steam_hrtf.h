#ifndef STEAM_HRTF_H
#define STEAM_HRTF_H

/*
 * steam_hrtf.h — Shared, header-only, C & C++ compatible Valve Steam Audio 4.8.1
 * Binaural 3D HRTF engine (dynamically loads phonon.dll, works on x86 and x64!).
 *
 * Uses Steam Audio's measured MIT KEMAR HRTF (IPL_HRTFTYPE_DEFAULT) or an
 * optional user-supplied SOFA file (IPL_HRTFTYPE_SOFA) with bilinear HRTF
 * interpolation (IPL_HRTFINTERPOLATION_BILINEAR) and arbitrary frame-size
 * chunking over a 256-frame internal DSP frame size (5.3 ms latency @ 48 kHz).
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
} SteamHrtfVoice;

static inline int steam_hrtf_init(SteamHrtfEngine *eng, const wchar_t *dll_dir, int sample_rate, const char *sofa_path) {
    if (!eng) return 0;
    memset(eng, 0, sizeof(*eng));
    if (sample_rate < 8000 || sample_rate > 96000) sample_rate = 48000;
    eng->sample_rate = sample_rate;
    eng->frame_size = STEAM_HRTF_FRAME_SIZE;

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
    ccfg.simdLevel = 1; /* SSE4 / AVX safe on both x86 and x64 */
    if (eng->pContextCreate(&ccfg, &eng->ctx) != 0 || !eng->ctx) {
        FreeLibrary(dll);
        memset(eng, 0, sizeof(*eng));
        return 0;
    }

    ShAudioSettings acfg;
    acfg.samplingRate = eng->sample_rate;
    acfg.frameSize = eng->frame_size;

    ShHrtfSettings hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.volume = 0.72f; /* -2.8 dB headroom prevents bass clipping in shared WASAPI mixer */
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
    /* Keep phonon.dll loaded in-process so MCCRayAudio / other modules never lose it */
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

static inline void steam_hrtf_voice_reset(SteamHrtfEngine *eng, SteamHrtfVoice *v) {
    if (!eng || !v) return;
    if (v->fx && eng->pBinReset) eng->pBinReset(v->fx);
    v->in_fill = 0;
    v->out_rd = 0;
    v->out_avail = 0;
    memset(v->in_fifo, 0, sizeof(v->in_fifo));
    memset(v->out_l, 0, sizeof(v->out_l));
    memset(v->out_r, 0, sizeof(v->out_r));
}

static inline void steam_hrtf_voice_destroy(SteamHrtfEngine *eng, SteamHrtfVoice *v) {
    if (!eng || !v) return;
    if (v->fx && eng->pBinRelease) eng->pBinRelease(&v->fx);
    memset(v, 0, sizeof(*v));
}

/*
 * Process arbitrary `frames` of mono input through Steam Audio's measured binaural HRTF
 * and accumulate (or overwrite if `accumulate == 0`) into interleaved stereo `out_lr` (`frames * 2`).
 * `dir_x, dir_y, dir_z` is the direction from listener -> source in (+X right, +Y up, -Z front).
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
    if (!eng || !eng->hrtf || !v || !v->fx || !mono_in || !out_lr || frames == 0) return;

    float len = sqrtf(dir_x * dir_x + dir_y * dir_y + dir_z * dir_z);
    if (len > 1e-5f) {
        dir_x /= len; dir_y /= len; dir_z /= len;
    } else {
        dir_x = 0.0f; dir_y = 0.0f; dir_z = -1.0f;
    }

    ShBinauralParams bp;
    bp.direction.x = dir_x;
    bp.direction.y = dir_y;
    bp.direction.z = dir_z;
    bp.interpolation = 1; /* IPL_HRTFINTERPOLATION_BILINEAR */
    bp.spatialBlend = spatial_blend;
    bp.hrtf = eng->hrtf;
    bp.peakDelays = NULL;

    for (unsigned i = 0; i < frames; ++i) {
        v->in_fifo[v->in_fill++] = mono_in[i];
        if (v->in_fill == STEAM_HRTF_FRAME_SIZE) {
            float *in_ptrs[1]  = { v->in_fifo };
            float *out_ptrs[2] = { v->out_l, v->out_r };
            ShAudioBuffer in_buf  = { 1, STEAM_HRTF_FRAME_SIZE, in_ptrs };
            ShAudioBuffer out_buf = { 2, STEAM_HRTF_FRAME_SIZE, out_ptrs };
            eng->pBinApply(v->fx, &bp, &in_buf, &out_buf);
            v->in_fill = 0;
            v->out_rd = 0;
            v->out_avail = STEAM_HRTF_FRAME_SIZE;
        }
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

#ifdef __cplusplus
}
#endif

#endif /* STEAM_HRTF_H */
