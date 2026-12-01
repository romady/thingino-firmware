// aec3d — WebRTC AudioProcessing (AEC3 + NS + HPF) helper for sip_call.
//
// sip_call (uClibc, owns the Ingenic audio hardware) starts this program
// with pipes on stdin/stdout. For every 10 ms block at 16 kHz mono it writes:
//     int16 ref[160]   speaker reference (what was played)
//     int16 mic[160]   microphone capture
// and reads back:
//     int16 out[160]   echo-cancelled, noise-suppressed capture
// Statistics (ERLE, estimated delay) go to stderr once per second.
//
// Built static against glibc so it needs nothing from the camera's libraries.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <getopt.h>

#include <memory>
#include "webrtc/modules/audio_processing/include/audio_processing.h"
#include "webrtc/api/audio/echo_canceller3_config.h"
#include "webrtc/modules/audio_processing/aec3/echo_canceller3.h"

using webrtc::EchoCanceller3Config;

// Tuning presets: 0 = WebRTC default, 1 = double-talk friendly, 2 = more transparent
static EchoCanceller3Config make_config(int mode) {
    EchoCanceller3Config c;
    if (mode >= 1) {
        auto &d = c.suppressor.dominant_nearend_detection;
        d.enr_threshold = mode >= 2 ? .05f : .1f;   // near-end wins at lower near/echo ratio
        d.snr_threshold = mode >= 2 ? 8.f : 12.f;   // ...and closer to the noise floor
        d.trigger_threshold = mode >= 2 ? 4 : 6;    // enter near-end state faster
        d.hold_duration = mode >= 2 ? 75 : 60;      // stay in it a bit longer (blocks of 4 ms)
        c.suppressor.nearend_tuning = EchoCanceller3Config::Suppressor::Tuning(
            EchoCanceller3Config::Suppressor::MaskingThresholds(mode >= 2 ? 1.5f : 1.25f, mode >= 2 ? 1.6f : 1.35f, .3f),
            EchoCanceller3Config::Suppressor::MaskingThresholds(mode >= 2 ? .5f : .3f, mode >= 2 ? .6f : .45f, .3f),
            2.f, .25f);
        c.ep_strength.default_gain = mode >= 2 ? .4f : .6f; // assume a weaker echo path
        c.ep_strength.bounded_erl = true;
    }
    // Optional overrides from the environment (inherited from sip_call):
    //   AEC3_HOLD     blocks (4 ms) to stay in near-end state after near-end stops
    //   AEC3_TRIGGER  blocks of near-end needed to enter near-end state
    //   AEC3_ENR      near-end/echo energy ratio needed for near-end state
    if (const char *v = getenv("AEC3_HOLD"))    c.suppressor.dominant_nearend_detection.hold_duration = atoi(v);
    if (const char *v = getenv("AEC3_TRIGGER")) c.suppressor.dominant_nearend_detection.trigger_threshold = atoi(v);
    if (const char *v = getenv("AEC3_ENR"))     c.suppressor.dominant_nearend_detection.enr_threshold = (float)atof(v);
    if (mode >= 2) {
        c.suppressor.normal_tuning = EchoCanceller3Config::Suppressor::Tuning(
            EchoCanceller3Config::Suppressor::MaskingThresholds(.5f, .65f, .3f),
            EchoCanceller3Config::Suppressor::MaskingThresholds(.15f, .25f, .3f),
            2.f, .25f);
    }
    return c;
}

class Aec3Factory : public webrtc::EchoControlFactory {
 public:
    explicit Aec3Factory(const EchoCanceller3Config &c) : cfg_(c) {}
    std::unique_ptr<webrtc::EchoControl> Create(int rate, int nr, int nc) override {
        return std::make_unique<webrtc::EchoCanceller3>(cfg_, rate, nr, nc);
    }
 private:
    EchoCanceller3Config cfg_;
};

static bool read_full(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    while (len) {
        ssize_t r = read(fd, p, len);
        if (r <= 0) return false;
        p += r; len -= r;
    }
    return true;
}

static bool write_full(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    while (len) {
        ssize_t w = write(fd, p, len);
        if (w <= 0) return false;
        p += w; len -= w;
    }
    return true;
}

int main(int argc, char **argv) {
    int delay_ms = 0;      // -d  hint for set_stream_delay_ms
    int ns_level = 2;      // -n  -1 off, 0 low .. 3 very high
    int hpf = 1;           // -f  high-pass filter
    int agc = 0;           // -g  AGC2 (adaptive digital gain)
    int stats_s = 1;       // -s  stats interval (s), 0 = off
    int rate = 16000;      // -r  16000 (or 8000)
    int mode = 1;          // -m  AEC3 tuning preset 0/1/2
    int opt;
    while ((opt = getopt(argc, argv, "d:n:f:g:s:r:m:")) != -1) {
        switch (opt) {
        case 'd': delay_ms = atoi(optarg); break;
        case 'n': ns_level = atoi(optarg); break;
        case 'f': hpf = atoi(optarg); break;
        case 'g': agc = atoi(optarg); break;
        case 's': stats_s = atoi(optarg); break;
        case 'r': rate = atoi(optarg); break;
        case 'm': mode = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: aec3d [-m tuning 0..2] [-d delay_ms] [-n ns -1..3] [-f hpf 0/1] [-g agc 0/1] [-s stats_s] [-r rate]\n");
            return 2;
        }
    }

    rtc::scoped_refptr<webrtc::AudioProcessing> apm =
        webrtc::AudioProcessingBuilder()
            .SetEchoControlFactory(std::make_unique<Aec3Factory>(make_config(mode)))
            .Create();
    if (!apm) { fprintf(stderr, "[AEC3] APM create failed\n"); return 1; }

    webrtc::AudioProcessing::Config cfg;
    cfg.pipeline.maximum_internal_processing_rate = rate;
    cfg.echo_canceller.enabled = true;          // AEC3
    cfg.echo_canceller.mobile_mode = false;
    cfg.high_pass_filter.enabled = hpf != 0;
    cfg.noise_suppression.enabled = ns_level >= 0;
    if (ns_level >= 0) {
        static const webrtc::AudioProcessing::Config::NoiseSuppression::Level lv[] = {
            webrtc::AudioProcessing::Config::NoiseSuppression::kLow,
            webrtc::AudioProcessing::Config::NoiseSuppression::kModerate,
            webrtc::AudioProcessing::Config::NoiseSuppression::kHigh,
            webrtc::AudioProcessing::Config::NoiseSuppression::kVeryHigh };
        cfg.noise_suppression.level = lv[ns_level > 3 ? 3 : ns_level];
    }
    cfg.gain_controller2.enabled = agc != 0;
    if (agc) cfg.gain_controller2.adaptive_digital.enabled = true;
    apm->ApplyConfig(cfg);

    const int n = rate / 100;                    // 10 ms block
    webrtc::StreamConfig sc(rate, 1);
    int16_t ref[480], mic[480], out[480], ref_out[480];

    {
        EchoCanceller3Config c = make_config(mode);
        auto &d = c.suppressor.dominant_nearend_detection;
        fprintf(stderr, "[AEC3] ready: %d Hz, tuning %d (hold %d, trigger %d, enr %.2f), NS %d, HPF %d\n",
                rate, mode, d.hold_duration, d.trigger_threshold, d.enr_threshold, ns_level, hpf);
    }

    long blocks = 0;
    int per_stat = stats_s * 100;
    while (true) {
        if (!read_full(0, ref, n * 2) || !read_full(0, mic, n * 2)) break;

        apm->ProcessReverseStream(ref, sc, sc, ref_out);
        apm->set_stream_delay_ms(delay_ms);
        if (apm->ProcessStream(mic, sc, sc, out) != 0)
            memcpy(out, mic, n * 2);

        if (!write_full(1, out, n * 2)) break;

        if (per_stat > 0 && ++blocks % per_stat == 0) {
            webrtc::AudioProcessingStats st = apm->GetStatistics();
            fprintf(stderr, "[AEC3] ERLE %5.1f dB | delay %3d ms | echo likelihood %.2f\n",
                    st.echo_return_loss_enhancement ? *st.echo_return_loss_enhancement : -99.0,
                    st.delay_ms ? *st.delay_ms : -1,
                    st.residual_echo_likelihood ? *st.residual_echo_likelihood : -1.0);
        }
    }
    fprintf(stderr, "[AEC3] exit after %ld blocks\n", blocks);
    return 0;
}
