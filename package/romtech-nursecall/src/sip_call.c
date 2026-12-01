/*
 * Minimal SIP Client for Nurse Call Button
 * Target: Ingenic T23N (MIPS32 LE) with Prudynt FIFO audio
 *
 * Features:
 *   - SIP REGISTER with server
 *   - SIP INVITE (make call) on button press
 *   - RTP audio streaming (G.711 u-law / PCMU)
 *   - SIP BYE (hang up)
 *   - Audio via Prudynt FIFOs (16kHz) with 8kHz resampling for G.711
 *
 * Usage: sip_call -s <sip_server> -u <username> -p <password> -d <dial_number>
 *
 * Build: mipsel-linux-gnu-gcc -static -O2 -o sip_call sip_call.c -lpthread
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
/* No OSS soundcard needed — using Prudynt FIFOs */
#include <sys/stat.h>
#include <sys/time.h>
#include <poll.h>

/* ---- Configuration ---- */
#define SIP_PORT        5060
#define RTP_PORT_BASE   10000
#define AUDIO_RATE      8000        /* G.711 / RTP rate */
#define PRUDYNT_RATE    16000       /* Prudynt FIFO rate */
#define AUDIO_CHANNELS  1
#define AUDIO_BITS      16
#define RTP_PTIME       20          /* ms per RTP packet */
#define RTP_SAMPLES     (AUDIO_RATE * RTP_PTIME / 1000)  /* 160 samples @ 8kHz */
#define PRUDYNT_SAMPLES (PRUDYNT_RATE * RTP_PTIME / 1000) /* 320 samples @ 16kHz */
#define MIC_FIFO        "/run/prudynt/audio_mic.pcm"
#define SPK_CMD_FIFO    "/run/prudynt/audio_out"
#define SPK_WAV_A       "/tmp/sip_spk_a.wav"
#define SPK_WAV_B       "/tmp/sip_spk_b.wav"
#define SPK_CHUNK_MS    40          /* ms per speaker WAV chunk (lower = less delay) */
#define SPK_CHUNK_SAMPLES (PRUDYNT_RATE * SPK_CHUNK_MS / 1000)  /* 960 */
#define RTP_PAYLOAD     0           /* PCMU (G.711 u-law) */
#define MAX_SIP_MSG     4096
#define REGISTER_EXPIRE 300
/* Echo ducking: tunable via -t <thresh> and -H <hold_ms> */
static int g_duck_thresh  = 800;    /* incoming peak above this = far-end talking */
static int g_duck_hold_ms = 600;    /* keep mic ducked this long after loud audio
                                       (must cover prudynt playback latency) */
static int g_daemon = 0;           /* -b: no stdin, control via FIFO only */
static int g_offer_g722 = 1;       /* -C: 1 = offer G.722 (wideband) first, 0 = PCMU only */
static int g_spk_amp = 3;          /* -a: software speaker amplification (1-4) */
static int g_spk_vol = 90;         /* -V: prudynt PLAY volume (0-100) */
static int g_duck_pct = 25;        /* -D: mic level while ducked, percent (0 = mute) */
static int g_spk_gain = 15;        /* -G: prudynt PLAY hardware gain (0-31) */
static int g_limit = 12000;        /* -L: soft limit for incoming audio peak (0 = off) */
static int g_verbose = 0;           /* -v: print audio levels every second */
static int g_auto_answer_ms = 1000; /* -U: answer incoming calls after N ms (-1 = never) */
static volatile int g_in_peak = 0;  /* max incoming (web->spk) level, reset each second */

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- G.711 u-law decode table ---- */
static const int16_t ulaw_decode_table[256] = {
    -32124,-31100,-30076,-29052,-28028,-27004,-25980,-24956,
    -23932,-22908,-21884,-20860,-19836,-18812,-17788,-16764,
    -15996,-15484,-14972,-14460,-13948,-13436,-12924,-12412,
    -11900,-11388,-10876,-10364, -9852, -9340, -8828, -8316,
     -7932, -7676, -7420, -7164, -6908, -6652, -6396, -6140,
     -5884, -5628, -5372, -5116, -4860, -4604, -4348, -4092,
     -3900, -3772, -3644, -3516, -3388, -3260, -3132, -3004,
     -2876, -2748, -2620, -2492, -2364, -2236, -2108, -1980,
     -1884, -1820, -1756, -1692, -1628, -1564, -1500, -1436,
     -1372, -1308, -1244, -1180, -1116, -1052,  -988,  -924,
      -876,  -844,  -812,  -780,  -748,  -716,  -684,  -652,
      -620,  -588,  -556,  -524,  -492,  -460,  -428,  -396,
      -372,  -356,  -340,  -324,  -308,  -292,  -276,  -260,
      -244,  -228,  -212,  -196,  -180,  -164,  -148,  -132,
      -120,  -112,  -104,   -96,   -88,   -80,   -72,   -64,
       -56,   -48,   -40,   -32,   -24,   -16,    -8,     0,
     32124, 31100, 30076, 29052, 28028, 27004, 25980, 24956,
     23932, 22908, 21884, 20860, 19836, 18812, 17788, 16764,
     15996, 15484, 14972, 14460, 13948, 13436, 12924, 12412,
     11900, 11388, 10876, 10364,  9852,  9340,  8828,  8316,
      7932,  7676,  7420,  7164,  6908,  6652,  6396,  6140,
      5884,  5628,  5372,  5116,  4860,  4604,  4348,  4092,
      3900,  3772,  3644,  3516,  3388,  3260,  3132,  3004,
      2876,  2748,  2620,  2492,  2364,  2236,  2108,  1980,
      1884,  1820,  1756,  1692,  1628,  1564,  1500,  1436,
      1372,  1308,  1244,  1180,  1116,  1052,   988,   924,
       876,   844,   812,   780,   748,   716,   684,   652,
       620,   588,   556,   524,   492,   460,   428,   396,
       372,   356,   340,   324,   308,   292,   276,   260,
       244,   228,   212,   196,   180,   164,   148,   132,
       120,   112,   104,    96,    88,    80,    72,    64,
        56,    48,    40,    32,    24,    16,     8,     0
};

static unsigned char linear_to_ulaw(int16_t sample) {
    int sign, exponent, mantissa;
    unsigned char ulaw;
    const int BIAS = 0x84;
    const int CLIP = 32635;

    sign = (sample >> 8) & 0x80;
    if (sign) sample = -sample;
    if (sample > CLIP) sample = CLIP;
    sample += BIAS;

    exponent = 7;
    for (int expMask = 0x4000; (sample & expMask) == 0 && exponent > 0;
         exponent--, expMask >>= 1);
    mantissa = (sample >> (exponent + 3)) & 0x0F;
    ulaw = ~(sign | (exponent << 4) | mantissa);
    return ulaw;
}

/* ---- Global State ---- */
typedef struct {
    /* SIP config */
    char server[256];
    int  server_port;
    char username[128];
    char password[128];
    char dial[128];
    char local_ip[64];
    int  local_sip_port;
    int  local_rtp_port;

    /* SIP state */
    int  sip_fd;
    char call_id[128];
    char from_tag[32];
    char to_tag[32];
    int  cseq;
    int  registered;
    int  calling;        /* INVITE sent, no final response yet */
    int  in_call;

    /* RTP */
    int  rtp_fd;
    struct sockaddr_in rtp_remote;
    uint16_t rtp_seq;
    uint32_t rtp_ts;
    int      codec;      /* negotiated RTP payload type: 0 = PCMU, 9 = G.722 */
    uint32_t rtp_ssrc;

    /* Audio */
    int  mic_fd;
    int  spk_active;             /* 1 = speaker output enabled */
    volatile long long spk_loud_until; /* ms timestamp: mic ducked until this time */

    /* Control */
    volatile int running;
    volatile int want_call;
    volatile int want_hangup;

    /* Incoming calls */
    char reg_call_id[64];
    int  ringing;            /* INVITE received, not answered yet */
    int  incoming;           /* current call was answered by us */
    long long answer_at;     /* auto-answer time (ms) */
    char in_req[MAX_SIP_MSG];
    struct sockaddr_in in_from;
    char in_tag[32];
    char in_ok[MAX_SIP_MSG]; /* our 200 OK, kept for retransmission */
    int  in_ok_len, in_acked, in_retx;
    long long in_next;
    int  in_cseq;
    unsigned inv_branch;     /* Via branch of our pending INVITE (for CANCEL) */
    int  inv_cseq;
} sip_state_t;

static sip_state_t g_state;

/* ---- Utility ---- */
static void gen_random_str(char *buf, int len) {
    static const char chars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int i = 0; i < len - 1; i++)
        buf[i] = chars[rand() % (sizeof(chars) - 1)];
    buf[len - 1] = 0;
}

static void get_local_ip(const char *server, char *ip, int iplen) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    inet_pton(AF_INET, server, &addr.sin_addr);
    connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    struct sockaddr_in local;
    socklen_t slen = sizeof(local);
    getsockname(fd, (struct sockaddr*)&local, &slen);
    inet_ntop(AF_INET, &local.sin_addr, ip, iplen);
    close(fd);
}

static char *sip_get_header(const char *msg, const char *name) {
    static char val[512];
    char search[128];
    snprintf(search, sizeof(search), "\r\n%s:", name);
    const char *p = strstr(msg, search);
    if (!p) {
        /* Try case-insensitive first char */
        snprintf(search, sizeof(search), "\r\n%c%s:", name[0] ^ 0x20, name + 1);
        p = strstr(msg, search);
    }
    if (!p) return NULL;
    p += strlen(search);
    while (*p == ' ') p++;
    int i = 0;
    while (*p && *p != '\r' && *p != '\n' && i < (int)sizeof(val) - 1)
        val[i++] = *p++;
    val[i] = 0;
    return val;
}

/* ---- SIP Message Builders ---- */
static int sip_send(sip_state_t *s, const char *msg, int len,
                     struct sockaddr_in *dest) {
    return sendto(s->sip_fd, msg, len, 0, (struct sockaddr*)dest, sizeof(*dest));
}

static struct sockaddr_in sip_server_addr(sip_state_t *s) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(s->server_port);
    inet_pton(AF_INET, s->server, &addr.sin_addr);
    return addr;
}

static void sip_register(sip_state_t *s) {
    char msg[MAX_SIP_MSG];
    s->cseq++;

    int n = snprintf(msg, sizeof(msg),
        "REGISTER sip:%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%08x;rport\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %d REGISTER\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "Max-Forwards: 70\r\n"
        "Expires: %d\r\n"
        "User-Agent: RomtechNurseCall/1.0\r\n"
        "Content-Length: 0\r\n"
        "\r\n",
        s->server,
        s->local_ip, s->local_sip_port, rand(),
        s->username, s->server, s->from_tag,
        s->username, s->server,
        s->reg_call_id,
        s->cseq,
        s->username, s->local_ip, s->local_sip_port,
        REGISTER_EXPIRE);

    struct sockaddr_in dest = sip_server_addr(s);
    sip_send(s, msg, n, &dest);
    printf("[SIP] REGISTER sent to %s\n", s->server);
}

static void sip_invite(sip_state_t *s) {
    char msg[MAX_SIP_MSG];
    char sdp[1024];
    s->cseq++;

    /* Generate new call-id for this call */
    gen_random_str(s->call_id, 32);
    s->to_tag[0] = 0;

    int sdp_len = snprintf(sdp, sizeof(sdp),
        "v=0\r\n"
        "o=%s 0 0 IN IP4 %s\r\n"
        "s=NurseCall\r\n"
        "c=IN IP4 %s\r\n"
        "t=0 0\r\n"
#ifdef USE_IMP
        "m=audio %d RTP/AVP %s\r\n"
        "%s"
        "a=rtpmap:0 PCMU/8000\r\n"
#else
        "m=audio %d RTP/AVP 0\r\n"
        "a=rtpmap:0 PCMU/8000\r\n"
#endif
        "a=ptime:%d\r\n"
        "a=sendrecv\r\n",
        s->username, s->local_ip,
        s->local_ip,
        s->local_rtp_port,
#ifdef USE_IMP
        g_offer_g722 ? "9 0" : "0",
        g_offer_g722 ? "a=rtpmap:9 G722/8000\r\n" : "",
#endif
        RTP_PTIME);

    s->inv_branch = (unsigned)rand();
    s->inv_cseq = s->cseq;
    int n = snprintf(msg, sizeof(msg),
        "INVITE sip:%s@%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%08x;rport\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %d INVITE\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "Max-Forwards: 70\r\n"
        "Content-Type: application/sdp\r\n"
        "User-Agent: RomtechNurseCall/1.0\r\n"
        "Content-Length: %d\r\n"
        "\r\n"
        "%s",
        s->dial, s->server,
        s->local_ip, s->local_sip_port, s->inv_branch,
        s->username, s->server, s->from_tag,
        s->dial, s->server,
        s->call_id,
        s->cseq,
        s->username, s->local_ip, s->local_sip_port,
        sdp_len,
        sdp);

    struct sockaddr_in dest = sip_server_addr(s);
    sip_send(s, msg, n, &dest);
    printf("[SIP] INVITE sent to %s@%s\n", s->dial, s->server);
}

static void sip_ack_branch(sip_state_t *s, unsigned branch) {
    char msg[MAX_SIP_MSG];

    int n = snprintf(msg, sizeof(msg),
        "ACK sip:%s@%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%08x;rport\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>%s%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %d ACK\r\n"
        "Max-Forwards: 70\r\n"
        "Content-Length: 0\r\n"
        "\r\n",
        s->dial, s->server,
        s->local_ip, s->local_sip_port, branch,
        s->username, s->server, s->from_tag,
        s->dial, s->server,
        s->to_tag[0] ? ";tag=" : "", s->to_tag,
        s->call_id,
        s->cseq);

    struct sockaddr_in dest = sip_server_addr(s);
    sip_send(s, msg, n, &dest);
    printf("[SIP] ACK sent\n");
}

static void sip_ack(sip_state_t *s) { sip_ack_branch(s, (unsigned)rand()); }

static void sip_cancel(sip_state_t *s) {
    char msg[MAX_SIP_MSG];
    int n = snprintf(msg, sizeof(msg),
        "CANCEL sip:%s@%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%08x;rport\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %d CANCEL\r\n"
        "Max-Forwards: 70\r\n"
        "Content-Length: 0\r\n"
        "\r\n",
        s->dial, s->server,
        s->local_ip, s->local_sip_port, s->inv_branch,
        s->username, s->server, s->from_tag,
        s->dial, s->server,
        s->call_id, s->inv_cseq);
    struct sockaddr_in dest = sip_server_addr(s);
    sip_send(s, msg, n, &dest);
    printf("[SIP] CANCEL sent\n");
}

static void sip_bye(sip_state_t *s) {
    char msg[MAX_SIP_MSG];
    s->cseq++;

    int n = snprintf(msg, sizeof(msg),
        "BYE sip:%s@%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%08x;rport\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>%s%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %d BYE\r\n"
        "Max-Forwards: 70\r\n"
        "Content-Length: 0\r\n"
        "\r\n",
        s->dial, s->server,
        s->local_ip, s->local_sip_port, rand(),
        s->username, s->server, s->from_tag,
        s->dial, s->server,
        s->to_tag[0] ? ";tag=" : "", s->to_tag,
        s->call_id,
        s->cseq);

    struct sockaddr_in dest = sip_server_addr(s);
    sip_send(s, msg, n, &dest);
    s->in_call = 0;
    printf("[SIP] BYE sent\n");
}

/* Copy every header line called `name` (or its compact form) from req. */
static void sip_copy_headers(const char *req, const char *name, char compact,
                             char *out, int outlen) {
    int used = 0;
    out[0] = 0;
    const char *p = strstr(req, "\r\n");
    while (p && p[2] && !(p[2] == '\r' && p[3] == '\n')) {
        const char *line = p + 2;
        const char *eol = strstr(line, "\r\n");
        if (!eol) break;
        size_t nl = strlen(name);
        const char *val = NULL;
        if (!strncasecmp(line, name, nl) && line[nl] == ':') val = line + nl + 1;
        else if (compact && (line[0] == compact || line[0] == (compact ^ 0x20)) && line[1] == ':') val = line + 2;
        if (val) {
            while (*val == ' ') val++;
            used += snprintf(out + used, outlen - used, "%s: %.*s\r\n", name, (int)(eol - val), val);
            if (used >= outlen) { out[outlen - 1] = 0; return; }
        }
        p = eol;
    }
}

/* Build a response to `req`; returns its length. totag is added to To if missing. */
static int sip_build_response(sip_state_t *s, const char *req, int code, const char *reason,
                              const char *totag, const char *sdp, char *msg, int msglen) {
    char vias[1536], from_h[512], to_h[512], cid[256], cseq[128];
    char *h;
    sip_copy_headers(req, "Via", 'v', vias, sizeof(vias));
    h = sip_get_header(req, "From");    snprintf(from_h, sizeof(from_h), "%s", h ? h : "");
    h = sip_get_header(req, "To");      snprintf(to_h, sizeof(to_h), "%s", h ? h : "");
    h = sip_get_header(req, "Call-ID"); snprintf(cid, sizeof(cid), "%s", h ? h : "");
    h = sip_get_header(req, "CSeq");    snprintf(cseq, sizeof(cseq), "%s", h ? h : "");
    int add_tag = totag && totag[0] && !strstr(to_h, "tag=");
    int blen = sdp ? (int)strlen(sdp) : 0;
    return snprintf(msg, msglen,
        "SIP/2.0 %d %s\r\n"
        "%s"
        "From: %s\r\n"
        "To: %s%s%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %s\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "Allow: INVITE, ACK, CANCEL, BYE, OPTIONS\r\n"
        "User-Agent: RomtechNurseCall/1.0\r\n"
        "%s"
        "Content-Length: %d\r\n"
        "\r\n"
        "%s",
        code, reason, vias, from_h, to_h,
        add_tag ? ";tag=" : "", add_tag ? totag : "",
        cid, cseq,
        s->username, s->local_ip, s->local_sip_port,
        sdp ? "Content-Type: application/sdp\r\n" : "",
        blen, sdp ? sdp : "");
}

static void sip_respond(sip_state_t *s, const char *req, struct sockaddr_in *to,
                        int code, const char *reason, const char *totag) {
    char msg[MAX_SIP_MSG];
    int n = sip_build_response(s, req, code, reason, totag, NULL, msg, sizeof(msg));
    if (n > 0 && n < (int)sizeof(msg)) sip_send(s, msg, n, to);
}

static void sip_send_ok(sip_state_t *s, const char *req, struct sockaddr_in *from) {
    sip_respond(s, req, from, 200, "OK", s->in_tag[0] ? s->in_tag : NULL);
}

/* ---- SIP Auth (MD5 Digest) ---- */
/* Simple MD5 implementation for SIP digest auth */
typedef struct {
    uint32_t state[4];
    uint64_t count;
    uint8_t  buffer[64];
} md5_ctx_t;

static void md5_transform(uint32_t state[4], const uint8_t block[64]) {
    uint32_t a=state[0], b=state[1], c=state[2], d=state[3], x[16];
    for (int i=0; i<16; i++)
        x[i] = (uint32_t)block[i*4] | ((uint32_t)block[i*4+1]<<8) |
                ((uint32_t)block[i*4+2]<<16) | ((uint32_t)block[i*4+3]<<24);
    #define F(x,y,z) (((x)&(y))|((~x)&(z)))
    #define G(x,y,z) (((x)&(z))|((y)&(~z)))
    #define H(x,y,z) ((x)^(y)^(z))
    #define I(x,y,z) ((y)^((x)|(~z)))
    #define ROT(x,n) (((x)<<(n))|((x)>>(32-(n))))
    #define STEP(f,a,b,c,d,x,t,s) (a)+=f((b),(c),(d))+(x)+(t);(a)=ROT((a),(s));(a)+=(b)
    STEP(F,a,b,c,d,x[ 0],0xd76aa478, 7); STEP(F,d,a,b,c,x[ 1],0xe8c7b756,12);
    STEP(F,c,d,a,b,x[ 2],0x242070db,17); STEP(F,b,c,d,a,x[ 3],0xc1bdceee,22);
    STEP(F,a,b,c,d,x[ 4],0xf57c0faf, 7); STEP(F,d,a,b,c,x[ 5],0x4787c62a,12);
    STEP(F,c,d,a,b,x[ 6],0xa8304613,17); STEP(F,b,c,d,a,x[ 7],0xfd469501,22);
    STEP(F,a,b,c,d,x[ 8],0x698098d8, 7); STEP(F,d,a,b,c,x[ 9],0x8b44f7af,12);
    STEP(F,c,d,a,b,x[10],0xffff5bb1,17); STEP(F,b,c,d,a,x[11],0x895cd7be,22);
    STEP(F,a,b,c,d,x[12],0x6b901122, 7); STEP(F,d,a,b,c,x[13],0xfd987193,12);
    STEP(F,c,d,a,b,x[14],0xa679438e,17); STEP(F,b,c,d,a,x[15],0x49b40821,22);
    STEP(G,a,b,c,d,x[ 1],0xf61e2562, 5); STEP(G,d,a,b,c,x[ 6],0xc040b340, 9);
    STEP(G,c,d,a,b,x[11],0x265e5a51,14); STEP(G,b,c,d,a,x[ 0],0xe9b6c7aa,20);
    STEP(G,a,b,c,d,x[ 5],0xd62f105d, 5); STEP(G,d,a,b,c,x[10],0x02441453, 9);
    STEP(G,c,d,a,b,x[15],0xd8a1e681,14); STEP(G,b,c,d,a,x[ 4],0xe7d3fbc8,20);
    STEP(G,a,b,c,d,x[ 9],0x21e1cde6, 5); STEP(G,d,a,b,c,x[14],0xc33707d6, 9);
    STEP(G,c,d,a,b,x[ 3],0xf4d50d87,14); STEP(G,b,c,d,a,x[ 8],0x455a14ed,20);
    STEP(G,a,b,c,d,x[13],0xa9e3e905, 5); STEP(G,d,a,b,c,x[ 2],0xfcefa3f8, 9);
    STEP(G,c,d,a,b,x[ 7],0x676f02d9,14); STEP(G,b,c,d,a,x[12],0x8d2a4c8a,20);
    STEP(H,a,b,c,d,x[ 5],0xfffa3942, 4); STEP(H,d,a,b,c,x[ 8],0x8771f681,11);
    STEP(H,c,d,a,b,x[11],0x6d9d6122,16); STEP(H,b,c,d,a,x[14],0xfde5380c,23);
    STEP(H,a,b,c,d,x[ 1],0xa4beea44, 4); STEP(H,d,a,b,c,x[ 4],0x4bdecfa9,11);
    STEP(H,c,d,a,b,x[ 7],0xf6bb4b60,16); STEP(H,b,c,d,a,x[10],0xbebfbc70,23);
    STEP(H,a,b,c,d,x[13],0x289b7ec6, 4); STEP(H,d,a,b,c,x[ 0],0xeaa127fa,11);
    STEP(H,c,d,a,b,x[ 3],0xd4ef3085,16); STEP(H,b,c,d,a,x[ 6],0x04881d05,23);
    STEP(H,a,b,c,d,x[ 9],0xd9d4d039, 4); STEP(H,d,a,b,c,x[12],0xe6db99e5,11);
    STEP(H,c,d,a,b,x[15],0x1fa27cf8,16); STEP(H,b,c,d,a,x[ 2],0xc4ac5665,23);
    STEP(I,a,b,c,d,x[ 0],0xf4292244, 6); STEP(I,d,a,b,c,x[ 7],0x432aff97,10);
    STEP(I,c,d,a,b,x[14],0xab9423a7,15); STEP(I,b,c,d,a,x[ 5],0xfc93a039,21);
    STEP(I,a,b,c,d,x[12],0x655b59c3, 6); STEP(I,d,a,b,c,x[ 3],0x8f0ccc92,10);
    STEP(I,c,d,a,b,x[10],0xffeff47d,15); STEP(I,b,c,d,a,x[ 1],0x85845dd1,21);
    STEP(I,a,b,c,d,x[ 8],0x6fa87e4f, 6); STEP(I,d,a,b,c,x[15],0xfe2ce6e0,10);
    STEP(I,c,d,a,b,x[ 6],0xa3014314,15); STEP(I,b,c,d,a,x[13],0x4e0811a1,21);
    STEP(I,a,b,c,d,x[ 4],0xf7537e82, 6); STEP(I,d,a,b,c,x[11],0xbd3af235,10);
    STEP(I,c,d,a,b,x[ 2],0x2ad7d2bb,15); STEP(I,b,c,d,a,x[ 9],0xeb86d391,21);
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
}

static void md5_init(md5_ctx_t *c) {
    c->state[0]=0x67452301; c->state[1]=0xefcdab89;
    c->state[2]=0x98badcfe; c->state[3]=0x10325476;
    c->count=0;
}

static void md5_update(md5_ctx_t *c, const void *data, size_t len) {
    const uint8_t *p = data;
    size_t idx = c->count % 64;
    c->count += len;
    if (idx) {
        size_t fill = 64 - idx;
        if (len < fill) { memcpy(c->buffer + idx, p, len); return; }
        memcpy(c->buffer + idx, p, fill);
        md5_transform(c->state, c->buffer);
        p += fill; len -= fill;
    }
    while (len >= 64) { md5_transform(c->state, p); p += 64; len -= 64; }
    if (len) memcpy(c->buffer, p, len);
}

static void md5_final(md5_ctx_t *c, uint8_t digest[16]) {
    uint8_t pad[64];
    memset(pad, 0, 64);
    pad[0] = 0x80;
    size_t idx = c->count % 64;
    size_t padlen = (idx < 56) ? (56 - idx) : (120 - idx);
    uint64_t bits = c->count * 8;
    md5_update(c, pad, padlen);
    uint8_t bitsle[8];
    for (int i=0; i<8; i++) bitsle[i] = (bits >> (i*8)) & 0xff;
    md5_update(c, bitsle, 8);
    for (int i=0; i<4; i++) {
        digest[i*4]   = c->state[i] & 0xff;
        digest[i*4+1] = (c->state[i]>>8) & 0xff;
        digest[i*4+2] = (c->state[i]>>16) & 0xff;
        digest[i*4+3] = (c->state[i]>>24) & 0xff;
    }
}

static void md5_hex(const void *data, size_t len, char hex[33]) {
    md5_ctx_t ctx;
    uint8_t digest[16];
    md5_init(&ctx);
    md5_update(&ctx, data, len);
    md5_final(&ctx, digest);
    for (int i=0; i<16; i++) sprintf(hex + i*2, "%02x", digest[i]);
    hex[32] = 0;
}

static void sip_register_auth(sip_state_t *s, const char *resp) {
    /* Extract realm, nonce from WWW-Authenticate */
    char *auth = sip_get_header(resp, "WWW-Authenticate");
    if (!auth) return;

    char realm[128] = "", nonce[256] = "";
    char *p;
    if ((p = strstr(auth, "realm=\""))) {
        p += 7;
        int i = 0;
        while (*p && *p != '"' && i < 127) realm[i++] = *p++;
        realm[i] = 0;
    }
    if ((p = strstr(auth, "nonce=\""))) {
        p += 7;
        int i = 0;
        while (*p && *p != '"' && i < 255) nonce[i++] = *p++;
        nonce[i] = 0;
    }

    /* Calculate digest: MD5(MD5(user:realm:pass):nonce:MD5(method:uri)) */
    char ha1_in[512], ha2_in[512], resp_in[1024];
    char ha1[33], ha2[33], response[33];
    char uri[256];

    snprintf(uri, sizeof(uri), "sip:%s", s->server);
    snprintf(ha1_in, sizeof(ha1_in), "%s:%s:%s", s->username, realm, s->password);
    md5_hex(ha1_in, strlen(ha1_in), ha1);
    snprintf(ha2_in, sizeof(ha2_in), "REGISTER:%s", uri);
    md5_hex(ha2_in, strlen(ha2_in), ha2);
    snprintf(resp_in, sizeof(resp_in), "%s:%s:%s", ha1, nonce, ha2);
    md5_hex(resp_in, strlen(resp_in), response);

    s->cseq++;
    char msg[MAX_SIP_MSG];
    int n = snprintf(msg, sizeof(msg),
        "REGISTER sip:%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%08x;rport\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %d REGISTER\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "Max-Forwards: 70\r\n"
        "Expires: %d\r\n"
        "Authorization: Digest username=\"%s\", realm=\"%s\", "
        "nonce=\"%s\", uri=\"%s\", response=\"%s\", algorithm=MD5\r\n"
        "User-Agent: RomtechNurseCall/1.0\r\n"
        "Content-Length: 0\r\n"
        "\r\n",
        s->server,
        s->local_ip, s->local_sip_port, rand(),
        s->username, s->server, s->from_tag,
        s->username, s->server,
        s->call_id,
        s->cseq,
        s->username, s->local_ip, s->local_sip_port,
        REGISTER_EXPIRE,
        s->username, realm, nonce, uri, response);

    struct sockaddr_in dest = sip_server_addr(s);
    sip_send(s, msg, n, &dest);
    printf("[SIP] REGISTER (auth) sent\n");
}

/* ---- Parse SDP for remote RTP port ---- */
static void parse_sdp_rtp(sip_state_t *s, const char *msg) {
    const char *sdp = strstr(msg, "\r\n\r\n");
    if (!sdp) return;
    sdp += 4;

    /* Get connection IP */
    char rtp_ip[64] = "";
    const char *c = strstr(sdp, "c=IN IP4 ");
    if (c) {
        c += 9;
        int i = 0;
        while (*c && *c != '\r' && *c != '\n' && i < 63) rtp_ip[i++] = *c++;
        rtp_ip[i] = 0;
    }

    /* Get media port and the codec the far end picked (first payload type) */
    int rtp_port = 0;
    const char *m = strstr(sdp, "m=audio ");
    s->codec = 0;
    if (m) {
        m += 8;
        rtp_port = atoi(m);
        const char *pt = strstr(m, "RTP/AVP ");
        const char *eol = strstr(m, "\r\n");
        if (pt && (!eol || pt < eol)) {
            int first = atoi(pt + 8);
            if (first == 9 && g_offer_g722) s->codec = 9;
        }
    }
    printf("[RTP] Codec: %s\n", s->codec == 9 ? "G.722 (wideband 16 kHz)" : "PCMU (8 kHz)");

    if (rtp_port > 0 && rtp_ip[0]) {
        memset(&s->rtp_remote, 0, sizeof(s->rtp_remote));
        s->rtp_remote.sin_family = AF_INET;
        s->rtp_remote.sin_port = htons(rtp_port);
        inet_pton(AF_INET, rtp_ip, &s->rtp_remote.sin_addr);
        printf("[RTP] Remote: %s:%d\n", rtp_ip, rtp_port);
    }
}

/* Pick a codec from an SDP offer and set the RTP destination; -1 if none fits. */
static int parse_sdp_offer(sip_state_t *s, const char *msg) {
    const char *sdp = strstr(msg, "\r\n\r\n");
    if (!sdp) return -1;
    sdp += 4;
    char ip[64] = "";
    const char *c = strstr(sdp, "c=IN IP4 ");
    if (c) {
        c += 9;
        int i = 0;
        while (*c && *c != '\r' && *c != '\n' && *c != ' ' && i < 63) ip[i++] = *c++;
        ip[i] = 0;
    }
    const char *m = strstr(sdp, "m=audio ");
    if (!m || !ip[0]) return -1;
    int port = atoi(m + 8);
    const char *pt = strstr(m, "RTP/AVP");
    const char *eol = strstr(m, "\r\n");
    if (!pt || (eol && pt > eol)) return -1;
    pt += 7;
    int have9 = 0, have0 = 0;
    while (*pt && pt != eol) {
        while (*pt == ' ') pt++;
        if (*pt < '0' || *pt > '9') break;
        int v = atoi(pt);
        if (v == 9) have9 = 1;
        if (v == 0) have0 = 1;
        while (*pt >= '0' && *pt <= '9') pt++;
    }
    int codec = -1;
#ifdef USE_IMP
    if (have9 && g_offer_g722) codec = 9;
    else
#endif
    if (have0) codec = 0;
    if (codec < 0 || port <= 0) return -1;
    memset(&s->rtp_remote, 0, sizeof(s->rtp_remote));
    s->rtp_remote.sin_family = AF_INET;
    s->rtp_remote.sin_port = htons(port);
    inet_pton(AF_INET, ip, &s->rtp_remote.sin_addr);
    printf("[RTP] Incoming offer: %s, remote %s:%d\n", codec == 9 ? "G.722" : "PCMU", ip, port);
    return codec;
}

/* ---- Audio (Prudynt FIFO + named pipe) ---- */
#ifndef USE_IMP
static int audio_open(sip_state_t *s) {
    /* Open mic FIFO (read) — blocking so reads are paced by FIFO production rate */
    s->mic_fd = open(MIC_FIFO, O_RDONLY);
    if (s->mic_fd < 0) {
        perror("[AUDIO] open mic FIFO");
        printf("[AUDIO] Is prudynt running? Start it first.\n");
        return -1;
    }

    /* Speaker: use double-buffer WAV file approach.
       Prudynt can only play complete files, so we write small WAV chunks
       and use PLAY append=1 to queue them for gapless playback. */
    unlink(SPK_WAV_A);
    unlink(SPK_WAV_B);
    s->spk_active = 1;
    s->spk_loud_until = 0;
    printf("[AUDIO] Speaker: double-buffer WAV mode (%dms chunks, duck thr=%d hold=%dms)\n",
           SPK_CHUNK_MS, g_duck_thresh, g_duck_hold_ms);

    printf("[AUDIO] Audio ready: mic=%s spk=WAV-chunks (%dHz <-> %dHz)\n",
           MIC_FIFO, PRUDYNT_RATE, AUDIO_RATE);
    return 0;
}

/* Amplify PCM samples (clip at int16 limits) */
#endif /* !USE_IMP */

static void amplify_samples(int16_t *data, int num_samples, int gain_x) {
    for (int i = 0; i < num_samples; i++) {
        int32_t v = (int32_t)data[i] * gain_x;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        data[i] = (int16_t)v;
    }
}

/* Write a complete WAV file from PCM samples */
#ifndef USE_IMP
static int write_wav_file(const char *path, const int16_t *data, int num_samples) {
    uint8_t hdr[44];
    uint32_t data_size = num_samples * 2;
    uint32_t sample_rate = PRUDYNT_RATE;

    memcpy(hdr +  0, "RIFF", 4);
    *((uint32_t*)(hdr +  4)) = data_size + 36;
    memcpy(hdr +  8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    *((uint32_t*)(hdr + 16)) = 16;
    *((uint16_t*)(hdr + 20)) = 1;             /* PCM */
    *((uint16_t*)(hdr + 22)) = 1;             /* mono */
    *((uint32_t*)(hdr + 24)) = sample_rate;
    *((uint32_t*)(hdr + 28)) = sample_rate * 2;
    *((uint16_t*)(hdr + 32)) = 2;             /* block align */
    *((uint16_t*)(hdr + 34)) = 16;            /* bits */
    memcpy(hdr + 36, "data", 4);
    *((uint32_t*)(hdr + 40)) = data_size;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    write(fd, hdr, 44);
    write(fd, data, data_size);
    close(fd);
    return 0;
}

static void spk_send_play(const char *path, int append) {
    int cmd_fd = open(SPK_CMD_FIFO, O_WRONLY | O_NONBLOCK);
    if (cmd_fd < 0) return;
    char cmd[256];
    if (append)
        snprintf(cmd, sizeof(cmd), "PLAY url=%s format=wav vol=%d gain=%d append=1\n", path, g_spk_vol, g_spk_gain);
    else
        snprintf(cmd, sizeof(cmd), "PLAY url=%s format=wav vol=%d gain=%d\n", path, g_spk_vol, g_spk_gain);
    write(cmd_fd, cmd, strlen(cmd));
    close(cmd_fd);
}

static void audio_close(sip_state_t *s) {
    if (s->mic_fd >= 0) {
        close(s->mic_fd);
        s->mic_fd = -1;
    }
    s->spk_active = 0;
    /* Tell prudynt to stop playback */
    int cmd_fd = open(SPK_CMD_FIFO, O_WRONLY | O_NONBLOCK);
    if (cmd_fd >= 0) {
        write(cmd_fd, "STOP\n", 5);
        close(cmd_fd);
    }
    unlink(SPK_WAV_A);
    unlink(SPK_WAV_B);
}

/* ---- RTP ---- */
#endif /* !USE_IMP */

static int rtp_open(sip_state_t *s) {
    s->rtp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s->rtp_fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(s->local_rtp_port);
    if (bind(s->rtp_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("[RTP] bind");
        close(s->rtp_fd);
        return -1;
    }

    s->rtp_seq = 0;
    s->rtp_ts = 0;
    s->rtp_ssrc = rand();
    printf("[RTP] Listening on port %d\n", s->local_rtp_port);
    return 0;
}

static void rtp_send_audio(sip_state_t *s, const int16_t *pcm, int samples) {
    uint8_t pkt[12 + RTP_SAMPLES];  /* RTP header + payload */

    /* RTP header */
    pkt[0] = 0x80;             /* V=2 */
    pkt[1] = RTP_PAYLOAD;      /* PT=0 (PCMU) */
    pkt[2] = (s->rtp_seq >> 8) & 0xFF;
    pkt[3] = s->rtp_seq & 0xFF;
    pkt[4] = (s->rtp_ts >> 24) & 0xFF;
    pkt[5] = (s->rtp_ts >> 16) & 0xFF;
    pkt[6] = (s->rtp_ts >> 8) & 0xFF;
    pkt[7] = s->rtp_ts & 0xFF;
    pkt[8] = (s->rtp_ssrc >> 24) & 0xFF;
    pkt[9] = (s->rtp_ssrc >> 16) & 0xFF;
    pkt[10] = (s->rtp_ssrc >> 8) & 0xFF;
    pkt[11] = s->rtp_ssrc & 0xFF;

    /* Encode PCM to u-law */
    for (int i = 0; i < samples && i < RTP_SAMPLES; i++)
        pkt[12 + i] = linear_to_ulaw(pcm[i]);

    sendto(s->rtp_fd, pkt, 12 + samples, 0,
           (struct sockaddr*)&s->rtp_remote, sizeof(s->rtp_remote));

    s->rtp_seq++;
    s->rtp_ts += samples;
}

static int rtp_recv_decode(sip_state_t *s, int16_t *pcm, int max_samples) {
    uint8_t pkt[2048];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);

    int n = recvfrom(s->rtp_fd, pkt, sizeof(pkt), MSG_DONTWAIT,
                     (struct sockaddr*)&from, &fromlen);
    if (n <= 12) return 0;

    int payload_len = n - 12;
    if (payload_len > max_samples) payload_len = max_samples;

    for (int i = 0; i < payload_len; i++)
        pcm[i] = ulaw_decode_table[pkt[12 + i]];

    return payload_len;
}

#ifdef USE_IMP
#include "g722_encoder.h"
#include "g722_decoder.h"
static G722_ENC_CTX *g_g722e;
static G722_DEC_CTX *g_g722d;

/* Send one 20 ms frame. pcm is 16 kHz (320 samples) for G.722, 8 kHz (160) for PCMU. */
static void rtp_send_frame(sip_state_t *s, const int16_t *pcm, int samples) {
    uint8_t pkt[12 + 320];
    int plen, ts_inc;
    pkt[0] = 0x80;
    pkt[1] = (uint8_t)s->codec;
    pkt[2] = (s->rtp_seq >> 8) & 0xFF;  pkt[3] = s->rtp_seq & 0xFF;
    pkt[4] = (s->rtp_ts >> 24) & 0xFF;  pkt[5] = (s->rtp_ts >> 16) & 0xFF;
    pkt[6] = (s->rtp_ts >> 8) & 0xFF;   pkt[7] = s->rtp_ts & 0xFF;
    pkt[8] = (s->rtp_ssrc >> 24) & 0xFF; pkt[9] = (s->rtp_ssrc >> 16) & 0xFF;
    pkt[10] = (s->rtp_ssrc >> 8) & 0xFF; pkt[11] = s->rtp_ssrc & 0xFF;
    if (s->codec == 9) {
        if (samples > 320) samples = 320;
        plen = g722_encode(g_g722e, pcm, samples, pkt + 12);   /* 2 samples -> 1 byte */
        ts_inc = samples / 2;                                   /* G.722 RTP clock is 8000 */
    } else {
        if (samples > 160) samples = 160;
        for (int i = 0; i < samples; i++) pkt[12 + i] = linear_to_ulaw(pcm[i]);
        plen = samples; ts_inc = samples;
    }
    sendto(s->rtp_fd, pkt, 12 + plen, 0, (struct sockaddr *)&s->rtp_remote, sizeof(s->rtp_remote));
    s->rtp_seq++;
    s->rtp_ts += ts_inc;
}

/* Receive one packet; returns samples decoded and sets *rate (16000 G.722, 8000 PCMU). */
static int rtp_recv_frame(sip_state_t *s, int16_t *pcm, int max_samples, int *rate) {
    uint8_t pkt[2048];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    int n = recvfrom(s->rtp_fd, pkt, sizeof(pkt), MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);
    if (n <= 12 || (pkt[0] >> 6) != 2) return 0;
    int hl = 12 + 4 * (pkt[0] & 0x0F);                         /* CSRCs */
    if ((pkt[0] & 0x10) && n >= hl + 4)                        /* header extension */
        hl += 4 + 4 * ((pkt[hl + 2] << 8) | pkt[hl + 3]);
    int plen = n - hl;
    if (pkt[0] & 0x20) plen -= pkt[n - 1];                     /* padding */
    if (plen <= 0) return 0;
    int pt = pkt[1] & 0x7F;
    if (pt == 9) {
        if (plen * 2 > max_samples) plen = max_samples / 2;
        *rate = 16000;
        return g722_decode(g_g722d, pkt + hl, plen, pcm);
    }
    if (pt == 0) {
        if (plen > max_samples) plen = max_samples;
        for (int i = 0; i < plen; i++) pcm[i] = ulaw_decode_table[pkt[hl + i]];
        *rate = 8000;
        return plen;
    }
    return 0;   /* comfort noise, DTMF, etc. */
}

#include "audio_imp.c"
#else
/* ---- Resampling helpers ---- */
/* Downsample 16kHz -> 8kHz: average pairs of samples */
static int downsample_2to1(const int16_t *in, int in_samples, int16_t *out) {
    int out_samples = in_samples / 2;
    for (int i = 0; i < out_samples; i++) {
        out[i] = (int16_t)(((int32_t)in[i*2] + (int32_t)in[i*2+1]) / 2);
    }
    return out_samples;
}

/* Upsample 8kHz -> 16kHz: linear interpolation */
static int upsample_1to2(const int16_t *in, int in_samples, int16_t *out) {
    for (int i = 0; i < in_samples; i++) {
        out[i*2] = in[i];
        if (i + 1 < in_samples)
            out[i*2+1] = (int16_t)(((int32_t)in[i] + (int32_t)in[i+1]) / 2);
        else
            out[i*2+1] = in[i];
    }
    return in_samples * 2;
}

/* ---- Audio/RTP thread ---- */
/* ---- MIC thread: read FIFO -> send RTP ---- */
/* Prudynt mic FIFO: 16kHz 16-bit mono PCM (raw, regardless of codec setting).
   We downsample 16k->8k for RTP. If mic sounds like baby/chipmunk,
   the FIFO might actually be 8kHz — set MIC_FIFO_8K=1 to skip downsample. */
#define MIC_FIFO_8K  1  /* FIFO is 8kHz after PCM codec setting — no downsample */

static void *mic_thread(void *arg) {
    sip_state_t *s = (sip_state_t *)arg;
    int16_t fifo_buf[PRUDYNT_SAMPLES];   /* big enough for either rate */
    int16_t rtp_buf[RTP_SAMPLES];         /* 8kHz buffer for RTP */

#if MIC_FIFO_8K
    int need_samples = RTP_SAMPLES;       /* 160 samples @ 8kHz = 20ms */
    printf("[MIC] Thread started (mic: 8kHz direct -> RTP: %dHz)\n", AUDIO_RATE);
#else
    int need_samples = PRUDYNT_SAMPLES;   /* 320 samples @ 16kHz = 20ms */
    printf("[MIC] Thread started (mic: %dHz -> RTP: %dHz)\n", PRUDYNT_RATE, AUDIO_RATE);
#endif
    int mic_peak = 0, pkt_count = 0, pkt_ducked = 0;

    while (s->running && s->in_call) {
        if (s->mic_fd < 0) { usleep(20000); continue; }

        int need = need_samples * 2;  /* bytes */
        int got = 0;
        /* Blocking read — paced by FIFO production rate */
        while (got < need && s->running && s->in_call) {
            int rd = read(s->mic_fd, ((uint8_t*)fifo_buf) + got, need - got);
            if (rd <= 0) break;  /* FIFO closed or error */
            got += rd;
        }
        if (got >= need) {
            /* Level stats (for tuning -t / -H) */
            if (g_verbose) {
                for (int i = 0; i < need_samples; i++) {
                    int v = fifo_buf[i] < 0 ? -fifo_buf[i] : fifo_buf[i];
                    if (v > mic_peak) mic_peak = v;
                }
            }
            /* While far-end is talking loudly, send silence instead of
               skipping — keeps RTP stream continuous (no gaps) */
            int ducked = now_ms() < s->spk_loud_until;
            if (ducked) {
                /* Attenuate instead of mute: echo (already reduced by AEC)
                   drops below audibility, near-end speech still gets through */
                for (int i = 0; i < need_samples; i++)
                    fifo_buf[i] = (int16_t)((int)fifo_buf[i] * g_duck_pct / 100);
                pkt_ducked++;
            }
            if (g_verbose && ++pkt_count >= 50) {   /* 50 x 20ms = 1 s */
                printf("[LVL] web->spk peak=%5d  mic peak=%5d  ducked=%3d%%\n",
                       g_in_peak, mic_peak, pkt_ducked * 2);
                g_in_peak = 0; mic_peak = 0; pkt_count = 0; pkt_ducked = 0;
            }
#if MIC_FIFO_8K
            rtp_send_audio(s, fifo_buf, RTP_SAMPLES);
#else
            int ds = downsample_2to1(fifo_buf, PRUDYNT_SAMPLES, rtp_buf);
            rtp_send_audio(s, rtp_buf, ds);
#endif
        }
    }

    printf("[MIC] Thread stopped\n");
    return NULL;
}

/* ---- SPEAKER thread: RTP recv -> upsample -> WAV files -> PLAY ---- */
static void *spk_thread(void *arg) {
    sip_state_t *s = (sip_state_t *)arg;
    int16_t spk_8k[RTP_SAMPLES];          /* 8kHz decoded from RTP */
    int16_t spk_16k[PRUDYNT_SAMPLES];     /* 16kHz upsampled for speaker */
    int16_t spk_accum[SPK_CHUNK_SAMPLES]; /* accumulate 300ms of 16kHz */
    int spk_pos = 0;
    int spk_idx = 0;

    printf("[SPK] Thread started (RTP: %dHz -> spk: %dHz)\n",
           AUDIO_RATE, PRUDYNT_RATE);

    while (s->running && s->in_call) {
        if (!s->spk_active) { usleep(20000); continue; }

        int samples = rtp_recv_decode(s, spk_8k, RTP_SAMPLES);
        if (samples > 0) {
            /* Duck mic only when incoming audio is actually loud (not silence) */
            int peak = 0;
            for (int i = 0; i < samples; i++) {
                int v = spk_8k[i] < 0 ? -spk_8k[i] : spk_8k[i];
                if (v > peak) peak = v;
            }
            if (peak > g_in_peak) g_in_peak = peak;
            if (g_duck_thresh > 0 && peak > g_duck_thresh)   /* -t 0 = ducking off */
                s->spk_loud_until = now_ms() + g_duck_hold_ms;
            int us = upsample_1to2(spk_8k, samples, spk_16k);

            int to_copy = us;
            if (spk_pos + to_copy > SPK_CHUNK_SAMPLES)
                to_copy = SPK_CHUNK_SAMPLES - spk_pos;
            memcpy(&spk_accum[spk_pos], spk_16k, to_copy * 2);
            spk_pos += to_copy;

            if (spk_pos >= SPK_CHUNK_SAMPLES) {
                const char *path = (spk_idx & 1) ? SPK_WAV_B : SPK_WAV_A;
                if (g_limit > 0) {          /* smooth limiter: never let speaker clip */
                    static int lim_gain = 1024;   /* Q10 */
                    int pk = 0;
                    for (int i = 0; i < spk_pos; i++) {
                        int v = spk_accum[i] < 0 ? -spk_accum[i] : spk_accum[i];
                        if (v > pk) pk = v;
                    }
                    int amp = g_spk_amp > 1 ? g_spk_amp : 1;
                    int lim = g_limit / amp;              /* limit before amplification */
                    int want = (pk * lim_gain >> 10) > lim ? (lim << 10) / (pk ? pk : 1) : 1024;
                    if (want < lim_gain) lim_gain = want;              /* fast attack */
                    else if (lim_gain < 1024) lim_gain += 16;          /* slow release */
                    if (lim_gain < 1024)
                        for (int i = 0; i < spk_pos; i++)
                            spk_accum[i] = (int16_t)((int)spk_accum[i] * lim_gain >> 10);
                }
                if (g_spk_amp > 1) amplify_samples(spk_accum, spk_pos, g_spk_amp);
                write_wav_file(path, spk_accum, spk_pos);
                spk_send_play(path, spk_idx > 0 ? 1 : 0);
                if (spk_idx == 0)
                    printf("[SPK] First speaker chunk sent (%d samples)\n", spk_pos);
                spk_pos = 0;
                spk_idx++;
            }
        } else {
            usleep(5000);
        }
    }

    printf("[SPK] Thread stopped\n");
    return NULL;
}

/* ---- SIP Message Handler ---- */
#endif /* USE_IMP */

#define STATE_FILE "/run/sip_call.state"
#define CTL_FIFO   "/run/sip_call.ctl"

static void write_state(sip_state_t *s) {
    FILE *f = fopen(STATE_FILE ".tmp", "w");
    if (!f) return;
    fprintf(f, "registered=%d\ncall=%s\nserver=%s\nuser=%s\ndial=%s\ncodec=%s\nupdated=%ld\n",
            s->registered,
            s->in_call ? "active" : s->calling ? "calling" : s->ringing ? "ringing" : "idle",
            s->server, s->username, s->dial,
            s->in_call ? (s->codec == 9 ? "G.722" : "PCMU") : "-",
            (long)time(NULL));
    fclose(f);
    rename(STATE_FILE ".tmp", STATE_FILE);
}

/* Drop RTP that arrived before the call was up (early media while ringing),
   otherwise the speaker plays that backlog and stays delayed for the whole call. */
static void rtp_drain(sip_state_t *s) {
    char junk[1500];
    int n = 0;
    while (recv(s->rtp_fd, junk, sizeof(junk), MSG_DONTWAIT) > 0) n++;
    if (n) printf("[RTP] Dropped %d queued packets before call start\n", n);
}

static void start_audio(sip_state_t *s) {
#ifdef USE_IMP
    play_stop();
#endif
    rtp_drain(s);
    if (audio_open(s) == 0) {
        pthread_t mic_tid, spk_tid;
        pthread_create(&mic_tid, NULL, mic_thread, s);
        pthread_detach(mic_tid);
        pthread_create(&spk_tid, NULL, spk_thread, s);
        pthread_detach(spk_tid);
    }
}

static void sip_answer(sip_state_t *s) {
    if (!s->ringing) return;
#ifdef USE_IMP
    play_stop();
#endif
    char sdp[512];
    snprintf(sdp, sizeof(sdp),
        "v=0\r\n"
        "o=%s 0 0 IN IP4 %s\r\n"
        "s=NurseCall\r\n"
        "c=IN IP4 %s\r\n"
        "t=0 0\r\n"
        "m=audio %d RTP/AVP %d\r\n"
        "a=rtpmap:%d %s/8000\r\n"
        "a=ptime:%d\r\n"
        "a=sendrecv\r\n",
        s->username, s->local_ip, s->local_ip, s->local_rtp_port,
        s->codec, s->codec, s->codec == 9 ? "G722" : "PCMU", RTP_PTIME);
    s->in_ok_len = sip_build_response(s, s->in_req, 200, "OK", s->in_tag, sdp,
                                      s->in_ok, sizeof(s->in_ok));
    sip_send(s, s->in_ok, s->in_ok_len, &s->in_from);
    s->ringing = 0;
    s->incoming = 1;
    s->in_call = 1;
    s->in_acked = 0;
    s->in_retx = 0;
    s->in_next = now_ms() + 500;
    s->in_cseq = 1;
    printf("[SIP] Incoming call answered (%s)\n", s->codec == 9 ? "G.722" : "PCMU");
    write_state(s);
    start_audio(s);
}

static void sip_decline(sip_state_t *s) {
    if (!s->ringing) return;
    sip_respond(s, s->in_req, &s->in_from, 486, "Busy Here", s->in_tag);
    s->ringing = 0;
    printf("[SIP] Incoming call declined\n");
    write_state(s);
#ifdef USE_IMP
    play_tone(TONE_BYE, 0);
#endif
}

/* BYE for a call we answered: our identity is the INVITE's To, theirs its From */
static void sip_bye_incoming(sip_state_t *s) {
    char our[512], their[512], contact[256], msg[MAX_SIP_MSG];
    char *h;
    h = sip_get_header(s->in_req, "To");   snprintf(our, sizeof(our), "%s", h ? h : "");
    h = sip_get_header(s->in_req, "From"); snprintf(their, sizeof(their), "%s", h ? h : "");
    h = sip_get_header(s->in_req, "Contact");
    contact[0] = 0;
    if (h) {
        const char *a = strchr(h, '<'), *b = a ? strchr(a, '>') : NULL;
        if (a && b) snprintf(contact, sizeof(contact), "%.*s", (int)(b - a - 1), a + 1);
        else snprintf(contact, sizeof(contact), "%s", h);
    }
    if (!contact[0]) snprintf(contact, sizeof(contact), "sip:%s", s->server);
    int add_tag = !strstr(our, "tag=");
    s->in_cseq++;
    int n = snprintf(msg, sizeof(msg),
        "BYE %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%08x;rport\r\n"
        "From: %s%s%s\r\n"
        "To: %s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %d BYE\r\n"
        "Max-Forwards: 70\r\n"
        "User-Agent: RomtechNurseCall/1.0\r\n"
        "Content-Length: 0\r\n"
        "\r\n",
        contact, s->local_ip, s->local_sip_port, rand(),
        our, add_tag ? ";tag=" : "", add_tag ? s->in_tag : "",
        their, s->call_id, s->in_cseq);
    sip_send(s, msg, n, &s->in_from);
    s->in_call = 0;
    printf("[SIP] BYE sent (incoming call)\n");
}

static void handle_sip_message(sip_state_t *s, char *msg, int len,
                                struct sockaddr_in *from) {
    msg[len] = 0;

    /* Response */
    if (strncmp(msg, "SIP/2.0 ", 8) == 0) {
        int code = atoi(msg + 8);
        printf("[SIP] Response: %d\n", code);

        if (code == 401) {
            /* Authentication required */
            sip_register_auth(s, msg);
        }
        else if (code == 200) {
            char *cseq = sip_get_header(msg, "CSeq");
            if (cseq && strstr(cseq, "REGISTER")) {
                s->registered = 1;
                printf("[SIP] Registered OK!\n");
                write_state(s);
            }
            else if (cseq && strstr(cseq, "INVITE")) {
                /* Call answered! Parse SDP for RTP info */
                char *to = sip_get_header(msg, "To");
                if (to) {
                    char *tag = strstr(to, "tag=");
                    if (tag) {
                        tag += 4;
                        int i = 0;
                        while (*tag && *tag != ';' && *tag != '>' && *tag != '\r' && i < 31)
                            s->to_tag[i++] = *tag++;
                        s->to_tag[i] = 0;
                    }
                }
                if (!s->calling && s->in_call) {   /* retransmitted 200 OK */
                    sip_ack(s);
                    return;
                }
                if (!s->calling) {                 /* answered after we hung up */
                    sip_ack(s);
                    sip_bye(s);
                    return;
                }
                parse_sdp_rtp(s, msg);
                sip_ack(s);
                s->calling = 0;
                s->in_call = 1;
                printf("[SIP] Call established!\n");
                write_state(s);

                start_audio(s);
            }
        }
        else if (code == 180 || code == 183) {
            printf("[SIP] Ringing...\n");
        }
        else if (code >= 300) {
            char *cseq = sip_get_header(msg, "CSeq");
            if (cseq && strstr(cseq, "INVITE")) {
                printf("[SIP] Call failed (%d)\n", code);
                sip_ack_branch(s, s->inv_branch);
                s->calling = 0;
                write_state(s);
#ifdef USE_IMP
                if (code == 486 || code == 600 || code == 603) play_busy_prompt();
                else play_tone(TONE_BYE, 0);
#endif
            } else if (cseq && strstr(cseq, "REGISTER") && code != 401 && code != 407) {
                printf("[SIP] Registration failed (%d)\n", code);
                s->registered = 0;
                write_state(s);
            }
        }
    }
    /* Requests */
    else if (strncmp(msg, "INVITE ", 7) == 0) {
        char cid[128];
        char *h = sip_get_header(msg, "Call-ID");
        snprintf(cid, sizeof(cid), "%s", h ? h : "");
        if ((s->ringing || s->incoming) && !strcmp(cid, s->call_id)) {   /* retransmission */
            if (s->ringing) sip_respond(s, msg, from, 180, "Ringing", s->in_tag);
            else if (s->in_call && s->in_ok_len > 0) sip_send(s, s->in_ok, s->in_ok_len, from);
            return;
        }
        printf("[SIP] Incoming INVITE\n");
        if (s->in_call || s->calling || s->ringing) {
            sip_respond(s, msg, from, 486, "Busy Here", "busy");
            return;
        }
        int codec = parse_sdp_offer(s, msg);
        if (codec < 0) {
            sip_respond(s, msg, from, 488, "Not Acceptable Here", "nocodec");
            return;
        }
        snprintf(s->in_req, sizeof(s->in_req), "%s", msg);
        s->in_from = *from;
        gen_random_str(s->in_tag, 16);
        snprintf(s->call_id, sizeof(s->call_id), "%s", cid);
        s->codec = codec;
        s->incoming = 0;
        sip_respond(s, msg, from, 100, "Trying", NULL);
        sip_respond(s, msg, from, 180, "Ringing", s->in_tag);
        s->ringing = 1;
        s->answer_at = g_auto_answer_ms >= 0 ? now_ms() + g_auto_answer_ms : 0;
        write_state(s);
#ifdef USE_IMP
        play_tone(TONE_RING_IN, 0);
#endif
    }
    else if (strncmp(msg, "CANCEL ", 7) == 0) {
        char cid[128];
        char *h = sip_get_header(msg, "Call-ID");
        snprintf(cid, sizeof(cid), "%s", h ? h : "");
        sip_respond(s, msg, from, 200, "OK", s->in_tag);
        if (s->ringing && !strcmp(cid, s->call_id)) {
            sip_respond(s, s->in_req, &s->in_from, 487, "Request Terminated", s->in_tag);
            s->ringing = 0;
            printf("[SIP] Incoming call cancelled\n");
            write_state(s);
#ifdef USE_IMP
            play_tone(TONE_BYE, 0);
#endif
        }
    }
    else if (strncmp(msg, "ACK ", 4) == 0) {
        char *h = sip_get_header(msg, "Call-ID");
        if (s->incoming && h && !strcmp(h, s->call_id)) s->in_acked = 1;
    }
    else if (strncmp(msg, "OPTIONS ", 8) == 0) {
        sip_respond(s, msg, from, 200, "OK", "opt");
    }
    else if (strncmp(msg, "BYE ", 4) == 0) {
        printf("[SIP] Received BYE\n");
        sip_respond(s, msg, from, 200, "OK", NULL);
        if (s->in_call) {
            s->in_call = 0;
            s->incoming = 0;
            audio_close(s);
            write_state(s);
#ifdef USE_IMP
            play_tone(TONE_BYE, 150);
#endif
        }
    }
}

/* ---- Signal handler ---- */
static void sig_handler(int sig) {
    (void)sig;
    g_state.running = 0;
}

static void call_toggle(sip_state_t *s, int want) {   /* want: 1 call, 0 hangup, -1 toggle */
    if (s->ringing) {
        if (want == 0) sip_decline(s);
        else sip_answer(s);
        return;
    }
    int active = s->in_call || s->calling;
    if (want == -1) want = !active;
    if (want == 0 && active) {
        printf("[BTN] Hanging up...\n");
        if (s->in_call && s->incoming) sip_bye_incoming(s);
        else if (s->in_call) sip_bye(s);
        else if (s->calling) sip_cancel(s);
        s->incoming = 0;
        s->calling = 0;
        s->in_call = 0;
        audio_close(s);
        write_state(s);
#ifdef USE_IMP
        play_tone(TONE_BYE, 150);
#endif
    } else if (want == 1 && !active) {
#ifdef USE_IMP
        play_stop();
#endif
        printf("[BTN] Calling %s...\n", s->dial);
        s->incoming = 0;
        s->in_tag[0] = 0;
        s->calling = 1;
        sip_invite(s);
        write_state(s);
#ifdef USE_IMP
        play_tone(TONE_CALL_OUT, 0);
#endif
    }
}

/* Commands from GPIO button / web UI: echo call|hangup|toggle > /run/sip_call.ctl */
static void *ctl_thread(void *arg) {
    sip_state_t *s = (sip_state_t *)arg;
    unlink(CTL_FIFO);
    if (mkfifo(CTL_FIFO, 0620) < 0) { perror("[CTL] mkfifo"); return NULL; }
    int fd = open(CTL_FIFO, O_RDWR);      /* RDWR: never sees EOF */
    if (fd < 0) { perror("[CTL] open"); return NULL; }
    FILE *f = fdopen(fd, "r");
    char line[192];
    printf("[CTL] Listening on %s\n", CTL_FIFO);
    while (s->running && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "call", 4))        call_toggle(s, 1);
        else if (!strncmp(line, "hangup", 6)) call_toggle(s, 0);
        else if (!strncmp(line, "toggle", 6)) call_toggle(s, -1);
        else if (!strncmp(line, "answer", 6)) call_toggle(s, 1);
        else if (!strncmp(line, "quit", 4))   s->running = 0;
#ifdef USE_IMP
        else if (!strncmp(line, "play ", 5)) {
            line[strcspn(line, "\r\n")] = 0;
            play_prompt(line + 5);
        }
        else if (!strncmp(line, "stop", 4))   play_stop();
#endif
    }
    fclose(f);
    return NULL;
}

/* ---- Button monitor ---- */
/*
 * thingino-button writes events to /tmp/button_event or
 * we can monitor GPIO directly. For now we watch stdin.
 * Press Enter = toggle call.
 */
static void *button_thread(void *arg) {
    sip_state_t *s = (sip_state_t *)arg;
    char line[64];

    printf("[BTN] Press Enter to call/hangup, 'q' to quit\n");

    while (s->running) {
        if (fgets(line, sizeof(line), stdin)) {
            if (line[0] == 'q' || line[0] == 'Q') {
                s->running = 0;
                break;
            }
            call_toggle(s, -1);
        }
    }
    return NULL;
}

/* ---- Main ---- */
static void usage(const char *prog) {
    fprintf(stderr,
        "Romtech NurseCall SIP Client v1.0\n"
        "Usage: %s -s <sip_server> -u <user> -p <pass> -d <dial>\n"
        "  -s  SIP server IP/hostname\n"
        "  -u  SIP username\n"
        "  -p  SIP password\n"
        "  -d  Number to dial when button pressed\n"
        "  -P  SIP local port (default 5060)\n"
        "  -R  RTP local port (default 10000)\n"
        "  -t  Echo duck threshold, incoming peak (default 800, 0 = off)\n"
        "  -H  Echo duck hold time in ms (default 600)\n"
        "  -D  Mic level while ducked, %% (default 25, 0 = mute)\n"
        "  -G  Speaker hardware gain 0-31 (default 15)\n"
        "  -L  Limit incoming peak to avoid clipping (default 12000, 0 = off)\n"
        "  -a  Speaker software amplification x (default 3, 1 = off)\n"
        "  -V  Speaker volume 0-100 (default 90)\n"
        "  -v  Print audio levels every second\n"
        "  -b  Service mode: ignore stdin, control via " "/run/sip_call.ctl\n"
#ifdef USE_IMP
        "\n Direct audio (prudynt must be stopped):\n"
        "  -V  Speaker volume -30..120, 60 = 0 dB (default 60)\n"
        "  -G  Speaker gain 0..31 (default 28)\n"
        "  -i  Mic volume -30..120, 60 = 0 dB (default 70)\n"
        "  -I  Mic gain 0..31 (default 25)\n"
        "  -A  Mic device (default 1)\n"
        "  -T  Echo tail, samples (default 1024 = 128 ms)\n"
        "  -e  Echo suppression dB, far-end talking (default -40)\n"
        "  -E  Echo suppression dB, both talking (default -15)\n"
        "  -n  Noise suppression dB (default -15, 0 = off)\n"
        "  -q  Max speaker queue, frames of 20 ms (default 3)\n"
        "  -r  Hardware sample rate 8000/16000 (default 16000)\n"
        "  -F  AO driver buffer frames (default 4)\n"
        "  -Y  Delay reference by N ms before AEC, negative delays mic (default -30)\n"
        "  -X  Echo canceller: 3 = WebRTC AEC3 helper (default), 1 = WebRTC legacy, 0 = speex\n"
        "  -J  Path of AEC3 helper (default /tmp/aec3d)\n"
        "  -M  AEC3 tuning: 0 default, 1 double-talk friendly, 2 more transparent (default)\n"
        "  -N  WebRTC NLP: 0 conservative, 1 moderate, 2 aggressive (default 1)\n"
        "  -Z  NLP floor %%: higher keeps more voice in double talk, lower kills more echo (default 25)\n"
        "  -K  WebRTC sound-card delay hint, ms (default 10)\n"
        "  -W  Noise suppression: -1 off, 0..3 (default 1)\n"
        "  -S  Call IMP_System_Init before audio init\n"
        "  -C  1 = offer G.722 wideband first (default), 0 = PCMU only\n"
#endif
        "  -h  Show this help\n",
        prog);
}

int main(int argc, char *argv[]) {
    sip_state_t *s = &g_state;
    memset(s, 0, sizeof(*s));
    s->server_port = SIP_PORT;
    s->local_sip_port = SIP_PORT;
    s->local_rtp_port = RTP_PORT_BASE;
    s->mic_fd = -1;
    s->spk_active = 0;
    s->running = 1;

    srand(time(NULL) ^ getpid());

#ifdef USE_IMP
    /* direct-audio defaults: full-duplex, no ducking, no digital gain */
    g_duck_thresh = 0;
    g_spk_amp = 1;
    g_spk_vol = 60;      /* Ingenic: 60 = 0 dB digital; above that clips */
    g_spk_gain = 28;     /* tuned on the EyeSec module */
    /* Tuned defaults (2026-12-01): AEC3 helper, mic delayed 30 ms so echo
       always trails the reference, double-talk preset 2, moderate NS. */
    g_aec_engine = 3;
    g_ref_delay_ms = -30; g_ydly_set = 1;
    g_aec3_mode = 2;
    g_wns = 1;
#endif
    int opt;
    while ((opt = getopt(argc, argv, "s:u:p:d:P:R:t:H:a:V:D:G:L:A:i:I:T:e:E:n:q:r:F:Y:X:N:K:W:Z:C:J:M:Q:O:U:Sbvh")) != -1) {
        switch (opt) {
        case 'v': g_verbose = 1; break;
#ifdef USE_IMP
        case 'Q': g_dump_path = optarg; break;
        case 'O': g_ai_ms = atoi(optarg); break;
#endif
        case 'U': g_auto_answer_ms = atoi(optarg); break;
#ifdef USE_IMP
#endif
        case 'b': g_daemon = 1; break;
        case 'a': g_spk_amp = atoi(optarg); break;
        case 'D': g_duck_pct = atoi(optarg); break;
        case 'G': g_spk_gain = atoi(optarg); break;
#ifdef USE_IMP
        case 'A': g_ai_dev = atoi(optarg); break;
        case 'i': g_mic_vol = atoi(optarg); break;
        case 'I': g_mic_gain = atoi(optarg); break;
        case 'T': g_ec_tail = atoi(optarg); break;
        case 'e': g_ec_supp = atoi(optarg); break;
        case 'E': g_ec_supp_act = atoi(optarg); break;
        case 'n': g_ns = atoi(optarg); break;
        case 'q': g_ao_maxq = atoi(optarg); break;
        case 'S': g_sys_init = 1; break;
        case 'r': g_dev_rate = atoi(optarg); break;
        case 'F': g_ao_frmnum = atoi(optarg); break;
        case 'Y': g_ref_delay_ms = atoi(optarg); g_ydly_set = 1; break;
        case 'Z': g_nlp_floor = atoi(optarg); break;
        case 'C': g_offer_g722 = atoi(optarg); break;
        case 'J': g_aec3_path = optarg; break;
        case 'M': g_aec3_mode = atoi(optarg); break;
        case 'X': g_aec_engine = atoi(optarg); break;
        case 'N': g_nlp = atoi(optarg); break;
        case 'K': g_sndcard_ms = atoi(optarg); break;
        case 'W': g_wns = atoi(optarg); break;
#endif
        case 'L': g_limit = atoi(optarg); break;
        case 'V': g_spk_vol = atoi(optarg); break;
        case 't': g_duck_thresh = atoi(optarg); break;
        case 'H': g_duck_hold_ms = atoi(optarg); break;
        case 's': strncpy(s->server, optarg, sizeof(s->server)-1); break;
        case 'u': strncpy(s->username, optarg, sizeof(s->username)-1); break;
        case 'p': strncpy(s->password, optarg, sizeof(s->password)-1); break;
        case 'd': strncpy(s->dial, optarg, sizeof(s->dial)-1); break;
        case 'P': s->local_sip_port = atoi(optarg); break;
        case 'R': s->local_rtp_port = atoi(optarg); break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 1;
        }
    }

    if (!s->server[0] || !s->username[0] || !s->dial[0]) {
        usage(argv[0]);
        return 1;
    }

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

#ifdef USE_IMP
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (imp_audio_init() < 0) {
        printf("[IMP] Audio init failed. Stop prudynt first: /etc/init.d/S31prudynt stop\n");
        return 1;
    }
#endif

    /* Resolve server IP if hostname */
    struct hostent *he = gethostbyname(s->server);
    if (he) {
        inet_ntop(AF_INET, he->h_addr, s->server, sizeof(s->server));
    }

    /* Get local IP */
    get_local_ip(s->server, s->local_ip, sizeof(s->local_ip));
    printf("[SIP] Local: %s:%d\n", s->local_ip, s->local_sip_port);
    printf("[SIP] Server: %s:%d\n", s->server, s->server_port);

    /* Generate tags */
    gen_random_str(s->from_tag, 16);
    gen_random_str(s->call_id, 32);
    gen_random_str(s->reg_call_id, 32);

    /* Open SIP socket */
    s->sip_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    bind_addr.sin_port = htons(s->local_sip_port);
    if (bind(s->sip_fd, (struct sockaddr*)&bind_addr, sizeof(bind_addr)) < 0) {
        perror("[SIP] bind");
        return 1;
    }

    /* Open RTP socket */
    if (rtp_open(s) < 0) {
        fprintf(stderr, "[RTP] Failed to open RTP socket\n");
        return 1;
    }

    /* Register */
    sip_register(s);

    write_state(s);
    pthread_t btn_tid, ctl_tid;
    pthread_create(&ctl_tid, NULL, ctl_thread, s);
    pthread_detach(ctl_tid);
#ifdef USE_IMP
    play_boot_prompt();
#endif
    if (!g_daemon) {
        pthread_create(&btn_tid, NULL, button_thread, s);
        pthread_detach(btn_tid);
    }

    /* Main SIP receive loop */
    char buf[MAX_SIP_MSG];
    struct sockaddr_in from;
    socklen_t fromlen;

    while (s->running) {
        struct pollfd pfd = { .fd = s->sip_fd, .events = POLLIN };
        int ret = poll(&pfd, 1, 100);

        if (ret > 0 && (pfd.revents & POLLIN)) {
            fromlen = sizeof(from);
            int n = recvfrom(s->sip_fd, buf, sizeof(buf) - 1, 0,
                            (struct sockaddr*)&from, &fromlen);
            if (n > 0) {
                handle_sip_message(s, buf, n, &from);
            }
        }

        if (s->ringing && s->answer_at && now_ms() >= s->answer_at)
            sip_answer(s);
        if (s->incoming && s->in_call && !s->in_acked && s->in_retx < 6 && now_ms() >= s->in_next) {
            sip_send(s, s->in_ok, s->in_ok_len, &s->in_from);
            s->in_retx++;
            s->in_next = now_ms() + (500LL << s->in_retx);
        }

        /* Refresh registration before it expires; retry every 30 s while unregistered */
        static time_t last_reg = 0;
        time_t now = time(NULL);
        if (last_reg == 0) last_reg = now;
        if ((s->registered && now - last_reg > REGISTER_EXPIRE - 30) ||
            (!s->registered && now - last_reg > 30)) {
            if (!s->registered) write_state(s);
            sip_register(s);
            last_reg = now;
        }
    }

    /* Cleanup */
    if (s->in_call) {
        sip_bye(s);
        audio_close(s);
    }
    close(s->sip_fd);
    close(s->rtp_fd);

    printf("[SIP] Shutdown complete\n");
    return 0;
}
