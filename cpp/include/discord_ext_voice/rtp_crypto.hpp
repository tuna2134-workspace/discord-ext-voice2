#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

namespace discord_ext_voice {

bool ensure_sodium_init();

enum class EncryptionMode {
    AEAD_XCHACHA20_POLY1305_RTPSIZE,
    AEAD_AES256_GCM_RTPSIZE,
};

std::optional<EncryptionMode> encryption_mode_from_string(const std::string& mode);
std::string encryption_mode_to_string(EncryptionMode mode);

struct RtpPacket {
    uint16_t sequence;
    uint32_t timestamp;
    uint32_t ssrc;
    uint8_t payload_type;
    std::vector<uint8_t> payload;
};

class RtpCrypto {
public:
    void set_secret_key(const std::array<uint8_t, 32>& key, EncryptionMode mode);
    bool is_ready() const;

    std::vector<uint8_t> encrypt_packet(uint16_t sequence,
                                        uint32_t timestamp,
                                        uint32_t ssrc,
                                        const uint8_t* payload,
                                        size_t payload_len);

    std::optional<RtpPacket> decrypt_packet(const uint8_t* data, size_t len) const;

    static bool is_rtcp(const uint8_t* data, size_t len) {
        return len >= 2 && data[1] >= 200 && data[1] <= 204;
    }

private:
    mutable std::shared_mutex mutex_;
    std::array<uint8_t, 32> key_{};
    EncryptionMode mode_ = EncryptionMode::AEAD_XCHACHA20_POLY1305_RTPSIZE;
    bool ready_ = false;
    std::atomic<uint32_t> nonce_counter_{0};
};

}  // namespace discord_ext_voice
