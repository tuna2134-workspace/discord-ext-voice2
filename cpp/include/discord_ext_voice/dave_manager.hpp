#pragma once

#include <dave/dave.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace discord_ext_voice {

class DaveManager {
public:
    struct CommitOutcome {
        bool failed = false;
        bool ignored = false;
        std::vector<uint64_t> roster_ids;
    };

    DaveManager();
    ~DaveManager();

    DaveManager(const DaveManager&) = delete;
    DaveManager& operator=(const DaveManager&) = delete;
    DaveManager(DaveManager&&) = delete;
    DaveManager& operator=(DaveManager&&) = delete;

    static uint16_t max_supported_protocol_version();

    void init_session(uint16_t protocol_version, uint64_t group_id, uint64_t self_user_id);
    void reset_session();
    uint16_t get_protocol_version() const;

    void set_external_sender(const std::vector<uint8_t>& data);

    void add_recognized_user(uint64_t user_id);
    void remove_recognized_user(uint64_t user_id);

    std::vector<uint8_t> get_marshalled_key_package();
    std::vector<uint8_t> process_proposals(const std::vector<uint8_t>& proposals);
    CommitOutcome process_commit(const std::vector<uint8_t>& commit);
    std::vector<uint64_t> process_welcome(const std::vector<uint8_t>& welcome);

    void setup_encryptor(uint64_t self_user_id, uint32_t ssrc);
    void setup_decryptor(uint64_t user_id);
    void remove_decryptor(uint64_t user_id);

    void set_passthrough_mode(bool enabled);
    bool is_passthrough_mode() const;

    std::vector<uint8_t> encrypt_audio(uint32_t ssrc,
                                       const uint8_t* opus_data,
                                       size_t len);
    std::optional<std::vector<uint8_t>> decrypt_audio(uint64_t user_id,
                                                      const uint8_t* encrypted_data,
                                                      size_t len);

private:
    struct SessionDeleter {
        void operator()(DAVESessionHandle handle) const noexcept {
            if (handle != nullptr) {
                daveSessionDestroy(handle);
            }
        }
    };

    struct EncryptorDeleter {
        void operator()(DAVEEncryptorHandle handle) const noexcept {
            if (handle != nullptr) {
                daveEncryptorDestroy(handle);
            }
        }
    };

    struct DecryptorDeleter {
        void operator()(DAVEDecryptorHandle handle) const noexcept {
            if (handle != nullptr) {
                daveDecryptorDestroy(handle);
            }
        }
    };

    using SessionPtr = std::unique_ptr<DAVESessionHandle_s, SessionDeleter>;
    using EncryptorPtr = std::unique_ptr<DAVEEncryptorHandle_s, EncryptorDeleter>;
    using DecryptorPtr = std::unique_ptr<DAVEDecryptorHandle_s, DecryptorDeleter>;

    mutable std::mutex mutex_;
    SessionPtr session_;
    EncryptorPtr encryptor_;
    std::unordered_map<uint64_t, DecryptorPtr> decryptors_;
    bool passthrough_ = true;
};

}  // namespace discord_ext_voice
