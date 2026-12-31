#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mmdevapi.lib")

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <vector>

#include "VoicePipeline.hpp"

static bool WriteWavPcm16Mono(const char* path, const std::vector<float>& samples, uint32_t rate) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;

    std::vector<int16_t> pcm(samples.size());
    for (size_t i = 0; i < samples.size(); ++i) {
        float v = std::clamp(samples[i], -1.0f, 1.0f);
        pcm[i] = static_cast<int16_t>(v * 32767.0f);
    }

    const uint32_t data_bytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
    const uint16_t channels = 1;
    const uint16_t bits = 16;
    const uint16_t block_align = channels * bits / 8;
    const uint32_t byte_rate = rate * block_align;
    const uint32_t riff_size = 36 + data_bytes;
    const uint32_t fmt_size = 16;
    const uint16_t pcm_fmt = 1;

    f.write("RIFF", 4); f.write(reinterpret_cast<const char*>(&riff_size), 4);
    f.write("WAVE", 4); f.write("fmt ", 4);
    f.write(reinterpret_cast<const char*>(&fmt_size), 4);
    f.write(reinterpret_cast<const char*>(&pcm_fmt), 2);
    f.write(reinterpret_cast<const char*>(&channels), 2);
    f.write(reinterpret_cast<const char*>(&rate), 4);
    f.write(reinterpret_cast<const char*>(&byte_rate), 4);
    f.write(reinterpret_cast<const char*>(&block_align), 2);
    f.write(reinterpret_cast<const char*>(&bits), 2);
    f.write("data", 4); f.write(reinterpret_cast<const char*>(&data_bytes), 4);
    f.write(reinterpret_cast<const char*>(pcm.data()), data_bytes);
    return true;
}

static void ToMonoFloat(const BYTE* src, const WAVEFORMATEX* fmt, UINT32 frames, std::vector<float>& out) {
    WORD tag = fmt->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        auto* e = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        tag = (e->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    }

    const int ch = fmt->nChannels;
    const size_t base = out.size();
    out.resize(base + frames);

    if (tag == WAVE_FORMAT_IEEE_FLOAT) {
        const float* s = reinterpret_cast<const float*>(src);
        for (UINT32 i = 0; i < frames; ++i) {
            out[base + i] = s[static_cast<size_t>(i) * ch];
        }
    }
    else {
        const int16_t* s = reinterpret_cast<const int16_t*>(src);
        constexpr float inv = 1.0f / 32768.0f;
        for (UINT32 i = 0; i < frames; ++i) {
            out[base + i] = s[static_cast<size_t>(i) * ch] * inv;
        }
    }
}

int main() {
    constexpr int kRate = voice::VoicePipeline::kSampleRate; // 48000
    constexpr int kFrame = voice::VoicePipeline::kFrame20ms;  // 960

    // 1. X25519 key exchange
    voice::ECDHManager alice, bob;
    auto key_a = alice.ComputeSharedAESKey(bob.public_key_hex);
    auto key_b = bob.ComputeSharedAESKey(alice.public_key_hex);
    if (key_a.empty() || key_a != key_b) {
        std::cerr << "[ERR] ECDH key mismatch\n";
        return 1;
    }

    // 2. Init pipeline
    voice::VoicePipeline pipeline(key_a, "df.dll", "DeepFilterNet3_onnx.tar.gz");
    std::cout << "[INFO] DeepFilterNet: " << (pipeline.HasDeepFilter() ? "loaded" : "not found (bypass)") << "\n";

    // 3. Init WASAPI default microphone capture (48 kHz)
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        std::cerr << "[ERR] CoInitializeEx failed\n";
        return 1;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* capture = nullptr;
    WAVEFORMATEX* fmt = nullptr;
    HANDLE ev = CreateEvent(nullptr, FALSE, FALSE, nullptr);

    auto cleanup = [&]() {
        if (client) client->Stop();
        if (capture) capture->Release();
        if (client) client->Release();
        if (device) device->Release();
        if (enumerator) enumerator->Release();
        if (fmt) CoTaskMemFree(fmt);
        if (ev) CloseHandle(ev);
        CoUninitialize();
        };

    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device)) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) ||
        FAILED(client->GetMixFormat(&fmt))) {
        std::cerr << "[ERR] Failed to open default microphone\n";
        cleanup();
        return 1;
    }

    fmt->nSamplesPerSec = kRate;
    fmt->nBlockAlign = (fmt->nChannels * fmt->wBitsPerSample) / 8;
    fmt->nAvgBytesPerSec = kRate * fmt->nBlockAlign;

    const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

    if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 200 * 10000, 0, fmt, nullptr)) ||
        FAILED(client->SetEventHandle(ev)) ||
        FAILED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&capture))) ||
        FAILED(client->Start())) {
        std::cerr << "[ERR] Failed to start WASAPI capture\n";
        cleanup();
        return 1;
    }

    std::cout << "[INFO] Recording 5 seconds from default microphone... Speak now!\n";

    std::vector<float> accum;
    std::vector<float> raw_out;
    std::vector<float> processed_out;
    raw_out.reserve(kRate * 5);
    processed_out.reserve(kRate * 5);

    size_t total_frames = 0;
    size_t sent_frames = 0;
    size_t dtx_skipped = 0;
    size_t total_wire_bytes = 0;
    double total_ms = 0.0;

    const auto t_start = std::chrono::steady_clock::now();
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count() < 5.0) {
        if (WaitForSingleObject(ev, 50) == WAIT_TIMEOUT) continue;

        UINT32 packet_size = 0;
        while (SUCCEEDED(capture->GetNextPacketSize(&packet_size)) && packet_size > 0) {
            BYTE* data = nullptr;
            DWORD buf_flags = 0;
            UINT32 frames = 0;
            if (FAILED(capture->GetBuffer(&data, &frames, &buf_flags, nullptr, nullptr))) break;

            if (!(buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                ToMonoFloat(data, fmt, frames, accum);
            }
            else {
                accum.insert(accum.end(), frames, 0.0f);
            }
            capture->ReleaseBuffer(frames);
        }

        size_t pos = 0;
        while (accum.size() - pos >= kFrame) {
            const float* frame = accum.data() + pos;
            pos += kFrame;

            raw_out.insert(raw_out.end(), frame, frame + kFrame);

            const auto p0 = std::chrono::steady_clock::now();
            bool skipped = false;
            auto pkt = pipeline.ProcessAndEncode(frame, skipped);
            if (skipped) {
                ++dtx_skipped;
                processed_out.insert(processed_out.end(), kFrame, 0.0f);
            }
            else if (!pkt.empty()) {
                ++sent_frames;
                total_wire_bytes += pkt.size();
                auto pcm = pipeline.DecryptAndDecode(pkt.data(), pkt.size());
                processed_out.insert(processed_out.end(), pcm.begin(), pcm.end());
            }
            const auto p1 = std::chrono::steady_clock::now();
            total_ms += std::chrono::duration<double, std::milli>(p1 - p0).count();
            ++total_frames;
        }
        if (pos > 0) accum.erase(accum.begin(), accum.begin() + static_cast<ptrdiff_t>(pos));
    }

    cleanup();

    WriteWavPcm16Mono("raw_mic.wav", raw_out, kRate);
    WriteWavPcm16Mono("processed_mic.wav", processed_out, kRate);

    const double avg_ms = total_frames > 0 ? total_ms / total_frames : 0.0;
    const double avg_kbps = (total_wire_bytes * 8.0) / 5.0 / 1000.0;

    std::cout << "\n--- Mic Test Result (5.00 s @ 48 kHz) ---\n"
        << "Frames total : " << total_frames << "\n"
        << "Sent frames  : " << sent_frames << "\n"
        << "DTX skipped  : " << dtx_skipped << "\n"
        << "Wire bytes   : " << total_wire_bytes << " (" << std::fixed << std::setprecision(2) << avg_kbps << " kbps)\n"
        << "Avg latency  : " << avg_ms << " ms / 20ms frame\n"
        << "Saved files  : raw_mic.wav, processed_mic.wav\n";

    return 0;
}