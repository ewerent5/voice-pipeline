#pragma once

#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace voice {

    inline float fast_tanh(float x) {
        if (x < -3.f) return -1.f;
        if (x > 3.f)  return  1.f;
        const float x2 = x * x;
        return x * (27.f + x2) / (27.f + 9.f * x2);
    }

    class FastRingBuffer {
        std::vector<int16_t> buffer_;
        size_t head_ = 0;
        size_t tail_ = 0;
        size_t size_ = 0;
        size_t capacity_;
    public:
        explicit FastRingBuffer(size_t cap = 96000) : capacity_(cap) {
            buffer_.resize(cap, 0);
        }

        void push(const int16_t* data, size_t count) {
            for (size_t i = 0; i < count; ++i) {
                buffer_[head_] = data[i];
                head_ = (head_ + 1) % capacity_;
                if (size_ < capacity_) size_++;
                else tail_ = (tail_ + 1) % capacity_;
            }
        }

        size_t pop(int16_t* out, size_t count) {
            size_t popped = 0;
            while (popped < count && size_ > 0) {
                out[popped++] = buffer_[tail_];
                tail_ = (tail_ + 1) % capacity_;
                size_--;
            }
            return popped;
        }

        size_t size() const { return size_; }
        void clear() { head_ = tail_ = size_ = 0; }

        size_t discard(size_t count) {
            const size_t n = std::min(count, size_);
            tail_ = (tail_ + n) % capacity_;
            size_ -= n;
            return n;
        }
    };

    struct PlaybackLimiter {
        float gain = 1.0f;

        static constexpr float kCeiling = 0.92f;
        static constexpr float kAttackCoef = 0.5f;
        static constexpr float kReleaseCoef = 0.05f;

        void process(std::vector<float>& buf) {
            if (buf.empty()) return;

            float peak = 0.0f;
            for (float s : buf) peak = std::max(peak, std::fabs(s));

            float target = 1.0f;
            if (peak * gain > kCeiling) {
                target = kCeiling / std::max(peak, 1e-6f);
            }

            const float start_g = gain;
            gain += ((target < gain) ? kAttackCoef : kReleaseCoef) * (target - gain);
            const float end_g = gain;

            const size_t n = buf.size();
            for (size_t i = 0; i < n; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(n);
                const float g = start_g + t * (end_g - start_g);
                buf[i] = std::clamp(buf[i] * g, -1.0f, 1.0f);
            }
        }
    };

    struct TxController {
        static constexpr float kAbsSilence = 0.0005f;
        static constexpr float kFloorMin = 0.00005f;
        static constexpr float kFloorMax = 0.004f;
        static constexpr int   kHangFrames = 180;
        static constexpr float kUiSpeechRms = 0.0015f;
        static constexpr int   kUiHold = 40;

        float floor_est = 0.0004f;
        int   silence_run = 0;
        int   ui_hold = 0;
        bool  transmitting = false;

        bool process(float rms) {
            if (rms < floor_est * 1.5f) {
                const float rate = (rms < floor_est) ? 0.2f : 0.02f;
                floor_est += rate * (rms - floor_est);
            }
            floor_est = std::clamp(floor_est, kFloorMin, kFloorMax);

            const float thresh = std::max(kAbsSilence, floor_est * 2.0f);
            if (rms > thresh) {
                silence_run = 0;
                transmitting = true;
            }
            else if (++silence_run >= kHangFrames) {
                transmitting = false;
            }

            if (rms > kUiSpeechRms) ui_hold = kUiHold;
            else if (ui_hold > 0)   --ui_hold;

            return transmitting;
        }

        bool isTransmitting() const { return transmitting; }
        bool isSpeakingUi()   const { return ui_hold > 0; }
    };

    struct DenoiseGate {
        float floor_est = 0.003f;
        int   hang = 0;

        static constexpr int   kHangFrames = 40;
        static constexpr float kOpenFactor = 2.2f;
        static constexpr float kFloorMin = 0.0008f;
        static constexpr float kFloorMax = 0.02f;

        bool shouldDenoise(float rms) {
            if (rms < floor_est * 1.5f) {
                const float rate = (rms < floor_est) ? 0.05f : 0.01f;
                floor_est += rate * (rms - floor_est);
            }
            floor_est = std::clamp(floor_est, kFloorMin, kFloorMax);

            if (rms > floor_est * kOpenFactor) { hang = kHangFrames; return true; }
            if (hang > 0) { --hang; return true; }
            return false;
        }
    };

    struct StreamLeveler {
        float target = 0.14f, maxGain = 12.0f, minGain = 0.15f, noiseFloor = 0.0015f;
        int   look = 240;
        float atk = 0.f, rel = 0.f, relG = 0.f;
        float env = 1e-6f, cur = 1.0f;
        std::vector<float> dl;
        int   dlpos = 0, idx = 0;
        std::deque<std::pair<int, float>> dq;

        void init(int rate) {
            look = std::max(1, rate * 5 / 1000);
            atk = std::exp(-1.0f / (0.002f * rate));
            rel = std::exp(-1.0f / (0.150f * rate));
            relG = std::exp(-1.0f / (0.080f * rate));
            dl.assign(look, 0.0f);
            dlpos = 0;
            idx = 0;
            env = 1e-6f;
            cur = 1.0f;
            dq.clear();
        }

        void setTarget(float t) { target = t; }

        float processSample(float x) {
            const float a = std::fabs(x);
            const float c = (a > env) ? atk : rel;
            env = c * env + (1.0f - c) * a;

            const float boost = std::clamp(target / std::max(env, 1e-5f), minGain, maxGain);
            const float t = std::clamp((env - noiseFloor) / (noiseFloor * 3.0f), 0.0f, 1.0f);
            const float sig = t * t * (3.0f - 2.0f * t);
            const float g = 1.0f + (boost - 1.0f) * sig;

            while (!dq.empty() && dq.back().second >= g) dq.pop_back();
            dq.emplace_back(idx, g);
            while (dq.front().first <= idx - look) dq.pop_front();
            const float gmin = dq.front().second;

            if (gmin < cur) cur = gmin;
            else cur = relG * cur + (1.0f - relG) * gmin;

            const float delayed = dl[dlpos];
            dl[dlpos] = x;
            dlpos = (dlpos + 1) % look;
            idx++;

            float y = delayed * cur;
            if (y > 0.95f)  y = 0.95f + 0.05f * std::tanh((y - 0.95f) / 0.05f);
            if (y < -0.95f) y = -0.95f + 0.05f * std::tanh((y + 0.95f) / 0.05f);
            return y;
        }

        void processFrame(float* f, int n) {
            for (int i = 0; i < n; ++i) f[i] = processSample(f[i]);
        }
    };

} // namespace voice