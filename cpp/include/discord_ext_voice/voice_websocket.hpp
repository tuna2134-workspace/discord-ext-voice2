#pragma once

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/ssl.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace discord_ext_voice {

class VoiceWebSocket {
public:
    using TextCallback = std::function<void(std::string)>;
    using BinaryCallback = std::function<void(std::vector<uint8_t>)>;
    using CloseCallback = std::function<void(int code, std::string reason)>;

    VoiceWebSocket();
    ~VoiceWebSocket();

    VoiceWebSocket(const VoiceWebSocket&) = delete;
    VoiceWebSocket& operator=(const VoiceWebSocket&) = delete;
    VoiceWebSocket(VoiceWebSocket&&) = delete;
    VoiceWebSocket& operator=(VoiceWebSocket&&) = delete;

    void set_on_text(TextCallback cb);
    void set_on_binary(BinaryCallback cb);
    void set_on_close(CloseCallback cb);

    void connect(const std::string& host,
                 const std::string& port = "443",
                 const std::string& target = "/?v=8",
                 bool use_ssl = true,
                 bool verify_ssl = true,
                 const std::string& ca_file = "");

    void send_text(const std::string& text);
    void send_binary(const std::vector<uint8_t>& data);

    void close(uint16_t code = 1000, const std::string& reason = "");
    bool is_connected() const;

private:
    using Tcp = boost::asio::ip::tcp;
    using Strand = boost::asio::strand<boost::asio::io_context::executor_type>;
    using SslStream = boost::beast::ssl_stream<boost::beast::tcp_stream>;
    using SslWebSocket = boost::beast::websocket::stream<SslStream>;
    using PlainWebSocket = boost::beast::websocket::stream<boost::beast::tcp_stream>;

    struct OutgoingMessage {
        std::string data;
        bool is_binary{false};
    };

    void close_lowest_layer();
    void start_read();
    void do_read();
    void do_write();
    void invoke_text(std::string text);
    void invoke_binary(std::vector<uint8_t> data);
    void notify_close(int code, std::string reason);

    boost::asio::io_context io_context_;
    std::optional<Strand> strand_;
    std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>
        work_guard_;

    std::unique_ptr<boost::asio::ssl::context> ssl_ctx_;
    std::unique_ptr<SslWebSocket> ws_ssl_;
    std::unique_ptr<PlainWebSocket> ws_plain_;

    std::thread io_thread_;
    boost::beast::flat_buffer read_buffer_;
    std::queue<OutgoingMessage> write_queue_;
    bool writing_{false};

    mutable std::mutex callback_mutex_;
    TextCallback on_text_;
    BinaryCallback on_binary_;
    CloseCallback on_close_;

    std::atomic<bool> connected_{false};
    std::atomic<bool> close_notified_{false};
};

}  // namespace discord_ext_voice
