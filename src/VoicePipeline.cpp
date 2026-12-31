#include "VoicePipeline.hpp"

#include <cmath>
#include <cstring>
#include <stdexcept>

namespace voice {

    VoicePipeline::VoicePipeline(const std::vector<uint8_t>& aes_key,
        const std::string& df_dll,
        const std::string& df_model)
        : aes_key_(aes_key)
    {
        leveler_.init(kSampleRate);

        if (!df_dll.empty() && !df_model.empty()) {
            try {
                df_ = std::make_unique<DeepFilter>(df_dll, df_model, 30.0f);
            }
            catch (...) {
                df_.reset();
            }
        }

        int err = OPUS_OK;
        encoder_ = opus_encoder_create(kSampleRate, 1, OPUS_APPLICATION_VOIP, &err);
        if (err != OPUS_OK || !encoder_) {
            throw std::runtime_error("opus_encoder_create failed");
        }
        opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(64000));
        opus_encoder_ctl(encoder_, OPUS_SET_COMPLEXITY(5));
        opus_encoder_ctl(encoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
        opus_encoder_ctl(encoder_, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(encoder_, OPUS_SET_PACKET_LOSS_PERC(15));

        decoder_ = opus_decoder_create(kSampleRate, 1, &err);
        if (err != OPUS_OK || !decoder_) {
            opus_encoder_destroy(encoder_);
            encoder_ = nullptr;
            throw std::runtime_error("opus_decoder_create failed");
        }
    }

    VoicePipeline::~VoicePipeline() {
        if (encoder_) opus_encoder_destroy(encoder_);
        if (decoder_) opus_decoder_destroy(decoder_);
    }

    std::vector<uint8_t> VoicePipeline::ProcessAndEncode(const float* pcm960, bool& out_dtx_skipped) {
        float work[kFrame20ms];
        std::memcpy(work, pcm960, sizeof(work));

        for (int sub = 0; sub < 2; ++sub) {
            float* frame = work + sub * kFrame10ms;

            float sum_sq = 0.0f;
            for (int i = 0; i < kFrame10ms; ++i) sum_sq += frame[i] * frame[i];
            const float rms = std::sqrt(sum_sq / kFrame10ms);

            if (df_) {
                if (!use_gate_ || gate_.shouldDenoise(rms)) {
                    df_->processInPlace(frame);
                }
                else {
                    std::memset(frame, 0, kFrame10ms * sizeof(float));
                }
            }

            if (use_leveler_) {
                leveler_.processFrame(frame, kFrame10ms);
            }

            float proc_sq = 0.0f;
            for (int i = 0; i < kFrame10ms; ++i) proc_sq += frame[i] * frame[i];
            tx_.process(std::sqrt(proc_sq / kFrame10ms));
        }

        if (!tx_.isTransmitting()) {
            out_dtx_skipped = true;
            return {};
        }
        out_dtx_skipped = false;

        int16_t pcm16[kFrame20ms];
        for (int i = 0; i < kFrame20ms; ++i) {
            pcm16[i] = static_cast<int16_t>(fast_tanh(work[i]) * 32767.0f);
        }

        uint8_t opus_buf[1024];
        const int opus_len = opus_encode(encoder_, pcm16, kFrame20ms, opus_buf, sizeof(opus_buf));
        if (opus_len <= 0) return {};

        std::vector<uint8_t> encrypted(static_cast<size_t>(opus_len) + 28);
        const int enc_len = EncryptAes256Gcm(opus_buf, static_cast<size_t>(opus_len), aes_key_, encrypted.data());
        if (enc_len <= 0) return {};
        encrypted.resize(static_cast<size_t>(enc_len));
        return encrypted;
    }

    std::vector<float> VoicePipeline::DecryptAndDecode(const uint8_t* packet, size_t len) {
        if (!packet || len <= 28) return {};

        std::vector<uint8_t> opus_buf(len);
        const int opus_len = DecryptAes256Gcm(packet, len, aes_key_, opus_buf.data());
        if (opus_len <= 0) return {};

        int16_t pcm16[kFrame20ms];
        const int decoded = opus_decode(decoder_, opus_buf.data(), opus_len, pcm16, kFrame20ms, 0);
        if (decoded <= 0) return {};

        std::vector<float> out(static_cast<size_t>(decoded));
        for (int i = 0; i < decoded; ++i) {
            out[i] = static_cast<float>(pcm16[i]) / 32768.0f;
        }
        limiter_.process(out);
        return out;
    }

} // namespace voice