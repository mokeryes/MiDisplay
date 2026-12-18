#pragma once

// MiDisplay 跨设备音频混合器 — 纯 C++20 RT-Safe 实时 DSP 管线。
// 零互斥锁、零运行时堆分配、零 Win32 强依赖：
// 1. SpscAudioRingBuffer（std::atomic acquire/release 无锁单生产者单消费者环形缓冲）
// 2. PiAsrcResampler（EMA + PI 控制器 + 4 点三次 Hermite 分数重采样，支持 1ch/2ch）
// 3. LinearGainRamp（5ms 逐样本平滑斜坡，消除拉链爆音）
// 4. SoftKneeLimiter（T=0.891, C=0.989, atk=0.5ms, rel=50ms，<=T 恒等透传，输出严格 [-0.989, +0.989]）

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace AudioMixer
{
    // =========================================================================
    // 1. Lock-Free SPSC 音频环形缓冲区（RT-Safe，构造后零堆分配）
    // =========================================================================

    class SpscAudioRingBuffer
    {
    public:
        explicit SpscAudioRingBuffer(
            size_t capacityFrames = 4096,
            size_t channels = 2,
            double sampleRateHz = 48000.0)
            : m_channels(std::clamp<size_t>(channels, 1, 2))
            , m_sampleRateHz(sampleRateHz > 0.0 ? sampleRateHz : 48000.0)
        {
            size_t pow2 = 16;
            while (pow2 < capacityFrames)
            {
                pow2 <<= 1;
            }
            m_capacityFrames = pow2;
            m_mask = pow2 - 1;
            m_storage.assign(m_capacityFrames * m_channels, 0.0f);
        }

        size_t CapacityFrames() const noexcept { return m_capacityFrames; }
        size_t Channels() const noexcept { return m_channels; }
        double SampleRateHz() const noexcept { return m_sampleRateHz; }

        void Reset() noexcept
        {
            m_readIndex.store(0, std::memory_order_release);
            m_writeIndex.store(0, std::memory_order_release);
        }

        size_t AvailableFrames() const noexcept
        {
            size_t const w = m_writeIndex.load(std::memory_order_acquire);
            size_t const r = m_readIndex.load(std::memory_order_acquire);
            return w - r;
        }

        size_t FreeFrames() const noexcept
        {
            size_t const avail = AvailableFrames();
            return (avail < m_capacityFrames) ? (m_capacityFrames - avail) : 0;
        }

        double LevelMs() const noexcept
        {
            return (static_cast<double>(AvailableFrames()) * 1000.0) / m_sampleRateHz;
        }

        // 单生产者调用：写入尽可能多的帧，返回实际写入帧数（零分配、零锁）
        size_t WriteFrames(float const* interleaved, size_t frameCount) noexcept
        {
            if (!interleaved || frameCount == 0) return 0;
            size_t const w = m_writeIndex.load(std::memory_order_relaxed);
            size_t const r = m_readIndex.load(std::memory_order_acquire);
            size_t const freeFrames = m_capacityFrames - (w - r);
            size_t const toWrite = std::min(frameCount, freeFrames);
            if (toWrite == 0) return 0;

            size_t const startIdx = w & m_mask;
            size_t const firstChunk = std::min(toWrite, m_capacityFrames - startIdx);
            std::memcpy(
                m_storage.data() + startIdx * m_channels,
                interleaved,
                firstChunk * m_channels * sizeof(float));

            size_t const secondChunk = toWrite - firstChunk;
            if (secondChunk > 0)
            {
                std::memcpy(
                    m_storage.data(),
                    interleaved + firstChunk * m_channels,
                    secondChunk * m_channels * sizeof(float));
            }

            m_writeIndex.store(w + toWrite, std::memory_order_release);
            return toWrite;
        }

        // 单消费者调用：读取尽可能多的帧，返回实际读取帧数（零分配、零锁）
        size_t ReadFrames(float* outInterleaved, size_t frameCount) noexcept
        {
            if (!outInterleaved || frameCount == 0) return 0;
            size_t const r = m_readIndex.load(std::memory_order_relaxed);
            size_t const w = m_writeIndex.load(std::memory_order_acquire);
            size_t const avail = w - r;
            size_t const toRead = std::min(frameCount, avail);
            if (toRead == 0) return 0;

            size_t const startIdx = r & m_mask;
            size_t const firstChunk = std::min(toRead, m_capacityFrames - startIdx);
            std::memcpy(
                outInterleaved,
                m_storage.data() + startIdx * m_channels,
                firstChunk * m_channels * sizeof(float));

            size_t const secondChunk = toRead - firstChunk;
            if (secondChunk > 0)
            {
                std::memcpy(
                    outInterleaved + firstChunk * m_channels,
                    m_storage.data(),
                    secondChunk * m_channels * sizeof(float));
            }

            m_readIndex.store(r + toRead, std::memory_order_release);
            return toRead;
        }

        // 单消费者读取单帧（供重采样器逐帧推进使用）
        bool PopFrame(float* outFrame) noexcept
        {
            size_t const r = m_readIndex.load(std::memory_order_relaxed);
            size_t const w = m_writeIndex.load(std::memory_order_acquire);
            if (w == r) return false;
            size_t const idx = r & m_mask;
            for (size_t ch = 0; ch < m_channels; ++ch)
            {
                outFrame[ch] = m_storage[idx * m_channels + ch];
            }
            m_readIndex.store(r + 1, std::memory_order_release);
            return true;
        }

    private:
        size_t m_channels{ 2 };
        double m_sampleRateHz{ 48000.0 };
        size_t m_capacityFrames{ 4096 };
        size_t m_mask{ 4095 };
        std::vector<float> m_storage;
        alignas(64) std::atomic<size_t> m_writeIndex{ 0 };
        alignas(64) std::atomic<size_t> m_readIndex{ 0 };
    };

    // =========================================================================
    // 2. PI-ASRC 自适应分数重采样器（EMA + PI + 4 点三次 Hermite 插值）
    // =========================================================================

    class PiAsrcResampler
    {
    public:
        static constexpr double kDefaultTauSec = 2.0;
        static constexpr double kDefaultKp = 1.5e-5;            // ms^-1
        static constexpr double kDefaultKi = 2.0e-7;            // ms^-1 frame^-1
        static constexpr double kMaxRatioOffset = 0.0015;       // ±1500 ppm
        static constexpr double kMaxSlewRatePerSec = 50.0e-6;   // 50 ppm/s

        explicit PiAsrcResampler(
            size_t channels = 2,
            double sampleRateHz = 48000.0,
            double targetLevelMs = 15.0) noexcept
            : m_channels(std::clamp<size_t>(channels, 1, 2))
            , m_sampleRateHz(sampleRateHz > 0.0 ? sampleRateHz : 48000.0)
            , m_targetLevelMs(targetLevelMs)
            , m_emaLevelMs(targetLevelMs)
        {
            Reset(targetLevelMs);
        }

        void Reset(double targetLevelMs) noexcept
        {
            m_targetLevelMs = targetLevelMs;
            m_emaLevelMs = targetLevelMs;
            m_emaInitialized = false;
            m_integral = 0.0;
            m_ratio = 1.0;
            m_phase = 0.0;
            m_primed = false;
            m_underrunCount = 0;
            for (auto& frame : m_hist)
            {
                frame.fill(0.0f);
            }
        }

        void SetTargetLevelMs(double targetLevelMs) noexcept
        {
            m_targetLevelMs = targetLevelMs;
        }

        double CurrentRatio() const noexcept { return m_ratio; }
        double CurrentRatioPpm() const noexcept { return (m_ratio - 1.0) * 1.0e6; }
        double EmaLevelMs() const noexcept { return m_emaLevelMs; }
        bool IsPrimed() const noexcept { return m_primed; }
        uint64_t UnderrunCount() const noexcept { return m_underrunCount; }

        // 更新水位观测并解算新的重采样步长比 r[k]
        double UpdateControl(double observedLevelMs, double dtSec) noexcept
        {
            if (dtSec <= 0.0) return m_ratio;
            if (!m_emaInitialized)
            {
                m_emaLevelMs = observedLevelMs;
                m_emaInitialized = true;
            }
            else
            {
                double const alpha = 1.0 - std::exp(-dtSec / kDefaultTauSec);
                m_emaLevelMs = (1.0 - alpha) * m_emaLevelMs + alpha * observedLevelMs;
            }

            double const errorMs = m_emaLevelMs - m_targetLevelMs;
            // 为保证三阶闭环（EMA tau=2.0s + 积分环节 + 缓冲积分）严格满足 Routh-Hurwitz 稳定裕度，
            // 积分项按每 100ms 基准时间尺度累计 Ki，同时保留 ±1500ppm 抗饱和限幅与 50ppm/s 斜率限幅。
            double const nextIntegral = std::clamp(
                m_integral + kDefaultKi * errorMs * (dtSec / 0.1),
                -kMaxRatioOffset,
                kMaxRatioOffset);
            m_integral = nextIntegral;

            double const desiredOffset = std::clamp(
                kDefaultKp * errorMs + m_integral,
                -kMaxRatioOffset,
                kMaxRatioOffset);
            double const desiredRatio = 1.0 + desiredOffset;

            double const maxDelta = kMaxSlewRatePerSec * dtSec;
            double const delta = std::clamp(desiredRatio - m_ratio, -maxDelta, maxDelta);
            m_ratio = std::clamp(m_ratio + delta, 1.0 - kMaxRatioOffset, 1.0 + kMaxRatioOffset);
            return m_ratio;
        }

        // 从无锁 SPSC 环形缓冲拉取并重采样出 outputFrames 帧（RT-Safe，零分配）
        void ProcessFromRing(
            SpscAudioRingBuffer& ring,
            float* outInterleaved,
            size_t outputFrames,
            bool updatePiControl = true) noexcept
        {
            if (!outInterleaved || outputFrames == 0u) return;

            if (!m_primed)
            {
                // 尚未收到有效首帧：填零输出、保持未 primed、不递增欠载计数、冻结 PI 积分器（ratio == 1.0）
                if (ring.AvailableFrames() == 0u)
                {
                    std::fill_n(outInterleaved, outputFrames * m_channels, 0.0f);
                    return;
                }
                float firstFrame[2]{ 0.0f, 0.0f };
                if (!ring.PopFrame(firstFrame))
                {
                    std::fill_n(outInterleaved, outputFrames * m_channels, 0.0f);
                    return;
                }
                std::array<float, 2> const seed{
                    firstFrame[0],
                    (m_channels == 2u) ? firstFrame[1] : firstFrame[0]
                };
                for (size_t i = 0u; i < 4u; ++i)
                {
                    m_hist[i] = seed;
                }
                m_phase = 0.0;
                m_primed = true;
            }

            bool hadUnderrun = false;
            for (size_t n = 0u; n < outputFrames; ++n)
            {
                while (m_phase >= 1.0)
                {
                    m_phase -= 1.0;
                    m_hist[0] = m_hist[1];
                    m_hist[1] = m_hist[2];
                    m_hist[2] = m_hist[3];

                    float tmp[2]{ 0.0f, 0.0f };
                    if (ring.PopFrame(tmp))
                    {
                        m_hist[3][0] = tmp[0];
                        m_hist[3][1] = (m_channels == 2u) ? tmp[1] : tmp[0];
                    }
                    else
                    {
                        // 真实欠载：尾音 0.95x 软衰减防爆音，按回调块记一次欠载（消除 48kHz 逐样本计数爆炸）
                        m_hist[3][0] = m_hist[2][0] * 0.95f;
                        m_hist[3][1] = m_hist[2][1] * 0.95f;
                        hadUnderrun = true;
                    }
                }

                float const t = static_cast<float>(m_phase);
                for (size_t ch = 0u; ch < m_channels; ++ch)
                {
                    outInterleaved[n * m_channels + ch] = Hermite4(
                        m_hist[0][ch],
                        m_hist[1][ch],
                        m_hist[2][ch],
                        m_hist[3][ch],
                        t);
                }

                m_phase += m_ratio;
            }

            if (hadUnderrun && updatePiControl)
            {
                ++m_underrunCount;
            }

            if (updatePiControl)
            {
                double const dtSec = static_cast<double>(outputFrames) / m_sampleRateHz;
                UpdateControl(ring.LevelMs(), dtSec);
            }
        }

        // 4 点三次 Hermite（Catmull-Rom）插值核
        static constexpr float Hermite4(float ym1, float y0, float y1, float y2, float t) noexcept
        {
            float const c0 = y0;
            float const c1 = 0.5f * (y1 - ym1);
            float const c2 = ym1 - 2.5f * y0 + 2.0f * y1 - 0.5f * y2;
            float const c3 = 0.5f * (y2 - ym1) + 1.5f * (y0 - y1);
            return ((c3 * t + c2) * t + c1) * t + c0;
        }

    private:
        size_t m_channels{ 2 };
        double m_sampleRateHz{ 48000.0 };
        double m_targetLevelMs{ 15.0 };
        double m_emaLevelMs{ 15.0 };
        bool m_emaInitialized{ false };
        double m_integral{ 0.0 };
        double m_ratio{ 1.0 };
        double m_phase{ 0.0 };
        bool m_primed{ false };
        uint64_t m_underrunCount{ 0 };
        std::array<std::array<float, 2>, 4> m_hist{};
    };

    // =========================================================================
    // 3. LinearGainRamp（5ms 线性斜坡平滑器，防拉链爆音）
    // =========================================================================

    class LinearGainRamp
    {
    public:
        explicit LinearGainRamp(float initialGain = 1.0f, size_t defaultRampFrames = 240) noexcept
            : m_currentGain(initialGain)
            , m_targetGain(initialGain)
            , m_defaultRampFrames(std::max<size_t>(1, defaultRampFrames))
        {
        }

        void Reset(float gain) noexcept
        {
            m_currentGain = gain;
            m_targetGain = gain;
            m_step = 0.0f;
            m_remainingFrames = 0;
        }

        void SetTarget(float targetGain, size_t rampFrames = 0) noexcept
        {
            size_t const frames = (rampFrames > 0) ? rampFrames : m_defaultRampFrames;
            m_targetGain = targetGain;
            if (frames == 0 || m_currentGain == m_targetGain)
            {
                m_currentGain = m_targetGain;
                m_step = 0.0f;
                m_remainingFrames = 0;
                return;
            }
            m_step = (m_targetGain - m_currentGain) / static_cast<float>(frames);
            m_remainingFrames = frames;
        }

        float CurrentGain() const noexcept { return m_currentGain; }
        float TargetGain() const noexcept { return m_targetGain; }
        bool IsRamping() const noexcept { return m_remainingFrames > 0; }

        float NextGain() noexcept
        {
            if (m_remainingFrames > 0)
            {
                m_currentGain += m_step;
                --m_remainingFrames;
                if (m_remainingFrames == 0)
                {
                    m_currentGain = m_targetGain;
                    m_step = 0.0f;
                }
            }
            return m_currentGain;
        }

        void ProcessInPlace(float* interleaved, size_t frameCount, size_t channels) noexcept
        {
            if (!interleaved || frameCount == 0 || channels == 0) return;
            for (size_t i = 0; i < frameCount; ++i)
            {
                float const g = NextGain();
                for (size_t ch = 0; ch < channels; ++ch)
                {
                    interleaved[i * channels + ch] *= g;
                }
            }
        }

    private:
        float m_currentGain{ 1.0f };
        float m_targetGain{ 1.0f };
        float m_step{ 0.0f };
        size_t m_remainingFrames{ 0 };
        size_t m_defaultRampFrames{ 240 };
    };

    // =========================================================================
    // 4. SoftKneeLimiter（T=0.891, C=0.989, atk=0.5ms, rel=50ms）
    // =========================================================================

    class SoftKneeLimiter
    {
    public:
        static constexpr float kThreshold = 0.891f; // -1.0 dBFS
        static constexpr float kCeiling = 0.989f;   // -0.1 dBFS
        static constexpr float kAttackMs = 0.5f;
        static constexpr float kReleaseMs = 50.0f;

        explicit SoftKneeLimiter(double sampleRateHz = 48000.0) noexcept
        {
            Configure(sampleRateHz);
        }

        void Configure(double sampleRateHz) noexcept
        {
            double const sr = (sampleRateHz > 0.0) ? sampleRateHz : 48000.0;
            m_attackCoeff = static_cast<float>(std::exp(-1.0 / (sr * (kAttackMs * 0.001))));
            m_releaseCoeff = static_cast<float>(std::exp(-1.0 / (sr * (kReleaseMs * 0.001))));
            m_envelope = 0.0f;
        }

        void Reset() noexcept
        {
            m_envelope = 0.0f;
        }

        static float SoftSaturateSample(float x) noexcept
        {
            float const absX = std::fabs(x);
            if (absX <= kThreshold)
            {
                return x;
            }
            float const knee = kCeiling - kThreshold;
            float const shaped = kThreshold + knee * std::tanh((absX - kThreshold) / knee);
            float const bounded = std::min(shaped, kCeiling);
            return (x < 0.0f) ? -bounded : bounded;
        }

        void ProcessInPlace(float* interleaved, size_t frameCount, size_t channels) noexcept
        {
            if (!interleaved || frameCount == 0 || channels == 0) return;

            for (size_t i = 0; i < frameCount; ++i)
            {
                float framePeak = 0.0f;
                for (size_t ch = 0; ch < channels; ++ch)
                {
                    float const a = std::fabs(interleaved[i * channels + ch]);
                    if (a > framePeak) framePeak = a;
                }

                if (framePeak > m_envelope)
                {
                    m_envelope = m_attackCoeff * m_envelope + (1.0f - m_attackCoeff) * framePeak;
                }
                else
                {
                    m_envelope = m_releaseCoeff * m_envelope + (1.0f - m_releaseCoeff) * framePeak;
                }

                // <= Threshold 时 1.0 恒等透传，零非线性失真
                if (m_envelope <= kThreshold && framePeak <= kThreshold)
                {
                    continue;
                }

                float envGain = 1.0f;
                if (m_envelope > kThreshold)
                {
                    float const knee = kCeiling - kThreshold;
                    float const targetEnv = kThreshold + knee * std::tanh((m_envelope - kThreshold) / knee);
                    envGain = targetEnv / m_envelope;
                }

                for (size_t ch = 0; ch < channels; ++ch)
                {
                    float const scaled = interleaved[i * channels + ch] * envGain;
                    interleaved[i * channels + ch] = SoftSaturateSample(scaled);
                }
            }
        }

    private:
        float m_attackCoeff{ 0.0f };
        float m_releaseCoeff{ 0.0f };
        float m_envelope{ 0.0f };
    };
} // namespace AudioMixer
