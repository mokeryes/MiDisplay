#include "midisplay_aec3.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <vector>

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;
constexpr int kDefaultSampleRate = 48000;
constexpr int kMaxDelayMs = 500;
constexpr int kBlockSize = 128;
constexpr int kFftSize = 256;
constexpr int kFftLog2 = 8;
constexpr int kNumBins = kFftSize / 2 + 1;
constexpr int kNumPartitions = 32;
constexpr int kGradientPartitionsPerBlock = 4;
constexpr int kCausalMarginSamples = 128;

struct Complex {
    float re = 0.0f;
    float im = 0.0f;
};

struct BiquadHpf {
    float b0 = 1.0f;
    float b1 = 0.0f;
    float b2 = 0.0f;
    float a1 = 0.0f;
    float a2 = 0.0f;
    float z1 = 0.0f;
    float z2 = 0.0f;

    void configure(int sample_rate_hz, float cutoff_hz) {
        const double sr = static_cast<double>(sample_rate_hz);
        const double w0 = 2.0 * 3.14159265358979323846 * static_cast<double>(cutoff_hz) / sr;
        const double cos_w0 = std::cos(w0);
        const double sin_w0 = std::sin(w0);
        const double alpha = sin_w0 / (2.0 * 0.70710678118654752440);
        const double a0 = 1.0 + alpha;
        b0 = static_cast<float>(((1.0 + cos_w0) * 0.5) / a0);
        b1 = static_cast<float>((-(1.0 + cos_w0)) / a0);
        b2 = static_cast<float>(((1.0 + cos_w0) * 0.5) / a0);
        a1 = static_cast<float>((-2.0 * cos_w0) / a0);
        a2 = static_cast<float>((1.0 - alpha) / a0);
        reset();
    }

    void reset() {
        z1 = 0.0f;
        z2 = 0.0f;
    }

    float process(float x) {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

struct Radix2Fft256 {
    std::array<int, kFftSize> bit_rev{};
    std::array<Complex, kFftSize / 2> twiddle_fwd{};
    std::array<Complex, kFftSize / 2> twiddle_inv{};

    void init() {
        for (int i = 0; i < kFftSize; ++i) {
            int rev = 0;
            int v = i;
            for (int b = 0; b < kFftLog2; ++b) {
                rev = (rev << 1) | (v & 1);
                v >>= 1;
            }
            bit_rev[static_cast<size_t>(i)] = rev;
        }
        for (int k = 0; k < kFftSize / 2; ++k) {
            const float angle = kTwoPi * static_cast<float>(k) / static_cast<float>(kFftSize);
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            twiddle_fwd[static_cast<size_t>(k)] = {c, -s};
            twiddle_inv[static_cast<size_t>(k)] = {c, s};
        }
    }

    void transform(std::array<Complex, kFftSize>& buf, bool inverse) const {
        for (int i = 0; i < kFftSize; ++i) {
            const int j = bit_rev[static_cast<size_t>(i)];
            if (i < j) {
                std::swap(buf[static_cast<size_t>(i)], buf[static_cast<size_t>(j)]);
            }
        }
        const auto& tw = inverse ? twiddle_inv : twiddle_fwd;
        for (int len = 2; len <= kFftSize; len <<= 1) {
            const int half = len >> 1;
            const int step = kFftSize / len;
            for (int i = 0; i < kFftSize; i += len) {
                int tw_idx = 0;
                for (int j = 0; j < half; ++j) {
                    const Complex w = tw[static_cast<size_t>(tw_idx)];
                    tw_idx += step;
                    const size_t idx_u = static_cast<size_t>(i + j);
                    const size_t idx_v = static_cast<size_t>(i + j + half);
                    const Complex u = buf[idx_u];
                    const Complex v = buf[idx_v];
                    const float tr = w.re * v.re - w.im * v.im;
                    const float ti = w.re * v.im + w.im * v.re;
                    buf[idx_u] = {u.re + tr, u.im + ti};
                    buf[idx_v] = {u.re - tr, u.im - ti};
                }
            }
        }
        if (inverse) {
            constexpr float kInvN = 1.0f / static_cast<float>(kFftSize);
            for (int i = 0; i < kFftSize; ++i) {
                buf[static_cast<size_t>(i)].re *= kInvN;
                buf[static_cast<size_t>(i)].im *= kInvN;
            }
        }
    }

    void forwardReal(const std::array<float, kFftSize>& in,
                     std::array<Complex, kFftSize>& work,
                     std::array<Complex, kNumBins>& out) const {
        for (int i = 0; i < kFftSize; ++i) {
            work[static_cast<size_t>(i)] = {in[static_cast<size_t>(i)], 0.0f};
        }
        transform(work, false);
        for (int k = 0; k < kNumBins; ++k) {
            out[static_cast<size_t>(k)] = work[static_cast<size_t>(k)];
        }
    }

    void inverseReal(const std::array<Complex, kNumBins>& in,
                     std::array<Complex, kFftSize>& work,
                     std::array<float, kFftSize>& out) const {
        work[0] = {in[0].re, 0.0f};
        work[kFftSize / 2] = {in[kFftSize / 2].re, 0.0f};
        for (int k = 1; k < kFftSize / 2; ++k) {
            const Complex c = in[static_cast<size_t>(k)];
            work[static_cast<size_t>(k)] = c;
            work[static_cast<size_t>(kFftSize - k)] = {c.re, -c.im};
        }
        transform(work, true);
        for (int i = 0; i < kFftSize; ++i) {
            out[static_cast<size_t>(i)] = work[static_cast<size_t>(i)].re;
        }
    }
};

struct ChannelAecState {
    BiquadHpf capture_hpf{};

    // PBFDAF Overlap-Save state
    std::array<float, kBlockSize> x_prev{};
    std::array<std::array<Complex, kNumBins>, kNumPartitions> x_hist{};
    std::array<std::array<Complex, kNumBins>, kNumPartitions> weights{};
    std::array<float, kNumBins> sx_smooth{};
    int part_head = 0;
    int grad_cursor = 0;

    // Double-talk & convergence tracking
    bool has_converged = false;
    float linear_erle_ema = 0.0f;
    float e_d_smooth = 0.0f;
    float e_e_smooth = 0.0f;
    float e_y_smooth = 0.0f;
    float e_x_smooth = 0.0f;
    float double_talk_prob = 0.0f;

    // NLP 50%-overlap Hann state
    std::array<float, kBlockSize> nlp_in_prev{};
    std::array<float, kBlockSize> nlp_out_overlap{};
    std::array<float, kNumBins> nlp_gain_smooth{};

    // Per-channel preallocated framing FIFOs (no heap alloc in process)
    std::vector<float> in_capture_fifo;
    size_t in_capture_count = 0;
    std::vector<float> out_capture_fifo;
    size_t out_capture_count = 0;

    // Deterministic comfort noise PRNG state
    uint32_t cng_state = 0x12345678u;

    void allocate(size_t fifo_cap) {
        in_capture_fifo.assign(fifo_cap, 0.0f);
        out_capture_fifo.assign(fifo_cap, 0.0f);
    }

    void resetFilterWeights() {
        x_prev.fill(0.0f);
        for (auto& p : x_hist) {
            p.fill(Complex{0.0f, 0.0f});
        }
        for (auto& w : weights) {
            w.fill(Complex{0.0f, 0.0f});
        }
        sx_smooth.fill(1e-5f);
        part_head = 0;
        grad_cursor = 0;
        has_converged = false;
        linear_erle_ema = 0.0f;
        e_d_smooth = 0.0f;
        e_e_smooth = 0.0f;
        e_y_smooth = 0.0f;
        e_x_smooth = 0.0f;
        double_talk_prob = 0.0f;
        nlp_in_prev.fill(0.0f);
        nlp_out_overlap.fill(0.0f);
        nlp_gain_smooth.fill(1.0f);
    }

    void resetAll() {
        capture_hpf.reset();
        resetFilterWeights();
        in_capture_count = 0;
        std::fill(in_capture_fifo.begin(), in_capture_fifo.end(), 0.0f);
        std::fill(out_capture_fifo.begin(), out_capture_fifo.end(), 0.0f);
        // Prime output FIFO with one block of zeros for exact 128-sample framing alignment.
        out_capture_count = static_cast<size_t>(kBlockSize);
        cng_state = 0x12345678u;
    }

    float nextNoise() {
        cng_state = cng_state * 1664525u + 1013904223u;
        const float u = static_cast<float>(static_cast<int32_t>(cng_state)) * (1.0f / 2147483648.0f);
        return u;
    }
};

size_t nextPowerOfTwo(size_t v) {
    size_t p = 1;
    while (p < v) {
        p <<= 1;
    }
    return p;
}

}  // namespace

struct MdAec3Opaque {
    int sample_rate_hz = kDefaultSampleRate;
    int render_channels = 1;
    int capture_channels = 1;
    int frame_samples = kDefaultSampleRate / 100;
    float render_downmix_scale = 1.0f;

    Radix2Fft256 fft{};
    std::array<float, kFftSize> hann_window{};

    // Scratch buffers (preallocated, RT-safe)
    std::array<Complex, kFftSize> fft_work{};
    std::array<float, kFftSize> time_buf{};
    std::array<Complex, kNumBins> spec_x{};
    std::array<Complex, kNumBins> spec_yhat{};
    std::array<Complex, kNumBins> spec_e{};
    std::array<Complex, kNumBins> spec_nlp{};
    std::array<float, kBlockSize> err_block{};
    std::array<float, kBlockSize> out_block{};

    // Render HPF and delay ring buffer (0..640+ ms)
    BiquadHpf render_hpf{};
    std::vector<float> render_ring;
    size_t render_ring_mask = 0;
    size_t render_write_pos = 0;

    // Shared render framing FIFO aligned with capture FIFOs
    std::vector<float> in_render_fifo;
    size_t in_render_count = 0;

    // Downsampled cross-correlation delay estimator (0..500 ms)
    int ds_decim = 30;
    int ds_max_lag = 800;
    std::vector<float> ds_render_ring;
    size_t ds_render_mask = 0;
    size_t ds_render_write_pos = 0;
    float ds_render_acc = 0.0f;
    int ds_render_acc_cnt = 0;

    float ds_capture_acc = 0.0f;
    int ds_capture_acc_cnt = 0;
    std::vector<float> ds_capture_frame;
    std::vector<float> corr_ema;
    std::vector<float> ex_ema;
    float ey_ema = 0.0f;

    int hint_delay_ms = 0;
    int estimated_delay_ms = 0;
    int candidate_delay_ms = 0;
    int candidate_confirm_count = 0;
    bool delay_locked = false;
    int active_align_samples = 0;

    // Metrics
    float capture_energy_ema = 0.0f;
    float residual_energy_ema = 0.0f;
    float erle_db = 0.0f;

    std::vector<ChannelAecState> channels;

    void init(int sr, int r_ch, int c_ch) {
        sample_rate_hz = (sr >= 8000 && sr <= 192000) ? sr : kDefaultSampleRate;
        render_channels = (r_ch >= 1 && r_ch <= 8) ? r_ch : 1;
        capture_channels = (c_ch >= 1 && c_ch <= 2) ? c_ch : 1;
        frame_samples = std::max(80, sample_rate_hz / 100);
        render_downmix_scale = 1.0f / std::sqrt(static_cast<float>(render_channels));

        fft.init();
        for (int n = 0; n < kFftSize; ++n) {
            hann_window[static_cast<size_t>(n)] =
                0.5f * (1.0f - std::cos(kTwoPi * static_cast<float>(n) / static_cast<float>(kFftSize)));
        }

        render_hpf.configure(sample_rate_hz, 80.0f);

        const size_t min_ring = static_cast<size_t>((sample_rate_hz * 640) / 1000 + frame_samples * 2);
        const size_t ring_sz = nextPowerOfTwo(min_ring);
        render_ring.assign(ring_sz, 0.0f);
        render_ring_mask = ring_sz - 1;

        const size_t fifo_cap = static_cast<size_t>(frame_samples + kBlockSize * 4);
        in_render_fifo.assign(fifo_cap, 0.0f);

        ds_decim = std::max(1, sample_rate_hz / 1600);
        ds_max_lag = std::max(1, (kMaxDelayMs * sample_rate_hz) / (1000 * ds_decim));
        const size_t ds_ring_sz = nextPowerOfTwo(static_cast<size_t>(ds_max_lag + 256));
        ds_render_ring.assign(ds_ring_sz, 0.0f);
        ds_render_mask = ds_ring_sz - 1;
        ds_capture_frame.assign(static_cast<size_t>(frame_samples / ds_decim + 4), 0.0f);
        corr_ema.assign(static_cast<size_t>(ds_max_lag + 1), 0.0f);
        ex_ema.assign(static_cast<size_t>(ds_max_lag + 1), 1e-6f);

        channels.resize(static_cast<size_t>(capture_channels));
        for (auto& ch : channels) {
            ch.capture_hpf.configure(sample_rate_hz, 80.0f);
            ch.allocate(fifo_cap);
        }

        reset();
    }

    void reset() {
        render_hpf.reset();
        std::fill(render_ring.begin(), render_ring.end(), 0.0f);
        render_write_pos = 0;

        std::fill(in_render_fifo.begin(), in_render_fifo.end(), 0.0f);
        in_render_count = 0;

        std::fill(ds_render_ring.begin(), ds_render_ring.end(), 0.0f);
        ds_render_write_pos = 0;
        ds_render_acc = 0.0f;
        ds_render_acc_cnt = 0;
        ds_capture_acc = 0.0f;
        ds_capture_acc_cnt = 0;
        std::fill(corr_ema.begin(), corr_ema.end(), 0.0f);
        std::fill(ex_ema.begin(), ex_ema.end(), 1e-6f);
        ey_ema = 1e-6f;

        hint_delay_ms = 0;
        estimated_delay_ms = 0;
        candidate_delay_ms = 0;
        candidate_confirm_count = 0;
        delay_locked = false;
        active_align_samples = 0;

        capture_energy_ema = 0.0f;
        residual_energy_ema = 0.0f;
        erle_db = 0.0f;

        for (auto& ch : channels) {
            ch.resetAll();
        }
    }

    void setStreamDelayMs(int delay_ms) {
        const int clamped = std::clamp(delay_ms, 0, kMaxDelayMs);
        hint_delay_ms = clamped;
        if (!delay_locked) {
            estimated_delay_ms = clamped;
            const int delay_samples = (clamped * sample_rate_hz) / 1000;
            const int target_align = std::max(0, delay_samples - kCausalMarginSamples);
            if (std::abs(target_align - active_align_samples) > kBlockSize) {
                active_align_samples = target_align;
                for (auto& ch : channels) {
                    ch.resetFilterWeights();
                }
            }
        }
    }

    void analyzeRender(const float* render_10ms) {
        for (int i = 0; i < frame_samples; ++i) {
            float mono = 0.0f;
            if (render_channels == 1) {
                mono = render_10ms[i];
            } else {
                const int base = i * render_channels;
                for (int c = 0; c < render_channels; ++c) {
                    mono += render_10ms[base + c];
                }
                mono *= render_downmix_scale;
            }
            const float filtered = render_hpf.process(mono);
            render_ring[render_write_pos & render_ring_mask] = filtered;
            ++render_write_pos;

            ds_render_acc += filtered;
            ++ds_render_acc_cnt;
            if (ds_render_acc_cnt >= ds_decim) {
                ds_render_ring[ds_render_write_pos & ds_render_mask] =
                    ds_render_acc / static_cast<float>(ds_decim);
                ++ds_render_write_pos;
                ds_render_acc = 0.0f;
                ds_render_acc_cnt = 0;
            }
        }
    }

    void updateDelayEstimator(size_t ds_count) {
        if (ds_count == 0 || ds_render_write_pos < ds_count) {
            return;
        }
        float ey_frame = 0.0f;
        for (size_t i = 0; i < ds_count; ++i) {
            ey_frame += ds_capture_frame[i] * ds_capture_frame[i];
        }
        constexpr float kAlpha = 0.06f;
        constexpr float kOneMinusAlpha = 1.0f - kAlpha;
        ey_ema = kOneMinusAlpha * ey_ema + kAlpha * ey_frame;

        if (ey_frame < 1e-8f) {
            return;
        }

        const size_t base_pos = ds_render_write_pos - ds_count;
        int best_lag = 0;
        float best_score = 0.0f;
        float sum_score = 0.0f;

        for (int lag = 0; lag <= ds_max_lag; ++lag) {
            float dot = 0.0f;
            float ex_frame = 0.0f;
            const size_t lag_offset = base_pos - static_cast<size_t>(lag);
            for (size_t i = 0; i < ds_count; ++i) {
                const float xr = ds_render_ring[(lag_offset + i) & ds_render_mask];
                const float yc = ds_capture_frame[i];
                dot += yc * xr;
                ex_frame += xr * xr;
            }
            const size_t idx = static_cast<size_t>(lag);
            corr_ema[idx] = kOneMinusAlpha * corr_ema[idx] + kAlpha * dot;
            ex_ema[idx] = kOneMinusAlpha * ex_ema[idx] + kAlpha * ex_frame;

            const float denom = ex_ema[idx] * ey_ema + 1e-10f;
            const float c = corr_ema[idx];
            const float score = (c * c) / denom;
            sum_score += score;
            if (score > best_score) {
                best_score = score;
                best_lag = lag;
            }
        }

        const float mean_score = sum_score / static_cast<float>(ds_max_lag + 1);
        if (best_score > 0.08f && best_score > 4.0f * mean_score) {
            const float raw_ms =
                static_cast<float>(best_lag * ds_decim) * 1000.0f / static_cast<float>(sample_rate_hz);
            const int est_ms = std::clamp(static_cast<int>(std::lround(raw_ms)), 0, kMaxDelayMs);

            if (std::abs(est_ms - candidate_delay_ms) <= 8) {
                if (candidate_confirm_count < 100) {
                    ++candidate_confirm_count;
                }
            } else {
                candidate_delay_ms = est_ms;
                candidate_confirm_count = 1;
            }

            if (candidate_confirm_count >= 5) {
                estimated_delay_ms = est_ms;
                delay_locked = true;
                const int target_align = std::max(0, best_lag * ds_decim - kCausalMarginSamples);
                if (std::abs(target_align - active_align_samples) > kBlockSize) {
                    active_align_samples = target_align;
                    for (auto& ch : channels) {
                        ch.resetFilterWeights();
                    }
                }
            }
        }
    }

    void processBlock(ChannelAecState& ch,
                      const float* x_block,
                      const float* d_block,
                      int is_saturated,
                      bool update_metrics) {
        // 1. Build 256-sample overlap-save render block and compute FFT
        for (int n = 0; n < kBlockSize; ++n) {
            time_buf[static_cast<size_t>(n)] = ch.x_prev[static_cast<size_t>(n)];
            time_buf[static_cast<size_t>(kBlockSize + n)] = x_block[n];
            ch.x_prev[static_cast<size_t>(n)] = x_block[n];
        }
        fft.forwardReal(time_buf, fft_work, spec_x);

        ch.part_head = (ch.part_head + kNumPartitions - 1) % kNumPartitions;
        ch.x_hist[static_cast<size_t>(ch.part_head)] = spec_x;

        // 2. Partitioned frequency-domain convolution Y_hat = sum_p W[p] * X_hist[p]
        for (int k = 0; k < kNumBins; ++k) {
            float sum_re = 0.0f;
            float sum_im = 0.0f;
            const size_t ku = static_cast<size_t>(k);
            for (int p = 0; p < kNumPartitions; ++p) {
                const size_t h_idx = static_cast<size_t>((ch.part_head + p) % kNumPartitions);
                const Complex x = ch.x_hist[h_idx][ku];
                const Complex w = ch.weights[static_cast<size_t>(p)][ku];
                sum_re += w.re * x.re - w.im * x.im;
                sum_im += w.re * x.im + w.im * x.re;
            }
            spec_yhat[ku] = {sum_re, sum_im};
        }
        fft.inverseReal(spec_yhat, fft_work, time_buf);

        // 3. Linear error e[n] = d[n] - y_hat[n] (second half of overlap-save)
        float e_d = 0.0f;
        float e_e = 0.0f;
        float e_y = 0.0f;
        float e_x = 0.0f;
        for (int n = 0; n < kBlockSize; ++n) {
            const float d = d_block[n];
            const float yh = time_buf[static_cast<size_t>(kBlockSize + n)];
            const float e = d - yh;
            err_block[static_cast<size_t>(n)] = e;
            e_d += d * d;
            e_e += e * e;
            e_y += yh * yh;
            e_x += x_block[n] * x_block[n];
        }

        ch.e_d_smooth = 0.85f * ch.e_d_smooth + 0.15f * e_d;
        ch.e_e_smooth = 0.85f * ch.e_e_smooth + 0.15f * e_e;
        ch.e_y_smooth = 0.85f * ch.e_y_smooth + 0.15f * e_y;
        ch.e_x_smooth = 0.85f * ch.e_x_smooth + 0.15f * e_x;

        // 4. Convergence & Double-Talk Detection
        if (ch.e_x_smooth > 1e-6f && ch.e_d_smooth > 1e-7f) {
            const float inst_lin_erle =
                10.0f * std::log10((ch.e_d_smooth + 1e-10f) / (ch.e_e_smooth + 1e-10f));
            ch.linear_erle_ema = 0.92f * ch.linear_erle_ema + 0.08f * std::clamp(inst_lin_erle, 0.0f, 40.0f);
            if (ch.linear_erle_ema > 5.0f && ch.e_y_smooth > 0.2f * ch.e_d_smooth) {
                ch.has_converged = true;
            }
        }

        bool double_talk_detected = false;
        if (ch.has_converged && e_d > 1e-6f) {
            if ((e_e > 0.55f * e_y && e_d > 1.45f * e_y) ||
                (ch.e_e_smooth > 0.65f * ch.e_y_smooth && ch.e_d_smooth > 1.5f * ch.e_y_smooth)) {
                double_talk_detected = true;
            }
        }
        if (double_talk_detected) {
            ch.double_talk_prob = 0.5f * ch.double_talk_prob + 0.5f;
        } else {
            ch.double_talk_prob *= 0.92f;
        }

        // 5. Frequency-domain NLMS weight update (skipped on saturation or silence)
        if (!is_saturated && e_x > 1e-8f) {
            for (int n = 0; n < kBlockSize; ++n) {
                time_buf[static_cast<size_t>(n)] = 0.0f;
                time_buf[static_cast<size_t>(kBlockSize + n)] = err_block[static_cast<size_t>(n)];
            }
            fft.forwardReal(time_buf, fft_work, spec_e);

            float mu = 0.45f;
            if (ch.double_talk_prob > 0.35f) {
                mu = 0.02f;
            } else if (ch.has_converged) {
                mu = 0.30f;
            }

            for (int k = 0; k < kNumBins; ++k) {
                const size_t ku = static_cast<size_t>(k);
                float power_sum = 0.0f;
                for (int p = 0; p < kNumPartitions; ++p) {
                    const Complex x = ch.x_hist[static_cast<size_t>(p)][ku];
                    power_sum += x.re * x.re + x.im * x.im;
                }
                ch.sx_smooth[ku] = 0.7f * ch.sx_smooth[ku] + 0.3f * power_sum;
                const float step = mu / (ch.sx_smooth[ku] + 1e-4f);
                const Complex ek = spec_e[ku];
                for (int p = 0; p < kNumPartitions; ++p) {
                    const size_t h_idx = static_cast<size_t>((ch.part_head + p) % kNumPartitions);
                    const Complex x = ch.x_hist[h_idx][ku];
                    // conj(x) * ek
                    const float gr = x.re * ek.re + x.im * ek.im;
                    const float gi = x.re * ek.im - x.im * ek.re;
                    Complex& w = ch.weights[static_cast<size_t>(p)][ku];
                    w.re += step * gr;
                    w.im += step * gi;
                }
            }

            // Round-robin overlap-save gradient constraint (zero second half of impulse response)
            for (int c = 0; c < kGradientPartitionsPerBlock; ++c) {
                const size_t p = static_cast<size_t>(ch.grad_cursor);
                ch.grad_cursor = (ch.grad_cursor + 1) % kNumPartitions;
                fft.inverseReal(ch.weights[p], fft_work, time_buf);
                for (int n = kBlockSize; n < kFftSize; ++n) {
                    time_buf[static_cast<size_t>(n)] = 0.0f;
                }
                fft.forwardReal(time_buf, fft_work, ch.weights[p]);
            }
        }

        // 6. Nonlinear Residual Echo Suppression (50%-overlap Hann synthesis)
        for (int n = 0; n < kBlockSize; ++n) {
            time_buf[static_cast<size_t>(n)] =
                ch.nlp_in_prev[static_cast<size_t>(n)] * hann_window[static_cast<size_t>(n)];
            time_buf[static_cast<size_t>(kBlockSize + n)] =
                err_block[static_cast<size_t>(n)] * hann_window[static_cast<size_t>(kBlockSize + n)];
            ch.nlp_in_prev[static_cast<size_t>(n)] = err_block[static_cast<size_t>(n)];
        }
        fft.forwardReal(time_buf, fft_work, spec_nlp);

        const bool far_active = (ch.e_x_smooth > 1e-6f);
        const bool in_dt = (ch.double_talk_prob >= 0.30f);
        const float echo_leak = in_dt ? 0.02f : 0.18f;
        const float over_sub = in_dt ? 0.50f : 2.20f;
        const float g_floor = in_dt ? 0.60f : 0.03f;

        float avg_gain = 0.0f;
        for (int k = 0; k < kNumBins; ++k) {
            const size_t ku = static_cast<size_t>(k);
            float g_target = 1.0f;
            if (far_active) {
                const Complex ek = spec_nlp[ku];
                const Complex yk = spec_yhat[ku];
                const float pe = ek.re * ek.re + ek.im * ek.im;
                const float py = yk.re * yk.re + yk.im * yk.im;
                const float p_res = echo_leak * py;
                g_target = std::clamp(1.0f - (over_sub * p_res) / (pe + 1e-10f), g_floor, 1.0f);
            }
            ch.nlp_gain_smooth[ku] = 0.65f * ch.nlp_gain_smooth[ku] + 0.35f * g_target;
            const float g = ch.nlp_gain_smooth[ku];
            spec_nlp[ku].re *= g;
            spec_nlp[ku].im *= g;
            avg_gain += g;
        }
        avg_gain /= static_cast<float>(kNumBins);

        fft.inverseReal(spec_nlp, fft_work, time_buf);

        const float cng_level = far_active ? (1.0f - avg_gain) * 2.5e-4f : 0.0f;
        float e_out = 0.0f;
        for (int n = 0; n < kBlockSize; ++n) {
            float s = ch.nlp_out_overlap[static_cast<size_t>(n)] + time_buf[static_cast<size_t>(n)];
            ch.nlp_out_overlap[static_cast<size_t>(n)] = time_buf[static_cast<size_t>(kBlockSize + n)];
            if (cng_level > 0.0f) {
                s += cng_level * ch.nextNoise();
            }
            s = std::clamp(s, -1.0f, 1.0f);
            out_block[static_cast<size_t>(n)] = s;
            e_out += s * s;
        }

        // Push processed block into output FIFO
        if (ch.out_capture_count + static_cast<size_t>(kBlockSize) <= ch.out_capture_fifo.size()) {
            std::memcpy(ch.out_capture_fifo.data() + ch.out_capture_count,
                        out_block.data(),
                        static_cast<size_t>(kBlockSize) * sizeof(float));
            ch.out_capture_count += static_cast<size_t>(kBlockSize);
        }

        // 7. Update ERLE metrics during far-end single-talk
        if (update_metrics && far_active && ch.double_talk_prob < 0.45f && e_d > 1e-7f) {
            capture_energy_ema = 0.94f * capture_energy_ema + 0.06f * e_d;
            residual_energy_ema = 0.94f * residual_energy_ema + 0.06f * e_out;
            const float ratio = (capture_energy_ema + 1e-10f) / (residual_energy_ema + 1e-10f);
            erle_db = std::clamp(10.0f * std::log10(ratio), 0.0f, 60.0f);
        }
    }

    void processCapture(float* capture_10ms, int is_saturated) {
        // 1. HPF capture channels & collect downsampled ch0 for delay estimator
        size_t ds_count = 0;
        for (int i = 0; i < frame_samples; ++i) {
            for (int c = 0; c < capture_channels; ++c) {
                const size_t idx = static_cast<size_t>(i * capture_channels + c);
                const float filtered = channels[static_cast<size_t>(c)].capture_hpf.process(capture_10ms[idx]);
                capture_10ms[idx] = filtered;
                if (c == 0) {
                    ds_capture_acc += filtered;
                    ++ds_capture_acc_cnt;
                    if (ds_capture_acc_cnt >= ds_decim) {
                        if (ds_count < ds_capture_frame.size()) {
                            ds_capture_frame[ds_count++] = ds_capture_acc / static_cast<float>(ds_decim);
                        }
                        ds_capture_acc = 0.0f;
                        ds_capture_acc_cnt = 0;
                    }
                }
            }
        }

        // 2. Update automatic 0..500 ms delay estimator
        updateDelayEstimator(ds_count);

        // 3. Append aligned render and capture samples into framing FIFOs
        const size_t render_base =
            render_write_pos - static_cast<size_t>(frame_samples) - static_cast<size_t>(active_align_samples);
        for (int i = 0; i < frame_samples; ++i) {
            if (in_render_count < in_render_fifo.size()) {
                in_render_fifo[in_render_count++] =
                    render_ring[(render_base + static_cast<size_t>(i)) & render_ring_mask];
            }
            for (int c = 0; c < capture_channels; ++c) {
                auto& ch = channels[static_cast<size_t>(c)];
                if (ch.in_capture_count < ch.in_capture_fifo.size()) {
                    ch.in_capture_fifo[ch.in_capture_count++] =
                        capture_10ms[static_cast<size_t>(i * capture_channels + c)];
                }
            }
        }

        // 4. Process all available 128-sample blocks
        size_t blocks_processed = 0;
        while (in_render_count >= static_cast<size_t>(kBlockSize) &&
               channels[0].in_capture_count >= static_cast<size_t>(kBlockSize)) {
            const float* x_blk = in_render_fifo.data() + blocks_processed * static_cast<size_t>(kBlockSize);
            for (int c = 0; c < capture_channels; ++c) {
                auto& ch = channels[static_cast<size_t>(c)];
                const float* d_blk =
                    ch.in_capture_fifo.data() + blocks_processed * static_cast<size_t>(kBlockSize);
                processBlock(ch, x_blk, d_blk, is_saturated, c == 0);
            }
            ++blocks_processed;
            in_render_count -= static_cast<size_t>(kBlockSize);
            for (auto& ch : channels) {
                ch.in_capture_count -= static_cast<size_t>(kBlockSize);
            }
        }

        if (blocks_processed > 0) {
            const size_t consumed = blocks_processed * static_cast<size_t>(kBlockSize);
            if (in_render_count > 0) {
                std::memmove(in_render_fifo.data(),
                             in_render_fifo.data() + consumed,
                             in_render_count * sizeof(float));
            }
            for (auto& ch : channels) {
                if (ch.in_capture_count > 0) {
                    std::memmove(ch.in_capture_fifo.data(),
                                 ch.in_capture_fifo.data() + consumed,
                                 ch.in_capture_count * sizeof(float));
                }
            }
        }

        // 5. Drain exactly frame_samples from output FIFOs back into capture_10ms
        const size_t need = static_cast<size_t>(frame_samples);
        for (int c = 0; c < capture_channels; ++c) {
            auto& ch = channels[static_cast<size_t>(c)];
            const size_t avail = std::min(need, ch.out_capture_count);
            for (size_t i = 0; i < avail; ++i) {
                capture_10ms[i * static_cast<size_t>(capture_channels) + static_cast<size_t>(c)] =
                    ch.out_capture_fifo[i];
            }
            for (size_t i = avail; i < need; ++i) {
                capture_10ms[i * static_cast<size_t>(capture_channels) + static_cast<size_t>(c)] = 0.0f;
            }
            ch.out_capture_count -= avail;
            if (ch.out_capture_count > 0) {
                std::memmove(ch.out_capture_fifo.data(),
                             ch.out_capture_fifo.data() + avail,
                             ch.out_capture_count * sizeof(float));
            }
        }
    }
};

extern "C" {

MdAec3Handle* md_aec3_create(int sample_rate_hz, int render_channels, int capture_channels) {
    MdAec3Handle* handle = new (std::nothrow) MdAec3Opaque();
    if (!handle) {
        return nullptr;
    }
    handle->init(sample_rate_hz, render_channels, capture_channels);
    return handle;
}

void md_aec3_destroy(MdAec3Handle* handle) {
    delete handle;
}

void md_aec3_reset(MdAec3Handle* handle) {
    if (!handle) {
        return;
    }
    handle->reset();
}

void md_aec3_set_stream_delay_ms(MdAec3Handle* handle, int delay_ms) {
    if (!handle) {
        return;
    }
    handle->setStreamDelayMs(delay_ms);
}

void md_aec3_analyze_render(MdAec3Handle* handle, const float* render_10ms) {
    if (!handle || !render_10ms) {
        return;
    }
    handle->analyzeRender(render_10ms);
}

void md_aec3_process_capture(MdAec3Handle* handle, float* capture_10ms, int is_saturated) {
    if (!handle || !capture_10ms) {
        return;
    }
    handle->processCapture(capture_10ms, is_saturated);
}

void md_aec3_get_metrics(const MdAec3Handle* handle, int* out_delay_ms, float* out_erle_db) {
    if (!handle) {
        if (out_delay_ms) {
            *out_delay_ms = 0;
        }
        if (out_erle_db) {
            *out_erle_db = 0.0f;
        }
        return;
    }
    if (out_delay_ms) {
        *out_delay_ms = handle->estimated_delay_ms;
    }
    if (out_erle_db) {
        *out_erle_db = handle->erle_db;
    }
}

}  // extern "C"
