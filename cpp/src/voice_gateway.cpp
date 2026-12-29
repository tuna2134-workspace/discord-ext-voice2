#include "discord_ext_voice/voice_gateway.hpp"

#include <sodium.h>

#include <array>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace discord_ext_voice {
namespace {

struct EndpointParts {
    std::string host;
    std::string port;
    std::string target;
    bool use_ssl = true;
};

EndpointParts parse_endpoint(const std::string& raw_endpoint) {
    std::string remaining = raw_endpoint;
    bool use_ssl = true;
    int default_port = 443;

    if (remaining.starts_with("wss://")) {
        use_ssl = true;
        default_port = 443;
        remaining.erase(0, 6);
    } else if (remaining.starts_with("ws://")) {
        use_ssl = false;
        default_port = 80;
        remaining.erase(0, 5);
    } else if (remaining.starts_with("https://")) {
        use_ssl = true;
        default_port = 443;
        remaining.erase(0, 8);
    } else if (remaining.starts_with("http://")) {
        use_ssl = false;
        default_port = 80;
        remaining.erase(0, 7);
    }

    std::string base_path;
    const auto slash = remaining.find('/');
    if (slash != std::string::npos) {
        base_path = remaining.substr(slash);
        remaining.erase(slash);
        const auto query = base_path.find('?');
        if (query != std::string::npos) {
            base_path.erase(query);
        }
        while (!base_path.empty() && base_path.back() == '/') {
            base_path.pop_back();
        }
    }

    EndpointParts result;
    result.use_ssl = use_ssl;
    result.port = std::to_string(default_port);
    result.target = base_path.empty() ? "/?v=8" : (base_path + "/?v=8");

    if (remaining.empty()) {
        throw std::runtime_error("Invalid voice gateway endpoint: " + raw_endpoint);
    }

    if (remaining.front() == '[') {
        const auto close_bracket = remaining.find(']');
        if (close_bracket == std::string::npos) {
            throw std::runtime_error("Invalid IPv6 voice gateway endpoint: " + raw_endpoint);
        }
        result.host = remaining.substr(1, close_bracket - 1);
        const auto after = close_bracket + 1;
        if (after < remaining.size()) {
            if (remaining[after] != ':') {
                throw std::runtime_error("Invalid IPv6 voice gateway endpoint: " + raw_endpoint);
            }
            result.port = remaining.substr(after + 1);
        }
    } else {
        const auto first_colon = remaining.find(':');
        const auto last_colon = remaining.rfind(':');
        if (first_colon != std::string::npos && first_colon == last_colon) {
            result.host = remaining.substr(0, first_colon);
            result.port = remaining.substr(first_colon + 1);
        } else {
            result.host = remaining;
        }
    }

    if (result.host.empty() || result.port.empty()) {
        throw std::runtime_error("Invalid voice gateway endpoint: " + raw_endpoint);
    }

    return result;
}

uint64_t json_to_uint64(const boost::json::value& value) {
    if (value.is_uint64()) {
        return value.as_uint64();
    }
    if (value.is_int64()) {
        const int64_t signed_value = value.as_int64();
        return signed_value < 0 ? 0 : static_cast<uint64_t>(signed_value);
    }
    if (value.is_string()) {
        try {
            return std::stoull(std::string(value.as_string().c_str(),
                                          value.as_string().size()));
        } catch (...) {
            return 0;
        }
    }
    if (value.is_double()) {
        const double d = value.as_double();
        return d <= 0.0 ? 0 : static_cast<uint64_t>(d);
    }
    return 0;
}

uint64_t field_uint64(const boost::json::object& object,
                      const char* key,
                      uint64_t default_value = 0) {
    const auto* value = object.if_contains(key);
    if (value == nullptr) {
        return default_value;
    }
    return json_to_uint64(*value);
}

std::string json_to_string(const boost::json::value& value) {
    if (!value.is_string()) {
        return {};
    }
    const auto string_value = value.as_string();
    return std::string(string_value.c_str(), string_value.size());
}

std::string field_string(const boost::json::object& object, const char* key) {
    const auto* value = object.if_contains(key);
    if (value == nullptr) {
        return {};
    }
    return json_to_string(*value);
}

bool is_supported_mode(const std::string& mode) {
    if (mode == "aead_xchacha20_poly1305_rtpsize") {
        return true;
    }
    if (mode == "aead_aes256_gcm_rtpsize") {
        return crypto_aead_aes256gcm_is_available() != 0;
    }
    return false;
}

EncryptionMode encryption_mode_to_enum(const std::string& mode) {
    if (mode == "aead_aes256_gcm_rtpsize") {
        return EncryptionMode::AEAD_AES256_GCM_RTPSIZE;
    }
    return EncryptionMode::AEAD_XCHACHA20_POLY1305_RTPSIZE;
}

uint16_t read_be16(const uint8_t* data) {
    return static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8) |
                                 static_cast<uint16_t>(data[1]));
}

}  // namespace

VoiceGateway::VoiceGateway(VoiceEngine& engine,
                           uint64_t server_id,
                           uint64_t user_id,
                           uint64_t channel_id,
                           std::string session_id,
                           std::string token,
                           std::string endpoint,
                           bool verify_ssl,
                           std::string ca_file)
    : engine_(engine),
      server_id_(server_id),
      user_id_(user_id),
      channel_id_(channel_id),
      session_id_(std::move(session_id)),
      token_(std::move(token)),
      endpoint_(std::move(endpoint)),
      verify_ssl_(verify_ssl),
      ca_file_(std::move(ca_file)) {}

VoiceGateway::~VoiceGateway() {
    close();
}

void VoiceGateway::connect() {
    const EndpointParts endpoint = parse_endpoint(endpoint_);

    ws_.set_on_text([this](std::string text) {
        IncomingEvent event;
        event.type = IncomingEvent::Type::Text;
        event.text = std::move(text);
        enqueue_event(std::move(event));
    });

    ws_.set_on_binary([this](std::vector<uint8_t> data) {
        IncomingEvent event;
        event.type = IncomingEvent::Type::Binary;
        event.binary = std::move(data);
        enqueue_event(std::move(event));
    });

    ws_.set_on_close([this](int code, std::string reason) {
        IncomingEvent event;
        event.type = IncomingEvent::Type::Close;
        event.close_code = code;
        event.close_reason = std::move(reason);
        enqueue_event(std::move(event));
    });

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        worker_stop_ = false;
    }
    worker_thread_ = std::thread([this] { worker_loop(); });

    try {
        ws_.connect(endpoint.host, endpoint.port, endpoint.target, endpoint.use_ssl,
                    verify_ssl_, ca_file_);
    } catch (const std::exception& ex) {
        {
            std::lock_guard<std::mutex> lock(ready_mutex_);
            error_ = true;
            error_message_ = ex.what();
        }
        ready_cv_.notify_all();
        close();
        throw;
    }
}

void VoiceGateway::wait_ready(double timeout_seconds) {
    std::unique_lock<std::mutex> lock(ready_mutex_);
    if (timeout_seconds < 0.0) {
        timeout_seconds = 0.0;
    }
    const bool signaled = ready_cv_.wait_for(
        lock, std::chrono::duration<double>(timeout_seconds),
        [this] { return ready_ || closed_ || error_; });

    if (!signaled) {
        throw std::runtime_error("Timed out waiting for voice gateway ready");
    }
    if (ready_) {
        return;
    }
    if (error_) {
        throw std::runtime_error(error_message_.empty()
                                     ? "Voice gateway error before ready"
                                     : error_message_);
    }
    throw std::runtime_error("Voice gateway closed before ready");
}

void VoiceGateway::close() {
    std::call_once(close_once_, [this] { do_close(); });
}

void VoiceGateway::do_close() {
    stopping_.store(true);

    {
        std::lock_guard<std::mutex> lock(heartbeat_mutex_);
        heartbeat_stop_ = true;
    }
    heartbeat_cv_.notify_all();

    {
        std::lock_guard<std::mutex> send_mutex_lock(send_mutex_);
        ws_.close();
    }

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        worker_stop_ = true;
    }
    queue_cv_.notify_all();

    {
        std::lock_guard<std::mutex> lock(ready_mutex_);
        closed_ = true;
    }
    ready_cv_.notify_all();

    if (heartbeat_thread_.joinable() &&
        heartbeat_thread_.get_id() != std::this_thread::get_id()) {
        heartbeat_thread_.join();
    }
    if (worker_thread_.joinable() &&
        worker_thread_.get_id() != std::this_thread::get_id()) {
        worker_thread_.join();
    }
}

void VoiceGateway::send_speaking(bool speaking) {
    send_speaking(speaking, ssrc_.load());
}

void VoiceGateway::send_speaking(bool speaking, uint32_t ssrc) {
    boost::json::object d;
    d["speaking"] = speaking ? 1 : 0;
    d["delay"] = 0;
    d["ssrc"] = ssrc;

    boost::json::object root;
    root["op"] = 5;
    root["d"] = std::move(d);
    send_json(root);
}

bool VoiceGateway::is_ready() const {
    std::lock_guard<std::mutex> lock(ready_mutex_);
    return ready_;
}

bool VoiceGateway::is_closed() const {
    std::lock_guard<std::mutex> lock(ready_mutex_);
    return closed_;
}

double VoiceGateway::latency() const {
    return latency_.load();
}

uint32_t VoiceGateway::ssrc() const {
    return ssrc_.load();
}

int64_t VoiceGateway::seq() const {
    return seq_.load();
}

std::string VoiceGateway::encryption_mode() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return encryption_mode_;
}

uint16_t VoiceGateway::dave_protocol_version() const {
    return dave_protocol_version_.load();
}

void VoiceGateway::enqueue_event(IncomingEvent event) {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        incoming_.push(std::move(event));
    }
    queue_cv_.notify_one();
}

void VoiceGateway::worker_loop() {
    for (;;) {
        IncomingEvent event;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] {
                return !incoming_.empty() || worker_stop_;
            });
            if (incoming_.empty()) {
                if (worker_stop_) {
                    break;
                }
                continue;
            }
            event = std::move(incoming_.front());
            incoming_.pop();
        }

        try {
            switch (event.type) {
                case IncomingEvent::Type::Text:
                    handle_json(event.text);
                    break;
                case IncomingEvent::Type::Binary:
                    handle_binary_frame(event.binary);
                    break;
                case IncomingEvent::Type::Close:
                    handle_close(event.close_code, event.close_reason);
                    break;
            }
        } catch (const std::exception& ex) {
            {
                std::lock_guard<std::mutex> lock(ready_mutex_);
                if (!error_) {
                    error_ = true;
                    error_message_ = ex.what();
                }
            }
            ready_cv_.notify_all();
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(ready_mutex_);
                if (!error_) {
                    error_ = true;
                    error_message_ = "Unknown error in voice gateway worker";
                }
            }
            ready_cv_.notify_all();
        }
    }
}

void VoiceGateway::handle_json(const std::string& text) {
    boost::system::error_code ec;
    boost::json::value root_value = boost::json::parse(text, ec);
    if (ec || !root_value.is_object()) {
        return;
    }

    const auto& root = root_value.as_object();

    if (const auto* seq_value = root.if_contains("seq"); seq_value != nullptr) {
        if (seq_value->is_int64()) {
            seq_.store(seq_value->as_int64());
        } else if (seq_value->is_uint64()) {
            seq_.store(static_cast<int64_t>(seq_value->as_uint64()));
        }
    }

    const auto* op_value = root.if_contains("op");
    if (op_value == nullptr) {
        return;
    }
    const uint64_t op = json_to_uint64(*op_value);

    const boost::json::object* d = nullptr;
    if (const auto* d_value = root.if_contains("d");
        d_value != nullptr && d_value->is_object()) {
        d = &d_value->as_object();
    }

    switch (op) {
        case 8: {  // HELLO
            if (d == nullptr) {
                return;
            }
            uint64_t interval = field_uint64(*d, "heartbeat_interval", 41250);
            if (interval < 1000) {
                interval = 1000;
            }
            start_heartbeat(interval);

            boost::json::object identify_data;
            identify_data["server_id"] = std::to_string(server_id_);
            identify_data["user_id"] = std::to_string(user_id_);
            identify_data["session_id"] = session_id_;
            identify_data["token"] = token_;
            identify_data["max_dave_protocol_version"] =
                DaveManager::max_supported_protocol_version();

            boost::json::object root;
            root["op"] = 0;
            root["d"] = std::move(identify_data);
            send_json(root);
            break;
        }
        case 6: {  // HEARTBEAT_ACK
            std::lock_guard<std::mutex> lock(heartbeat_mutex_);
            if (has_heartbeat_sent_) {
                const auto now = std::chrono::steady_clock::now();
                const std::chrono::duration<double> elapsed =
                    now - last_heartbeat_sent_;
                latency_.store(elapsed.count());
            }
            break;
        }
        case 2: {  // READY
            if (d == nullptr) {
                return;
            }
            const uint32_t ssrc =
                static_cast<uint32_t>(field_uint64(*d, "ssrc", 0));
            ssrc_.store(ssrc);
            const std::string ip = field_string(*d, "ip");
            const uint16_t port =
                static_cast<uint16_t>(field_uint64(*d, "port", 0));

            std::string chosen_mode;
            if (const auto* modes_value = d->if_contains("modes");
                modes_value != nullptr && modes_value->is_array()) {
                for (const auto& mode_value : modes_value->as_array()) {
                    if (!mode_value.is_string()) {
                        continue;
                    }
                    const std::string mode = json_to_string(mode_value);
                    if (is_supported_mode(mode)) {
                        chosen_mode = mode;
                        break;
                    }
                }
            }
            if (chosen_mode.empty()) {
                chosen_mode = "aead_xchacha20_poly1305_rtpsize";
            }

            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                selected_mode_ = chosen_mode;
            }

            const auto [ext_ip, ext_port] =
                engine_.connect_udp(ip, port, ssrc);

            boost::json::object data;
            data["address"] = ext_ip;
            data["port"] = ext_port;
            data["mode"] = chosen_mode;

            boost::json::object select_data;
            select_data["protocol"] = "udp";
            select_data["data"] = std::move(data);

            boost::json::object root;
            root["op"] = 1;
            root["d"] = std::move(select_data);
            send_json(root);
            break;
        }
        case 4: {  // SESSION_DESCRIPTION
            if (d == nullptr) {
                return;
            }
            std::array<uint8_t, 32> secret_key{};
            if (const auto* key_value = d->if_contains("secret_key");
                key_value != nullptr && key_value->is_array()) {
                const auto& key_array = key_value->as_array();
                for (size_t i = 0; i < secret_key.size() && i < key_array.size();
                     ++i) {
                    secret_key[i] =
                        static_cast<uint8_t>(json_to_uint64(key_array[i]));
                }
            }

            std::string mode = field_string(*d, "mode");
            if (mode.empty()) {
                std::lock_guard<std::mutex> lock(state_mutex_);
                mode = selected_mode_;
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                encryption_mode_ = mode;
            }

            engine_.set_secret_key(secret_key,
                                   encryption_mode_to_enum(mode));

            const uint16_t dave_version = static_cast<uint16_t>(
                field_uint64(*d, "dave_protocol_version", 0));
            if (dave_version > 0) {
                init_dave_session(dave_version);
            } else {
                engine_.dave().set_passthrough_mode(true);
            }

            {
                std::lock_guard<std::mutex> lock(ready_mutex_);
                ready_ = true;
            }
            ready_cv_.notify_all();
            break;
        }
        case 5: {  // SPEAKING
            if (d == nullptr) {
                return;
            }
            const uint32_t ssrc =
                static_cast<uint32_t>(field_uint64(*d, "ssrc", 0));
            const uint64_t uid = field_uint64(*d, "user_id", 0);
            engine_.register_ssrc(ssrc, uid);
            break;
        }
        case 11: {  // CLIENTS_CONNECT
            if (d == nullptr) {
                return;
            }
            if (const auto* ids_value = d->if_contains("user_ids");
                ids_value != nullptr && ids_value->is_array()) {
                for (const auto& id_value : ids_value->as_array()) {
                    const uint64_t uid = json_to_uint64(id_value);
                    {
                        std::lock_guard<std::mutex> lock(recognized_mutex_);
                        recognized_users_.insert(uid);
                    }
                    engine_.dave().add_recognized_user(uid);
                }
            }
            break;
        }
        case 13: {  // CLIENT_DISCONNECT
            if (d == nullptr) {
                return;
            }
            const uint64_t uid = field_uint64(*d, "user_id", 0);
            {
                std::lock_guard<std::mutex> lock(recognized_mutex_);
                recognized_users_.erase(uid);
            }
            engine_.dave().remove_recognized_user(uid);
            engine_.dave().remove_decryptor(uid);
            engine_.unregister_user(uid);
            break;
        }
        case 21: {  // DAVE_PREPARE_TRANSITION
            if (d == nullptr) {
                return;
            }
            const uint16_t transition_id =
                static_cast<uint16_t>(field_uint64(*d, "transition_id", 0));
            const uint16_t protocol_version = static_cast<uint16_t>(
                field_uint64(*d, "protocol_version", 0));

            {
                std::lock_guard<std::mutex> lock(recognized_mutex_);
                pending_transitions_[transition_id] = protocol_version;
            }

            if (protocol_version == 0) {
                engine_.dave().set_passthrough_mode(true);
            }
            if (transition_id != 0) {
                boost::json::object transition_data;
                transition_data["transition_id"] = transition_id;
                boost::json::object root;
                root["op"] = 23;
                root["d"] = std::move(transition_data);
                send_json(root);
            }
            break;
        }
        case 22: {  // DAVE_EXECUTE_TRANSITION
            if (d == nullptr) {
                return;
            }
            const uint16_t transition_id =
                static_cast<uint16_t>(field_uint64(*d, "transition_id", 0));
            uint16_t version = 0;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(recognized_mutex_);
                auto it = pending_transitions_.find(transition_id);
                if (it != pending_transitions_.end()) {
                    version = it->second;
                    pending_transitions_.erase(it);
                    found = true;
                }
            }
            if (!found) {
                version = engine_.dave().get_protocol_version();
            }
            apply_transition(version);
            break;
        }
        case 24: {  // DAVE_PREPARE_EPOCH
            if (d == nullptr) {
                return;
            }
            const uint64_t epoch = field_uint64(*d, "epoch", 0);
            const uint16_t protocol_version = static_cast<uint16_t>(
                field_uint64(*d, "protocol_version", 0));
            if (epoch == 1) {
                init_dave_session(protocol_version);
            }
            break;
        }
        default:
            break;
    }
}

void VoiceGateway::handle_binary_frame(const std::vector<uint8_t>& data) {
    if (data.size() < 3) {
        return;
    }

    const uint16_t seq = read_be16(data.data());
    seq_.store(static_cast<int64_t>(seq));

    const uint8_t opcode = data[2];
    const std::vector<uint8_t> payload(data.begin() + 3, data.end());

    switch (opcode) {
        case 25: {  // EXTERNAL_SENDER
            engine_.dave().set_external_sender(payload);
            break;
        }
        case 27: {  // PROPOSALS
            const std::vector<uint8_t> commit_welcome =
                engine_.dave().process_proposals(payload);
            if (!commit_welcome.empty()) {
                send_binary(28, commit_welcome);
            }
            break;
        }
        case 29: {  // ANNOUNCE_COMMIT_TRANSITION
            if (payload.size() < 2) {
                return;
            }
            const uint16_t transition_id = read_be16(payload.data());
            const std::vector<uint8_t> commit(payload.begin() + 2,
                                              payload.end());
            auto outcome = engine_.dave().process_commit(commit);
            if (outcome.failed) {
                boost::json::object transition_data;
                transition_data["transition_id"] = transition_id;
                boost::json::object root;
                root["op"] = 31;
                root["d"] = std::move(transition_data);
                send_json(root);
                reinitialize_dave_session();
            } else if (!outcome.ignored) {
                {
                    std::lock_guard<std::mutex> lock(recognized_mutex_);
                    for (uint64_t uid : outcome.roster_ids) {
                        recognized_users_.insert(uid);
                    }
                }
                handle_commit_welcome_transition(
                    transition_id, engine_.dave().get_protocol_version());
            }
            break;
        }
        case 30: {  // WELCOME
            if (payload.size() < 2) {
                return;
            }
            const uint16_t transition_id = read_be16(payload.data());
            const std::vector<uint8_t> welcome(payload.begin() + 2,
                                               payload.end());
            const std::vector<uint64_t> roster =
                engine_.dave().process_welcome(welcome);
            if (roster.empty()) {
                boost::json::object transition_data;
                transition_data["transition_id"] = transition_id;
                boost::json::object root;
                root["op"] = 31;
                root["d"] = std::move(transition_data);
                send_json(root);
                reinitialize_dave_session();
            } else {
                {
                    std::lock_guard<std::mutex> lock(recognized_mutex_);
                    for (uint64_t uid : roster) {
                        recognized_users_.insert(uid);
                    }
                }
                handle_commit_welcome_transition(
                    transition_id, engine_.dave().get_protocol_version());
            }
            break;
        }
        default:
            break;
    }
}

void VoiceGateway::handle_close(int code, const std::string& reason) {
    (void)code;
    {
        std::lock_guard<std::mutex> lock(ready_mutex_);
        closed_ = true;
        if (!ready_ && !error_) {
            error_ = true;
            error_message_ = reason.empty()
                                 ? "Voice gateway websocket closed before ready"
                                 : "Voice gateway websocket closed: " + reason;
        }
    }
    ready_cv_.notify_all();

    {
        std::lock_guard<std::mutex> lock(heartbeat_mutex_);
        heartbeat_stop_ = true;
    }
    heartbeat_cv_.notify_all();
}

void VoiceGateway::start_heartbeat(uint64_t interval_ms) {
    {
        std::lock_guard<std::mutex> lock(heartbeat_mutex_);
        heartbeat_interval_ms_ = interval_ms < 1000 ? 1000 : interval_ms;
        heartbeat_stop_ = false;
    }
    if (!heartbeat_thread_.joinable()) {
        heartbeat_thread_ = std::thread([this] { heartbeat_loop(); });
    } else {
        heartbeat_cv_.notify_all();
    }
}

void VoiceGateway::heartbeat_loop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(heartbeat_mutex_);
            const uint64_t interval_ms = heartbeat_interval_ms_;
            const bool stopped = heartbeat_cv_.wait_for(
                lock, std::chrono::milliseconds(interval_ms),
                [this] { return heartbeat_stop_ || stopping_.load(); });
            if (stopped || heartbeat_stop_ || stopping_.load()) {
                break;
            }
        }

        const uint64_t nonce = ++heartbeat_nonce_;
        const int64_t seq_ack = seq_.load();

        {
            std::lock_guard<std::mutex> lock(heartbeat_mutex_);
            last_heartbeat_sent_ = std::chrono::steady_clock::now();
            has_heartbeat_sent_ = true;
        }

        boost::json::object d;
        d["t"] = nonce;
        d["seq_ack"] = seq_ack;

        boost::json::object root;
        root["op"] = 3;
        root["d"] = std::move(d);
        send_json(root);
    }
}

void VoiceGateway::init_dave_session(uint16_t version) {
    dave_protocol_version_.store(version);
    auto& dave = engine_.dave();
    dave.init_session(version, channel_id_, user_id_);
    const std::vector<uint8_t> key_package = dave.get_marshalled_key_package();
    send_binary(26, key_package);
}

void VoiceGateway::apply_transition(uint16_t version) {
    auto& dave = engine_.dave();
    if (version == 0) {
        dave.set_passthrough_mode(true);
        return;
    }

    dave.setup_encryptor(user_id_, ssrc_.load());

    std::vector<uint64_t> users;
    {
        std::lock_guard<std::mutex> lock(recognized_mutex_);
        users.assign(recognized_users_.begin(), recognized_users_.end());
    }
    for (uint64_t uid : users) {
        if (uid != user_id_) {
            dave.setup_decryptor(uid);
        }
    }
    dave.set_passthrough_mode(false);
}

void VoiceGateway::handle_commit_welcome_transition(uint16_t transition_id,
                                                    uint16_t version) {
    if (transition_id != 0) {
        {
            std::lock_guard<std::mutex> lock(recognized_mutex_);
            pending_transitions_[transition_id] = version;
        }
        boost::json::object transition_data;
        transition_data["transition_id"] = transition_id;
        boost::json::object root;
        root["op"] = 23;
        root["d"] = std::move(transition_data);
        send_json(root);
    } else {
        apply_transition(version);
    }
}

void VoiceGateway::reinitialize_dave_session() {
    const uint16_t version = dave_protocol_version_.load();
    if (version > 0) {
        init_dave_session(version);
    } else {
        engine_.dave().reset_session();
        engine_.dave().set_passthrough_mode(true);
    }
}

void VoiceGateway::send_json(const boost::json::value& value) {
    if (stopping_.load()) {
        return;
    }
    const std::string text = boost::json::serialize(value);
    std::lock_guard<std::mutex> lock(send_mutex_);
    if (stopping_.load() || !ws_.is_connected()) {
        return;
    }
    try {
        ws_.send_text(text);
    } catch (...) {
        // Connection closed concurrently while sending.
    }
}

void VoiceGateway::send_binary(uint8_t opcode,
                               const std::vector<uint8_t>& payload) {
    if (stopping_.load()) {
        return;
    }
    std::vector<uint8_t> frame;
    frame.reserve(payload.size() + 1);
    frame.push_back(opcode);
    frame.insert(frame.end(), payload.begin(), payload.end());

    std::lock_guard<std::mutex> lock(send_mutex_);
    if (stopping_.load() || !ws_.is_connected()) {
        return;
    }
    try {
        ws_.send_binary(frame);
    } catch (...) {
        // Connection closed concurrently while sending.
    }
}

}  // namespace discord_ext_voice
