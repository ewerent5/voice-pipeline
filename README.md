# voice-pipeline

> **Note:** This repository contains a **stripped-down prototype** extracted from my private production messenger. The full commercial codebase is closed-source and cannot be published. The production version performs roughly **80% better** due to deeper tuning, adaptive buffering, and additional processing stages. This repo intentionally provides only the raw core pipeline as a starting point for further work.

Self-contained C++20 real-time voice processing pipeline combining **DSP**, **DeepFilterNet3** neural noise suppression, **Opus** encoding/decoding, and **X25519 + AES-256-GCM** encryption.

Extracted as a standalone library without network or GUI coupling.

## Pipeline Stages

```text
Microphone (WASAPI, 48 kHz mono)
  -> DenoiseGate (RMS VAD)
  -> DeepFilterNet3 (optional runtime df.dll)
  -> StreamLeveler (look-ahead loudness leveling)
  -> TxController (DTX silence gating)
  -> Opus Encode (VOIP, in-band FEC)
  -> AES-256-GCM Encrypt (X25519 ECDH shared key)
  -> AES-256-GCM Decrypt
  -> Opus Decode
  -> PlaybackLimiter
  -> processed_mic.wav
