#pragma once

#include <boost/asio.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "audio_decoder.hpp"
#include "audio_recorder.hpp"
#include "dave_manager.hpp"
#include "rtp_crypto.hpp"

namespace discord_ext_voice {

class VoiceEngine {
public:
    using FinishCallback = std::function<void(std::optional<std::string>)>;
    using SpeakingCallback = std::function<void(bool)>;

    struct VoiceStats {
        uint64_t packets_sent = 0;
        uint64_t packets_received = 0;
        uint64_t packets_decrypted = 0;
        uint64_t decrypt_errors = 0;
    };

    VoiceEngine();
    ~VoiceEngine();

    VoiceEngine(const VoiceEngine&) = delete;
    VoiceEngine& operator=(const VoiceEngine&) = delete;

    std::pair<std::string, uint16_t> connect_udp(const std::string& host,
                                                 uint16_t port,
                                                 uint32_t ssrc);
    void disconnect();
    bool is_connected() const;

    void set_secret_key(const std::array<uint8_t, 32>& key, EncryptionMode mode);
    void register_ssrc(uint32_t ssrc, uint64_t user_id);
    void unregister_user(uint64_t user_id);
    DaveManager& dave();

    bool play_file(const std::string& path_or_url,
                   const std::map<std::string, std::string>& av_options = {},
                   int bitrate = 128000,
                   float volume = 1.0f,
                   FinishCallback on_finish = nullptr);
    bool play_pcm_stream(int bitrate = 128000,
                         float volume = 1.0f,
                         FinishCallback on_finish = nullptr);
    void push_pcm(const uint8_t* data, size_t len);
    void mark_pcm_eof();
    void pause();
    void resume();
    void stop_playback();
    bool is_playing() const;
    bool is_paused() const;
    void set_volume(float volume);
    float get_volume() const;
    bool seek_ms(int64_t position_ms);

    bool send_opus_frame(const uint8_t* opus_data, size_t len);

    void start_recording_per_user_wav(const std::string& output_dir);
    void start_recording_mixed_wav(const std::string& output_path);
    void set_pcm_callback(PcmCallback cb);
    std::vector<std::string> stop_recording();
    bool is_recording() const;

    void set_speaking_callback(SpeakingCallback cb);
    VoiceStats get_stats() const;

private:
    void start_receive();
    void handle_receive(const boost::system::error_code& ec,
                        std::size_t bytes_transferred);
    void process_datagram(const uint8_t* data, std::size_t len);
    void playback_loop();
    void notify_speaking(bool speaking);

    boost::asio::io_context io_context_;
    std::optional<boost::asio::executor_work_guard<
        boost::asio::io_context::executor_type>>
        work_guard_;
    boost::asio::ip::udp::socket socket_;
    boost::asio::ip::udp::endpoint remote_endpoint_;
    boost::asio::ip::udp::endpoint recv_endpoint_;
    std::array<uint8_t, 1500> recv_buffer_{};
    std::thread io_thread_;
    std::atomic<bool> connected_{false};
    uint32_t ssrc_ = 0;
    std::mutex socket_mutex_;

    RtpCrypto rtp_crypto_;
    std::mutex send_mutex_;
    uint16_t rtp_sequence_ = 0;
    uint32_t rtp_timestamp_ = 0;
    std::atomic<uint64_t> packets_sent_{0};
    std::atomic<uint64_t> packets_received_{0};
    std::atomic<uint64_t> packets_decrypted_{0};
    std::atomic<uint64_t> decrypt_errors_{0};

    DaveManager dave_;
    std::mutex ssrc_mutex_;
    std::unordered_map<uint32_t, uint64_t> ssrc_to_user_;

    AudioSourceDecoder decoder_;
    AudioRecorder recorder_;

    std::mutex playback_mutex_;
    std::atomic<bool> playing_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> stop_requested_{false};
    std::thread playback_thread_;
    FinishCallback on_finish_;
    std::atomic<float> volume_{1.0f};

    std::mutex callback_mutex_;
    SpeakingCallback speaking_callback_;
};

}  // namespace discord_ext_voice
