#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <openssl/evp.h>

namespace voice {

    class ECDHManager {
        EVP_PKEY* pkey_ = nullptr;
    public:
        std::string public_key_hex;

        ECDHManager();
        ~ECDHManager();

        ECDHManager(const ECDHManager&) = delete;
        ECDHManager& operator=(const ECDHManager&) = delete;

        std::vector<uint8_t> ComputeSharedAESKey(const std::string& peer_hex) const;
    };

    // Format: [12-byte IV][ciphertext][16-byte GCM tag]. Returns total bytes written or 0 on error.
    int EncryptAes256Gcm(const uint8_t* data, size_t data_len,
        const std::vector<uint8_t>& key, uint8_t* out_buffer);

    int DecryptAes256Gcm(const uint8_t* packet_ptr, size_t packet_len,
        const std::vector<uint8_t>& key, uint8_t* out_buffer);

} // namespace voice