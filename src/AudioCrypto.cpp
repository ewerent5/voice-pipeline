#include "AudioCrypto.hpp"

#include <cstdio>
#include <cstdlib>
#include <openssl/rand.h>
#include <openssl/sha.h>

namespace voice {
    namespace {

        struct EvpCtx {
            EVP_CIPHER_CTX* p = EVP_CIPHER_CTX_new();
            ~EvpCtx() { if (p) EVP_CIPHER_CTX_free(p); }
        };

    } // namespace

    ECDHManager::ECDHManager() {
        EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
        EVP_PKEY_keygen_init(pctx);
        EVP_PKEY_keygen(pctx, &pkey_);
        EVP_PKEY_CTX_free(pctx);

        size_t pub_len = 0;
        EVP_PKEY_get_raw_public_key(pkey_, nullptr, &pub_len);
        std::vector<uint8_t> pub_bytes(pub_len);
        EVP_PKEY_get_raw_public_key(pkey_, pub_bytes.data(), &pub_len);

        public_key_hex.clear();
        public_key_hex.reserve(pub_bytes.size() * 2);
        for (uint8_t b : pub_bytes) {
            char buf[3];
            std::snprintf(buf, sizeof(buf), "%02x", b);
            public_key_hex += buf;
        }
    }

    ECDHManager::~ECDHManager() {
        if (pkey_) EVP_PKEY_free(pkey_);
    }

    std::vector<uint8_t> ECDHManager::ComputeSharedAESKey(const std::string& peer_hex) const {
        std::vector<uint8_t> peer_bytes;
        peer_bytes.reserve(peer_hex.length() / 2);
        for (size_t i = 0; i + 1 < peer_hex.length(); i += 2) {
            peer_bytes.push_back(static_cast<uint8_t>(std::strtol(peer_hex.substr(i, 2).c_str(), nullptr, 16)));
        }

        EVP_PKEY* peer_key = EVP_PKEY_new_raw_public_key(
            EVP_PKEY_X25519, nullptr, peer_bytes.data(), peer_bytes.size());
        if (!peer_key) return {};

        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(pkey_, nullptr);
        EVP_PKEY_derive_init(ctx);
        EVP_PKEY_derive_set_peer(ctx, peer_key);

        size_t shared_len = 0;
        EVP_PKEY_derive(ctx, nullptr, &shared_len);
        std::vector<uint8_t> shared_secret(shared_len);
        EVP_PKEY_derive(ctx, shared_secret.data(), &shared_len);

        EVP_PKEY_CTX_free(ctx);
        EVP_PKEY_free(peer_key);

        std::vector<uint8_t> aes_key(32);
        SHA256(shared_secret.data(), shared_secret.size(), aes_key.data());
        return aes_key;
    }

    int EncryptAes256Gcm(const uint8_t* data, size_t data_len,
        const std::vector<uint8_t>& key, uint8_t* out_buffer) {
        if (!data || !out_buffer || key.size() < 32) return 0;

        uint8_t* iv = out_buffer;
        uint8_t* ciphertext = out_buffer + 12;
        RAND_bytes(iv, 12);

        thread_local EvpCtx enc;
        EVP_CIPHER_CTX* ctx = enc.p;
        EVP_CIPHER_CTX_reset(ctx);
        EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr);
        EVP_EncryptInit_ex(ctx, nullptr, nullptr, key.data(), iv);

        int len = 0;
        EVP_EncryptUpdate(ctx, ciphertext, &len, data, static_cast<int>(data_len));
        const int ciphertext_len = len;
        EVP_EncryptFinal_ex(ctx, ciphertext + len, &len);

        uint8_t* tag = ciphertext + ciphertext_len;
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag);
        return 12 + ciphertext_len + 16;
    }

    int DecryptAes256Gcm(const uint8_t* packet_ptr, size_t packet_len,
        const std::vector<uint8_t>& key, uint8_t* out_buffer) {
        if (!packet_ptr || !out_buffer || packet_len <= 28 || key.size() < 32) return 0;

        const uint8_t* iv = packet_ptr;
        const uint8_t* ciphertext = packet_ptr + 12;
        const size_t cipher_len = packet_len - 12 - 16;
        const uint8_t* tag = packet_ptr + packet_len - 16;

        thread_local EvpCtx dec;
        EVP_CIPHER_CTX* ctx = dec.p;
        EVP_CIPHER_CTX_reset(ctx);
        EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr);
        EVP_DecryptInit_ex(ctx, nullptr, nullptr, key.data(), iv);

        int len = 0;
        EVP_DecryptUpdate(ctx, out_buffer, &len, ciphertext, static_cast<int>(cipher_len));
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, const_cast<uint8_t*>(tag));
        const int ret = EVP_DecryptFinal_ex(ctx, out_buffer + len, &len);
        return (ret > 0) ? static_cast<int>(cipher_len) : 0;
    }

} // namespace voice