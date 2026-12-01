/*
 * audio_imp.c — direct Ingenic IMP audio for sip_call (no prudynt).
 *
 * Included from sip_call.c when built with -DUSE_IMP (uClibc toolchain).
 *
 *   mic : AI dev (default 1) ch 0, 8 kHz mono, 160 samples / 20 ms frame
 *   spk : AO dev 0 ch 0, 8 kHz mono — RTP frames go straight to AO_SendFrame
 *   AEC : IMP_AI_EnableAecRefFrame gives, for every mic frame, the speaker
 *         samples that were playing at that moment (hardware loopback).
 *         speexdsp cancels that reference out of the mic, then its
 *         preprocessor removes residual echo + noise with tunable strength.
 *
 * libimp is dlopen()ed at runtime, so nothing from the Ingenic SDK is needed
 * at build time. prudynt must NOT be running (it owns the audio devices).
 */

#include <dlfcn.h>
#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>
#include <speex/speex_resampler.h>
#include <math.h>

/* ---- WebRTC legacy AEC + NS (C, float) ---- */
typedef struct { int16_t nlpMode, skewMode, metricsMode; int delay_logging; } AecConfig;
void   *WebRtcAec_Create(void);
int32_t WebRtcAec_Init(void *, int32_t sampFreq, int32_t scSampFreq);
int32_t WebRtcAec_BufferFarend(void *, const float *farend, size_t n);
int32_t WebRtcAec_Process(void *, const float *const *nearend, size_t num_bands,
                          float *const *out, size_t n, int16_t msInSndCardBuf, int32_t skew);
int     WebRtcAec_set_config(void *, AecConfig);
int     WebRtcAec_get_echo_status(void *, int *status);
int32_t WebRtcAec_get_error_code(void *);
struct AecCore *WebRtcAec_aec_core(void *);
void    WebRtcAec_enable_delay_agnostic(struct AecCore *, int);
void    WebRtcAec_enable_extended_filter(struct AecCore *, int);
extern float WebRtcAec_nlp_floor;   /* Romtech patch in aec_core.c */
typedef struct NsHandleT NsHandle;
NsHandle *WebRtcNs_Create(void);
int     WebRtcNs_Init(NsHandle *, uint32_t fs);
int     WebRtcNs_set_policy(NsHandle *, int mode);
void    WebRtcNs_Analyze(NsHandle *, const float *spframe);
void    WebRtcNs_Process(NsHandle *, const float *const *spframe, size_t num_bands, float *const *outframe);

#define IMP_FRM_MAX 320               /* samples per 20 ms frame at 16 kHz */
#define RTP_FRM     160               /* samples per 20 ms frame at 8 kHz (RTP) */

/* ---- Minimal IMP audio ABI (from Ingenic imp_audio.h) ---- */
typedef struct {
    int samplerate;   /* Hz */
    int bitwidth;     /* 16 */
    int soundmode;    /* 1 = mono */
    int frmNum;       /* frames in driver buffer */
    int numPerFrm;    /* samples per frame */
    int chnCnt;       /* 1 */
} imp_io_attr_t;

typedef struct {
    int       bitwidth;
    int       soundmode;
    uint32_t *virAddr;
    uint32_t  phyAddr;
    int64_t   timeStamp;
    int       seq;
    int       len;        /* bytes */
} imp_frame_t;

typedef struct { int usrFrmDepth; int rev; } imp_ichn_param_t;
typedef struct { int chnTotalNum; int chnFreeNum; int chnBusyNum; } imp_ochn_state_t;

enum { IMP_BLOCK = 0, IMP_NOBLOCK = 1 };

/* ---- function pointers resolved from libimp.so ---- */
static int (*AI_SetPubAttr)(int, imp_io_attr_t *);
static int (*AI_Enable)(int);
static int (*AI_SetChnParam)(int, int, imp_ichn_param_t *);
static int (*AI_EnableChn)(int, int);
static int (*AI_SetVol)(int, int, int);
static int (*AI_SetGain)(int, int, int);
static int (*AI_PollingFrame)(int, int, unsigned int);
static int (*AI_GetFrame)(int, int, imp_frame_t *, int);
static int (*AI_GetFrameAndRef)(int, int, imp_frame_t *, imp_frame_t *, int);
static int (*AI_ReleaseFrame)(int, int, imp_frame_t *);
static int (*AI_EnableAecRefFrame)(int, int, int, int);
static int (*AO_SetPubAttr)(int, imp_io_attr_t *);
static int (*AO_Enable)(int);
static int (*AO_EnableChn)(int, int);
static int (*AO_SetVol)(int, int, int);
static int (*AO_SetGain)(int, int, int);
static int (*AO_SendFrame)(int, int, imp_frame_t *, int);
static int (*AO_QueryChnStat)(int, int, imp_ochn_state_t *);
static int (*AO_FlushChnBuf)(int, int);
static int (*AO_ClearChnBuf)(int, int);
static int (*SYS_Init)(void);
static int g_sys_init = 0;        /* -S  call IMP_System_Init first */

/* ---- tunables (set from command line) ---- */
static int g_ai_dev      = 1;     /* -A  mic device (prudynt uses 1) */
static int g_mic_vol     = 70;    /* -i  AI volume  [-30..120] */
static int g_mic_gain    = 25;    /* -I  AI gain    [0..31]   */
static int g_ec_tail     = 1024;  /* -T  echo tail in samples (1024 = 128 ms) */
static int g_ec_supp     = -40;   /* -e  residual echo suppression, dB (far-end only) */
static int g_ec_supp_act = -15;   /* -E  residual echo suppression, dB (double-talk) */
static int g_ns          = -15;   /* -n  noise suppression, dB (0 = off) */
static int g_ao_maxq     = 3;     /* -q  max frames queued in AO (latency cap, 20 ms each) */
static int g_dev_rate    = 16000; /* -r  hardware rate for AI/AO (prudynt uses 16000) */
static int g_ao_frmnum   = 4;     /* -F  AO driver buffer depth (frames); AO only starts once full */
static int g_frm;                 /* hardware samples per 20 ms frame */
static int g_ai_ms = 40;          /* -O  mic frame length in ms (20 or 40); 40 keeps the T23 AEC reference whole */
static int g_ai_frm;              /* mic samples per frame */
#define IMP_AI_MAX 640            /* 40 ms at 16 kHz */
static SpeexResamplerState *g_up, *g_down;   /* 8k->dev (spk), dev->8k (mic) */
static volatile int g_ao_busy = -1;
static int g_ref_delay_ms = 0;    /* -Y  delay reference by N ms before AEC (<0: delay mic) */
static int g_aec_engine   = 1;    /* -X  1 = WebRTC AEC (default), 0 = speex */
static int g_nlp          = 1;    /* -N  WebRTC NLP: 0 conservative, 1 moderate, 2 aggressive */
static int g_nlp_floor    = 25;   /* -Z  NLP gain floor, %: higher = more near-end in double talk */
static int g_ydly_set     = 0;    /* -Y given on command line */
static int g_sndcard_ms   = 10;   /* -K  delay hint passed to WebRTC AEC (ms) */
static int g_wns          = 2;    /* -W  WebRTC NS: -1 off, 0 mild .. 3 very aggressive */
static void     *g_waec;
static const char *g_aec3_path = "/tmp/aec3d";   /* -J  path of the AEC3 helper */
static int g_aec3_mode = 1;                      /* -M  AEC3 tuning preset 0..2 */
static int g_aec3_in = -1, g_aec3_out = -1;      /* pipes to/from helper */
static pid_t g_aec3_pid = -1;
static const char *g_dump_path;                  /* -Q  dump raw mic/ref (debug) */

/* Start the AEC3 helper (static glibc C++ program) with pipes on stdin/stdout. */
static int aec3_start(void) {
    int to_child[2], from_child[2];
    if (pipe(to_child) < 0 || pipe(from_child) < 0) return -1;
    signal(SIGPIPE, SIG_IGN);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        dup2(to_child[0], 0);
        dup2(from_child[1], 1);
        close(to_child[0]); close(to_child[1]); close(from_child[0]); close(from_child[1]);
        char ns[8], rate[8], mode[8];
        snprintf(ns, sizeof(ns), "%d", g_wns);
        snprintf(rate, sizeof(rate), "%d", g_dev_rate);
        snprintf(mode, sizeof(mode), "%d", g_aec3_mode);
        execl(g_aec3_path, "aec3d", "-m", mode, "-n", ns, "-r", rate, "-s", g_verbose ? "1" : "0", (char *)NULL);
        _exit(127);
    }
    close(to_child[0]); close(from_child[1]);
    g_aec3_in = to_child[1];
    g_aec3_out = from_child[0];
    g_aec3_pid = pid;
    return 0;
}

static int full_write(int fd, const void *b, size_t n) {
    const uint8_t *p = b;
    while (n) { ssize_t w = write(fd, p, n); if (w <= 0) return -1; p += w; n -= w; }
    return 0;
}
static int full_read(int fd, void *b, size_t n) {
    uint8_t *p = b;
    while (n) { ssize_t r = read(fd, p, n); if (r <= 0) return -1; p += r; n -= r; }
    return 0;
}
static NsHandle *g_wns_h;

/* ---- echo delay estimator (envelope cross-correlation, 1 ms bins) ---- */
#define ENV_N    1000             /* 1 s history */
#define LAG_MIN  (-100)           /* ms */
#define LAG_MAX  400              /* ms */
static int32_t env_mic[ENV_N], env_ref[ENV_N];
static int env_pos;

static void env_push(const int16_t *mic, const int16_t *ref, int n, int per_ms) {
    for (int i = 0; i + per_ms <= n; i += per_ms) {
        int32_t a = 0, b = 0;
        for (int k = 0; k < per_ms; k++) {
            a += mic[i + k] < 0 ? -mic[i + k] : mic[i + k];
            b += ref[i + k] < 0 ? -ref[i + k] : ref[i + k];
        }
        env_mic[env_pos] = a / per_ms;
        env_ref[env_pos] = b / per_ms;
        env_pos = (env_pos + 1) % ENV_N;
    }
}

/* returns best lag in ms (echo in mic comes `lag` ms after ref), score 0..100 */
static int env_estimate(int *score) {
    int64_t mr = 0, mm = 0;
    for (int i = 0; i < ENV_N; i++) { mr += env_ref[i]; mm += env_mic[i]; }
    mr /= ENV_N; mm /= ENV_N;
    int64_t er = 0, em = 0;
    for (int i = 0; i < ENV_N; i++) {
        int64_t r = env_ref[i] - mr, m = env_mic[i] - mm;
        er += r * r; em += m * m;
    }
    *score = 0;
    if (er == 0 || em == 0) return 0;
    int best = 0; double bestc = -1e30;
    for (int lag = LAG_MIN; lag <= LAG_MAX; lag++) {
        int64_t c = 0;
        for (int i = 0; i < ENV_N; i++) {
            int j = i + lag;
            if (j < 0 || j >= ENV_N) continue;
            int ri = (env_pos + i) % ENV_N, mj = (env_pos + j) % ENV_N;
            c += (int64_t)(env_ref[ri] - mr) * (env_mic[mj] - mm);
        }
        if ((double)c > bestc) { bestc = (double)c; best = lag; }
    }
    /* normalised correlation, approx */
    double norm = 1.0;
    { double x = (double)er * (double)em; double r = x; for (int k = 0; k < 30; k++) r = 0.5 * (r + x / r); norm = r; }
    int sc = (int)(100.0 * bestc / norm);
    *score = sc < 0 ? 0 : sc;
    return best;
}

/* simple delay line for ref or mic */
#define DLY_MAX (16000 / 2)       /* up to 500 ms at 16 kHz */
static int16_t dly_buf[DLY_MAX];
static int dly_pos;
static void delay_line(int16_t *x, int n, int dsamp) {
    if (dsamp <= 0) return;
    if (dsamp > DLY_MAX - 1) dsamp = DLY_MAX - 1;
    for (int i = 0; i < n; i++) {
        int rd = (dly_pos - dsamp + DLY_MAX) % DLY_MAX;
        int16_t v = dly_buf[rd];
        dly_buf[dly_pos] = x[i];
        dly_pos = (dly_pos + 1) % DLY_MAX;
        x[i] = v;
    }
}

static SpeexEchoState       *g_echo;
static SpeexPreprocessState *g_pp;
static int g_have_ref;

#define IMP_SYM(var, name) do { \
        *(void **)&var = dlsym(h, name); \
        if (!var && required) { printf("[IMP] missing symbol %s\n", name); return -1; } \
    } while (0)

static int imp_load(void) {
    /* Ingenic libs don't list all their dependencies (missing DT_NEEDED):
       load everything prudynt loads, globally, before libimp. Otherwise
       weak references inside libimp stay NULL and it jumps to address 0. */
    static const char *pre[] = {
        "libgcc_s.so.1", "libatomic.so.1", "libstdc++.so.6", "libuclibcshim.so",
        "libalog.so", "libsysutils.so", "libaudioProcess.so", NULL
    };
    for (int i = 0; pre[i]; i++) {
        void *ph = dlopen(pre[i], RTLD_NOW | RTLD_GLOBAL);
        printf("[IMP] preload %-20s %s\n", pre[i], ph ? "ok" : dlerror());
    }
    void *h = dlopen("libimp.so", RTLD_NOW | RTLD_GLOBAL);
    printf("[IMP] load libimp.so          %s\n", h ? "ok" : "FAILED");
    if (!h) { printf("[IMP] dlopen libimp.so: %s\n", dlerror()); return -1; }

    int required = 1;
    IMP_SYM(AI_SetPubAttr,  "IMP_AI_SetPubAttr");
    IMP_SYM(AI_Enable,      "IMP_AI_Enable");
    IMP_SYM(AI_SetChnParam, "IMP_AI_SetChnParam");
    IMP_SYM(AI_EnableChn,   "IMP_AI_EnableChn");
    IMP_SYM(AI_SetVol,      "IMP_AI_SetVol");
    IMP_SYM(AI_SetGain,     "IMP_AI_SetGain");
    IMP_SYM(AI_PollingFrame,"IMP_AI_PollingFrame");
    IMP_SYM(AI_GetFrame,    "IMP_AI_GetFrame");
    IMP_SYM(AI_ReleaseFrame,"IMP_AI_ReleaseFrame");
    IMP_SYM(AO_SetPubAttr,  "IMP_AO_SetPubAttr");
    IMP_SYM(AO_Enable,      "IMP_AO_Enable");
    IMP_SYM(AO_EnableChn,   "IMP_AO_EnableChn");
    IMP_SYM(AO_SetVol,      "IMP_AO_SetVol");
    IMP_SYM(AO_SetGain,     "IMP_AO_SetGain");
    IMP_SYM(AO_SendFrame,   "IMP_AO_SendFrame");
    required = 0;
    IMP_SYM(AI_GetFrameAndRef,    "IMP_AI_GetFrameAndRef");
    IMP_SYM(AI_EnableAecRefFrame, "IMP_AI_EnableAecRefFrame");
    IMP_SYM(AO_QueryChnStat,      "IMP_AO_QueryChnStat");
    IMP_SYM(AO_FlushChnBuf,       "IMP_AO_FlushChnBuf");
    IMP_SYM(AO_ClearChnBuf,       "IMP_AO_ClearChnBuf");
    IMP_SYM(SYS_Init,             "IMP_System_Init");
    return 0;
}

/* Open AO + AI once at program start; they stay up for the whole run. */
static int imp_audio_init(void) {
    if (imp_load() < 0) return -1;

    if (g_dev_rate != 8000 && g_dev_rate != 16000) g_dev_rate = 16000;
    if (g_offer_g722 && g_dev_rate != 16000) {
        printf("[IMP] G.722 needs 16 kHz hardware rate, switching -r to 16000\n");
        g_dev_rate = 16000;
    }
    g_g722e = g722_encoder_new(64000, 0);
    g_g722d = g722_decoder_new(64000, 0);
    g_frm = g_dev_rate / 50;
    imp_io_attr_t ao = { g_dev_rate, 16, 1, g_ao_frmnum, g_frm, 1 };
    int rc;
#define IMPSTEP(x) (printf("[IMP] %-28s", #x), fflush(stdout), rc = (x), printf(" rc=%d\n", rc), rc)
    if (g_sys_init && SYS_Init) (void)IMPSTEP(SYS_Init());
    if (IMPSTEP(AO_SetPubAttr(0, &ao)) || IMPSTEP(AO_Enable(0)) || IMPSTEP(AO_EnableChn(0, 0))) {
        printf("[IMP] AO init failed (rc=%d) — is prudynt still running?\n", rc);
        return -1;
    }
    (void)IMPSTEP(AO_SetVol(0, 0, g_spk_vol));
    (void)IMPSTEP(AO_SetGain(0, 0, g_spk_gain));

    if (g_ai_ms != 20) g_ai_ms = 40;
    g_ai_frm = g_dev_rate * g_ai_ms / 1000;
    imp_io_attr_t ai = { g_dev_rate, 16, 1, 20, g_ai_frm, 1 };
    imp_ichn_param_t cp = { 20, 0 };
    if (IMPSTEP(AI_SetPubAttr(g_ai_dev, &ai)) || IMPSTEP(AI_Enable(g_ai_dev)) ||
        IMPSTEP(AI_SetChnParam(g_ai_dev, 0, &cp)) || IMPSTEP(AI_EnableChn(g_ai_dev, 0))) {
        printf("[IMP] AI dev %d init failed (rc=%d) — is prudynt still running?\n", g_ai_dev, rc);
        return -1;
    }
    (void)IMPSTEP(AI_SetVol(g_ai_dev, 0, g_mic_vol));
    (void)IMPSTEP(AI_SetGain(g_ai_dev, 0, g_mic_gain));

    g_have_ref = 0;
    if (AI_EnableAecRefFrame && AI_GetFrameAndRef) {
        (void)IMPSTEP(AI_EnableAecRefFrame(g_ai_dev, 0, 0, 0));
        g_have_ref = (rc == 0);
        printf("[IMP] AEC reference frames: %s (rc=%d)\n", g_have_ref ? "ON" : "FAILED", rc);
    } else {
        printf("[IMP] AEC reference not available in this libimp — echo cancel disabled\n");
    }

    int rate = g_dev_rate;
    int tail = g_ec_tail * (rate / 8000);          /* -T is given in 8 kHz samples */
    g_echo = speex_echo_state_init(g_frm, tail);
    speex_echo_ctl(g_echo, SPEEX_ECHO_SET_SAMPLING_RATE, &rate);
    g_pp = speex_preprocess_state_init(g_frm, rate);
    if (g_aec_engine == 3) {
        if (access(g_aec3_path, X_OK) != 0) {
            printf("[AEC3] helper %s not found/executable — falling back to legacy WebRTC AEC\n", g_aec3_path);
            g_aec_engine = 1; g_ref_delay_ms = -40; g_wns = 2;
        } else if (aec3_start() < 0) {
            printf("[AEC3] could not start helper — falling back to legacy WebRTC AEC\n");
            g_aec_engine = 1; g_ref_delay_ms = -40; g_wns = 2;
        } else {
            printf("[AEC3] helper started (pid %d): %s\n", (int)g_aec3_pid, g_aec3_path);
        }
    }
    if (g_aec_engine == 1) {
        /* legacy WebRTC AEC needs the far end to lead the mic; the IMP
           reference is sample-aligned, so delay the mic by 40 ms */
        if (!g_ydly_set) g_ref_delay_ms = -40;
        WebRtcAec_nlp_floor = g_nlp_floor / 100.0f;
        g_waec = WebRtcAec_Create();
        int r1 = g_waec ? WebRtcAec_Init(g_waec, rate, rate) : -1;
        if (r1 == 0) {
            AecConfig cfg = { (int16_t)g_nlp, 0, 0, 0 };
            WebRtcAec_set_config(g_waec, cfg);
            WebRtcAec_enable_delay_agnostic(WebRtcAec_aec_core(g_waec), 1);
            WebRtcAec_enable_extended_filter(WebRtcAec_aec_core(g_waec), 1);
        }
        printf("[AEC] WebRTC AEC init rc=%d (NLP %d, floor %d%%, mic delay %d ms, delay-agnostic, extended filter)\n",
               r1, g_nlp, g_nlp_floor, -g_ref_delay_ms);
        if (r1 != 0) g_aec_engine = 0;
        if (g_wns >= 0) {
            g_wns_h = WebRtcNs_Create();
            int r2 = g_wns_h ? WebRtcNs_Init(g_wns_h, rate) : -1;
            if (r2 == 0) WebRtcNs_set_policy(g_wns_h, g_wns);
            else g_wns_h = NULL;
            printf("[AEC] WebRTC NS init rc=%d (mode %d)\n", r2, g_wns);
        }
    }
    /* float ABI self-test: wrong numbers here = soft/hard-float mismatch */
    {
        volatile float a = 1.0f, b = 2.0f;
        printf("[FPU] expf(1)=%.4f sqrtf(2)=%.4f powf(2,10)=%.1f (expect 2.7183 1.4142 1024.0)\n",
               (double)expf(a), (double)sqrtf(b), (double)powf(b, 10.0f));
    }
    if (rate != 8000) {
        int err;
        g_up   = speex_resampler_init(1, 8000, rate, 5, &err);
        g_down = speex_resampler_init(1, rate, 8000, 5, &err);
    }
    speex_preprocess_ctl(g_pp, SPEEX_PREPROCESS_SET_ECHO_STATE, g_echo);
    int on = 1, off = 0;
    speex_preprocess_ctl(g_pp, SPEEX_PREPROCESS_SET_DENOISE, g_ns ? &on : &off);
    if (g_ns) speex_preprocess_ctl(g_pp, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &g_ns);
    speex_preprocess_ctl(g_pp, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS, &g_ec_supp);
    speex_preprocess_ctl(g_pp, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS_ACTIVE, &g_ec_supp_act);

    printf("[IMP] Audio up @ %d Hz: mic dev %d vol %d gain %d | spk vol %d gain %d | "
           "AEC tail %d ms supp %d/%d dB, NS %d dB\n",
           g_dev_rate, g_ai_dev, g_mic_vol, g_mic_gain, g_spk_vol, g_spk_gain,
           g_ec_tail / 8, g_ec_supp, g_ec_supp_act, g_ns);
    return 0;
}

static int audio_open(sip_state_t *s) {
    speex_echo_state_reset(g_echo);
    if (g_aec_engine == 1 && g_waec) {
        WebRtcAec_Init(g_waec, g_dev_rate, g_dev_rate);
        AecConfig cfg = { (int16_t)g_nlp, 0, 0, 0 };
        WebRtcAec_set_config(g_waec, cfg);
        WebRtcAec_enable_delay_agnostic(WebRtcAec_aec_core(g_waec), 1);
        WebRtcAec_enable_extended_filter(WebRtcAec_aec_core(g_waec), 1);
        if (g_wns_h) { WebRtcNs_Init(g_wns_h, g_dev_rate); WebRtcNs_set_policy(g_wns_h, g_wns); }
    }
    if (g_up)   speex_resampler_reset_mem(g_up);
    if (g_down) speex_resampler_reset_mem(g_down);
    if (AO_ClearChnBuf) AO_ClearChnBuf(0, 0);
    else if (AO_FlushChnBuf) AO_FlushChnBuf(0, 0);
    if (g_g722e) { g722_encoder_destroy(g_g722e); g_g722e = g722_encoder_new(64000, 0); }
    if (g_g722d) { g722_decoder_destroy(g_g722d); g_g722d = g722_decoder_new(64000, 0); }
    s->spk_active = 1;
    s->spk_loud_until = 0;
    printf("[AUDIO] IMP direct audio, full-duplex, %s AEC %s, codec %s\n",
           g_aec_engine == 3 ? "WebRTC AEC3" : g_aec_engine == 1 ? "WebRTC" : "speex",
           g_have_ref ? "active" : "OFF (no reference)",
           s->codec == 9 ? "G.722" : "PCMU");
    return 0;
}

static void audio_close(sip_state_t *s) {
    s->spk_active = 0;   /* threads stop on in_call = 0; devices stay open */
}

static inline int peak16(const int16_t *b, int n) {
    int p = 0;
    for (int i = 0; i < n; i++) { int v = b[i] < 0 ? -b[i] : b[i]; if (v > p) p = v; }
    return p;
}

/* ---- mic: AI frame (+ speaker reference) -> AEC -> 8 kHz -> RTP ---- */
static void *mic_thread(void *arg) {
    sip_state_t *s = (sip_state_t *)arg;
    int16_t mic[IMP_AI_MAX], ref[IMP_AI_MAX], out[IMP_AI_MAX], tx[RTP_FRM * 2];
    int pk_mic = 0, pk_ref = 0, pk_out = 0, cnt = 0;

    printf("[MIC] Thread started (IMP AI dev %d, %d Hz, %d ms frames, AEC %s, ref delay %d ms)\n",
           g_ai_dev, g_dev_rate, g_ai_ms, g_have_ref ? "on" : "off", g_ref_delay_ms);
    memset(dly_buf, 0, sizeof(dly_buf)); dly_pos = 0;

    while (s->running && s->in_call) {
        if (AI_PollingFrame(g_ai_dev, 0, 100) != 0) continue;

        imp_frame_t frm, rfrm;
        memset(&frm, 0, sizeof(frm));
        memset(&rfrm, 0, sizeof(rfrm));
        int rc = g_have_ref
            ? AI_GetFrameAndRef(g_ai_dev, 0, &frm, &rfrm, IMP_BLOCK)
            : AI_GetFrame(g_ai_dev, 0, &frm, IMP_BLOCK);
        if (rc != 0) continue;

        int n = frm.len / 2;
        if (n > g_ai_frm) n = g_ai_frm;
        memcpy(mic, frm.virAddr, n * 2);
        if (g_have_ref && rfrm.virAddr && rfrm.len >= n * 2)
            memcpy(ref, rfrm.virAddr, n * 2);
        else
            memset(ref, 0, sizeof(ref));
        {
            static int shown;
            if (!shown++)
                printf("[DIAG] mic len %d bw %d mode %d ts %lld | ref %p len %d bw %d mode %d ts %lld\n",
                       frm.len, frm.bitwidth, frm.soundmode, (long long)frm.timeStamp,
                       (void *)rfrm.virAddr, rfrm.len, rfrm.bitwidth, rfrm.soundmode,
                       (long long)rfrm.timeStamp);
        }
        if (g_dump_path) {
            static FILE *dm, *dr;
            static int dn;
            if (!dm) {
                char p[160];
                snprintf(p, sizeof(p), "%s.mic", g_dump_path); dm = fopen(p, "wb");
                snprintf(p, sizeof(p), "%s.ref", g_dump_path); dr = fopen(p, "wb");
            }
            if (dm && dr && dn < g_dev_rate * 20) {
                fwrite(mic, 2, n, dm);
                if (rfrm.virAddr && rfrm.len > 0) fwrite(rfrm.virAddr, 1, rfrm.len, dr);
                dn += n;
                if (dn >= g_dev_rate * 20) { fclose(dm); fclose(dr); dm = dr = (FILE *)1; printf("[DIAG] dump done\n"); }
            }
        }
        AI_ReleaseFrame(g_ai_dev, 0, &frm);
        if (n != g_ai_frm) continue;            /* AEC needs whole frames */

        /* measure echo delay on the raw signals (before any alignment) */
        if (g_verbose && g_have_ref) env_push(mic, ref, n, g_dev_rate / 1000);

        /* align: delay the reference (echo arrives late) or the mic (echo early) */
        if (g_ref_delay_ms > 0)      delay_line(ref, n, g_ref_delay_ms * g_dev_rate / 1000);
        else if (g_ref_delay_ms < 0) delay_line(mic, n, -g_ref_delay_ms * g_dev_rate / 1000);

        if (g_aec_engine == 3 && g_aec3_in >= 0) {
            int blk = g_dev_rate / 100;
            for (int off = 0; off + blk <= n; off += blk) {
                if (full_write(g_aec3_in, ref + off, blk * 2) < 0 ||
                    full_write(g_aec3_in, mic + off, blk * 2) < 0 ||
                    full_read(g_aec3_out, out + off, blk * 2) < 0) {
                    printf("[AEC3] helper died — sending raw mic\n");
                    close(g_aec3_in); close(g_aec3_out);
                    g_aec3_in = g_aec3_out = -1;
                    memcpy(out + off, mic + off, (n - off) * 2);
                    break;
                }
            }
        } else if (g_aec_engine == 1 && g_waec) {
            /* WebRTC works on 10 ms blocks: 160 samples @ 16 kHz, 80 @ 8 kHz */
            int blk = g_dev_rate / 100;
            float fn[IMP_FRM_MAX / 2], ff[IMP_FRM_MAX / 2], fo[IMP_FRM_MAX / 2], fo2[IMP_FRM_MAX / 2];
            for (int off = 0; off + blk <= n; off += blk) {
                for (int i = 0; i < blk; i++) { fn[i] = mic[off + i]; ff[i] = ref[off + i]; }
                const float *nb[1] = { fn };
                float *ob[1] = { fo };
                if (g_have_ref) {
                    WebRtcAec_BufferFarend(g_waec, ff, blk);
                    if (WebRtcAec_Process(g_waec, nb, 1, ob, blk, (int16_t)g_sndcard_ms, 0) != 0)
                        memcpy(fo, fn, blk * sizeof(float));
                } else {
                    memcpy(fo, fn, blk * sizeof(float));
                }
                float *src = fo;
                if (g_wns_h) {
                    const float *nb2[1] = { fo };
                    float *ob2[1] = { fo2 };
                    WebRtcNs_Analyze(g_wns_h, fo);
                    WebRtcNs_Process(g_wns_h, nb2, 1, ob2);
                    src = fo2;
                }
                for (int i = 0; i < blk; i++) {
                    float v = src[i];
                    out[off + i] = (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : v);
                }
            }
        } else {
            for (int off = 0; off + g_frm <= n; off += g_frm) {
                if (g_have_ref) speex_echo_cancellation(g_echo, mic + off, ref + off, out + off);
                else            memcpy(out + off, mic + off, g_frm * 2);
                speex_preprocess_run(g_pp, out + off);
            }
        }

        if (g_verbose) {
            int a = peak16(mic, n), b = peak16(ref, n), c = peak16(out, n);
            if (a > pk_mic) pk_mic = a;
            if (b > pk_ref) pk_ref = b;
            if (c > pk_out) pk_out = c;
            if (++cnt >= 1000 / g_ai_ms) {
                printf("[LVL] web->spk %5d | spk ref %5d | mic raw %5d -> sent %5d | AO queue %d\n",
                       g_in_peak, pk_ref, pk_mic, pk_out, g_ao_busy);
                if (g_have_ref && pk_ref > 3000) {
                    int sc, lag = env_estimate(&sc);
                    printf("[ECHO] delay estimate: echo arrives %+d ms after ref (match %d%%)\n", lag, sc);
                }
                g_in_peak = pk_mic = pk_ref = pk_out = cnt = 0;
            }
        }

        for (int off = 0; off + g_frm <= n; off += g_frm) {
            int txn = g_frm;
            const int16_t *txp = out + off;
            if (s->codec != 9 && g_down) {       /* PCMU: 16 kHz -> 8 kHz */
                spx_uint32_t inl = g_frm, outl = RTP_FRM * 2;
                speex_resampler_process_int(g_down, 0, out + off, &inl, tx, &outl);
                txn = outl; txp = tx;
            }
            if (txn > 0) rtp_send_frame(s, txp, txn);
        }
    }
    printf("[MIC] Thread stopped\n");
    return NULL;
}

/* ---- speaker: RTP (8 kHz) -> resample -> AO (bounded queue) ---- */
static void *spk_thread(void *arg) {
    sip_state_t *s = (sip_state_t *)arg;
    int16_t pcm[IMP_FRM_MAX], dev[IMP_FRM_MAX + 16];
    int dropped = 0;

    printf("[SPK] Thread started (IMP AO dev 0, %d Hz, max queue %d ms)\n",
           g_dev_rate, g_ao_maxq * 20);

    while (s->running && s->in_call) {
        struct pollfd pfd = { s->rtp_fd, POLLIN, 0 };
        if (poll(&pfd, 1, 50) <= 0) continue;

        int in_rate = 8000;
        int n = rtp_recv_frame(s, pcm, IMP_FRM_MAX, &in_rate);
        if (n <= 0) continue;

        int pk = peak16(pcm, n);
        if (pk > g_in_peak) g_in_peak = pk;

        /* anti-clip limiter + optional software gain */
        if (g_limit > 0) {
            static int lim_gain = 1024;                         /* Q10 */
            int amp = g_spk_amp > 1 ? g_spk_amp : 1;
            int lim = g_limit / amp;
            int want = (pk * lim_gain >> 10) > lim ? (lim << 10) / (pk ? pk : 1) : 1024;
            if (want < lim_gain) lim_gain = want;
            else if (lim_gain < 1024) lim_gain += 16;
            if (lim_gain < 1024)
                for (int i = 0; i < n; i++) pcm[i] = (int16_t)((int)pcm[i] * lim_gain >> 10);
        }
        if (g_spk_amp > 1) amplify_samples(pcm, n, g_spk_amp);

        const int16_t *outp = pcm;
        int outn = n;
        if (g_up && in_rate == 8000) {             /* PCMU: 8 kHz -> 16 kHz */
            spx_uint32_t inl = n, outl = IMP_FRM_MAX + 16;
            speex_resampler_process_int(g_up, 0, pcm, &inl, dev, &outl);
            outp = dev; outn = outl;
        }

        if (AO_QueryChnStat) {
            imp_ochn_state_t st;
            if (AO_QueryChnStat(0, 0, &st) == 0) {
                g_ao_busy = st.chnBusyNum;
                if (st.chnBusyNum > g_ao_maxq) {         /* latency cap */
                    if (++dropped % 50 == 1)
                        printf("[SPK] AO queue %d/%d frames (free %d), dropping\n",
                               st.chnBusyNum, st.chnTotalNum, st.chnFreeNum);
                    continue;
                }
            }
        }

        imp_frame_t f;
        memset(&f, 0, sizeof(f));
        f.bitwidth = 16;
        f.soundmode = 1;
        f.virAddr = (uint32_t *)outp;
        f.len = outn * 2;
        AO_SendFrame(0, 0, &f, IMP_BLOCK);
    }
    printf("[SPK] Thread stopped\n");
    return NULL;
}

/* Keep prompts/tones at most ~120 ms ahead of real time. AO_SendFrame accepts
   far more than its queue depth, and anything buffered before a call starts
   would delay the call audio by the same amount. */
typedef struct { long long t0; long long sent; } pace_t;
static void pace_wait(pace_t *p, int n) {
    if (!p->t0) p->t0 = now_ms();
    for (;;) {
        long long ahead = p->sent - (now_ms() - p->t0) * g_dev_rate / 1000;
        if (ahead <= g_dev_rate * 120 / 1000) break;
        usleep(5000);
    }
    p->sent += n;
}

/* ---- Prompt playback (idle only): "play /path.wav" on the control FIFO ---- */
static volatile int g_play_busy, g_play_abort;

static void *play_thread(void *arg) {
    char *path = (char *)arg;
    sip_state_t *s = &g_state;
    FILE *f = fopen(path, "rb");
    if (!f) { printf("[PLAY] cannot open %s\n", path); goto out; }

    unsigned char hdr[12], ck[8];
    int rate = 8000, ch = 1, bits = 16;
    long data_len = -1;
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        printf("[PLAY] %s: not a WAV file\n", path); fclose(f); goto out;
    }
    while (fread(ck, 1, 8, f) == 8) {
        long len = ck[4] | ck[5] << 8 | ck[6] << 16 | (long)ck[7] << 24;
        if (!memcmp(ck, "fmt ", 4)) {
            unsigned char fmt[16];
            if (len < 16 || fread(fmt, 1, 16, f) != 16) break;
            ch = fmt[2] | fmt[3] << 8;
            rate = fmt[4] | fmt[5] << 8 | fmt[6] << 16 | fmt[7] << 24;
            bits = fmt[14] | fmt[15] << 8;
            fseek(f, len - 16 + (len & 1), SEEK_CUR);
        } else if (!memcmp(ck, "data", 4)) {
            data_len = len;
            break;
        } else {
            fseek(f, len + (len & 1), SEEK_CUR);
        }
    }
    if (data_len < 0 || bits != 16 || ch != 1 || rate < 8000 || rate > 48000) {
        printf("[PLAY] %s: need 16-bit mono PCM WAV\n", path); fclose(f); goto out;
    }

    int err;
    SpeexResamplerState *rs = rate != g_dev_rate ?
        speex_resampler_init(1, rate, g_dev_rate, 5, &err) : NULL;
    int16_t in[IMP_FRM_MAX], outb[IMP_FRM_MAX * 3];
    int in_n = rate / 50;
    if (in_n > IMP_FRM_MAX) in_n = IMP_FRM_MAX;
    printf("[PLAY] %s (%d Hz, %ld bytes)\n", path, rate, data_len);

    int n;
    pace_t pc = { 0, 0 };
    while (data_len > 0 && !g_play_abort && !s->in_call && !s->calling &&
           (n = fread(in, 2, in_n, f)) > 0) {
        data_len -= n * 2;
        int pk = peak16(in, n);
        if (g_limit > 0 && pk > g_limit)
            for (int i = 0; i < n; i++) in[i] = (int16_t)((int)in[i] * g_limit / pk);
        const int16_t *p = in;
        int pn = n;
        if (rs) {
            spx_uint32_t il = n, ol = sizeof(outb) / 2;
            speex_resampler_process_int(rs, 0, in, &il, outb, &ol);
            p = outb; pn = ol;
        }
        imp_frame_t fr;
        memset(&fr, 0, sizeof(fr));
        fr.bitwidth = 16;
        fr.soundmode = 1;
        fr.virAddr = (uint32_t *)p;
        fr.len = pn * 2;
        pace_wait(&pc, pn);
        AO_SendFrame(0, 0, &fr, IMP_BLOCK);
    }
    fclose(f);
    if (rs) speex_resampler_destroy(rs);

    /* AO starts/finishes playback only on a full buffer: flush with silence */
    memset(outb, 0, sizeof(outb));
    for (int i = 0; i < g_ao_frmnum + 1 && !g_play_abort && !s->in_call; i++) {
        imp_frame_t fr;
        memset(&fr, 0, sizeof(fr));
        fr.bitwidth = 16;
        fr.soundmode = 1;
        fr.virAddr = (uint32_t *)outb;
        fr.len = g_frm * 2;
        pace_wait(&pc, g_frm);
        AO_SendFrame(0, 0, &fr, IMP_BLOCK);
    }
out:
    free(path);
    g_play_busy = 0;
    return NULL;
}

static void play_prompt(const char *path) {
    if (g_state.in_call || g_state.calling) return;
    if (g_play_busy) { printf("[PLAY] busy, skipping %s\n", path); return; }
    char *p = strdup(path);
    if (!p) return;
    g_play_busy = 1;
    g_play_abort = 0;
    pthread_t t;
    if (pthread_create(&t, NULL, play_thread, p) != 0) { free(p); g_play_busy = 0; return; }
    pthread_detach(t);
}

static void play_stop(void) {
    g_play_abort = 1;
    for (int i = 0; i < 40 && g_play_busy; i++) usleep(5000);
}

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
/* ---- Call progress tones, same cadences as the ESP32 endpoint ---- */
enum { TONE_BYE = 1, TONE_RING_IN, TONE_CALL_OUT, TONE_CONFIG };
static const struct { int f1, f2, on_ms, off_ms, count; const char *name; } g_tones[] = {
    [TONE_BYE]      = {  500,   0,  200,  400, 3, "hangup" },
    [TONE_RING_IN]  = {  440, 480,  400,  200, 2, "ring" },
    [TONE_CALL_OUT] = {  425,   0, 1500, 1000, 5, "ringback" },
    [TONE_CONFIG]   = { 1200,   0,  100,  100, 4, "setup" },
};
static int g_tone_amp = 6000;
static volatile int g_tone_req, g_tone_delay;

static void tone_send(const int16_t *p, int n) {
    imp_frame_t fr;
    memset(&fr, 0, sizeof(fr));
    fr.bitwidth = 16;
    fr.soundmode = 1;
    fr.virAddr = (uint32_t *)p;
    fr.len = n * 2;
    AO_SendFrame(0, 0, &fr, IMP_BLOCK);
}

static void *tone_thread(void *arg) {
    (void)arg;
    sip_state_t *s = &g_state;
    int t = g_tone_req;
    if (g_tone_delay > 0) usleep(g_tone_delay * 1000);
    const int rate = g_dev_rate, frm = g_frm;
    int16_t buf[IMP_FRM_MAX];
    double w1 = 2.0 * M_PI * g_tones[t].f1 / rate, w2 = 2.0 * M_PI * g_tones[t].f2 / rate;
    long idx = 0;
    int on = g_tones[t].on_ms * rate / 1000, off = g_tones[t].off_ms * rate / 1000;
    int cycle = on + off, beeps = 0;
    pace_t pc = { 0, 0 };
    printf("[TONE] %s\n", g_tones[t].name);
    while (!g_play_abort) {
        if (t == TONE_CALL_OUT) {
            if (!s->calling || s->in_call) break;
        } else if (s->in_call && t != TONE_RING_IN) {
            break;
        }
        for (int i = 0; i < frm; i++, idx++) {
            int pos = idx % cycle;
            double v = 0;
            if (pos < on) {
                v = sin(w1 * pos);
                if (g_tones[t].f2) v = (v + sin(w2 * pos)) / 2;
            }
            buf[i] = (int16_t)(v * g_tone_amp);
        }
        pace_wait(&pc, frm);
        tone_send(buf, frm);
        if (idx >= (long)cycle * (beeps + 1)) {
            beeps++;
            if (beeps >= g_tones[t].count && t != TONE_CALL_OUT) break;
        }
    }
    memset(buf, 0, sizeof(buf));
    for (int i = 0; i < g_ao_frmnum + 1 && !g_play_abort && !s->in_call; i++) {
        pace_wait(&pc, frm);
        tone_send(buf, frm);
    }
    g_play_busy = 0;
    return NULL;
}

static void play_tone(int tone, int delay_ms) {
    play_stop();
    g_play_abort = 0;
    g_play_busy = 1;
    g_tone_req = tone;
    g_tone_delay = delay_ms;
    pthread_t t;
    if (pthread_create(&t, NULL, tone_thread, NULL) != 0) { g_play_busy = 0; return; }
    pthread_detach(t);
}

#define SND_DIR "/usr/share/nursecall/"
static void play_busy_prompt(void) {
    play_stop();
    play_prompt(SND_DIR "busy.wav");
}

static void play_boot_prompt(void) {
    if (access("/run/portal_mode", F_OK) == 0) {
        play_tone(TONE_CONFIG, 0);
        return;
    }
    if (access("/run/nc_boot_prompt", F_OK) == 0) return;
    int fd = open("/run/nc_boot_prompt", O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
    play_prompt(SND_DIR "startup.wav");
}
