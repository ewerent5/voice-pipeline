#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "AudioDsp.hpp"
#include "AudioCrypto.hpp"
#include "DeepFilter.hpp"
#include "opus/opus.h"

namespace voice {

    class VoicePipeline {
    public:
        static constexpr int kSampleRate = 48000;
        static constexpr int kFrame10ms = 480;
        static constexpr int kFrame20ms = 960;

        VoicePipeline(const std::vector<uint8_t>& aes_key,
            const std::string& df_dll = "",
            const std::string& df_model = "");
        ~VoicePipeline();

        VoicePipeline(const VoicePipeline&) = delete;
        VoicePipeline& operator=(const VoicePipeline&) = delete;

        // Input: 960 float samples (20 ms @ 48 kHz).
        // Returns encrypted Opus packet, or empty vector if gated by DTX.
        std::vector<uint8_t> ProcessAndEncode(const float* pcm960, bool& out_dtx_skipped);

        // Input: encrypted Opus packet.
        // Returns 960 decoded float samples (20 ms @ 48 kHz).
        std::vector<float> DecryptAndDecode(const uint8_t* packet, size_t len);

        void SetLevelerEnabled(bool on) { use_leveler_ = on; }
        void SetDenoiseGateEnabled(bool on) { use_gate_ = on; }
        bool HasDeepFilter() const { return df_ != nullptr; }

    private:
        std::vector<uint8_t> aes_key_;
        std::unique_ptr<DeepFilter> df_;
        OpusEncoder* encoder_ = nullptr;
        OpusDecoder* decoder_ = nullptr;

        DenoiseGate gate_;
        TxController tx_;
        StreamLeveler leveler_;
        PlaybackLimiter limiter_;

        bool use_leveler_ = true;
        bool use_gate_ = true;
    };

} // namespace voice