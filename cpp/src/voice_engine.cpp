#include "discord_ext_voice/voice_engine.hpp"

#include <chrono>
#include <stdexcept>
#include <utility>

namespace discord_ext_voice {

namespace {

constexpr std::size_t kDiscoveryPacketSize = 74;
constexpr std::size_t kDiscoveryIpOffset = 8;
constexpr std::size_t kDiscoveryIpLength = 64;
constexpr std::size_t kDiscoveryPortOffset = 72;

constexpr uint8_t kOpusSilenceFrame[3] = {0xF8, 0xFF, 0xFE};

}  // namespace

VoiceEngine::VoiceEngine() : socket_(io_context_) {}

VoiceEngine::~VoiceEngine() {
    disconnect();
}

std::pair<std::string, uint16_t> VoiceEngine::connect_udp(const std::string& host,
                                                          uint16_t port,
                                                          uint32_t ssrc) {
    disconnect();
    io_context_.restart();

    boost::asio::ip::udp::resolver resolver(io_context_);
    boost::system::error_code ec;
    auto results = resolver.resolve(host, std::to_string(port), ec);
    if (ec) {
        throw std::runtime_error("Failed to resolve UDP endpoint: " + ec.message());
    }
    if (results.empty()) {
        throw std::runtime_error("Failed to resolve UDP endpoint: no results");
    }

    boost::asio::ip::udp::endpoint endpoint;
    bool found_ipv4 = false;
    for (const auto& entry : results) {
        if (entry.endpoint().address().is_v4()) {
            endpoint = entry.endpoint();
            found_ipv4 = true;
            break;
        }
    }
    if (!found_ipv4) {
        endpoint = results.begin()->endpoint();
    }
    remote_endpoint_ = endpoint;

    socket_.open(endpoint.protocol(), ec);
    if (ec) {
        throw std::runtime_error("Failed to open UDP socket: " + ec.message());
    }

    // Discord IP discovery request: type 0x0001, length 0x0046, SSRC, 66 zeros.
    std::array<uint8_t, kDiscoveryPacketSize> request{};
    request[0] = 0x00;
    request[1] = 0x01;
    request[2] = 0x00;
    request[3] = 0x46;
    request[4] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
    request[5] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
    request[6] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
    request[7] = static_cast<uint8_t>(ssrc & 0xFF);

    socket_.send_to(boost::asio::buffer(request), remote_endpoint_, 0, ec);
    if (ec) {
        boost::system::error_code close_ec;
        socket_.close(close_ec);
        throw std::runtime_error("Failed to send IP discovery request: " +
                                 ec.message());
    }

    std::array<uint8_t, kDiscoveryPacketSize> response{};
    boost::asio::ip::udp::endpoint responder;
    bool got_response = false;
    bool finished = false;

    boost::asio::steady_timer timer(io_context_);
    timer.expires_after(std::chrono::seconds(5));

    std::function<void()> start_discovery_receive;
    start_discovery_receive = [&]() {
        if (finished) {
            return;
        }
        socket_.async_receive_from(
            boost::asio::buffer(response),
            responder,
            [&](const boost::system::error_code& recv_ec, std::size_t n) {
                if (finished) {
                    return;
                }
                if (recv_ec) {
                    if (recv_ec == boost::asio::error::operation_aborted) {
                        return;
                    }
                    finished = true;
                    timer.cancel();
                    return;
                }
                if (n == kDiscoveryPacketSize && response[0] == 0x00 &&
                    response[1] == 0x02) {
                    got_response = true;
                    finished = true;
                    timer.cancel();
                    return;
                }
                start_discovery_receive();
            });
    };

    timer.async_wait([&](const boost::system::error_code& timer_ec) {
        if (timer_ec) {
            return;
        }
        finished = true;
        boost::system::error_code cancel_ec;
        socket_.cancel(cancel_ec);
    });

    start_discovery_receive();
    io_context_.run();

    if (!got_response) {
        boost::system::error_code close_ec;
        socket_.close(close_ec);
        throw std::runtime_error("UDP IP discovery timed out");
    }

    std::string external_ip;
    std::size_t ip_len = 0;
    while (ip_len < kDiscoveryIpLength &&
           response[kDiscoveryIpOffset + ip_len] != 0) {
        ++ip_len;
    }
    external_ip.assign(
        reinterpret_cast<const char*>(response.data() + kDiscoveryIpOffset),
        ip_len);
    uint16_t external_port =
        static_cast<uint16_t>((static_cast<uint16_t>(response[kDiscoveryPortOffset]) << 8) |
                              response[kDiscoveryPortOffset + 1]);

    {
        std::lock_guard<std::mutex> lock(send_mutex_);
        rtp_sequence_ = 0;
        rtp_timestamp_ = 0;
    }
    ssrc_ = ssrc;
    connected_.store(true);

    io_context_.restart();
    this->start_receive();
    work_guard_.emplace(io_context_.get_executor());
    io_thread_ = std::thread([this]() { io_context_.run(); });

    return {external_ip, external_port};
}

void VoiceEngine::disconnect() {
    stop_playback();
    recorder_.stop();

    connected_.store(false);
    {
        std::lock_guard<std::mutex> lock(socket_mutex_);
        if (socket_.is_open()) {
            boost::system::error_code ec;
            socket_.cancel(ec);
            socket_.close(ec);
        }
    }

    work_guard_.reset();
    io_context_.stop();

    if (io_thread_.joinable()) {
        if (io_thread_.get_id() == std::this_thread::get_id()) {
            io_thread_.detach();
        } else {
            io_thread_.join();
        }
    }
}

bool VoiceEngine::is_connected() const {
    return connected_.load();
}

void VoiceEngine::set_secret_key(const std::array<uint8_t, 32>& key,
                                 EncryptionMode mode) {
    rtp_crypto_.set_secret_key(key, mode);
}

void VoiceEngine::register_ssrc(uint32_t ssrc, uint64_t user_id) {
    std::lock_guard<std::mutex> lock(ssrc_mutex_);
    ssrc_to_user_[ssrc] = user_id;
}

void VoiceEngine::unregister_user(uint64_t user_id) {
    {
        std::lock_guard<std::mutex> lock(ssrc_mutex_);
        for (auto it = ssrc_to_user_.begin(); it != ssrc_to_user_.end();) {
            if (it->second == user_id) {
                it = ssrc_to_user_.erase(it);
            } else {
                ++it;
            }
        }
    }
    dave_.remove_decryptor(user_id);
}

DaveManager& VoiceEngine::dave() {
    return dave_;
}

void VoiceEngine::start_receive() {
    if (!connected_.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(socket_mutex_);
    if (!socket_.is_open()) {
        return;
    }
    socket_.async_receive_from(
        boost::asio::buffer(recv_buffer_),
        recv_endpoint_,
        [this](const boost::system::error_code& ec, std::size_t bytes_transferred) {
            handle_receive(ec, bytes_transferred);
        });
}

void VoiceEngine::handle_receive(const boost::system::error_code& ec,
                                 std::size_t bytes_transferred) {
    if (ec) {
        if (ec == boost::asio::error::operation_aborted ||
            ec == boost::asio::error::bad_descriptor) {
            return;
        }
        if (connected_.load()) {
            start_receive();
        }
        return;
    }

    if (bytes_transferred > 0) {
        process_datagram(recv_buffer_.data(), bytes_transferred);
    }

    if (connected_.load()) {
        start_receive();
    }
}

void VoiceEngine::process_datagram(const uint8_t* data, std::size_t len) {
    packets_received_.fetch_add(1);

    // Skip RTCP packets early so they do not acquire crypto locks or count as
    // decrypt errors.
    if (len >= 2 && data[1] >= 200 && data[1] <= 204) {
        return;
    }

    auto pkt = rtp_crypto_.decrypt_packet(data, len);
    if (!pkt) {
        decrypt_errors_.fetch_add(1);
        return;
    }

    uint64_t user_id = 0;
    {
        std::lock_guard<std::mutex> lock(ssrc_mutex_);
        auto it = ssrc_to_user_.find(pkt->ssrc);
        if (it != ssrc_to_user_.end()) {
            user_id = it->second;
        }
    }

    const uint8_t* opus_ptr = pkt->payload.data();
    std::size_t opus_len = pkt->payload.size();
    std::vector<uint8_t> dave_plain;

    if (user_id != 0 && !dave_.is_passthrough_mode()) {
        auto decrypted = dave_.decrypt_audio(user_id, opus_ptr, opus_len);
        if (!decrypted) {
            decrypt_errors_.fetch_add(1);
            return;
        }
        dave_plain = std::move(*decrypted);
        opus_ptr = dave_plain.data();
        opus_len = dave_plain.size();
    }

    packets_decrypted_.fetch_add(1);
    recorder_.push_opus_packet(
        user_id, pkt->ssrc, opus_ptr, opus_len, pkt->timestamp);
}

bool VoiceEngine::play_file(const std::string& path_or_url,
                            const std::map<std::string, std::string>& av_options,
                            int bitrate,
                            float volume,
                            FinishCallback on_finish) {
    stop_playback();
    if (!decoder_.open_file(path_or_url, av_options, bitrate)) {
        return false;
    }
    volume_.store(volume);
    decoder_.set_volume(volume);

    {
        std::lock_guard<std::mutex> lock(playback_mutex_);
        on_finish_ = std::move(on_finish);
    }
    paused_.store(false);
    stop_requested_.store(false);
    playing_.store(true);
    playback_thread_ = std::thread([this]() { playback_loop(); });
    return true;
}

bool VoiceEngine::play_pcm_stream(int bitrate,
                                  float volume,
                                  FinishCallback on_finish) {
    stop_playback();
    if (!decoder_.open_pcm_stream(bitrate)) {
        return false;
    }
    volume_.store(volume);
    decoder_.set_volume(volume);

    {
        std::lock_guard<std::mutex> lock(playback_mutex_);
        on_finish_ = std::move(on_finish);
    }
    paused_.store(false);
    stop_requested_.store(false);
    playing_.store(true);
    playback_thread_ = std::thread([this]() { playback_loop(); });
    return true;
}

void VoiceEngine::push_pcm(const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) {
        return;
    }
    decoder_.push_pcm(data, len);
}

void VoiceEngine::mark_pcm_eof() {
    decoder_.mark_pcm_eof();
}

void VoiceEngine::pause() {
    if (playing_.load()) {
        paused_.store(true);
    }
}

void VoiceEngine::resume() {
    paused_.store(false);
}

void VoiceEngine::stop_playback() {
    stop_requested_.store(true);
    paused_.store(false);

    if (playback_thread_.joinable()) {
        if (playback_thread_.get_id() == std::this_thread::get_id()) {
            playback_thread_.detach();
        } else {
            playback_thread_.join();
        }
    }

    playing_.store(false);
    paused_.store(false);
    decoder_.close();
}

bool VoiceEngine::is_playing() const {
    return playing_.load();
}

bool VoiceEngine::is_paused() const {
    return paused_.load();
}

void VoiceEngine::set_volume(float volume) {
    volume_.store(volume);
    decoder_.set_volume(volume);
}

float VoiceEngine::get_volume() const {
    return volume_.load();
}

bool VoiceEngine::seek_ms(int64_t position_ms) {
    if (!playing_.load()) {
        return false;
    }
    return decoder_.seek_ms(position_ms);
}

bool VoiceEngine::send_opus_frame(const uint8_t* opus_data, size_t len) {
    if (!connected_.load() || opus_data == nullptr || len == 0) {
        return false;
    }

    const bool is_silence_frame =
        (len == sizeof(kOpusSilenceFrame) &&
         opus_data[0] == kOpusSilenceFrame[0] &&
         opus_data[1] == kOpusSilenceFrame[1] &&
         opus_data[2] == kOpusSilenceFrame[2]);

    const uint8_t* payload_ptr = opus_data;
    size_t payload_len = len;
    std::vector<uint8_t> dave_encrypted;

    if (!is_silence_frame && !dave_.is_passthrough_mode()) {
        dave_encrypted = dave_.encrypt_audio(ssrc_, opus_data, len);
        if (dave_encrypted.empty()) {
            return false;
        }
        payload_ptr = dave_encrypted.data();
        payload_len = dave_encrypted.size();
    }

    std::lock_guard<std::mutex> send_lock(send_mutex_);
    uint16_t sequence = rtp_sequence_++;
    uint32_t timestamp = rtp_timestamp_;
    rtp_timestamp_ += static_cast<uint32_t>(FRAME_SAMPLES);

    auto packet =
        rtp_crypto_.encrypt_packet(sequence, timestamp, ssrc_, payload_ptr, payload_len);
    if (packet.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> socket_lock(socket_mutex_);
    if (!socket_.is_open()) {
        return false;
    }
    boost::system::error_code ec;
    socket_.send_to(boost::asio::buffer(packet), remote_endpoint_, 0, ec);
    if (ec) {
        return false;
    }
    packets_sent_.fetch_add(1);
    return true;
}

void VoiceEngine::playback_loop() {
    notify_speaking(true);

    auto next_tick = std::chrono::steady_clock::now();
    bool natural_eof = false;

    while (!stop_requested_.load()) {
        if (paused_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            next_tick = std::chrono::steady_clock::now();
            continue;
        }

        auto frame = decoder_.read_opus_frame();
        if (!frame) {
            if (decoder_.is_pcm_waiting()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                next_tick = std::chrono::steady_clock::now();
                continue;
            }
            natural_eof = true;
            break;
        }
        if (!frame->empty()) {
            send_opus_frame(frame->data(), frame->size());
        }

        next_tick += std::chrono::milliseconds(20);
        auto now = std::chrono::steady_clock::now();
        if (next_tick > now) {
            std::this_thread::sleep_until(next_tick);
        } else {
            next_tick = now;
        }
    }

    if (natural_eof && !stop_requested_.load()) {
        for (int i = 0; i < 5; ++i) {
            send_opus_frame(kOpusSilenceFrame, sizeof(kOpusSilenceFrame));
            if (i < 4) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
    } else {
        for (int i = 0; i < 5; ++i) {
            send_opus_frame(kOpusSilenceFrame, sizeof(kOpusSilenceFrame));
        }
    }

    playing_.store(false);
    paused_.store(false);

    notify_speaking(false);

    FinishCallback cb;
    {
        std::lock_guard<std::mutex> lock(playback_mutex_);
        cb = std::move(on_finish_);
        on_finish_ = nullptr;
    }
    if (cb) {
        cb(std::nullopt);
    }
}

void VoiceEngine::notify_speaking(bool speaking) {
    SpeakingCallback cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = speaking_callback_;
    }
    if (cb) {
        cb(speaking);
    }
}

void VoiceEngine::start_recording_per_user_wav(const std::string& output_dir) {
    recorder_.start_per_user_wav(output_dir);
}

void VoiceEngine::start_recording_mixed_wav(const std::string& output_path) {
    recorder_.start_mixed_wav(output_path);
}

void VoiceEngine::set_pcm_callback(PcmCallback cb) {
    recorder_.set_pcm_callback(std::move(cb));
}

std::vector<std::string> VoiceEngine::stop_recording() {
    recorder_.stop();
    return recorder_.get_output_files();
}

bool VoiceEngine::is_recording() const {
    return recorder_.is_recording();
}

void VoiceEngine::set_speaking_callback(SpeakingCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    speaking_callback_ = std::move(cb);
}

VoiceEngine::VoiceStats VoiceEngine::get_stats() const {
    VoiceStats stats;
    stats.packets_sent = packets_sent_.load();
    stats.packets_received = packets_received_.load();
    stats.packets_decrypted = packets_decrypted_.load();
    stats.decrypt_errors = decrypt_errors_.load();
    return stats;
}

}  // namespace discord_ext_voice
