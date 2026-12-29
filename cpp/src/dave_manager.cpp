#include "discord_ext_voice/dave_manager.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace discord_ext_voice {
namespace {

void mls_failure_callback(const char* /*source*/,
                          const char* /*reason*/,
                          void* /*user_data*/) {}

struct DaveFreeDeleter {
    void operator()(void* ptr) const noexcept {
        daveFree(ptr);
    }
};

struct KeyRatchetDeleter {
    void operator()(DAVEKeyRatchetHandle handle) const noexcept {
        if (handle != nullptr) {
            daveKeyRatchetDestroy(handle);
        }
    }
};

struct CommitResultDeleter {
    void operator()(DAVECommitResultHandle handle) const noexcept {
        if (handle != nullptr) {
            daveCommitResultDestroy(handle);
        }
    }
};

struct WelcomeResultDeleter {
    void operator()(DAVEWelcomeResultHandle handle) const noexcept {
        if (handle != nullptr) {
            daveWelcomeResultDestroy(handle);
        }
    }
};

using KeyRatchetPtr =
    std::unique_ptr<DAVEKeyRatchetHandle_s, KeyRatchetDeleter>;
using CommitResultPtr =
    std::unique_ptr<DAVECommitResultHandle_s, CommitResultDeleter>;
using WelcomeResultPtr =
    std::unique_ptr<DAVEWelcomeResultHandle_s, WelcomeResultDeleter>;

std::vector<uint8_t> take_byte_buffer(uint8_t* data, size_t length) {
    std::unique_ptr<uint8_t, DaveFreeDeleter> owner(data);
    if (data == nullptr || length == 0) {
        return {};
    }
    return std::vector<uint8_t>(data, data + length);
}

std::vector<uint64_t> take_id_buffer(uint64_t* ids, size_t count) {
    std::unique_ptr<uint64_t, DaveFreeDeleter> owner(ids);
    if (ids == nullptr || count == 0) {
        return {};
    }
    return std::vector<uint64_t>(ids, ids + count);
}

}  // namespace

DaveManager::DaveManager()
    : session_(daveSessionCreate(nullptr, nullptr, &mls_failure_callback, nullptr)),
      encryptor_(daveEncryptorCreate()) {
    if (!session_) {
        throw std::runtime_error("Failed to create DAVE session");
    }
    if (!encryptor_) {
        throw std::runtime_error("Failed to create DAVE encryptor");
    }
    passthrough_ = true;
    daveEncryptorSetPassthroughMode(encryptor_.get(), passthrough_);
}

DaveManager::~DaveManager() {
    std::lock_guard<std::mutex> lock(mutex_);
    decryptors_.clear();
    encryptor_.reset();
    session_.reset();
}

uint16_t DaveManager::max_supported_protocol_version() {
    return daveMaxSupportedProtocolVersion();
}

void DaveManager::init_session(uint16_t protocol_version,
                               uint64_t group_id,
                               uint64_t self_user_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return;
    }
    const std::string self_id = std::to_string(self_user_id);
    daveSessionInit(session_.get(), protocol_version, group_id, self_id.c_str());
}

void DaveManager::reset_session() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_) {
        daveSessionReset(session_.get());
    }
    decryptors_.clear();
}

uint16_t DaveManager::get_protocol_version() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return 0;
    }
    return daveSessionGetProtocolVersion(session_.get());
}

void DaveManager::set_external_sender(const std::vector<uint8_t>& data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return;
    }
    daveSessionSetExternalSender(session_.get(), data.data(), data.size());
}

void DaveManager::add_recognized_user(uint64_t user_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return;
    }
    const std::string id = std::to_string(user_id);
    daveSessionAddRecognizedUser(session_.get(), id.c_str());
}

void DaveManager::remove_recognized_user(uint64_t user_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return;
    }
    const std::string id = std::to_string(user_id);
    daveSessionRemoveRecognizedUser(session_.get(), id.c_str());
}

std::vector<uint8_t> DaveManager::get_marshalled_key_package() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return {};
    }
    uint8_t* data = nullptr;
    size_t length = 0;
    daveSessionGetMarshalledKeyPackage(session_.get(), &data, &length);
    return take_byte_buffer(data, length);
}

std::vector<uint8_t> DaveManager::process_proposals(
    const std::vector<uint8_t>& proposals) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return {};
    }
    uint8_t* data = nullptr;
    size_t length = 0;
    daveSessionProcessProposals(session_.get(),
                                proposals.data(),
                                proposals.size(),
                                &data,
                                &length);
    return take_byte_buffer(data, length);
}

DaveManager::CommitOutcome DaveManager::process_commit(
    const std::vector<uint8_t>& commit) {
    std::lock_guard<std::mutex> lock(mutex_);
    CommitOutcome outcome;
    if (!session_) {
        outcome.failed = true;
        return outcome;
    }

    CommitResultPtr result(
        daveSessionProcessCommit(session_.get(), commit.data(), commit.size()));
    if (!result) {
        outcome.failed = true;
        return outcome;
    }

    outcome.failed = daveCommitResultIsFailed(result.get());
    outcome.ignored = daveCommitResultIsIgnored(result.get());

    uint64_t* ids = nullptr;
    size_t count = 0;
    daveCommitResultGetRosterMemberIds(result.get(), &ids, &count);
    outcome.roster_ids = take_id_buffer(ids, count);
    return outcome;
}

std::vector<uint64_t> DaveManager::process_welcome(
    const std::vector<uint8_t>& welcome) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return {};
    }

    WelcomeResultPtr result(
        daveSessionProcessWelcome(session_.get(), welcome.data(), welcome.size()));
    if (!result) {
        return {};
    }

    uint64_t* ids = nullptr;
    size_t count = 0;
    daveWelcomeResultGetRosterMemberIds(result.get(), &ids, &count);
    return take_id_buffer(ids, count);
}

void DaveManager::setup_encryptor(uint64_t self_user_id, uint32_t ssrc) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_ || !encryptor_) {
        return;
    }

    const std::string self_id = std::to_string(self_user_id);
    KeyRatchetPtr ratchet(
        daveSessionGetKeyRatchet(session_.get(), self_id.c_str()));
    if (ratchet) {
        daveEncryptorSetKeyRatchet(encryptor_.get(), ratchet.get());
        daveKeyRatchetDestroy(ratchet.release());
    }
    daveEncryptorAssignSsrcToCodec(encryptor_.get(), ssrc, DAVE_CODEC_OPUS);
}

void DaveManager::setup_decryptor(uint64_t user_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return;
    }

    const std::string id = std::to_string(user_id);
    auto it = decryptors_.find(user_id);
    if (it == decryptors_.end()) {
        DecryptorPtr decryptor(daveDecryptorCreate());
        if (!decryptor) {
            return;
        }
        daveDecryptorTransitionToPassthroughMode(decryptor.get(), passthrough_);
        it = decryptors_.emplace(user_id, std::move(decryptor)).first;
    }

    KeyRatchetPtr ratchet(
        daveSessionGetKeyRatchet(session_.get(), id.c_str()));
    if (ratchet) {
        daveDecryptorTransitionToKeyRatchet(it->second.get(), ratchet.get());
        daveKeyRatchetDestroy(ratchet.release());
        daveDecryptorTransitionToPassthroughMode(it->second.get(), passthrough_);
    }
}

void DaveManager::remove_decryptor(uint64_t user_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = decryptors_.find(user_id);
    if (it != decryptors_.end()) {
        decryptors_.erase(it);
    }
}

void DaveManager::set_passthrough_mode(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    passthrough_ = enabled;
    if (encryptor_) {
        daveEncryptorSetPassthroughMode(encryptor_.get(), enabled);
    }
    for (auto& entry : decryptors_) {
        if (entry.second) {
            daveDecryptorTransitionToPassthroughMode(entry.second.get(), enabled);
        }
    }
}

bool DaveManager::is_passthrough_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return passthrough_;
}

std::vector<uint8_t> DaveManager::encrypt_audio(uint32_t ssrc,
                                                const uint8_t* opus_data,
                                                size_t len) {
    if (len > 0 && opus_data == nullptr) {
        return {};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!encryptor_ || len == 0) {
        return {};
    }

    const size_t max_size = daveEncryptorGetMaxCiphertextByteSize(
        encryptor_.get(), DAVE_MEDIA_TYPE_AUDIO, len);
    if (max_size == 0) {
        return {};
    }
    std::vector<uint8_t> output(max_size);
    size_t bytes_written = 0;

    const DAVEEncryptorResultCode result = daveEncryptorEncrypt(
        encryptor_.get(),
        DAVE_MEDIA_TYPE_AUDIO,
        ssrc,
        opus_data,
        len,
        output.data(),
        output.size(),
        &bytes_written);

    if (result != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS ||
        bytes_written > output.size()) {
        return {};
    }
    output.resize(bytes_written);
    return output;
}

std::optional<std::vector<uint8_t>> DaveManager::decrypt_audio(
    uint64_t user_id,
    const uint8_t* encrypted_data,
    size_t len) {
    if (len > 0 && encrypted_data == nullptr) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (len == 0) {
        return std::vector<uint8_t>{};
    }
    auto it = decryptors_.find(user_id);
    if (it == decryptors_.end() || !it->second) {
        if (passthrough_) {
            return std::vector<uint8_t>(encrypted_data, encrypted_data + len);
        }
        return std::nullopt;
    }

    DAVEDecryptorHandle decryptor = it->second.get();
    const size_t max_size = daveDecryptorGetMaxPlaintextByteSize(
        decryptor, DAVE_MEDIA_TYPE_AUDIO, len);
    if (max_size == 0) {
        return std::nullopt;
    }
    std::vector<uint8_t> output(max_size);
    size_t bytes_written = 0;

    const DAVEDecryptorResultCode result = daveDecryptorDecrypt(
        decryptor,
        DAVE_MEDIA_TYPE_AUDIO,
        encrypted_data,
        len,
        output.data(),
        output.size(),
        &bytes_written);

    if (result != DAVE_DECRYPTOR_RESULT_CODE_SUCCESS ||
        bytes_written > output.size()) {
        return std::nullopt;
    }
    output.resize(bytes_written);
    return output;
}

}  // namespace discord_ext_voice
