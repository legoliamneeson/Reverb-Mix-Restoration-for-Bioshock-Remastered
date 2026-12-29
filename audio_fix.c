/*
 * Reverb & Mix Restoration for BioShock Remastered - dsound.dll
 * (so audio; as correcoes graficas ficam no BioShock Remastered Fixes, dinput8.dll)
 *
 * Corrige o audio do BioShock Remastered (BioshockHD.exe) na memoria, sem
 * alterar nenhum arquivo do jogo.
 *
 * Como o BioShock original (2007) fazia o reverb:
 *   O audio monta 5 grupos de canais por "tipo de zona". Cada ZoneInfo do
 *   mapa tem um byte com o tipo de reverb (0 = seco, 1..4), e cada som toca
 *   no grupo da zona do ator que o emite. Nos grupos 1..4 o original punha um
 *   DSP freeverb (FMOD_DSP_TYPE_REVERB) com 6 parametros tirados de uma
 *   tabela do FMODAudioSettings. No sub-grupo "filtravel" de cada grupo havia
 *   ainda um passa-baixa (o som abafado de alguns efeitos).
 *
 * O que o Remastered quebrou:
 *   O FMOD 4.44 nao tem mais o freeverb. O port continua montando os 5
 *   grupos e escolhendo o grupo pela zona, mas nao cria o reverb, e cria o
 *   passa-baixa sem nunca liga-lo (falta ChannelGroup::addDSP).
 *
 * O que o mod faz:
 *  1. Reverb por zona: um freeverb proprio (DSP customizado do FMOD, mesmo
 *     algoritmo do original) em cada grupo de zona 1..4, com os parametros
 *     da tabela do jogo (detectada na memoria). Zonas sem reverb ficam secas.
 *  2. Liga o passa-baixa de cada grupo, como no original.
 *  3. Vozes: 64 -> 256 vozes de software e mais decodificadores Vorbis.
 *  4. Distancia: a curva e o calculo por zonas/portas sao iguais aos do
 *     original; ficam configuraveis (padrao = original).
 *  5. Log de diagnostico com nome do som, distancia, raio, zona e volume.
 *
 * Configuracao: BioshockRemasteredAudioFix.ini (criado na primeira execucao).
 * Log: BioshockRemasteredAudioFix.log (pasta do jogo, ou %TEMP%).
 */
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include "spatial_atmos.h"
#include "steam_hrtf.h"

static SteamHrtfEngine g_sh;
static SteamHrtfMaster g_sh_master;
static volatile int g_sh_ok;
static wchar_t g_sh_dir[MAX_PATH];
static char g_sh_sofa[MAX_PATH];

#define BRAF_VERSION "1.7.0"
#define WAIT_MS 120000

/* ------------------------------------------------------------------ log */

static FILE *g_log;
static wchar_t g_dir[MAX_PATH];

static void open_log(void)
{
    wchar_t p[MAX_PATH];
#ifdef BRAF_DIAG
    wchar_t up[MAX_PATH];
    GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH);
    _snwprintf(p, MAX_PATH, L"%ls/Documents/BioshockAudioFix/diag/audiofix_grupos.log", up);
#else
    _snwprintf(p, MAX_PATH, L"%lsBioshockRemasteredAudioFix.log", g_dir);
#endif
    g_log = _wfopen(p, L"w");
    if (!g_log) {
        GetTempPathW(MAX_PATH, p);
        wcscat(p, L"BioshockRemasteredAudioFix.log");
        g_log = _wfopen(p, L"w");
    }
}


static void logf_(const char *fmt, ...)
{
    va_list ap;
    SYSTEMTIME t;
    if (!g_log) return;
    GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static int readable(const void *p, size_t size)
{
    MEMORY_BASIC_INFORMATION mbi;
    const unsigned char *a = (const unsigned char *)p, *end = a + size;
    if (!p) return 0;
    while (a < end) {
        if (!VirtualQuery(a, &mbi, sizeof mbi)) return 0;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
        a = (const unsigned char *)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}


/* --------------------------------------------------------------- config */

static struct {
    int reverb_on;
    int hw_dry;              /* 1 = som direto 1.0 como o original em hardware (EAX); 0 = dry x2 do freeverb (original em software) */
    float reverb_level_db;   /* ajuste do nivel do reverb (dB) */
    int connect_filter;
    float curve;             /* 1 = original (linear) */
    float zone_weight;       /* 1 = original */
    float door_weight;       /* 1 = original */
    float geom_occl;         /* 1 = original */
    float min_radius;        /* 0 = original */
    int zone_fallback;       /* 1 = comportamento do Remastered */
    int zone_table;          /* 1 = corrige a ordem da tabela de caminhos do som */
    int sw_channels;
    int virt_channels;
    int vorbis_codecs;
    int log_samples;
    float log_maxdist;
    int log_file;
    int stream2d_full;       /* 1 = canal 3D mono usa os niveis de alto-falante do FMOD 4.07 (frente esq/dir 1.0) na parte 2D do pan level */
    int hw_mode;             /* 1 = como o original com aceleracao de hardware (mixer de software estereo) */
    int hw_streams;          /* teste descartado: streams fora do reverb (medido: no original elas passam pelo reverb) */
    int spk_from_windows;    /* 1 = modo de alto-falantes pelo formato do Windows (como o FMOD 4.07) */
    int surround_front_fix;  /* 1 = impede som 2D e tiros 3D em dist=0 de vazarem para caixas traseiras em 5.1/7.1 */
    int hrtf_on;             /* 1 = HRTF 3D esferico por fonte (azimute + elevacao) para fones de ouvido */
    int spatial_atmos;       /* 1 = Windows Spatial Audio / Dolby Atmos 3D dynamic objects + 7.1 bed (soundbars) */
    int steam_air_shelf;     /* 1 = calibrated MIT KEMAR diffuse-field air-shelf (+1.8 dB > 4.5 kHz) */
    float turn_smooth_ms;    /* 0 = auto (25ms HP / 65ms HT; 20ms SteamHRTF) */
} cfg;

static const char DEFAULT_INI[] =
"; Reverb & Mix Restoration for BioShock Remastered " BRAF_VERSION "\r\n"
"; Edit and restart the game to apply.\r\n"
"[Audio]\r\n"
"; 1 = like the original BioShock with hardware acceleration (EAX) on:\r\n"
";     stereo mix, strong reverb (default)\r\n"
"; 0 = like the original BioShock in software mode: the mix follows the\r\n"
";     Windows speaker setup (stereo, 5.1, 7.1), weaker reverb\r\n"
"HardwareMode=1\r\n"
"; 1 = keep 2D sounds and player-origin 3D sounds (gunshots/plasmids) on the\r\n"
";     front soundstage in 5.1/7.1/Atmos instead of bleeding into rear speakers\r\n"
"; 0 = upstream FMOD 4.07 surround matrix (allows rear bleed on 2D/near sounds)\r\n"
"SurroundFrontFix=1\r\n"
"; 1 = per-source 3D binaural HRTF for HEADPHONES (keep 0 for speakers/soundbars)\r\n"
"HRTF=0\r\n"
"; 1 = Windows Spatial Audio / Dolby Atmos 3D objects (with height!) + 7.1.4 bed\r\n"
";     for Dolby Atmos Home Theater OR Dolby Atmos for Headphones (auto-falls back if inactive)\r\n"
"SpatialAtmos=0\r\n"
"; OutputMode: Auto | HomeTheater | Headphones | SteamHRTF\r\n"
";   Auto        = automatically detects Dolby Atmos for Headphones vs Home Theater\r\n"
";   Headphones  = natural elevation, crisp 25ms turns, 0% height bleed, 0% center fill, 64 dynamic objects\r\n"
";   HomeTheater = soundbar/AVR elevation lift, height ambience bed, center fill\r\n"
";   SteamHRTF   = Valve Steam Audio 4.8.1 3D Binaural HRTF (free, no Dolby license required)\r\n"
"OutputMode=Auto\r\n"
"; Optional custom SOFA HRTF file path when using SteamHRTF (blank = built-in MIT KEMAR)\r\n"
"SteamHRTFSofa=\r\n"
"; 1 = MIT KEMAR diffuse-field air-shelf (+1.8 dB > 4.5 kHz, auto-off for custom SOFA)\r\n"
"SteamHRTFAirShelf=1\r\n"
"; Height ambience (0-200) and center fill (0-60), in percent (Home Theater only)\r\n"
"HeightAmbience=65\r\n"
"CenterFill=18\r\n"
"; Optional gain trims in dB (-12 to +12) and turn smoothing in ms (0 = Auto)\r\n"
"DynamicGainDb=0\r\n"
"BedGainDb=0\r\n"
"TurnSmoothingMs=0\r\n";

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static float g_hw_gain = 2.51f;   /* ganho das vozes da placa (modo hardware) */

static void load_config(void)
{
    wchar_t ini[MAX_PATH], bak[MAX_PATH];
    int exists;
    _snwprintf(ini, MAX_PATH, L"%lsBioshockRemasteredAudioFix.ini", g_dir);
    exists = GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES;
    /* .ini de versao anterior (sem [Audio] HardwareMode): guarda copia e cria o novo */
    if (exists && GetPrivateProfileIntW(L"Audio", L"HardwareMode", -1, ini) == -1) {
        _snwprintf(bak, MAX_PATH, L"%ls.old", ini);
        CopyFileW(ini, bak, FALSE);
        DeleteFileW(ini);
        exists = 0;
    }
    if (!exists) {
        FILE *f = _wfopen(ini, L"wb");
        if (f) { fputs(DEFAULT_INI, f); fclose(f); }
    }
    cfg.hw_mode = GetPrivateProfileIntW(L"Audio", L"HardwareMode", 1, ini) != 0;
    cfg.surround_front_fix = GetPrivateProfileIntW(L"Audio", L"SurroundFrontFix", 1, ini) != 0;
    cfg.spatial_atmos = GetPrivateProfileIntW(L"Audio", L"SpatialAtmos", 0, ini) != 0;
    {
        wchar_t mode_buf[64] = {0};
        wchar_t sofa_buf[MAX_PATH] = {0};
        wcsncpy(g_sh_dir, ini, MAX_PATH - 1);
        { wchar_t *sl = wcsrchr(g_sh_dir, L'\\'); if (sl) *(sl + 1) = L'\0'; }
        GetPrivateProfileStringW(L"Audio", L"SteamHRTFSofa", L"", sofa_buf, MAX_PATH, ini);
        if (sofa_buf[0]) WideCharToMultiByte(CP_UTF8, 0, sofa_buf, -1, g_sh_sofa, MAX_PATH, NULL, NULL);
        GetPrivateProfileStringW(L"Audio", L"OutputMode", L"Auto", mode_buf, 64, ini);
        if (_wcsicmp(mode_buf, L"SteamHRTF") == 0 || _wcsicmp(mode_buf, L"SteamAudio") == 0 ||
            _wcsicmp(mode_buf, L"Steam") == 0 || _wcsicmp(mode_buf, L"HRTF") == 0 || wcscmp(mode_buf, L"3") == 0) {
            cfg.spatial_atmos = 0;
            cfg.hrtf_on = 1;
        } else if (_wcsicmp(mode_buf, L"Headphones") == 0 || _wcsicmp(mode_buf, L"Headphone") == 0 || wcscmp(mode_buf, L"2") == 0)
            atmos_set_output_mode(ATMOS_MODE_HEADPHONES);
        else if (_wcsicmp(mode_buf, L"HomeTheater") == 0 || _wcsicmp(mode_buf, L"Speakers") == 0 || wcscmp(mode_buf, L"1") == 0)
            atmos_set_output_mode(ATMOS_MODE_HOME_THEATER);
        else
            atmos_set_output_mode(ATMOS_MODE_AUTO);
    }
    atmos_set_height_gain(GetPrivateProfileIntW(L"Audio", L"HeightAmbience", 65, ini) / 100.0f);
    atmos_set_center_fill(GetPrivateProfileIntW(L"Audio", L"CenterFill", 18, ini) / 100.0f);
    {
        wchar_t fbuf[64] = {0};
        GetPrivateProfileStringW(L"Audio", L"DynamicGainDb", L"0", fbuf, 64, ini);
        atmos_set_dyn_gain_db((float)_wtof(fbuf));
        GetPrivateProfileStringW(L"Audio", L"BedGainDb", L"0", fbuf, 64, ini);
        atmos_set_bed_gain_db((float)_wtof(fbuf));
        GetPrivateProfileStringW(L"Audio", L"TurnSmoothingMs", L"0", fbuf, 64, ini);
        cfg.turn_smooth_ms = (float)_wtof(fbuf);
        atmos_set_turn_smooth_ms(cfg.turn_smooth_ms);
    }
    cfg.steam_air_shelf = GetPrivateProfileIntW(L"Audio", L"SteamHRTFAirShelf", 1, ini) != 0;
    if (!cfg.hrtf_on)
        cfg.hrtf_on = cfg.spatial_atmos ? 0 : (GetPrivateProfileIntW(L"Audio", L"HRTF", 0, ini) != 0);

    /* Valores fixos: comportamento do BioShock original (sem opcoes) */
    cfg.reverb_on = 1;
    cfg.hw_dry = 1;              /* som direto 1.0 nas zonas com reverb (como a versao 3.0; dry x2 deixava o reverb fraco) */
    cfg.reverb_level_db = 0.0f;
    cfg.connect_filter = 0;
    cfg.curve = 1.0f;
    cfg.zone_weight = 1.0f;
    cfg.door_weight = 1.0f;
    cfg.geom_occl = 1.0f;
    cfg.min_radius = 0.0f;
    cfg.zone_fallback = 0;       /* som sem passagem ate o ouvinte fica mudo, como no original */
    cfg.zone_table = 1;
    cfg.sw_channels = 256;
    cfg.virt_channels = 256;
    cfg.vorbis_codecs = 128;
    cfg.log_samples = 0;
    cfg.log_maxdist = 800.0f;
#ifdef BRAF_DIAG
    cfg.log_file = 1;
#else
    cfg.log_file = GetPrivateProfileIntW(L"Debug", L"LogFile", 0, ini) != 0;
#endif
    cfg.hw_streams = 0;
    cfg.stream2d_full = 1;
    /* No modo hardware o mixer de software do FMOD 4.07 do original era estereo (saida OpenAL) */
    cfg.spk_from_windows = cfg.hw_mode ? 0 : 1;
}

/* ------------------------------------------------------ FMOD Ex 4.44 */

#define ADV_SIZE 0x6c          /* sizeof(FMOD_ADVANCEDSETTINGS) no 4.44 */

typedef struct { void *instance; void *plugindata; unsigned short speakermask; } DspState;
typedef int (__stdcall *DspCreate_t)(DspState *);
typedef int (__stdcall *DspRead_t)(DspState *, float *, float *, unsigned, int, int);

typedef struct {               /* FMOD_DSP_DESCRIPTION (4.44) */
    char name[32];
    unsigned version;
    int channels;
    DspCreate_t create, release, reset;
    DspRead_t read;
    void *setposition;
    int numparameters;
    void *paramdesc, *setparameter, *getparameter, *config;
    int configwidth, configheight;
    void *userdata;
} DspDesc;

typedef int (__stdcall *SysInit_t)(void *, int, unsigned, void *);
typedef int (__stdcall *SysInt_t)(void *, int);
typedef int (__stdcall *ObjPtr_t)(void *, void *);
typedef int (__stdcall *ObjPtr2_t)(void *, void *, void *);
typedef int (__stdcall *ObjNameLen_t)(void *, char *, int);
typedef int (__stdcall *ChVol_t)(void *, float);
typedef int (__stdcall *SysFmt_t)(void *, int *, int *, int *, int *, int *, int *);
typedef int (__stdcall *AddPoly_t)(void *, float, float, int, int, const void *, int *);

static SysInit_t o_init;
static ChVol_t o_setVolume;
static AddPoly_t o_addPolygon;
static SysInt_t p_setSoftwareChannels;
static ObjPtr_t p_getAdvanced, p_setAdvanced, p_getCurrentSound;
static ObjPtr2_t p_createDSP, p_cgAddDSP, p_get3DOcclusion;
static ObjNameLen_t p_soundGetName;
static SysFmt_t p_getSoftwareFormat;

static void *g_sys;
static int g_rate = 48000;
static volatile LONG g_polys;
static double g_poly_direct_sum;

/* ------------------------------------------------- freeverb (Jezar) */
/* O mesmo algoritmo do FMOD_DSP_TYPE_REVERB do FMOD antigo usado pelo
   BioShock original. Parametros 0..1: roomsize, damp, wet, dry, width, mode. */

#define NCOMB 8
#define NALLP 4
static const int COMB_TUNING[NCOMB] = { 1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617 };
static const int ALLP_TUNING[NALLP] = { 556, 441, 341, 225 };
#define STEREO_SPREAD 23

typedef struct { float *buf; int size, idx; float store; } Comb;
typedef struct { float *buf; int size, idx; } Allp;

typedef struct {
    Comb cl[NCOMB], cr[NCOMB];
    Allp al[NALLP], ar[NALLP];
    float p[6];
    float gain, fb, damp1, damp2, wet1, wet2, dry, wet_ramp;
    int zone;
    float atmos_reverb_in[2048];
    unsigned atmos_reverb_len;
} Verb;

static Verb *g_pending_verb;
static Verb *g_zone_verbs[16];

static int scaled(int n)
{
    int v = (int)((double)n * g_rate / 44100.0 + 0.5);
    return v < 1 ? 1 : v;
}

static Verb *verb_new(const float p[6], int zone)
{
    Verb *v = (Verb *)calloc(1, sizeof *v);
    float wet, width, room, damp;
    int i;
    if (!v) return NULL;
    for (i = 0; i < NCOMB; i++) {
        v->cl[i].size = scaled(COMB_TUNING[i]);
        v->cr[i].size = scaled(COMB_TUNING[i] + STEREO_SPREAD);
        v->cl[i].buf = (float *)calloc(v->cl[i].size, sizeof(float));
        v->cr[i].buf = (float *)calloc(v->cr[i].size, sizeof(float));
    }
    for (i = 0; i < NALLP; i++) {
        v->al[i].size = scaled(ALLP_TUNING[i]);
        v->ar[i].size = scaled(ALLP_TUNING[i] + STEREO_SPREAD);
        v->al[i].buf = (float *)calloc(v->al[i].size, sizeof(float));
        v->ar[i].buf = (float *)calloc(v->ar[i].size, sizeof(float));
    }
    memcpy(v->p, p, sizeof v->p);
    v->zone = zone;
    room = clampf(p[0], 0, 1); damp = clampf(p[1], 0, 1);
    wet = clampf(p[2], 0, 1) * 3.0f * powf(10.0f, cfg.reverb_level_db / 20.0f);
    width = clampf(p[4], 0, 1);
    if (p[5] >= 0.5f) {               /* freeze */
        v->fb = 1.0f; v->damp1 = 0; v->gain = 0;
    } else {
        v->fb = room * 0.28f + 0.7f; v->damp1 = damp * 0.4f; v->gain = 0.015f;
    }
    v->damp2 = 1.0f - v->damp1;
    v->wet1 = wet * (width / 2 + 0.5f);
    v->wet2 = wet * ((1 - width) / 2);
    /* Como no FMOD do original (revmodel::setdry): parametro limitado a 0..1 e
       multiplicado por 2, sem limite depois (dry 0.80 -> som direto x1.6) */
    v->dry = clampf(p[3], 0.0f, 1.0f) * 2.0f;
    /* No original com aceleracao de hardware (placa com EAX), o reverb e feito pela placa:
       o som direto segue em 1.0 e so o eco e somado. O dry x2 acima so existe no modo software. */
    if (cfg.hw_dry) v->dry = 1.0f;
    return v;
}

static void verb_free(Verb *v)
{
    int i;
    if (!v) return;
    for (i = 0; i < NCOMB; i++) { free(v->cl[i].buf); free(v->cr[i].buf); }
    for (i = 0; i < NALLP; i++) { free(v->al[i].buf); free(v->ar[i].buf); }
    free(v);
}

static inline float comb_run(Comb *c, float in, float fb, float d1, float d2)
{
    float out = c->buf[c->idx];
    c->store = out * d2 + c->store * d1;
    if (fabsf(c->store) < 1e-20f) c->store = 0;
    c->buf[c->idx] = in + c->store * fb;
    if (++c->idx >= c->size) c->idx = 0;
    return out;
}

static inline float allp_run(Allp *a, float in)
{
    float b = a->buf[a->idx], out = b - in;
    if (fabsf(b) < 1e-20f) b = 0;
    a->buf[a->idx] = in + b * 0.5f;
    if (++a->idx >= a->size) a->idx = 0;
    return out;
}

static int __stdcall verb_create(DspState *st)
{
    st->plugindata = g_pending_verb;
    return 0;
}

static int __stdcall verb_release(DspState *st)
{
    Verb *v = (Verb *)st->plugindata;
    if (v && v->zone > 0 && v->zone < 16 && g_zone_verbs[v->zone] == v)
        g_zone_verbs[v->zone] = NULL;
    verb_free(v);
    st->plugindata = NULL;
    return 0;
}

static volatile LONG g_verb_reads;

static int __stdcall verb_read(DspState *st, float *in, float *out, unsigned len, int inch, int outch)
{
    Verb *v = (Verb *)st->plugindata;
    unsigned n;
    int c, i, nch = inch < outch ? inch : outch;
    if (!v || nch <= 0) {
        if (in != out) memcpy(out, in, (size_t)len * outch * sizeof(float));
        return 0;
    }
    if (g_verb_reads < 4 && InterlockedIncrement(&g_verb_reads) <= 3)
        logf_("freeverb zona %d processando (%u amostras, %d canais)", v->zone, len, inch);
    for (n = 0; n < len; n++) {
        const float *pi = in + (size_t)n * inch;
        float *po = out + (size_t)n * outch;
        float L = isfinite(pi[0]) ? pi[0] : 0.0f;
        float R = (inch > 1 && isfinite(pi[1])) ? pi[1] : L;
        float extra_wet = 0.0f;
        if (n < v->atmos_reverb_len) {
            extra_wet = v->atmos_reverb_in[n];
            v->atmos_reverb_in[n] = 0.0f;
        }
        float x = (L + R + extra_wet) * v->gain, ol = 0, orr = 0;
        for (i = 0; i < NCOMB; i++) {
            ol += comb_run(&v->cl[i], x, v->fb, v->damp1, v->damp2);
            orr += comb_run(&v->cr[i], x, v->fb, v->damp1, v->damp2);
        }
        for (i = 0; i < NALLP; i++) {
            ol = allp_run(&v->al[i], ol);
            orr = allp_run(&v->ar[i], orr);
        }
        /* Fade in the new room return without changing the direct voice. */
        v->wet_ramp += (1.0f - v->wet_ramp) * 0.0007f;
        po[0] = (ol * v->wet1 + orr * v->wet2) * v->wet_ramp + L * v->dry;
        if (outch > 1) po[1] = (orr * v->wet1 + ol * v->wet2) * v->wet_ramp + R * v->dry;
        /* FMOD 4.07: so os canais 0 e 1 passam pelo freeverb; os outros (centro, LFE,
           traseiros) sao copiados sem mudanca (memcpy antes do processreplace) */
        for (c = 2; c < outch; c++) po[c] = (c < inch && isfinite(pi[c])) ? pi[c] : 0.0f;
    }
    if (v->atmos_reverb_len > len) {
        memset(v->atmos_reverb_in + len, 0, (size_t)(v->atmos_reverb_len - len) * sizeof(float));
    }
    v->atmos_reverb_len = 0;
    return 0;
}

static DspDesc g_verb_desc = {
    "BioShock Freeverb", 0x00010000, 0,
    verb_create, verb_release, NULL, verb_read, NULL,
    0, NULL, NULL, NULL, NULL, 0, 0, NULL };

/* Modo hardware: as streams mono (vozes) tocavam na placa (OpenAL da X-Fi), que
   poe a fonte centralizada em nivel cheio nos dois lados; o mixer de software do
   FMOD usa pan de potencia constante (0.707 no centro). Ganho de 0.707 -> 1.0. */
static int __stdcall gain_read(DspState *st, float *in, float *out, unsigned len, int inch, int outch)
{
    unsigned i, n = len * (unsigned)outch;
    (void)st;
    if (inch != outch) { memcpy(out, in, (size_t)len * outch * sizeof(float)); return 0; }
    for (i = 0; i < n; i++) out[i] = in[i] * g_hw_gain;
    return 0;
}
static DspDesc g_gain_desc = {
    "BioShock X-Fi voice level", 0x00010000, 0,
    NULL, NULL, NULL, gain_read, NULL,
    0, NULL, NULL, NULL, NULL, 0, 0, NULL };

/* ------------------------------------------------------ hooks do FMOD */

/* Canais do formato de mixagem do Windows (dispositivo padrao de saida).
   O FMOD 4.07 do original, na saida WASAPI, abre o dispositivo com esse numero
   de canais e posiciona os sons 3D nesse layout (5.1 num Windows em 5.1), mesmo
   com o jogo pedindo estereo. O FMOD 4.44 obedece ao estereo pedido. */
static const GUID AF_CLSID_MMDE = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID AF_IID_MMDE = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID AF_IID_AC = { 0x1CB9AD4C, 0xDBFA, 0x4c32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
#define AFVT(o, i) ((*(void ***)(o))[i])
static int windows_mix_channels(void)
{
    typedef HRESULT (__stdcall *CoInit_t)(void *, DWORD);
    typedef HRESULT (__stdcall *CoCreate_t)(REFCLSID, void *, DWORD, REFIID, void **);
    typedef void (__stdcall *CoUninit_t)(void);
    typedef void (__stdcall *CoFree_t)(void *);
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    CoInit_t ci = ole ? (CoInit_t)GetProcAddress(ole, "CoInitializeEx") : NULL;
    CoCreate_t cc = ole ? (CoCreate_t)GetProcAddress(ole, "CoCreateInstance") : NULL;
    CoUninit_t cu = ole ? (CoUninit_t)GetProcAddress(ole, "CoUninitialize") : NULL;
    CoFree_t cf = ole ? (CoFree_t)GetProcAddress(ole, "CoTaskMemFree") : NULL;
    void *en = NULL, *dev = NULL, *ac = NULL;
    WAVEFORMATEX *mf = NULL;
    int ch = 0;
    HRESULT hi;
    if (!ci || !cc || !cu || !cf) return 0;
    hi = ci(NULL, 0 /* COINIT_MULTITHREADED */);
    if (cc(&AF_CLSID_MMDE, NULL, CLSCTX_ALL, &AF_IID_MMDE, &en) == 0 && en) {
        if (((HRESULT (__stdcall *)(void *, int, int, void **))AFVT(en, 4))(en, 0 /* eRender */, 0 /* eConsole */, &dev) == 0 && dev) {
            if (((HRESULT (__stdcall *)(void *, REFIID, DWORD, void *, void **))AFVT(dev, 3))(dev, &AF_IID_AC, CLSCTX_ALL, NULL, &ac) == 0 && ac) {
                if (((HRESULT (__stdcall *)(void *, WAVEFORMATEX **))AFVT(ac, 8))(ac, &mf) == 0 && mf) { ch = mf->nChannels; cf(mf); }
                ((ULONG (__stdcall *)(void *))AFVT(ac, 2))(ac);
            }
            ((ULONG (__stdcall *)(void *))AFVT(dev, 2))(dev);
        }
        ((ULONG (__stdcall *)(void *))AFVT(en, 2))(en);
    }
    if (hi == S_OK || hi == S_FALSE) cu();
    return ch;
}

static int g_spkmode = -1;

/* FMOD 4.07 (original), ChannelSoftware::set3DAttributes: cada alto-falante = nivel 3D * pan level
   + (1 - pan level) * nivel de alto-falante do canal, que comeca em 1.0. Os sons que o jogo toca como
   3D com set3DPanLevel(0) (radio do Atlas/Langford e outros) saem com 1.0 na frente esq/dir.
   No 4.07 o set3DPanLevel refaz os niveis por esse caminho mesmo em canal 2D (streams 2D do jogo,
   como o radio, recebem set3DPanLevel(0) e saem com 1.0); canais 2D sem essa chamada ficam no pan
   central. O FMOD 4.44 usa o pan central (0.707 em cada lado) e ignora o pan level em canal 2D, a
   menos que o canal tenha um speakermix: ao receber set3DPanLevel < 1, o canal mono ganha o
   speakermix frente esq/dir 1.0, como no 4.07. Medido no original: so a frente esq/dir chega a saida. */
typedef int (__stdcall *SndMode_t)(void *, unsigned *);
typedef int (__stdcall *SndFmt_t)(void *, int *, int *, int *, int *);
typedef int (__stdcall *ChMix_t)(void *, float, float, float, float, float, float, float, float);
typedef int (__stdcall *ChPl_t)(void *, float);
static ChPl_t o_set3DPanLevel;
static SndMode_t p_chGetMode;
static SndFmt_t p_sndGetFormat;
static ChMix_t p_chSpeakerMix;
static LONG g_mix_logs;
static void mix407(void *ch, const char *why)
{
    unsigned mode = 0;
    void *snd = NULL;
    int ty, fm, nch = 0, bits;
    if (!ch || g_spkmode < 2 || (g_spkmode == 2 && !cfg.hw_mode) || !p_chGetMode || !p_sndGetFormat || !p_chSpeakerMix || !p_getCurrentSound) return;
    if (p_chGetMode(ch, &mode)) return;
    if (p_getCurrentSound(ch, (void *)&snd) || !snd) return;
    if (p_sndGetFormat(snd, &ty, &fm, &nch, &bits) || nch != 1) return;
    {
        /* canal 3D: niveis do 4.07 = 1.0 em FL..BR (SL/SR 0: no 5.1 o FMOD 4.44 soma SL/SR em BL/BR).
           Em som 3D puro (pan level 1) isso e o padrao e nao muda nada, inclusive o LFE.
           canal 2D (radio): so frente esq/dir 1.0, como medido na saida do original. */
        int d3 = (mode & 0x10) != 0;
        /* estereo (modo hardware do original: o mixer de software do 4.07 era estereo):
           so frente esq/dir 1.0 */
        int r2 = d3 && g_spkmode >= 3
            ? (cfg.surround_front_fix
                ? p_chSpeakerMix(ch, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f)
                : p_chSpeakerMix(ch, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0, 0))
            : p_chSpeakerMix(ch, 1.0f, 1.0f, 0, 0, 0, 0, 0, 0);
        if (InterlockedIncrement(&g_mix_logs) <= 60) {
            char nm[64] = "";
            if (p_soundGetName) p_soundGetName(snd, nm, sizeof nm);
            logf_("%s canal %s mono \"%s\" (%s): niveis de alto-falante do FMOD 4.07 (modo 0x%08x, FMOD_RESULT %d)", r2 ? "ERRO:" : "[ok]", (mode & 0x10) ? "3D" : "2D", nm, why, mode, r2);
        }
    }
}
typedef struct { float x, y, z; } FmodVec;
typedef int (__stdcall *SysListen_t)(void *, int, const FmodVec *, const FmodVec *, const FmodVec *, const FmodVec *);
typedef int (__stdcall *Ch3DAttr_t)(void *, const FmodVec *, const FmodVec *);
typedef int (__stdcall *SysPlay_t)(void *, int, void *, int, void **);
typedef int (__stdcall *ChPlayQ_t)(void *, unsigned char *);
typedef int (__stdcall *ChSetCG_t)(void *, void *);
static SysListen_t o_set3DListener;
static Ch3DAttr_t o_set3DAttr;
static SysPlay_t o_playSound;
static ChSetCG_t o_hrtfSetCG;
static ObjPtr2_t p_hrtfCreateCG;
static ObjPtr_t p_hrtfCgAddGroup, p_hrtfGetMasterCG;
static ChPlayQ_t p_hrtfChIsPlaying;
static FmodVec g_lpos, g_lfwd, g_lup;
static volatile int g_lpos_valid;
static LONG g_play_logs, g_near_logs, g_hrtf_logs;

/* ---- Per-source 3D Spherical HRTF (Woodworth ITD + Brown-Duda ILD + Pinna Elevation) ---- */
#define HRTF_SLOTS ATMOS_MAX_VOICES
#define HRTF_DLY_N 64

typedef struct {
    void *cg;
    void *dsp;
    void *ch;
    volatile float px, py, pz;
    volatile float pan_level;
    float cur_gain, bed_send;
    volatile int pos_valid;
    volatile int zone;
    float dly[HRTF_DLY_N];
    int wpos;
    float cur_dL, cur_dR;
    float shLx1, shLy1, shRx1, shRy1;
    float bqLx1, bqLx2, bqLy1, bqLy2;
    float bqRx1, bqRx2, bqRy1, bqRy2;
    SteamHrtfVoice sh_v;
} HrtfSlot;

static HrtfSlot g_hrtf[HRTF_SLOTS];
static CRITICAL_SECTION g_hrtf_cs;
static volatile int g_hrtf_ready;
static volatile int g_atmos_on;
static int g_pool_slots = HRTF_SLOTS;
static int g_hrtf_init_idx;

static int __stdcall atmos_bed_dsp_read(DspState *st, float *in, float *out, unsigned len, int inch, int outch)
{
    (void)st;
    if (g_atmos_on && atmos_is_active()) {
        atmos_push_bed(in, len, inch);
        if (len > 0 && outch > 0)
            memset(out, 0, (size_t)len * (size_t)outch * sizeof(float));
        return 0;
    }
    if (in != out && len > 0 && outch > 0)
        memcpy(out, in, (size_t)len * (size_t)outch * sizeof(float));
    return 0;
}

static DspDesc g_atmos_bed_desc = {
    "BioShock Spatial Atmos Bed", 0x00010000, 0,
    NULL, NULL, NULL, atmos_bed_dsp_read, NULL,
    0, NULL, NULL, NULL, NULL, 0, 0, NULL };

static int __stdcall steam_master_dsp_read(DspState *st, float *in, float *out, unsigned len, int inch, int outch)
{
    (void)st;
    if (in != out && len > 0 && outch > 0)
        memcpy(out, in, (size_t)len * (size_t)outch * sizeof(float));
    if (g_sh_ok && out && len > 0 && outch >= 2)
        steam_hrtf_master_process(&g_sh_master, out, len, outch);
    return 0;
}

static DspDesc g_steam_master_desc = {
    "BioShock SteamHRTF Master", 0x00010000, 0,
    NULL, NULL, NULL, steam_master_dsp_read, NULL,
    0, NULL, NULL, NULL, NULL, 0, 0, NULL };

static int __stdcall hrtf_create(DspState *st)
{
    int idx = g_hrtf_init_idx;
    if (idx >= 0 && idx < HRTF_SLOTS) st->plugindata = &g_hrtf[idx];
    return 0;
}

static int __stdcall hrtf_release(DspState *st)
{
    st->plugindata = NULL;
    return 0;
}

static int __stdcall hrtf_dsp_read(DspState *st, float *in, float *out, unsigned len, int inch, int outch)
{
    HrtfSlot *s = (HrtfSlot *)st->plugindata;
    unsigned n;
    if (!s || inch < 1 || outch < 2) {
        if (in != out && len > 0 && outch > 0)
            memcpy(out, in, (size_t)len * (size_t)outch * sizeof(float));
        return 0;
    }

    if (g_atmos_on && atmos_is_active()) {
        int slot_idx = (int)(s - g_hrtf);
        float sx = 0.0f, sy = 0.0f, sz = -1.5f;
        int valid = 0;
        if (s->pos_valid && g_lpos_valid && s->pan_level > 0.01f) {
            FmodVec lp = g_lpos, lf = g_lfwd, lu = g_lup;
            float fl = sqrtf(lf.x * lf.x + lf.y * lf.y + lf.z * lf.z);
            float ul = sqrtf(lu.x * lu.x + lu.y * lu.y + lu.z * lu.z);
            if (fl > 1e-4f && ul > 1e-4f) {
                lf.x /= fl; lf.y /= fl; lf.z /= fl;
                lu.x /= ul; lu.y /= ul; lu.z /= ul;
                float rx = lu.y * lf.z - lu.z * lf.y;
                float ry = lu.z * lf.x - lu.x * lf.z;
                float rz = lu.x * lf.y - lu.y * lf.x;
                float rl = sqrtf(rx * rx + ry * ry + rz * rz);
                if (rl > 1e-4f) {
                    rx /= rl; ry /= rl; rz /= rl;
                    float dx = s->px - lp.x, dy = s->py - lp.y, dz = s->pz - lp.z;
                    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                    /* Smoothstep blend from front-center (dist<=12 UU) to full 3D (dist>=50 UU)
                       on a tight 1.0m..1.8m dome sphere for crisp Atmos height separation */
                    float t = clampf((dist - 12.0f) / 38.0f, 0.0f, 1.0f);
                    t = t * t * (3.0f - 2.0f * t);
                    float dm = clampf(dist * 0.012f, 1.0f, 1.8f);
                    float scale = (dist > 1e-4f) ? (dm / dist) : 0.0f;
                    float tx = (dx * rx + dy * ry + dz * rz) * scale;
                    float ty = (dx * lu.x + dy * lu.y + dz * lu.z) * scale;
                    float tz = -(dx * lf.x + dy * lf.y + dz * lf.z) * scale;
                    sx = tx * t;
                    sy = ty * t;
                    sz = -1.5f * (1.0f - t) + tz * t;
                    valid = 1;
                }
            }
        }
        atmos_mix_source(slot_idx, in, out, len, inch, outch, sx, sy, sz, valid,
                         1.0f, &s->cur_gain, &s->bed_send);
        /* Restore full BioShock 1 zone Freeverb wet reverb on 3D Atmos objects:
           atmos_mix_source attenuated FMOD's dry out to ~0.08 so the dynamic object
           carries the dry voice; feed the exact missing wet-only send (1.414 - 2*sg)
           into this zone's Freeverb comb bank (runs next on the same FMOD mixer thread). */
        {
            int z = s->zone;
            if (z > 0 && z < 16 && g_zone_verbs[z]) {
                float wet_comp = 1.41421356f - 2.0f * s->bed_send;
                if (wet_comp > 0.01f) {
                    Verb *zv = g_zone_verbs[z];
                    unsigned nmax = len < 2048 ? len : 2048;
                    for (n = 0; n < nmax; n++) {
                        float raw = in[(size_t)n * (size_t)inch];
                        if (isfinite(raw)) zv->atmos_reverb_in[n] += raw * wet_comp;
                    }
                    if (nmax > zv->atmos_reverb_len) zv->atmos_reverb_len = nmax;
                }
            }
        }
        return 0;
    }

    float sr = (float)(g_rate > 8000 ? g_rate : 48000);
    float pan = s->pan_level;

    /* Valve Steam Audio 4.8.1 Measured Binaural HRTF (replaces analytic Woodworth/Brown-Duda when phonon.dll is loaded) */
    if (g_sh_ok && s->sh_v.fx) {
        float dx_u = 0.0f, dy_u = 0.0f, dz_u = -1.0f;
        float blend = 0.0f;
        if (s->pos_valid && g_lpos_valid && pan > 0.01f) {
            FmodVec lp = g_lpos, lf = g_lfwd, lu = g_lup;
            float fl = sqrtf(lf.x * lf.x + lf.y * lf.y + lf.z * lf.z);
            float ul = sqrtf(lu.x * lu.x + lu.y * lu.y + lu.z * lu.z);
            if (fl > 1e-4f && ul > 1e-4f) {
                lf.x /= fl; lf.y /= fl; lf.z /= fl;
                lu.x /= ul; lu.y /= ul; lu.z /= ul;
                float rx = lu.y * lf.z - lu.z * lf.y;
                float ry = lu.z * lf.x - lu.x * lf.z;
                float rz = lu.x * lf.y - lu.y * lf.x;
                float rl = sqrtf(rx * rx + ry * ry + rz * rz);
                if (rl > 1e-4f) {
                    rx /= rl; ry /= rl; rz /= rl;
                    float ddx = s->px - lp.x, ddy = s->py - lp.y, ddz = s->pz - lp.z;
                    float dist = sqrtf(ddx * ddx + ddy * ddy + ddz * ddz);
                    /* Smoothstep near-field blend (12..50 UU) matching Atmos — zero hard pop at threshold! */
                    if (dist > 1e-4f) {
                        float t = clampf((dist - 12.0f) / 38.0f, 0.0f, 1.0f);
                        t = t * t * (3.0f - 2.0f * t);
                        if (t > 0.001f) {
                            dx_u = (ddx * rx + ddy * ry + ddz * rz) / dist;
                            dy_u = (ddx * lu.x + ddy * lu.y + ddz * lu.z) / dist;
                            dz_u = -(ddx * lf.x + ddy * lf.y + ddz * lf.z) / dist;
                            blend = clampf(pan * t, 0.0f, 1.0f);
                        }
                    }
                }
            }
        }
        float mono_blk[512], lr_blk[1024];
        unsigned off = 0;
        while (off < len) {
            unsigned blk = len - off;
            if (blk > 512) blk = 512;
            for (n = 0; n < blk; n++) mono_blk[n] = in[(size_t)(off + n) * (size_t)inch];
            steam_hrtf_voice_process(&g_sh, &s->sh_v, mono_blk, lr_blk, blk, dx_u, dy_u, dz_u, blend, 1.0f, 0);
            for (n = 0; n < blk; n++) {
                float oL = lr_blk[n * 2 + 0], oR = lr_blk[n * 2 + 1];
                float *po = out + (size_t)(off + n) * (size_t)outch;
                po[0] = steam_hrtf_soft_clip(oL, 0.88f, 0.98f);
                po[1] = steam_hrtf_soft_clip(oR, 0.88f, 0.98f);
                { int c; for (c = 2; c < outch; c++) po[c] = 0.0f; }
            }
            off += blk;
        }
        return 0;
    }

    float tgt_dL = 0.0f, tgt_dR = 0.0f;
    float gL = 1.0f, gR = 1.0f;         /* broadband ILD */
    float aL = 1.0f, aR = 1.0f;         /* Brown-Duda head-shadow alpha [0.14..1.0] */
    float back_att = 1.0f;              /* high-freq rear pinna shadow */
    float notch_hz = 8000.0f, notch_db = 0.0f;
    int active = (s->pos_valid && g_lpos_valid && pan > 0.01f);

    if (active) {
        FmodVec lp = g_lpos, lf = g_lfwd, lu = g_lup;
        float fl = sqrtf(lf.x * lf.x + lf.y * lf.y + lf.z * lf.z);
        float ul = sqrtf(lu.x * lu.x + lu.y * lu.y + lu.z * lu.z);
        if (fl > 1e-4f && ul > 1e-4f) {
            lf.x /= fl; lf.y /= fl; lf.z /= fl;
            lu.x /= ul; lu.y /= ul; lu.z /= ul;
            /* FMOD left-handed: right = cross(up, fwd) */
            float rx = lu.y * lf.z - lu.z * lf.y;
            float ry = lu.z * lf.x - lu.x * lf.z;
            float rz = lu.x * lf.y - lu.y * lf.x;
            float rl = sqrtf(rx * rx + ry * ry + rz * rz);
            if (rl > 1e-4f) {
                rx /= rl; ry /= rl; rz /= rl;
                float dx = s->px - lp.x, dy = s->py - lp.y, dz = s->pz - lp.z;
                float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                if (dist >= 25.0f) {
                    float lx = (dx * rx + dy * ry + dz * rz) / dist; /* +right, -left */
                    float ly = (dx * lu.x + dy * lu.y + dz * lu.z) / dist; /* +up, -down */
                    float lz = (dx * lf.x + dy * lf.y + dz * lf.z) / dist; /* +front, -back */
                    float lat = clampf(lx, -1.0f, 1.0f);
                    float th = asinf(lat);
                    /* Woodworth spherical-head ITD (a/c = 0.0002551s) */
                    float itd_samp = 0.0002551f * sr * (fabsf(th) + sinf(fabsf(th))) * pan;
                    if (itd_samp > (float)(HRTF_DLY_N - 4)) itd_samp = (float)(HRTF_DLY_N - 4);
                    if (lat > 0.0f) { tgt_dL = itd_samp; tgt_dR = 0.0f; }
                    else            { tgt_dL = 0.0f; tgt_dR = itd_samp; }
                    /* Broadband ILD + Brown-Duda head-shadow alpha per ear */
                    gR = clampf(1.0f + 0.15f * lat * pan - (lat < 0.0f ? -0.55f * lat * pan : 0.0f), 0.30f, 1.15f);
                    gL = clampf(1.0f - 0.15f * lat * pan - (lat > 0.0f ?  0.55f * lat * pan : 0.0f), 0.30f, 1.15f);
                    aR = clampf(1.0f + 0.65f * (lat - 1.0f) * pan, 0.14f, 1.0f);
                    aL = clampf(1.0f + 0.65f * (-lat - 1.0f) * pan, 0.14f, 1.0f);
                    if (lz < 0.0f) back_att = 1.0f + 0.50f * lz * pan;
                    float elev = asinf(clampf(ly, -1.0f, 1.0f));
                    float en = elev * (2.0f / 3.14159265f);
                    notch_hz = 7800.0f + en * (en > 0.0f ? 3600.0f : 2600.0f);
                    if (notch_hz > sr * 0.42f) notch_hz = sr * 0.42f;
                    notch_db = -8.0f * pan * (0.35f + 0.65f * fabsf(en));
                }
            }
        }
    }

    /* 1st-order Brown-Duda head-shadow shelving coefficients (fc ~ 1.3 kHz) */
    float k_sh = 1.0f / tanf(3.14159265f * 1300.0f / sr);
    float inv_sh = 1.0f / (1.0f + k_sh);
    float b0L = (aL * back_att + k_sh) * inv_sh, b1L = (aL * back_att - k_sh) * inv_sh;
    float b0R = (aR * back_att + k_sh) * inv_sh, b1R = (aR * back_att - k_sh) * inv_sh;
    float a1_sh = (1.0f - k_sh) * inv_sh;

    /* 2nd-order peaking/notch biquad for vertical elevation pinna cue */
    float A = powf(10.0f, notch_db / 40.0f);
    float w0 = 2.0f * 3.14159265f * notch_hz / sr;
    float cw = cosf(w0), sw = sinf(w0);
    float q_alpha = sw / (2.0f * 2.0f);
    float pb0 = 1.0f + q_alpha * A, pb1 = -2.0f * cw, pb2 = 1.0f - q_alpha * A;
    float pa0 = 1.0f + q_alpha / A, pa1 = -2.0f * cw, pa2 = 1.0f - q_alpha / A;
    float ip0 = 1.0f / pa0;
    pb0 *= ip0; pb1 *= ip0; pb2 *= ip0; pa1 *= ip0; pa2 *= ip0;

    float cur_dL = s->cur_dL, cur_dR = s->cur_dR;
    int wp = s->wpos;
    float shLx1 = s->shLx1, shLy1 = s->shLy1, shRx1 = s->shRx1, shRy1 = s->shRy1;
    float bqLx1 = s->bqLx1, bqLx2 = s->bqLx2, bqLy1 = s->bqLy1, bqLy2 = s->bqLy2;
    float bqRx1 = s->bqRx1, bqRx2 = s->bqRx2, bqRy1 = s->bqRy1, bqRy2 = s->bqRy2;

    for (n = 0; n < len; n++) {
        float x = in[(size_t)n * (size_t)inch];
        s->dly[wp] = x;

        cur_dL += (tgt_dL - cur_dL) * 0.01f;
        cur_dR += (tgt_dR - cur_dR) * 0.01f;

        /* Fractional-sample linear interpolation for ITD */
        int iL = (int)cur_dL; float fL = cur_dL - (float)iL;
        int pL0 = (wp - iL) & (HRTF_DLY_N - 1), pL1 = (wp - iL - 1) & (HRTF_DLY_N - 1);
        float dL = s->dly[pL0] + (s->dly[pL1] - s->dly[pL0]) * fL;

        int iR = (int)cur_dR; float fR = cur_dR - (float)iR;
        int pR0 = (wp - iR) & (HRTF_DLY_N - 1), pR1 = (wp - iR - 1) & (HRTF_DLY_N - 1);
        float dR = s->dly[pR0] + (s->dly[pR1] - s->dly[pR0]) * fR;

        /* Head-shadow ILD filter */
        float yL = b0L * dL + b1L * shLx1 - a1_sh * shLy1;
        shLx1 = dL; shLy1 = yL;
        float yR = b0R * dR + b1R * shRx1 - a1_sh * shRy1;
        shRx1 = dR; shRy1 = yR;

        /* Pinna elevation notch + broadband ILD */
        float oL = (pb0 * yL + pb1 * bqLx1 + pb2 * bqLx2 - pa1 * bqLy1 - pa2 * bqLy2) * gL;
        bqLx2 = bqLx1; bqLx1 = yL; bqLy2 = bqLy1; bqLy1 = oL / (gL > 0.01f ? gL : 1.0f);
        float oR = (pb0 * yR + pb1 * bqRx1 + pb2 * bqRx2 - pa1 * bqRy1 - pa2 * bqRy2) * gR;
        bqRx2 = bqRx1; bqRx1 = yR; bqRy2 = bqRy1; bqRy1 = oR / (gR > 0.01f ? gR : 1.0f);

        float *po = out + (size_t)n * (size_t)outch;
        po[0] = steam_hrtf_soft_clip(oL, 0.88f, 0.98f);
        po[1] = steam_hrtf_soft_clip(oR, 0.88f, 0.98f);
        {
            int c;
            for (c = 2; c < outch; c++) po[c] = 0.0f;
        }
        wp = (wp + 1) & (HRTF_DLY_N - 1);
    }

    s->wpos = wp; s->cur_dL = cur_dL; s->cur_dR = cur_dR;
    s->shLx1 = shLx1; s->shLy1 = shLy1; s->shRx1 = shRx1; s->shRy1 = shRy1;
    s->bqLx1 = bqLx1; s->bqLx2 = bqLx2; s->bqLy1 = bqLy1; s->bqLy2 = bqLy2;
    s->bqRx1 = bqRx1; s->bqRx2 = bqRx2; s->bqRy1 = bqRy1; s->bqRy2 = bqRy2;
    return 0;
}

static DspDesc g_hrtf_desc = {
    "BioShock 3D HRTF", 0x00010000, 0,
    hrtf_create, hrtf_release, NULL, hrtf_dsp_read, NULL,
    0, NULL, NULL, NULL, NULL, 0, 0, NULL };

static void hrtf_init_pool(void *sys)
{
    void *master = NULL;
    int i, ok = 0, limit = 32;
    if ((!cfg.hrtf_on && !g_atmos_on) || !sys || !p_hrtfCreateCG || !p_createDSP || !p_cgAddDSP || !p_hrtfCgAddGroup) return;
    if (g_atmos_on) {
        limit = ATMOS_MAX_VOICES;
        if (limit > HRTF_SLOTS) limit = HRTF_SLOTS;
        if (limit <= 0) return;
    } else if (cfg.hrtf_on) {
        g_sh_ok = steam_hrtf_init(&g_sh, g_sh_dir, g_rate > 8000 ? g_rate : 48000, g_sh_sofa);
        if (g_sh_ok) {
            if (cfg.turn_smooth_ms >= 5.0f) g_sh.turn_smooth_ms = cfg.turn_smooth_ms;
            steam_hrtf_master_init(&g_sh_master, g_rate > 8000 ? g_rate : 48000,
                                   cfg.steam_air_shelf && !g_sh.using_sofa);
            limit = 64;
            if (limit > HRTF_SLOTS) limit = HRTF_SLOTS;
            logf_("[ok] Valve Steam Audio 4.8.1 Binaural HRTF loaded (%s, airShelf=%d, slots=%d)",
                  g_sh.using_sofa ? g_sh_sofa : "MIT KEMAR", g_sh_master.air_shelf_on, limit);
        }
    }
    g_pool_slots = limit;
    if (p_hrtfGetMasterCG) p_hrtfGetMasterCG(sys, &master);
    if (g_sh_ok && master && p_createDSP && p_cgAddDSP) {
        void *mdsp = NULL, *mconn = NULL;
        if (p_createDSP(sys, &g_steam_master_desc, &mdsp) == 0 && mdsp &&
            p_cgAddDSP(master, mdsp, &mconn) == 0) {
            logf_("[ok] SteamHRTF Master air-shelf & linked stereo limiter conectado");
        }
    }
    EnterCriticalSection(&g_hrtf_cs);
    for (i = 0; i < limit; i++) {
        char nm[24];
        void *cg = NULL, *dsp = NULL, *conn = NULL;
        _snprintf(nm, sizeof nm, g_atmos_on ? "ATMOS_%02d" : "HRTF_%02d", i);
        if (p_hrtfCreateCG(sys, nm, &cg) == 0 && cg) {
            g_hrtf_init_idx = i;
            if (p_createDSP(sys, &g_hrtf_desc, &dsp) == 0 && dsp) {
                if (p_cgAddDSP(cg, dsp, &conn) == 0) {
                    if (master) p_hrtfCgAddGroup(master, cg);
                    memset(&g_hrtf[i], 0, sizeof g_hrtf[i]);
                    g_hrtf[i].cg = cg;
                    g_hrtf[i].dsp = dsp;
                    g_hrtf[i].pan_level = 1.0f;
                    if (g_sh_ok) steam_hrtf_voice_init(&g_sh, &g_hrtf[i].sh_v);
                    ok++;
                }
            }
        }
    }
    g_hrtf_init_idx = -1;
    g_hrtf_ready = (ok > 0);
    LeaveCriticalSection(&g_hrtf_cs);
    logf_("[ok] %s iniciado: %d/%d slots de canal prontos",
          g_atmos_on ? "SpatialAtmos 3D" : (g_sh_ok ? "Steam Audio 3D HRTF" : "HRTF 3D esferico (fallback)"), ok, limit);
}

static HrtfSlot *hrtf_find_slot(void *ch)
{
    int i;
    if (!g_hrtf_ready || !ch) return NULL;
    for (i = 0; i < g_pool_slots; i++)
        if (g_hrtf[i].ch == ch) return &g_hrtf[i];
    return NULL;
}

static HrtfSlot *hrtf_acquire_slot(void *ch)
{
    int i;
    HrtfSlot *slot = NULL;
    if (!g_hrtf_ready || !ch) return NULL;
    EnterCriticalSection(&g_hrtf_cs);
    for (i = 0; i < g_pool_slots; i++) {
        if (g_hrtf[i].ch == ch) { slot = &g_hrtf[i]; break; }
    }
    if (!slot) {
        for (i = 0; i < g_pool_slots; i++) {
            unsigned char playing = 0;
            if (!g_hrtf[i].cg || (g_atmos_on && atmos_obj_pending(i))) continue;
            if (!g_hrtf[i].ch || (p_hrtfChIsPlaying && (p_hrtfChIsPlaying(g_hrtf[i].ch, &playing) != 0 || !playing))) {
                slot = &g_hrtf[i];
                break;
            }
        }
    }
    if (slot) {
        if (g_atmos_on) atmos_reset_obj((int)(slot - g_hrtf));
        if (g_sh_ok) steam_hrtf_voice_request_reset(&slot->sh_v);
        slot->bed_send = 0.70f;
        slot->ch = ch;
        slot->pos_valid = 0;
        slot->zone = 0;
        slot->pan_level = 1.0f;
        slot->cur_gain = 0.0f;
        memset(slot->dly, 0, sizeof slot->dly);
        slot->shLx1 = slot->shLy1 = slot->shRx1 = slot->shRy1 = 0.0f;
        slot->bqLx1 = slot->bqLx2 = slot->bqLy1 = slot->bqLy2 = 0.0f;
        slot->bqRx1 = slot->bqRx2 = slot->bqRy1 = slot->bqRy2 = 0.0f;
        slot->cur_dL = slot->cur_dR = 0.0f;
    }
    LeaveCriticalSection(&g_hrtf_cs);
    return slot;
}

static void **g_zgroups;
static int g_nzones;

static int __stdcall hrtf_setcg_hook(void *ch, void *grp)
{
    if ((cfg.hrtf_on || g_atmos_on) && g_hrtf_ready && grp) {
        HrtfSlot *s = hrtf_find_slot(ch);
        if (s && s->cg && grp != s->cg && p_hrtfCgAddGroup) {
            int z_found = 0;
            if (g_zgroups && g_nzones > 1) {
                int zi, zk;
                for (zi = 0; zi < g_nzones && !z_found; zi++) {
                    for (zk = 0; zk < 6; zk++) {
                        if (zk != 1 && zk != 3 && g_zgroups[zi * 6 + zk] == grp) {
                            z_found = zi;
                            break;
                        }
                    }
                }
            }
            s->zone = z_found;
            p_hrtfCgAddGroup(grp, s->cg);
            return 0;
        }
    }
    return o_hrtfSetCG(ch, grp);
}

static int __stdcall listener_hook(void *sys, int listener, const FmodVec *pos, const FmodVec *vel, const FmodVec *fwd, const FmodVec *up)
{
    if (listener == 0 && pos && fwd) {
        g_lpos = *pos;
        g_lfwd = *fwd;
        if (up) g_lup = *up;
        else { g_lup.x = 0.0f; g_lup.y = 1.0f; g_lup.z = 0.0f; }
        g_lpos_valid = 1;
    }
    return o_set3DListener(sys, listener, pos, vel, fwd, up);
}

static int __stdcall set3dattr_hook(void *ch, const FmodVec *pos, const FmodVec *vel)
{
    FmodVec adj;
    if (pos && (cfg.hrtf_on || g_atmos_on) && g_hrtf_ready) {
        HrtfSlot *s = hrtf_find_slot(ch);
        if (s) {
            s->px = pos->x; s->py = pos->y; s->pz = pos->z;
            s->pos_valid = 1;
        }
    }
    if (pos && cfg.surround_front_fix && g_spkmode >= 3 && g_lpos_valid) {
        float dx = pos->x - g_lpos.x, dy = pos->y - g_lpos.y, dz = pos->z - g_lpos.z;
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        float snap = g_atmos_on ? 15.0f : 45.0f;
        if (dist < snap) {
            float flen = sqrtf(g_lfwd.x * g_lfwd.x + g_lfwd.y * g_lfwd.y + g_lfwd.z * g_lfwd.z);
            if (flen > 0.001f) {
                adj.x = g_lpos.x + (g_lfwd.x / flen) * snap;
                adj.y = g_lpos.y + (g_lfwd.y / flen) * snap;
                adj.z = g_lpos.z + (g_lfwd.z / flen) * snap;
                pos = &adj;
            }
            if (p_chSpeakerMix) p_chSpeakerMix(ch, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            if (InterlockedIncrement(&g_near_logs) <= 40) {
                float dot = dx * g_lfwd.x + dy * g_lfwd.y + dz * g_lfwd.z;
                logf_("[front-snap] 3D near-player dist=%.1f dot=%.1f -> pushed forward", dist, dot);
            }
        }
    }
    return o_set3DAttr(ch, pos, vel);
}

static int __stdcall playsound_hook(void *sys, int chidx, void *snd, int paused, void **ch_out)
{
    int r = o_playSound(sys, chidx, snd, paused, ch_out);
    if (r == 0 && ch_out && *ch_out && p_chGetMode) {
        unsigned cm = 0;
        if (p_chGetMode(*ch_out, &cm) == 0) {
            int is3d = (cm & 0x10) != 0;
            int ty = 0, fm = 0, nch = 0, bits = 0;
            if (snd && p_sndGetFormat) p_sndGetFormat(snd, &ty, &fm, &nch, &bits);
            if ((cfg.hrtf_on || g_atmos_on) && g_hrtf_ready && is3d && nch == 1 && o_hrtfSetCG) {
                HrtfSlot *s = hrtf_acquire_slot(*ch_out);
                if (s && s->cg) {
                    if (o_set3DPanLevel) o_set3DPanLevel(*ch_out, 0.0f);
                    if (p_chSpeakerMix) p_chSpeakerMix(*ch_out, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                    o_hrtfSetCG(*ch_out, s->cg);
                    if (InterlockedIncrement(&g_hrtf_logs) <= 30)
                        logf_("[%s] 3D mono atribuido ao slot %d", g_atmos_on ? "SpatialAtmos" : "HRTF", (int)(s - g_hrtf));
                }
            } else if (cfg.surround_front_fix && g_spkmode >= 3 && p_chSpeakerMix) {
                if (!is3d && nch <= 2) {
                    p_chSpeakerMix(*ch_out, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                }
                if (InterlockedIncrement(&g_play_logs) <= 40) {
                    logf_("[playSound] %s nch=%d mode=0x%08x%s", is3d ? "3D" : "2D", nch, cm, is3d ? "" : " -> front-only");
                }
            }
        }
    }
    return r;
}

static int __stdcall set3dpanlevel_hook(void *ch, float lvl)
{
    if ((cfg.hrtf_on || g_atmos_on) && g_hrtf_ready) {
        HrtfSlot *s = hrtf_find_slot(ch);
        if (s) {
            s->pan_level = clampf(lvl, 0.0f, 1.0f);
            return o_set3DPanLevel(ch, 0.0f);
        }
    }
    int r = o_set3DPanLevel(ch, lvl);
    if (r == 0 && lvl < 1.0f) mix407(ch, "set3DPanLevel");
    return r;
}

static int __stdcall init_hook(void *sys, int maxch, unsigned flags, void *extra)
{
    int r, adv[ADV_SIZE / 4];
    logf_("FMOD System::init(maxchannels=%d, flags=0x%x)", maxch, flags);

    if (cfg.sw_channels > 0 && p_setSoftwareChannels) {
        r = p_setSoftwareChannels(sys, cfg.sw_channels);
        logf_("%s vozes de software: %d (FMOD_RESULT %d)", r ? "ERRO:" : "[ok]", cfg.sw_channels, r);
    }
    if (cfg.vorbis_codecs > 0 && p_getAdvanced && p_setAdvanced) {
        memset(adv, 0, sizeof adv);
        adv[0] = ADV_SIZE;
        r = p_getAdvanced(sys, adv);
        if (r == 0) {
            int old = adv[5];
            if (adv[5] < cfg.vorbis_codecs) adv[5] = cfg.vorbis_codecs;      /* maxVORBIScodecs */
            if (adv[1] < 64) adv[1] = 64;                                    /* maxMPEGcodecs */
            if (adv[2] < 64) adv[2] = 64;                                    /* maxADPCMcodecs */
            r = p_setAdvanced(sys, adv);
            logf_("%s decodificadores Vorbis: %d -> %d (FMOD_RESULT %d)", r ? "ERRO:" : "[ok]", old, adv[5], r);
        } else {
            logf_("getAdvancedSettings falhou (FMOD_RESULT %d); decodificadores nao alterados", r);
        }
    }
    if (cfg.virt_channels > maxch) maxch = cfg.virt_channels;
    if (cfg.spatial_atmos) {
        typedef int (__stdcall *SetI_t)(void *, int);
        HMODULE fm = GetModuleHandleW(L"fmodex.dll");
        SetI_t ssm = fm ? (SetI_t)GetProcAddress(fm, "?setSpeakerMode@System@FMOD@@QAG?AW4FMOD_RESULT@@W4FMOD_SPEAKERMODE@@@Z") : NULL;
        if (ssm) {
            r = ssm(sys, 6); /* FMOD_SPEAKERMODE_7POINT1 for 7.1 Atmos bed */
            logf_("%s SpatialAtmos=1: FMOD em modo 7.1 (FMOD_RESULT %d)", r ? "ERRO:" : "[ok]", r);
        }
    } else if (cfg.hrtf_on) {
        typedef int (__stdcall *SetI_t)(void *, int);
        HMODULE fm = GetModuleHandleW(L"fmodex.dll");
        SetI_t ssm = fm ? (SetI_t)GetProcAddress(fm, "?setSpeakerMode@System@FMOD@@QAG?AW4FMOD_RESULT@@W4FMOD_SPEAKERMODE@@@Z") : NULL;
        if (ssm) {
            r = ssm(sys, 2); /* FMOD_SPEAKERMODE_STEREO for binaural HRTF */
            logf_("%s HRTF=1: forcando FMOD em modo estereo binaural (FMOD_RESULT %d)", r ? "ERRO:" : "[ok]", r);
        }
    } else if (cfg.spk_from_windows) {
        typedef int (__stdcall *SetI_t)(void *, int);
        typedef int (__stdcall *GetI_t)(void *, int *);
        HMODULE fm = GetModuleHandleW(L"fmodex.dll");
        SetI_t ssm = fm ? (SetI_t)GetProcAddress(fm, "?setSpeakerMode@System@FMOD@@QAG?AW4FMOD_RESULT@@W4FMOD_SPEAKERMODE@@@Z") : NULL;
        GetI_t gsm = fm ? (GetI_t)GetProcAddress(fm, "?getSpeakerMode@System@FMOD@@QAG?AW4FMOD_RESULT@@PAW4FMOD_SPEAKERMODE@@@Z") : NULL;
        int ch = windows_mix_channels(), want = 0, cur = -1;
        /* FMOD_SPEAKERMODE 4.44: 1 mono, 2 estereo, 3 quad, 4 surround, 5 5.1, 6 7.1 */
        want = ch == 1 ? 1 : ch == 2 ? 2 : ch == 4 ? 3 : ch == 5 ? 4 : ch == 6 ? 5 : ch == 8 ? 6 : 0;
        if (gsm) gsm(sys, &cur);
        if (want && ssm && cur == 2 && want != cur) {
            r = ssm(sys, want);
            logf_("%s modo de alto-falantes: Windows mixa em %d canais -> FMOD %d -> %d, como o FMOD 4.07 do original (FMOD_RESULT %d)",
                  r ? "ERRO:" : "[ok]", ch, cur, want, r);
        } else {
            logf_("modo de alto-falantes mantido (Windows %d canais, FMOD %d)", ch, cur);
        }
    }

    r = o_init(sys, maxch, flags, extra);
    logf_("FMOD iniciado com %d canais virtuais (FMOD_RESULT %d)", maxch, r);
    if (r == 0) {
        int rate = 0, d1, d2, d3, d4, d5;
        g_sys = sys;
        if (p_getSoftwareFormat && p_getSoftwareFormat(sys, &rate, &d1, &d2, &d3, &d4, &d5) == 0 && rate > 8000)
            g_rate = rate;
        logf_("taxa de mixagem: %d Hz", g_rate);
        {
            typedef int (__stdcall *GetI_t)(void *, int *);
            HMODULE fm = GetModuleHandleW(L"fmodex.dll");
            GetI_t gsm = fm ? (GetI_t)GetProcAddress(fm, "?getSpeakerMode@System@FMOD@@QAG?AW4FMOD_RESULT@@PAW4FMOD_SPEAKERMODE@@@Z") : NULL;
            GetI_t gout = fm ? (GetI_t)GetProcAddress(fm, "?getOutput@System@FMOD@@QAG?AW4FMOD_RESULT@@PAW4FMOD_OUTPUTTYPE@@@Z") : NULL;
            int sm = -1, ot = -1;
            if (gsm) gsm(sys, &sm);
            if (gout) gout(sys, &ot);
            d1 = d2 = d3 = 0;
            if (p_getSoftwareFormat) p_getSoftwareFormat(sys, &rate, &d1, &d2, &d3, &d4, &d5);
            logf_("saida: speakermode=%d output=%d canais de saida=%d (formato %d, entrada max %d)", sm, ot, d2, d1, d3);
            g_spkmode = sm;
        }
        if (cfg.spatial_atmos) {
            if (atmos_start(g_rate, logf_)) {
                void *master = NULL, *bed_dsp = NULL, *conn = NULL;
                if (p_hrtfGetMasterCG && p_hrtfGetMasterCG(sys, &master) == 0 && master &&
                    p_createDSP && p_createDSP(sys, &g_atmos_bed_desc, &bed_dsp) == 0 && bed_dsp &&
                    p_cgAddDSP && p_cgAddDSP(master, bed_dsp, &conn) == 0) {
                    logf_("[ok] [SpatialAtmos] Master 7.1 bed tap conectado");
                    g_atmos_on = 1;
                    hrtf_init_pool(sys);
                } else {
                    logf_("[SpatialAtmos] Master tap unavailable; retaining native FMOD");
                    atmos_stop();
                }
            }
        } else if (cfg.hrtf_on) {
            hrtf_init_pool(sys);
        }
    }
    return r;
}

typedef int (__stdcall *ChMinMax_t)(void *, float, float);
static ChMinMax_t o_minmax;

/* O jogo usa min = max = raio no FMOD (rolloff linear): o FMOD corta o som
   na borda do raio. Com MinRadius, a borda vai junto com a curva do jogo. */
typedef int (__stdcall *ChSetMode_t)(void *, unsigned);
static ChSetMode_t p_chSetMode;
static int __stdcall minmax_hook(void *ch, float mn, float mx)
{
    /* Modo hardware: a curva inversa da placa com min 0 nao faz sentido; volta a linear */
    if (cfg.hw_streams && mn <= 0 && p_chGetMode && p_chSetMode) {
        unsigned md = 0;
        if (!p_chGetMode(ch, &md) && (md & 0x100000)) p_chSetMode(ch, (md & ~0x100000u) | 0x200000u);
    }
    if (cfg.min_radius > 0 && mx > 0 && mx < cfg.min_radius) {
        mn *= cfg.min_radius / mx;
        mx = cfg.min_radius;
    }
    return o_minmax(ch, mn, mx);
}

static int __stdcall addpoly_hook(void *geo, float direct, float reverb, int dbl, int nv, const void *verts, int *idx)
{
    InterlockedIncrement(&g_polys);
    g_poly_direct_sum += direct;
    return o_addPolygon(geo, direct * cfg.geom_occl, reverb * cfg.geom_occl, dbl, nv, verts, idx);
}

/* ---------------------------------------------- diagnostico por canal */

static struct {
    void *ch;
    float inner, radius, dist, straight, path, door, curve;
    int zone;
    const void *snd;
} g_last;

static struct { void *ch; DWORD tick; } g_seen[64];
static int ZS = -1, ZA = -1, ZL = -1; static float ZT = -1;
static volatile LONG g_log_lines;

static int sound_zone(const void *snd)
{
    const char *actor, *zone;
    if (!readable((const char *)snd + 0xc, 4)) return -1;
    actor = *(const char *const *)((const char *)snd + 0xc);
    if (!actor || !readable(actor + 0x118, 4)) return -1;
    zone = *(const char *const *)(actor + 0x118);
    if (!zone || !readable(zone + 0x5f5, 1)) return -1;
    return *(const unsigned char *)(zone + 0x5f5);
}

static int __stdcall setvolume_hook(void *ch, float vol)
{
    if (cfg.log_samples > 0 && g_log_lines < cfg.log_samples && ch && ch == g_last.ch &&
        g_last.straight <= cfg.log_maxdist) {
        DWORD now = GetTickCount();
        int h, oldest = 0;
        for (h = 0; h < 64; h++) {           /* procura o canal (busca exata) */
            if (g_seen[h].ch == ch) break;
            if (g_seen[h].tick < g_seen[oldest].tick) oldest = h;
        }
        if (h == 64) { h = oldest; g_seen[h].ch = ch; g_seen[h].tick = 0; }
        if (g_seen[h].tick == 0 || now - g_seen[h].tick > 2000) {
            void *s = NULL;
            float att = g_last.curve * g_last.door;
            g_seen[h].tick = now ? now : 1;
            if (p_getCurrentSound) p_getCurrentSound(ch, &s);
            InterlockedIncrement(&g_log_lines);
            const float *sp = (const float *)((const char *)g_last.snd + 0x10);
            int nchl = 0, tyl, fml, bil;
            unsigned model = 0;
            if (s && p_sndGetFormat) p_sndGetFormat(s, &tyl, &fml, &nchl, &bil);
            if (p_chGetMode) p_chGetMode(ch, &model);
            logf_("som %p canais=%d modo=0x%08x", s, nchl, model);
            logf_("som %p pos=(%.0f,%.0f,%.0f) zonas som=%d ator=%d ouvinte=%d tab=%.0f zona=%d | dist=%.0f (reta %.0f, caminho %.0f) raio=%.0f..%.0f | curva=%.3f portas=%.2f | base=%.3f volume final=%.3f",
                  s, sp[0], sp[1], sp[2], ZS, ZA, ZL, ZT, g_last.zone, g_last.dist, g_last.straight, g_last.path, g_last.inner, g_last.radius,
                  g_last.curve, g_last.door, att > 0 ? vol / att : 0.0f, vol);
        }
    }
    return o_setVolume(ch, vol);
}

/* ---------------------------------------------------------- hooks */

static const unsigned char FMOD_PROLOGUE[6] = { 0x55, 0x8B, 0xEC, 0x8B, 0x4D, 0x08 };

static int write_jmp(unsigned char *at, const void *to)
{
    DWORD old;
    if (!VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old)) return 0;
    at[0] = 0xE9;
    *(int *)(at + 1) = (int)((const unsigned char *)to - (at + 5));
    VirtualProtect(at, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    return 1;
}

static void *hook_export(HMODULE m, const char *name, const char *label, void *hook)
{
    unsigned char *p = (unsigned char *)GetProcAddress(m, name), *t;
    if (!p) { logf_("ERRO: %s nao encontrado no fmodex.dll", label); return NULL; }
    if (memcmp(p, FMOD_PROLOGUE, sizeof FMOD_PROLOGUE) != 0) {
        logf_("ERRO: %s com codigo inesperado (fmodex.dll diferente?); hook nao instalado", label);
        return NULL;
    }
    t = (unsigned char *)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t) return NULL;
    memcpy(t, p, sizeof FMOD_PROLOGUE);
    t[6] = 0xE9;
    *(int *)(t + 7) = (int)((p + 6) - (t + 11));
    if (!write_jmp(p, hook)) { logf_("ERRO: VirtualProtect falhou em %s", label); return NULL; }
    logf_("[ok] hook %s", label);
    return t;
}

#define FMODFN(m, n) GetProcAddress(m, n)

/* Modo hardware do original (subsistema +0x1a0 = 1, saida OpenAL na placa):
   os efeitos sao amostras comprimidas (FMOD_CREATECOMPRESSEDSAMPLE, so em
   software) e passam pelo freeverb da zona; as streams (vozes, musica, sons
   longos) eram criadas sem FMOD_SOFTWARE e tocavam na placa, onde os DSPs dos
   ChannelGroups nao agem e o jogo nao define reverb EAX. Aqui a stream que iria
   para um grupo de zona com reverb vai para o mesmo sub-grupo da zona 0 (seca). */
typedef int (__stdcall *ChGrp_t)(void *, void *);
static ChGrp_t o_setChannelGroup;
static SndMode_t p_sndGetMode;
static void *g_hwgroup;
static ObjPtr2_t p_createCG, p_get3DMinMax;
static ObjPtr_t p_cgAddGroup;
static LONG g_hw_logs;
static int __stdcall setchannelgroup_hook(void *ch, void *grp)
{
    void **g = g_zgroups;
    int i, k, n = g_nzones;
    if (grp && g && n > 1 && p_getCurrentSound && p_sndGetMode) {
        for (i = 0; i < n; i++)
            for (k = 0; k < 6; k++)
                if (g[i * 6 + k] == grp && k != 1 && k != 3 && g[k]) {
                    void *snd = NULL;
                    unsigned mode = 0;
                    int ty, fm, nch = 0, bits;
                    if (!p_getCurrentSound(ch, &snd) && snd && !p_sndGetMode(snd, &mode) && (mode & 0x80)) {
                        int mono = p_sndGetFormat && !p_sndGetFormat(snd, &ty, &fm, &nch, &bits) && nch == 1;
                        unsigned cm = 0;
                        float mn = 1, mx = 1;
                        /* Na placa (OpenAL) o FMOD 4.07 nao tem rolloff linear: a distancia segue a
                           curva inversa com limite no max (AL_INVERSE_DISTANCE_CLAMPED). Com min = max
                           (o que o jogo usa) o som nunca e cortado na borda do raio. */
                        if (p_chGetMode && p_chSetMode && !p_chGetMode(ch, &cm) && (cm & 0x10) && (cm & 0x200000) &&
                            !(p_get3DMinMax && !p_get3DMinMax(ch, &mn, &mx) && mn <= 0)) {
                            int r = p_chSetMode(ch, (cm & ~0x200000u) | 0x100000u);
                            if (InterlockedIncrement(&g_hw_logs) <= 40)
                                logf_("modo hardware: stream 3D com curva de distancia da placa (inversa), min %.0f max %.0f (FMOD_RESULT %d)", mn, mx, r);
                        }
                        void *to = mono && g_hwgroup ? g_hwgroup : g[k];
                        if (to != grp && InterlockedIncrement(&g_hw_logs) <= 40)
                            logf_("modo hardware: stream %s (modo 0x%08x) da zona tipo %d vai para %s", mono ? "mono" : "estereo", mode, i,
                                  to == g_hwgroup ? "o grupo da placa (sem reverb, nivel cheio no centro)" : "a zona 0 sem reverb");
                        grp = to;
                    }
                    goto done;
                }
    }
done:
    return o_setChannelGroup(ch, grp);
}

#ifdef BRAF_DIAG
/* Diagnostico: em qual grupo (tipo de reverb da zona, sub-grupo) o jogo poe cada som */
static ChGrp_t o_cgdiag;
static ObjNameLen_t p_cgGetName;
static char g_seen_names[3000][72];
static int g_nseen;
static int __stdcall cgdiag_hook(void *ch, void *grp)
{
    void **g = g_zgroups;
    int i, k, zi = -1, zk = -1, n = g_nzones;
    void *snd = NULL;
    char nm[48] = "", key[72];
    unsigned smode = 0, cmode = 0;
    int ty, fm, nch = 0, bits;
    if (g && n > 0) for (i = 0; i < n && zi < 0; i++) for (k = 0; k < 6; k++) if (g[i * 6 + k] == grp) { zi = i; zk = k; break; }
    if (p_getCurrentSound && !p_getCurrentSound(ch, &snd) && snd) {
        if (p_soundGetName) p_soundGetName(snd, nm, sizeof nm);
        if (p_sndGetFormat) p_sndGetFormat(snd, &ty, &fm, &nch, &bits);
        if (p_sndGetMode) p_sndGetMode(snd, &smode);
    }
    if (p_chGetMode) p_chGetMode(ch, &cmode);
    _snprintf(key, sizeof key, "%s|%d|%d", nm, zi, zk);
    for (i = 0; i < g_nseen; i++) if (!strcmp(g_seen_names[i], key)) break;
    if (i == g_nseen && g_nseen < 3000) {
        char gname[48] = "";
        strcpy(g_seen_names[g_nseen++], key);
        if (zi < 0 && grp && p_cgGetName) p_cgGetName(grp, gname, sizeof gname);
        logf_("GRUPO som \"%s\" %s %s -> zona tipo %d sub %d %s%s (som modo 0x%08x)", nm, nch == 1 ? "mono" : nch == 2 ? "estereo" : "?",
              (cmode & 0x10) ? "3D" : "2D", zi, zk, zi > 0 ? "[REVERB]" : zi == 0 ? "[seco]" : "[fora dos grupos de zona] ", gname, smode);
    }
    return o_cgdiag(ch, grp);
}
#endif

static void install_fmod_hooks(void)
{
    HMODULE m = GetModuleHandleW(L"fmodex.dll");
    if (!m) { logf_("ERRO: fmodex.dll nao carregado; nada de audio aplicado"); return; }
    p_setSoftwareChannels = (SysInt_t)FMODFN(m, "?setSoftwareChannels@System@FMOD@@QAG?AW4FMOD_RESULT@@H@Z");
    p_getAdvanced = (ObjPtr_t)FMODFN(m, "?getAdvancedSettings@System@FMOD@@QAG?AW4FMOD_RESULT@@PAUFMOD_ADVANCEDSETTINGS@@@Z");
    p_setAdvanced = (ObjPtr_t)FMODFN(m, "?setAdvancedSettings@System@FMOD@@QAG?AW4FMOD_RESULT@@PAUFMOD_ADVANCEDSETTINGS@@@Z");
    p_getSoftwareFormat = (SysFmt_t)FMODFN(m, "?getSoftwareFormat@System@FMOD@@QAG?AW4FMOD_RESULT@@PAHPAW4FMOD_SOUND_FORMAT@@00PAW4FMOD_DSP_RESAMPLER@@0@Z");
    p_createDSP = (ObjPtr2_t)FMODFN(m, "?createDSP@System@FMOD@@QAG?AW4FMOD_RESULT@@PAUFMOD_DSP_DESCRIPTION@@PAPAVDSP@2@@Z");
    p_cgAddDSP = (ObjPtr2_t)FMODFN(m, "?addDSP@ChannelGroup@FMOD@@QAG?AW4FMOD_RESULT@@PAVDSP@2@PAPAVDSPConnection@2@@Z");
    p_getCurrentSound = (ObjPtr_t)FMODFN(m, "?getCurrentSound@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAPAVSound@2@@Z");
    p_soundGetName = (ObjNameLen_t)FMODFN(m, "?getName@Sound@FMOD@@QAG?AW4FMOD_RESULT@@PADH@Z");
    p_get3DOcclusion = (ObjPtr2_t)FMODFN(m, "?get3DOcclusion@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAM0@Z");

    o_init = (SysInit_t)hook_export(m, "?init@System@FMOD@@QAG?AW4FMOD_RESULT@@HIPAX@Z", "System::init", (void *)init_hook);
    if (cfg.geom_occl != 1.0f) o_addPolygon = (AddPoly_t)hook_export(m, "?addPolygon@Geometry@FMOD@@QAG?AW4FMOD_RESULT@@MM_NHPBUFMOD_VECTOR@@PAH@Z",
                                          "Geometry::addPolygon", (void *)addpoly_hook);
    if (cfg.min_radius > 0)
        o_minmax = (ChMinMax_t)hook_export(m, "?set3DMinMaxDistance@Channel@FMOD@@QAG?AW4FMOD_RESULT@@MM@Z",
                                           "Channel::set3DMinMaxDistance", (void *)minmax_hook);
    if (cfg.stream2d_full) {
        p_chGetMode = (SndMode_t)FMODFN(m, "?getMode@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAI@Z");
        p_sndGetFormat = (SndFmt_t)FMODFN(m, "?getFormat@Sound@FMOD@@QAG?AW4FMOD_RESULT@@PAW4FMOD_SOUND_TYPE@@PAW4FMOD_SOUND_FORMAT@@PAH2@Z");
        p_chSpeakerMix = (ChMix_t)FMODFN(m, "?setSpeakerMix@Channel@FMOD@@QAG?AW4FMOD_RESULT@@MMMMMMMM@Z");
        o_set3DPanLevel = (ChPl_t)hook_export(m, "?set3DPanLevel@Channel@FMOD@@QAG?AW4FMOD_RESULT@@M@Z",
                                              "Channel::set3DPanLevel (niveis 4.07)", (void *)set3dpanlevel_hook);
        if (cfg.surround_front_fix || cfg.hrtf_on || cfg.spatial_atmos) {
            o_set3DListener = (SysListen_t)hook_export(m, "?set3DListenerAttributes@System@FMOD@@QAG?AW4FMOD_RESULT@@HPBUFMOD_VECTOR@@000@Z",
                                                       "System::set3DListenerAttributes", (void *)listener_hook);
            o_set3DAttr = (Ch3DAttr_t)hook_export(m, "?set3DAttributes@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PBUFMOD_VECTOR@@0@Z",
                                                  "Channel::set3DAttributes (front-snap/HRTF/Atmos)", (void *)set3dattr_hook);
            o_playSound = (SysPlay_t)hook_export(m, "?playSound@System@FMOD@@QAG?AW4FMOD_RESULT@@W4FMOD_CHANNELINDEX@@PAVSound@2@_NPAPAVChannel@2@@Z",
                                                 "System::playSound (2D front-only/HRTF/Atmos)", (void *)playsound_hook);
        }
        if (cfg.hrtf_on || cfg.spatial_atmos) {
            p_hrtfCreateCG = (ObjPtr2_t)FMODFN(m, "?createChannelGroup@System@FMOD@@QAG?AW4FMOD_RESULT@@PBDPAPAVChannelGroup@2@@Z");
            p_hrtfCgAddGroup = (ObjPtr_t)FMODFN(m, "?addGroup@ChannelGroup@FMOD@@QAG?AW4FMOD_RESULT@@PAV12@@Z");
            p_hrtfGetMasterCG = (ObjPtr_t)FMODFN(m, "?getMasterChannelGroup@System@FMOD@@QAG?AW4FMOD_RESULT@@PAPAVChannelGroup@2@@Z");
            p_hrtfChIsPlaying = (ChPlayQ_t)FMODFN(m, "?isPlaying@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PA_N@Z");
            o_hrtfSetCG = (ChSetCG_t)hook_export(m, "?setChannelGroup@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAVChannelGroup@2@@Z",
                                                 "Channel::setChannelGroup (HRTF/Atmos)", (void *)hrtf_setcg_hook);
        }
    }
    if (cfg.hw_streams && cfg.reverb_on) {
        p_sndGetMode = (SndMode_t)FMODFN(m, "?getMode@Sound@FMOD@@QAG?AW4FMOD_RESULT@@PAI@Z");
        p_sndGetFormat = (SndFmt_t)FMODFN(m, "?getFormat@Sound@FMOD@@QAG?AW4FMOD_RESULT@@PAW4FMOD_SOUND_TYPE@@PAW4FMOD_SOUND_FORMAT@@PAH2@Z");
        p_chGetMode = (SndMode_t)FMODFN(m, "?getMode@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAI@Z");
        p_chSetMode = (ChSetMode_t)FMODFN(m, "?setMode@Channel@FMOD@@QAG?AW4FMOD_RESULT@@I@Z");
        p_get3DMinMax = (ObjPtr2_t)FMODFN(m, "?get3DMinMaxDistance@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAM0@Z");
        if (!o_minmax) o_minmax = (ChMinMax_t)hook_export(m, "?set3DMinMaxDistance@Channel@FMOD@@QAG?AW4FMOD_RESULT@@MM@Z",
                                                          "Channel::set3DMinMaxDistance (modo hardware)", (void *)minmax_hook);
        p_createCG = (ObjPtr2_t)FMODFN(m, "?createChannelGroup@System@FMOD@@QAG?AW4FMOD_RESULT@@PBDPAPAVChannelGroup@2@@Z");
        p_cgAddGroup = (ObjPtr_t)FMODFN(m, "?addGroup@ChannelGroup@FMOD@@QAG?AW4FMOD_RESULT@@PAV12@@Z");
        o_setChannelGroup = (ChGrp_t)hook_export(m, "?setChannelGroup@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAVChannelGroup@2@@Z",
                                                 "Channel::setChannelGroup (modo hardware)", (void *)setchannelgroup_hook);
    }
#ifdef BRAF_DIAG
    p_sndGetMode = (SndMode_t)FMODFN(m, "?getMode@Sound@FMOD@@QAG?AW4FMOD_RESULT@@PAI@Z");
    p_cgGetName = (ObjNameLen_t)FMODFN(m, "?getName@ChannelGroup@FMOD@@QAG?AW4FMOD_RESULT@@PADH@Z");
    o_cgdiag = (ChGrp_t)hook_export(m, "?setChannelGroup@Channel@FMOD@@QAG?AW4FMOD_RESULT@@PAVChannelGroup@2@@Z",
                                    "Channel::setChannelGroup (diag)", (void *)cgdiag_hook);
#endif
    if (cfg.log_samples > 0)
        o_setVolume = (ChVol_t)hook_export(m, "?setVolume@Channel@FMOD@@QAG?AW4FMOD_RESULT@@M@Z", "Channel::setVolume (log)", (void *)setvolume_hook);
}

/* ------------------------------------------ reverb por zona (lazy) */

/* Layout do subsistema de audio (igual nos builds GOG e Steam):
     +0x6c / +0x70  TArray de grupos por zona, 24 bytes cada:
                    [0] grupo da zona  [1] DSP de reverb (vazio no Remastered)
                    [2] sub-grupo filtravel  [3] passa-baixa  [4] sub-grupo seco
     +0xe0          FMODAudioSettings                                       */
#define SUB_GROUPS 0x6c
#define SUB_SETTINGS 0xe0

static void *g_groups_done;

/* Procura na FMODAudioSettings um TArray com >= n entradas de 6 floats em
   [0,1] (roomsize, damp, wet, dry, width, mode). No original ficava em +0x38. */
static const float *find_reverb_table(const char *settings, int need, int *count, int *offset)
{
    static const int prefer[] = { 0x38, 0x40, 0x30 };
    int o, k, i, j;
    if (!readable(settings, 0x300)) return NULL;
    for (k = -3; k < 0x300 / 4; k++) {
        const float *t;
        int num, max, ok = 1, nonzero = 0;
        o = k < 0 ? prefer[k + 3] : k * 4;
        if (k >= 0 && (o == 0x38 || o == 0x40 || o == 0x30)) continue;
        t = *(const float *const *)(settings + o);
        num = *(const int *)(settings + o + 4);
        max = *(const int *)(settings + o + 8);
        if (num < need || num > 16 || max < num) continue;
        if (!readable(t, (size_t)num * 24)) continue;
        for (i = 0; i < num && ok; i++)
            for (j = 0; j < 6; j++) {
                float f = t[i * 6 + j];
                if (!(f >= 0.0f && f <= 1.0001f)) { ok = 0; break; }
                if (f != 0) nonzero++;
            }
        if (ok && nonzero >= num * 2) { *count = num; *offset = o; return t; }
    }
    return NULL;
}

/* Valores de reserva se a tabela nao for encontrada (salas pequenas -> grandes) */
static const float FALLBACK[4][6] = {
    { 0.30f, 0.50f, 0.20f, 0.50f, 1.0f, 0 },
    { 0.50f, 0.50f, 0.25f, 0.50f, 1.0f, 0 },
    { 0.70f, 0.40f, 0.30f, 0.50f, 1.0f, 0 },
    { 0.90f, 0.30f, 0.33f, 0.50f, 1.0f, 0 },
};

static void setup_zone_groups(void *self)
{
    const char *s = (const char *)self;
    void **g;
    int n, i, tcount = 0, toff = 0;
    const float *table = NULL;
    const char *settings;

    if (!readable(s + SUB_GROUPS, 8)) return;
    g = *(void ***)(s + SUB_GROUPS);
    n = *(const int *)(s + SUB_GROUPS + 4);
    if (!g || (void *)g == g_groups_done) return;
    g_groups_done = g;

    logf_("grupos de zona do audio: %d (em %p); poligonos de geometria: %ld (oclusao media %.2f)",
          n, (void *)g, (long)g_polys, g_polys ? g_poly_direct_sum / g_polys : 0.0);
    if (n < 2 || n > 16 || !readable(g, (size_t)n * 24)) { logf_("ERRO: grupos de zona inesperados; reverb e filtro NAO aplicados"); return; }
    g_nzones = n; g_zgroups = g;
    if (!g_sys || !p_createDSP || !p_cgAddDSP) { logf_("ERRO: FMOD nao pronto; reverb e filtro NAO aplicados"); return; }
    if (cfg.hw_streams && cfg.reverb_on && g[0] && p_createCG && p_cgAddGroup) {
        void *hg = NULL, *dsp = NULL;
        int r1 = p_createCG(g_sys, (void *)"BioShock X-Fi voices", &hg), r2 = -1, r3 = -1, r4 = -1;
        if (r1 == 0 && hg) r2 = p_cgAddGroup(g[0], hg);
        if (r2 == 0) r3 = p_createDSP(g_sys, &g_gain_desc, &dsp);
        if (r3 == 0 && dsp) r4 = p_cgAddDSP(hg, dsp, NULL);
        if (r4 == 0) g_hwgroup = hg;
        logf_("%s modo hardware: grupo das vozes da placa (createChannelGroup %d, addGroup %d, createDSP %d, addDSP %d)",
              r4 == 0 ? "[ok]" : "ERRO:", r1, r2, r3, r4);
    }

    if (cfg.reverb_on) {
        settings = readable(s + SUB_SETTINGS, 4) ? *(const char *const *)(s + SUB_SETTINGS) : NULL;
        table = settings ? find_reverb_table(settings, n - 1, &tcount, &toff) : NULL;
        if (cfg.log_samples > 0 && settings && readable(settings, 0xc0)) {
            int o;
            logf_("FMODAudioSettings (Remastered) em %p:", (void *)settings);
            for (o = 0x30; o < 0xb8; o += 4)
                logf_("  +0x%02x = %08x  %g", o, *(const unsigned *)(settings + o), *(const float *)(settings + o));
        }
        if (table) {
            logf_("[ok] tabela de reverb do jogo encontrada (FMODAudioSettings+0x%x, %d presets)", toff, tcount);
            for (i = 0; i < tcount; i++)
                logf_("     preset %d: roomsize=%.2f damp=%.2f wet=%.2f dry=%.2f width=%.2f mode=%.0f", i,
                      table[i * 6], table[i * 6 + 1], table[i * 6 + 2], table[i * 6 + 3], table[i * 6 + 4], table[i * 6 + 5]);
        } else {
            logf_("tabela de reverb do jogo NAO encontrada; usando valores de reserva");
        }
        for (i = 1; i < n; i++) {
            void *grp = g[i * 6], *dsp = NULL;
            const float *p = table ? table + (i - 1) * 6 : FALLBACK[(i - 1) & 3];
            int r1, r2 = -1;
            if (!grp) continue;
            g_pending_verb = verb_new(p, i);
            if (!g_pending_verb) continue;
            r1 = p_createDSP(g_sys, &g_verb_desc, &dsp);
            if (r1 == 0 && dsp) {
                r2 = p_cgAddDSP(grp, dsp, NULL);
                if (r2 == 0 && i < 16) g_zone_verbs[i] = g_pending_verb;
            } else {
                verb_free(g_pending_verb);
            }
            g_pending_verb = NULL;
            logf_("%s reverb na zona tipo %d (createDSP %d, addDSP %d)", (r1 == 0 && r2 == 0) ? "[ok]" : "ERRO:", i, r1, r2);
        }
    }
    if (cfg.connect_filter) {
        int ok = 0;
        for (i = 0; i < n; i++) {
            void *sub = g[i * 6 + 2], *lp = g[i * 6 + 3];
            if (sub && lp && p_cgAddDSP(sub, lp, NULL) == 0) ok++;
        }
        logf_("%s filtro passa-baixa ligado em %d de %d grupos", ok ? "[ok]" : "ERRO:", ok, n);
    }
}

/* ------------------------------------------ patches no BioshockHD.exe */

/* float VolumeCurve(float inner, float radius, float dist)  (cdecl, build GOG) */
static const short SIG_CURVE[] = {
    0x55, 0x8B, 0xEC, 0xD9, 0x45, 0x0C, 0xD9, 0x45, 0x10, 0xDB, 0xF1, 0x76, 0x10,
    0xDD, 0xD8, 0xC7, 0x45, 0x10, 0x00, 0x00, 0x00, 0x00, 0xDD, 0xD8 };
/* chamada de EffectiveDistance(snd, listenerPos, &occlusion) (build GOG) */
static const short SIG_ZONE[] = {
    0x8D, 0x45, 0xF4, 0x50, 0xFF, 0x75, 0x0C, 0x8B, 0xCF, 0x56,
    0xC7, 0x45, 0xF4, 0x00, 0x00, 0x80, 0x3F, 0xE8 };
/* Build Steam: a curva vem embutida no calculo de volume (58 bytes:
   d = [ebp+8], inner = [esi+5Ch], radius = [esi+60h], resultado em [ebp+8]) */
static const short SIG_CURVE_INLINE[] = {
    0xD9, 0x46, 0x60, 0xD9, 0x45, 0x08, 0xDB, 0xF1, 0x76, 0x0D, 0xDD, 0xD8,
    0xC7, 0x45, 0x08, 0x00, 0x00, 0x00, 0x00, 0xDD, 0xD8, 0xEB, 0x23,
    0xD9, 0x46, 0x5C, 0xDB, 0xF1, 0x72, 0x0F, 0xDD, 0xD8,
    0xC7, 0x45, 0x08, 0x00, 0x00, 0x80, 0x3F, 0xDD, 0xD8, 0xDD, 0xD8, 0xEB, 0x0D,
    0xDC, 0xE9, 0xDE, 0xEA, 0xDE, 0xF1, 0xD9, 0xE8, 0xDE, 0xE1, 0xD9, 0x5D, 0x08 };
static const short SIG_ZONE_STEAM[] = {
    0x8D, 0x45, 0xF8, 0xC7, 0x45, 0xF8, 0x00, 0x00, 0x80, 0x3F,
    0x50, 0xFF, 0x75, 0x0C, 0x8B, 0xCF, 0x56, 0xE8 };
/* Fim da distancia efetiva (GOG e Steam): o Remastered acrescentou
     if (tabela >= 524288) return linhaReta;                  // jae
     if (caminho > 9000 && caminho < 524288) return linhaReta; // ja
   O original nao tem isso: o som fica longe demais e some. */
static const short SIG_FALLBACK[] = {
    0xD9, 0x5D, 0x0C, 0x73, -1, 0xF3, 0x0F, 0x10, 0x45, 0xEC, 0x0F, 0x2F, 0x05,
    -1, -1, -1, -1, 0x76, 0x05, 0x0F, 0x2F, 0xC8, 0x77, -1 };
#define NELEM(a) (int)(sizeof a / sizeof a[0])
static unsigned char *g_text;
static size_t g_size;
static char g_build[8];

typedef float (__attribute__((thiscall)) *Zone_t)(void *, void *, const float *, float *);
static Zone_t o_zone;

static float __cdecl curve_hook(float inner, float radius, float dist)
{
    float v;
    if (cfg.min_radius > 0 && radius > 0 && radius < cfg.min_radius) {
        inner *= cfg.min_radius / radius;
        radius = cfg.min_radius;
    }
    if (dist > radius) v = 0.0f;
    else if (dist <= inner) v = 1.0f;
    else {
        v = 1.0f - (dist - inner) / (radius - inner);
        if (cfg.curve != 1.0f) v = powf(v, cfg.curve);
    }
    g_last.inner = inner; g_last.radius = radius; g_last.dist = dist; g_last.curve = v;
    return v;
}


typedef void *(__attribute__((thiscall)) *VGet_t)(void *);
static void dump_prop_table(void *self, int o_a, int o_b, int vt, int o_lvl, int o_tab, int entry0)
{
    static int done;
    char *a, *b, *x, *lvl, *tab;
    int s, l, ninf = 0, nzero = 0, nfin = 0, maxz = -1;
    if (done) return;
    a = *(char **)((char *)self + o_a);
    if (!a) return;
    b = *(char **)(a + o_b);
    if (!b) return;
    x = (char *)((VGet_t)(*(void ***)b)[vt / 4])(b);
    if (!x) return;
    lvl = *(char **)(x + o_lvl);
    if (!lvl) return;
    tab = *(char **)(lvl + o_tab);
    done = 1;
    logf_("tabela de propagacao: level=%p tabela=%p", lvl, tab);
    if (!tab) return;
    for (s = 0; s < 128; s++)
        for (l = 0; l < 128; l++) {
            float d = *(float *)(tab + ((s << 7) + l) * 28 + entry0);
            if (d > 1e30f) ninf++; else if (d == 0) nzero++; else { nfin++; if (s > maxz) maxz = s; if (l > maxz) maxz = l; }
        }
    logf_("  entradas: infinito=%d zero=%d finitas=%d (maior zona com dados=%d)", ninf, nzero, nfin, maxz);
    for (s = 0; s < 6; s++) {
        char line[512]; int n = 0;
        for (l = 0; l < 12; l++) {
            float d = *(float *)(tab + ((s << 7) + l) * 28 + entry0);
            n += sprintf(line + n, d > 1e30f ? "   inf" : " %5.0f", d);
        }
        logf_("  zona %d -> %s", s, line);
    }
}

typedef void *(__attribute__((thiscall)) *PR_t)(void *, void *, void *, float, float, float);
static char *get_level(void *self, int o_a, int o_b, int vt, int o_lvl)
{
    char *a, *b, *x;
    a = *(char **)((char *)self + o_a); if (!a) return NULL;
    b = *(char **)(a + o_b); if (!b) return NULL;
    x = (char *)((VGet_t)(*(void ***)b)[vt / 4])(b); if (!x) return NULL;
    return *(char **)(x + o_lvl);
}
static int point_zone(char *lvl, PR_t pr, int o_model, int o_li, const float *p)
{
    unsigned char out[16];
    memset(out, 0, sizeof out);
    pr(*(void **)(lvl + o_model), out, **(void ***)(lvl + o_li), p[0], p[1], p[2]);
    return out[8];
}

static void zone_diag(void *self, void *snd, const float *pos, int o_a, int o_b, int vt, int o_lvl,
                      PR_t pr, int o_model, int o_li, int o_tab, int entry0, int o_actzone)
{
    char *lvl = get_level(self, o_a, o_b, vt, o_lvl), *act, *tab;
    ZS = ZA = ZL = -1; ZT = -1;
    if (!lvl) return;
    ZS = point_zone(lvl, pr, o_model, o_li, (const float *)((char *)snd + 0x10));
    ZL = point_zone(lvl, pr, o_model, o_li, pos);
    act = *(char **)((char *)snd + 0xc);
    if (act) ZA = *(unsigned char *)(act + o_actzone);
    tab = *(char **)(lvl + o_tab);
    if (tab && ZL >= 0) { int s = ZA > 0 ? ZA : ZS; ZT = *(float *)(tab + ((s << 7) + ZL) * 28 + entry0); }
}

static int sig_find(const unsigned char *d, size_t size, const short *pat, int len, unsigned char **hit);
/* ------------------------------ ordem da tabela de caminhos do som
   A distancia efetiva le ZoneSoundPropagation[zonaSom][zonaOuvinte]. O Remastered renumerou as zonas,
   mas em varias fases a tabela ficou em outra ordem: um som perto lia o caminho de uma sala distante
   e vice-versa. Em vez de mexer na tabela (usada tambem por outros sistemas), os dois numeros de zona
   sao traduzidos so nesta leitura. A lista so vale para a tabela exata da fase (hash das distancias). */
#include "zone_luts.h"

static unsigned char g_zone_lut[256];
static char *g_zt_tab;
static unsigned g_zt_probe;
#define ZT_DIST(t, s, l) (*(const unsigned *)((t) + 0x40 + (((s) << 7) + (l)) * 28))

static void zone_lut_identity(void)
{
    int i;
    for (i = 0; i < 256; i++) g_zone_lut[i] = (unsigned char)i;
}

static unsigned zone_probe(const char *t)
{
    unsigned h = 2166136261u;
    int i;
    for (i = 0; i < 24; i++) h = (h ^ ZT_DIST(t, i, i + 1)) * 16777619u;
    return h;
}

static unsigned zone_hash(const char *t, int n)
{
    unsigned h = 2166136261u;
    int s, l, b;
    for (s = 0; s < n; s++)
        for (l = 0; l < n; l++) {
            unsigned v = ZT_DIST(t, s, l);
            for (b = 0; b < 4; b++) h = (h ^ ((v >> (b * 8)) & 255)) * 16777619u;
        }
    return h;
}

static void zone_table_update(void *self)
{
    char *lvl = get_level(self, 0xe8, 0x48, 0x308, 0xfc), *tab;
    unsigned p;
    int k, i, moved = 0;
    if (!lvl) return;
    tab = *(char **)(lvl + 0x42c0);
    if (!tab) { if (g_zt_tab) { g_zt_tab = NULL; zone_lut_identity(); } return; }
    if (tab == g_zt_tab) {
        if (g_zt_probe == 0xffffffffu) return;        /* tabela ilegivel: nao mexe */
        if (zone_probe(tab) == g_zt_probe) return;
    }
    g_zt_tab = tab;
    zone_lut_identity();
    if (!readable(tab, 0x40 + 128 * 128 * 28)) {
        g_zt_probe = 0xffffffffu;
        logf_("tabela de som: memoria inesperada; sem traducao");
        return;
    }
    p = zone_probe(tab);
    g_zt_probe = p;
    for (k = 0; k < (int)(sizeof ZONE_LUTS / sizeof ZONE_LUTS[0]); k++) {
        const ZoneLut *z = &ZONE_LUTS[k];
        if (zone_hash(tab, z->n) != z->hash) continue;
        for (i = 0; i < z->nl; i++) {     /* nl > n: zonas sem linha propria na tabela */
            g_zone_lut[i] = z->lut[i];
            if (z->lut[i] != i) moved++;
        }
        logf_("[ok] tabela de som de %s: %d de %d salas traduzidas", z->map, moved, z->n);
        return;
    }
    logf_("tabela de som: fase sem traducao (tabela ja na ordem certa ou desconhecida)");
}

/* troca  movzx edx,al ; movzx ecx,bl  pela mesma leitura passando pela lista */
static int patch_zone_lookup(void)
{
    static const short SIG[] = { 0x0F, 0xB6, 0xD0, 0x0F, 0xB6, 0xCB, 0x8B, 0x9F, 0xC0, 0x42, 0x00, 0x00 };
    unsigned char *at = NULL, *c, j[6];
    DWORD old;
    int n = sig_find(g_text, g_size, SIG, NELEM(SIG), &at);
    if (n != 1) { logf_("tabela de som: assinatura encontrada %d vezes (esperado 1); NAO corrigida", n); return 0; }
    c = (unsigned char *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!c) return 0;
    zone_lut_identity();
    memcpy(c, "\x0F\xB6\xD0\x0F\xB6\x92", 6); *(unsigned char **)(c + 6) = g_zone_lut;
    memcpy(c + 10, "\x0F\xB6\xCB\x0F\xB6\x89", 6); *(unsigned char **)(c + 16) = g_zone_lut;
    c[20] = 0xE9; *(int *)(c + 21) = (int)((at + 6) - (c + 25));
    FlushInstructionCache(GetCurrentProcess(), c, 32);
    j[0] = 0xE9; *(int *)(j + 1) = (int)(c - (at + 5)); j[5] = 0x90;
    if (!VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy(at, j, 6);
    VirtualProtect(at, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 6);
    logf_("[ok] leitura da tabela de caminhos do som corrigida em %p", at);
    return 1;
}

static int g_zone_patched;

static float __attribute__((thiscall)) zone_hook(void *self, void *snd, const float *pos, float *occl)
{
    float d, s;
    if (g_zone_patched) zone_table_update(self);
    d = o_zone(self, snd, pos, occl);
    if (cfg.log_samples > 0) dump_prop_table(self, 0xe8, 0x48, 0x308, 0xfc, 0x42c0, 0x40);
    if (cfg.log_samples > 0) {
        static PR_t pr;
        if (!pr) pr = (PR_t)((char *)GetModuleHandleW(NULL) + (0x10c50980 - 0x10900000));
        if (!memcmp(g_build, "GOG", 3))
            zone_diag(self, snd, pos, 0xe8, 0x48, 0x308, 0xfc, pr, 0xbc, 0x44, 0x42c0, 0x40, 0x120);
    }
    const float *sp = (const float *)((const char *)snd + 0x10);
    float dx = pos[0] - sp[0], dy = pos[1] - sp[1], dz = pos[2] - sp[2];
    if ((void *)*(void ***)((char *)self + SUB_GROUPS) != g_groups_done) setup_zone_groups(self);
    s = sqrtf(dx * dx + dy * dy + dz * dz);
    if (cfg.log_samples > 0) {
        g_last.ch = *(void **)((char *)snd + 0x8);
        g_last.snd = snd;
        g_last.straight = s; g_last.path = d;
        g_last.zone = sound_zone(snd);
    }
    if (d > s) d = s + cfg.zone_weight * (d - s);
    *occl = 1.0f + cfg.door_weight * (*occl - 1.0f);
    g_last.door = *occl;
    return d;
}

static int find_text(unsigned char **start, size_t *size)
{
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    int i;
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (memcmp(sec->Name, ".text", 6) == 0) {
            *start = base + sec->VirtualAddress;
            *size = sec->Misc.VirtualSize;
            return 1;
        }
    }
    return 0;
}

/* Retorna o numero de ocorrencias; guarda a primeira em *hit. */
static int sig_find(const unsigned char *d, size_t size, const short *pat, int len, unsigned char **hit)
{
    size_t i;
    int k, n = 0;
    for (i = 0; i + len <= size; i++) {
        if (d[i] != (unsigned char)pat[0]) continue;
        for (k = 1; k < len; k++) if (pat[k] >= 0 && d[i + k] != (unsigned char)pat[k]) break;
        if (k == len) { if (!n) *hit = (unsigned char *)d + i; n++; }
    }
    return n;
}



/* Troca a curva embutida (build Steam) por:
     push [ebp+8] ; push [esi+60h] ; push [esi+5Ch] ; call curve_hook
     add esp,0Ch ; fstp [ebp+8] ; jmp fim_do_bloco                          */
static int patch_inline_curve(unsigned char *at)
{
    unsigned char code[NELEM(SIG_CURVE_INLINE)];
    DWORD old;
    int n = (int)sizeof code;
    memset(code, 0x90, sizeof code);
    memcpy(code, "\xFF\x75\x08\xFF\x76\x60\xFF\x76\x5C\xE8\0\0\0\0\x83\xC4\x0C\xD9\x5D\x08\xEB", 21);
    *(int *)(code + 10) = (int)((unsigned char *)curve_hook - (at + 14));
    code[21] = (unsigned char)(n - 22);
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy(at, code, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return 1;
}

/* 1 = resolvido; 0 = codigo ainda nao legivel / nao encontrado.
   O hook das zonas e sempre instalado: e por ele que o reverb por zona e
   ligado (na primeira vez que o jogo calcula o volume de um som 3D). */
static int try_patch_exe(int final)
{
    unsigned char *curve = NULL, *zone = NULL, *call;
    const char *build;
    int nc, nz, inl, zlen;
    if (!readable(g_text, g_size)) return 0;
    inl = sig_find(g_text, g_size, SIG_CURVE_INLINE, NELEM(SIG_CURVE_INLINE), &curve);
    if (inl == 1) {
        build = "Steam";
        nc = 1;
        nz = sig_find(g_text, g_size, SIG_ZONE_STEAM, NELEM(SIG_ZONE_STEAM), &zone);
        zlen = NELEM(SIG_ZONE_STEAM);
    } else {
        build = "GOG";
        nc = sig_find(g_text, g_size, SIG_CURVE, NELEM(SIG_CURVE), &curve);
        nz = sig_find(g_text, g_size, SIG_ZONE, NELEM(SIG_ZONE), &zone);
        zlen = NELEM(SIG_ZONE);
    }
    if ((nc != 1 || nz != 1) && !final) return 0;
    if (nc == 1 && nz == 1) logf_("executavel reconhecido: build %s", build);
    strncpy(g_build, build, 7);

    if (nc == 1) {
        int ok;
        if (cfg.curve == 1.0f && cfg.min_radius <= 0 && cfg.log_samples <= 0) {
            logf_("curva de volume: original (nao alterada)");
            goto curve_done;
        }
        ok = inl == 1 ? patch_inline_curve(curve) : write_jmp(curve, (void *)curve_hook);
        if (ok) logf_("[ok] curva de volume (expoente %.2f%s) em %p", cfg.curve, cfg.curve == 1.0f ? " = original" : "", curve);
        else logf_("ERRO: VirtualProtect falhou na curva de volume");
    curve_done:;
    } else {
        logf_("curva de volume: assinatura encontrada %d vezes (esperado 1); NAO alterada", nc);
    }
    if (nz == 1) {
        DWORD old;
        call = zone + zlen - 1;  /* opcode E8 */
        o_zone = (Zone_t)(call + 5 + *(int *)(call + 1));
        if (VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old)) {
            *(int *)(call + 1) = (int)((unsigned char *)zone_hook - (call + 5));
            VirtualProtect(call, 5, old, &old);
            FlushInstructionCache(GetCurrentProcess(), call, 5);
            logf_("[ok] hook de distancia/zonas (ZonePath %.2f, portas %.2f) em %p", cfg.zone_weight, cfg.door_weight, call);
        } else {
            logf_("ERRO: VirtualProtect falhou nas zonas");
        }
    } else {
        logf_("zonas: assinatura encontrada %d vezes (esperado 1); reverb por zona e filtro NAO aplicados", nz);
    }
    if (cfg.zone_table && nz == 1) g_zone_patched = patch_zone_lookup();
    if (!cfg.zone_fallback) {
        unsigned char *fb = NULL;
        int nf = sig_find(g_text, g_size, SIG_FALLBACK, NELEM(SIG_FALLBACK), &fb);
        DWORD old;
        if (nf == 1 && VirtualProtect(fb, NELEM(SIG_FALLBACK), PAGE_EXECUTE_READWRITE, &old)) {
            fb[3] = fb[4] = 0x90;     /* jae -> nop */
            fb[22] = fb[23] = 0x90;   /* ja  -> nop */
            VirtualProtect(fb, NELEM(SIG_FALLBACK), old, &old);
            FlushInstructionCache(GetCurrentProcess(), fb, NELEM(SIG_FALLBACK));
            logf_("[ok] propagacao entre salas como no original (sem atalho para linha reta) em %p", fb);
        } else {
            logf_("propagacao: assinatura encontrada %d vezes (esperado 1); NAO alterada", nf);
        }
    }
    return 1;
}

/* Executavel criptografado (DRM): espera o codigo ficar legivel. */
static DWORD WINAPI patch_thread(LPVOID unused)
{
    DWORD t0 = GetTickCount();
    (void)unused;
    for (;;) {
        if (try_patch_exe(0)) break;
        if (GetTickCount() - t0 > WAIT_MS) {
            logf_("executavel nao reconhecido apos %lu ms", (unsigned long)(GetTickCount() - t0));
            if (!try_patch_exe(1)) logf_("codigo do jogo ilegivel; curva e zonas NAO alteradas");
            return 0;
        }
        Sleep(GetTickCount() - t0 < 10000 ? 1 : 100);
    }
    logf_("executavel corrigido apos %lu ms", (unsigned long)(GetTickCount() - t0));
    return 0;
}

/* ------------------------------ repasse para o dsound.dll do Windows
   O jogo importa DSOUND.dll pelo ordinal 11 (DirectSoundCreate8): os ordinais do .def
   seguem os do dsound.dll do Windows. */

static HMODULE g_real;

static FARPROC real_proc(const char *name)
{
    if (!g_real) {
        wchar_t p[MAX_PATH];
        GetSystemDirectoryW(p, MAX_PATH);
        wcscat(p, L"\\dsound.dll");
        g_real = LoadLibraryW(p);
        if (!g_real) { logf_("ERRO: nao carregou %ls", p); return NULL; }
    }
    return GetProcAddress(g_real, name);
}

typedef HRESULT (WINAPI *P3_t)(void *, void *, void *);
typedef HRESULT (WINAPI *P2_t)(void *, void *);
#define FWD3(name) __declspec(dllexport) HRESULT WINAPI name(void *a, void *b, void *c) \
    { P3_t f = (P3_t)real_proc(#name); return f ? f(a, b, c) : E_FAIL; }
#define FWD2(name) __declspec(dllexport) HRESULT WINAPI name(void *a, void *b) \
    { P2_t f = (P2_t)real_proc(#name); return f ? f(a, b) : E_FAIL; }
FWD3(DirectSoundCreate)
FWD2(DirectSoundEnumerateA)
FWD2(DirectSoundEnumerateW)
FWD3(DirectSoundCaptureCreate)
FWD2(DirectSoundCaptureEnumerateA)
FWD2(DirectSoundCaptureEnumerateW)
FWD2(GetDeviceID)
FWD3(DirectSoundCreate8)
FWD3(DirectSoundCaptureCreate8)
__declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID r, LPVOID *o)
{
    typedef HRESULT (WINAPI *F)(REFCLSID, REFIID, LPVOID *);
    F f = (F)real_proc("DllGetClassObject");
    return f ? f(c, r, o) : E_FAIL;
}

__declspec(dllexport) HRESULT WINAPI DllCanUnloadNow(void)
{
    return S_FALSE;
}

__declspec(dllexport) HRESULT WINAPI DirectSoundFullDuplexCreate(void *a, void *b, void *c, void *d, void *e, DWORD f_, void *g, void *h, void *i, void *j, void *k)
{
    typedef HRESULT (WINAPI *F)(void *, void *, void *, void *, void *, DWORD, void *, void *, void *, void *, void *);
    F f = (F)real_proc("DirectSoundFullDuplexCreate");
    return f ? f(a, b, c, d, e, f_, g, h, i, j, k) : E_FAIL;
}

__declspec(dllexport) const char *BioshockRemasteredAudioFixVersion(void)
{
    return BRAF_VERSION;
}

static DWORD WINAPI fmod_wait_thread(LPVOID unused)
{
    int i;
    (void)unused;
    for (i = 0; i < 600 && !GetModuleHandleW(L"fmodex.dll"); i++) Sleep(50);
    install_fmod_hooks();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r)
{
    (void)r;
    if (reason == DLL_PROCESS_ATTACH) {
        wchar_t *s;
        HANDLE t;
        DisableThreadLibraryCalls(h);
        InitializeCriticalSection(&g_hrtf_cs);
        GetModuleFileNameW(NULL, g_dir, MAX_PATH);
        s = wcsrchr(g_dir, L'\\');
        if (s) s[1] = 0; else g_dir[0] = 0;
        load_config();                      /* o log so existe com [Debug] LogFile=1 */
        if (cfg.log_file) {
            open_log();
            logf_("Reverb & Mix Restoration for BioShock Remastered " BRAF_VERSION " (dsound.dll) carregado");
            logf_("config: Reverb=%d Level=%.1fdB Lowpass=%d", cfg.reverb_on, cfg.reverb_level_db, cfg.connect_filter);
        }
        /* como dsound.dll o mod pode iniciar antes do fmodex.dll estar no processo: espera */
        if (GetModuleHandleW(L"fmodex.dll")) install_fmod_hooks();
        else { HANDLE th = CreateThread(NULL, 0, fmod_wait_thread, NULL, 0, NULL); if (th) CloseHandle(th); }
        if (!find_text(&g_text, &g_size)) { logf_("secao .text nao encontrada; curva e zonas nao alteradas"); return TRUE; }
        if (try_patch_exe(0)) return TRUE;
        t = CreateThread(NULL, 0, patch_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH) {
        atmos_stop();
    }
    return TRUE;
}
