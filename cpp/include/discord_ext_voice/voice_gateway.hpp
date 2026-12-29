#pragma once

#include <boost/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "dave_manager.hpp"
#include "voice_engine.hpp"
#include "voice_websocket.hpp"

namespace discord_ext_voice {

class VoiceGateway {
public:
    VoiceGateway(VoiceEngine& engine,
                 uint64_t server_id,
                 uint64_t user_id,
                 uint64_t channel_id,
                 std::string session_id,
                 std::string token,
                 std::string endpoint,
                 bool verify_ssl = true,
                 std::string ca_file = "");
    ~VoiceGateway();

    VoiceGateway(const VoiceGateway&) = delete;
    VoiceGateway& operator=(const VoiceGateway&) = delete;
    VoiceGateway(VoiceGateway&&) = delete;
    VoiceGateway& operator=(VoiceGateway&&) = delete;

    void connect();
    void wait_ready(double timeout_seconds = 30.0);
    void close();

    void send_speaking(bool speaking);
    void send_speaking(bool speaking, uint32_t ssrc);

    bool is_ready() const;
    bool is_closed() const;
    double latency() const;
    uint32_t ssrc() const;
    int64_t seq() const;
    std::string encryption_mode() const;
    uint16_t dave_protocol_version() const;

private:
    struct IncomingEvent {
        enum class Type { Text, Binary, Close };

        Type type = Type::Text;
        std::string text;
        std::vector<uint8_t> binary;
        int close_code = 1000;
        std::string close_reason;
    };

    void enqueue_event(IncomingEvent event);
    void worker_loop();
    void handle_json(const std::string& text);
    void handle_binary_frame(const std::vector<uint8_t>& data);
    void handle_close(int code, const std::string& reason);

    void start_heartbeat(uint64_t interval_ms);
    void heartbeat_loop();

    void init_dave_session(uint16_t version);
    void apply_transition(uint16_t version);
    void handle_commit_welcome_transition(uint16_t transition_id, uint16_t version);
    void reinitialize_dave_session();

    void send_json(const boost::json::value& value);
    void send_binary(uint8_t opcode, const std::vector<uint8_t>& payload);
    void do_close();

    VoiceEngine& engine_;
    uint64_t server_id_;
    uint64_t user_id_;
    uint64_t channel_id_;
    std::string session_id_;
    std::string token_;
    std::string endpoint_;
    bool verify_ssl_;
    std::string ca_file_;

    std::thread worker_thread_;
    std::thread heartbeat_thread_;

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::queue<IncomingEvent> incoming_;
    bool worker_stop_ = false;

    mutable std::mutex ready_mutex_;
    std::condition_variable ready_cv_;
    bool ready_ = false;
    bool closed_ = false;
    bool error_ = false;
    std::string error_message_;

    std::mutex heartbeat_mutex_;
    std::condition_variable heartbeat_cv_;
    bool heartbeat_stop_ = false;
    uint64_t heartbeat_interval_ms_ = 0;
    bool has_heartbeat_sent_ = false;
    std::chrono::steady_clock::time_point last_heartbeat_sent_{};
    std::atomic<uint64_t> heartbeat_nonce_{0};

    mutable std::mutex state_mutex_;
    std::string selected_mode_;
    std::string encryption_mode_;

    std::atomic<bool> stopping_{false};
    std::atomic<uint32_t> ssrc_{0};
    std::atomic<int64_t> seq_{-1};
    std::atomic<double> latency_{0.0};
    std::atomic<uint16_t> dave_protocol_version_{0};

    std::mutex recognized_mutex_;
    std::unordered_set<uint64_t> recognized_users_;
    std::unordered_map<uint16_t, uint16_t> pending_transitions_;

    std::mutex send_mutex_;
    std::once_flag close_once_;

    VoiceWebSocket ws_;
};

}  // namespace discord_ext_voice
