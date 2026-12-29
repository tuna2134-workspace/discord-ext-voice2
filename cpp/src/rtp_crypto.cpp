#include "discord_ext_voice/rtp_crypto.hpp"

#include <sodium.h>

#include <algorithm>
#include <cctype>
#include <mutex>

namespace discord_ext_voice {
namespace {

constexpr size_t kRtpHeaderSize = 12;
constexpr size_t kTagSize = 16;
constexpr size_t kNonceSuffixSize = 4;

void write_be16(uint8_t* out, uint16_t value) {
    out[0] = static_cast<uint8_t>((value >> 8) & 0xFF);
    out[1] = static_cast<uint8_t>(value & 0xFF);
}

void write_be32(uint8_t* out, uint32_t value) {
    out[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
    out[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
    out[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
    out[3] = static_cast<uint8_t>(value & 0xFF);
}

uint16_t read_be16(const uint8_t* in) {
    return static_cast<uint16_t>((static_cast<uint16_t>(in[0]) << 8) |
                                 static_cast<uint16_t>(in[1]));
}

uint32_t read_be32(const uint8_t* in) {
    return (static_cast<uint32_t>(in[0]) << 24) |
           (static_cast<uint32_t>(in[1]) << 16) |
           (static_cast<uint32_t>(in[2]) << 8) |
           static_cast<uint32_t>(in[3]);
}

}  // namespace

bool ensure_sodium_init() {
    static const bool initialized = (sodium_init() >= 0);
    return initialized;
}

std::optional<EncryptionMode> encryption_mode_from_string(const std::string& mode) {
    std::string normalized;
    normalized.reserve(mode.size());
    for (const unsigned char c : mode) {
        if (c == '-') {
            normalized.push_back('_');
        } else {
            normalized.push_back(static_cast<char>(std::tolower(c)));
        }
    }

    if (normalized == "aead_xchacha20_poly1305_rtpsize" ||
        normalized == "xchacha20_poly1305_rtpsize") {
        return EncryptionMode::AEAD_XCHACHA20_POLY1305_RTPSIZE;
    }
    if (normalized == "aead_aes256_gcm_rtpsize" ||
        normalized == "aes256_gcm_rtpsize") {
        return EncryptionMode::AEAD_AES256_GCM_RTPSIZE;
    }
    return std::nullopt;
}

std::string encryption_mode_to_string(EncryptionMode mode) {
    switch (mode) {
        case EncryptionMode::AEAD_AES256_GCM_RTPSIZE:
            return "aead_aes256_gcm_rtpsize";
        case EncryptionMode::AEAD_XCHACHA20_POLY1305_RTPSIZE:
        default:
            return "aead_xchacha20_poly1305_rtpsize";
    }
}

void RtpCrypto::set_secret_key(const std::array<uint8_t, 32>& key, EncryptionMode mode) {
    if (!ensure_sodium_init()) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(mutex_);
    key_ = key;
    mode_ = mode;
    ready_ = true;
}

bool RtpCrypto::is_ready() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return ready_;
}

std::vector<uint8_t> RtpCrypto::encrypt_packet(uint16_t sequence,
                                               uint32_t timestamp,
                                               uint32_t ssrc,
                                               const uint8_t* payload,
                                               size_t payload_len) {
    if (payload_len > 0 && payload == nullptr) {
        return {};
    }

    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!ready_) {
        return {};
    }

    const uint8_t dummy = 0;
    const uint8_t* message = (payload != nullptr) ? payload : &dummy;

    const size_t output_size =
        kRtpHeaderSize + payload_len + kTagSize + kNonceSuffixSize;
    std::vector<uint8_t> output(output_size, 0);

    output[0] = 0x80;
    output[1] = 0x78;
    write_be16(output.data() + 2, sequence);
    write_be32(output.data() + 4, timestamp);
    write_be32(output.data() + 8, ssrc);

    const uint32_t counter = nonce_counter_.fetch_add(1, std::memory_order_relaxed);

    uint8_t nonce[24] = {};
    write_be32(nonce, counter);

    unsigned char* ciphertext = output.data() + kRtpHeaderSize;
    unsigned long long ciphertext_len = 0;
    int result = -1;

    if (mode_ == EncryptionMode::AEAD_XCHACHA20_POLY1305_RTPSIZE) {
        result = crypto_aead_xchacha20poly1305_ietf_encrypt(
            ciphertext,
            &ciphertext_len,
            message,
            static_cast<unsigned long long>(payload_len),
            output.data(),
            static_cast<unsigned long long>(kRtpHeaderSize),
            nullptr,
            nonce,
            key_.data());
    } else {
        if (crypto_aead_aes256gcm_is_available() == 0) {
            return {};
        }
        result = crypto_aead_aes256gcm_encrypt(
            ciphertext,
            &ciphertext_len,
            message,
            static_cast<unsigned long long>(payload_len),
            output.data(),
            static_cast<unsigned long long>(kRtpHeaderSize),
            nullptr,
            nonce,
            key_.data());
    }

    if (result != 0 || ciphertext_len != payload_len + kTagSize) {
        return {};
    }

    write_be32(output.data() + kRtpHeaderSize + ciphertext_len, counter);
    return output;
}

std::optional<RtpPacket> RtpCrypto::decrypt_packet(const uint8_t* data, size_t len) const {
    if (data == nullptr ||
        len < kRtpHeaderSize + kTagSize + kNonceSuffixSize) {
        return std::nullopt;
    }

    // Ignore RTCP packets.
    if (is_rtcp(data, len)) {
        return std::nullopt;
    }

    const uint8_t version = static_cast<uint8_t>((data[0] >> 6) & 0x03);
    if (version != 2) {
        return std::nullopt;
    }

    const bool has_extension = (data[0] & 0x10) != 0;
    const bool has_padding = (data[0] & 0x20) != 0;
    const size_t csrc_count = static_cast<size_t>(data[0] & 0x0F);
    const uint8_t payload_type = static_cast<uint8_t>(data[1] & 0x7F);

    const size_t csrc_end = kRtpHeaderSize + csrc_count * 4;
    const size_t aad_len = csrc_end + (has_extension ? 4 : 0);

    if (aad_len + kTagSize + kNonceSuffixSize > len) {
        return std::nullopt;
    }

    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!ready_) {
        return std::nullopt;
    }
    if (mode_ == EncryptionMode::AEAD_AES256_GCM_RTPSIZE &&
        crypto_aead_aes256gcm_is_available() == 0) {
        return std::nullopt;
    }

    const uint8_t* nonce_suffix = data + len - kNonceSuffixSize;
    uint8_t nonce[24] = {};
    nonce[0] = nonce_suffix[0];
    nonce[1] = nonce_suffix[1];
    nonce[2] = nonce_suffix[2];
    nonce[3] = nonce_suffix[3];

    const uint8_t* ciphertext = data + aad_len;
    const size_t ciphertext_len = len - kNonceSuffixSize - aad_len;
    if (ciphertext_len < kTagSize) {
        return std::nullopt;
    }

    const size_t plaintext_capacity = ciphertext_len - kTagSize;
    std::vector<uint8_t> plaintext(plaintext_capacity == 0 ? 1 : plaintext_capacity);
    unsigned long long plaintext_len = 0;
    int result = -1;

    if (mode_ == EncryptionMode::AEAD_XCHACHA20_POLY1305_RTPSIZE) {
        result = crypto_aead_xchacha20poly1305_ietf_decrypt(
            plaintext.data(),
            &plaintext_len,
            nullptr,
            ciphertext,
            static_cast<unsigned long long>(ciphertext_len),
            data,
            static_cast<unsigned long long>(aad_len),
            nonce,
            key_.data());
    } else {
        result = crypto_aead_aes256gcm_decrypt(
            plaintext.data(),
            &plaintext_len,
            nullptr,
            ciphertext,
            static_cast<unsigned long long>(ciphertext_len),
            data,
            static_cast<unsigned long long>(aad_len),
            nonce,
            key_.data());
    }

    if (result != 0 || plaintext_len > plaintext_capacity) {
        return std::nullopt;
    }
    plaintext.resize(static_cast<size_t>(plaintext_len));

    size_t payload_len = plaintext.size();

    if (has_padding) {
        if (payload_len == 0) {
            return std::nullopt;
        }
        const uint8_t padding_len = plaintext[payload_len - 1];
        if (padding_len == 0 || static_cast<size_t>(padding_len) > payload_len) {
            return std::nullopt;
        }
        payload_len -= static_cast<size_t>(padding_len);
    }

    size_t extension_skip = 0;
    if (has_extension) {
        const uint16_t ext_words = read_be16(data + csrc_end + 2);
        extension_skip = static_cast<size_t>(ext_words) * 4;
    }

    if (extension_skip > payload_len) {
        return std::nullopt;
    }

    RtpPacket packet;
    packet.sequence = read_be16(data + 2);
    packet.timestamp = read_be32(data + 4);
    packet.ssrc = read_be32(data + 8);
    packet.payload_type = payload_type;
    packet.payload.assign(plaintext.begin() + static_cast<std::ptrdiff_t>(extension_skip),
                          plaintext.begin() + static_cast<std::ptrdiff_t>(payload_len));
    return packet;
}

}  // namespace discord_ext_voice
