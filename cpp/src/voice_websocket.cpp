#include "discord_ext_voice/voice_websocket.hpp"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/ssl.h>

#include <chrono>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

namespace discord_ext_voice {

VoiceWebSocket::VoiceWebSocket() = default;

VoiceWebSocket::~VoiceWebSocket() {
    close();
}

void VoiceWebSocket::set_on_text(TextCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_text_ = std::move(cb);
}

void VoiceWebSocket::set_on_binary(BinaryCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_binary_ = std::move(cb);
}

void VoiceWebSocket::set_on_close(CloseCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_close_ = std::move(cb);
}

void VoiceWebSocket::connect(const std::string& host,
                             const std::string& port,
                             const std::string& target,
                             bool use_ssl,
                             bool verify_ssl,
                             const std::string& ca_file) {
    close();

    try {
        io_context_.restart();
        strand_.emplace(boost::asio::make_strand(io_context_));

        Tcp::resolver resolver(io_context_);
        boost::system::error_code ec;
        const auto results = resolver.resolve(host, port, ec);
        if (ec) {
            throw std::runtime_error("WebSocket resolve failed: " + ec.message());
        }

        if (use_ssl) {
            ssl_ctx_ = std::make_unique<boost::asio::ssl::context>(
                boost::asio::ssl::context::tlsv12_client);

            if (!ca_file.empty()) {
                ssl_ctx_->load_verify_file(ca_file);
            } else {
                ssl_ctx_->set_default_verify_paths();
            }

            if (verify_ssl) {
                ssl_ctx_->set_verify_mode(boost::asio::ssl::verify_peer);
                ssl_ctx_->set_verify_callback(
                    boost::asio::ssl::host_name_verification(host));
            } else {
                ssl_ctx_->set_verify_mode(boost::asio::ssl::verify_none);
            }

            ws_ssl_ = std::make_unique<SslWebSocket>(*strand_, *ssl_ctx_);

            auto& lowest = boost::beast::get_lowest_layer(*ws_ssl_);
            lowest.expires_after(std::chrono::seconds(15));
            lowest.connect(results, ec);
            if (ec) {
                throw std::runtime_error("WebSocket TCP connect failed: " + ec.message());
            }

            if (!SSL_set_tlsext_host_name(ws_ssl_->next_layer().native_handle(),
                                          host.c_str())) {
                throw std::runtime_error("WebSocket failed to set TLS SNI host name");
            }

            ws_ssl_->next_layer().handshake(boost::asio::ssl::stream_base::client, ec);
            if (ec) {
                throw std::runtime_error("WebSocket TLS handshake failed: " + ec.message());
            }

            boost::beast::get_lowest_layer(*ws_ssl_).expires_never();
        } else {
            ws_plain_ = std::make_unique<PlainWebSocket>(*strand_);

            auto& lowest = boost::beast::get_lowest_layer(*ws_plain_);
            lowest.expires_after(std::chrono::seconds(15));
            lowest.connect(results, ec);
            if (ec) {
                throw std::runtime_error("WebSocket TCP connect failed: " + ec.message());
            }
            lowest.expires_never();
        }

        const std::string host_header =
            (port == "443" || port == "80") ? host : (host + ":" + port);

        if (ws_ssl_) {
            auto& ws = *ws_ssl_;
            ws.set_option(
                boost::beast::websocket::stream_base::timeout::suggested(
                    boost::beast::role_type::client));
            ws.set_option(boost::beast::websocket::stream_base::decorator(
                [](boost::beast::websocket::request_type& req) {
                    req.set(boost::beast::http::field::user_agent,
                            "discord-ext-voice/0.1.0");
                }));
            ws.read_message_max(0);
            boost::beast::websocket::response_type res;
            ws.handshake(res, host_header, target, ec);
            if (ec) {
                throw std::runtime_error(
                    "WebSocket handshake failed: " + ec.message() +
                    " (HTTP " + std::to_string(res.result_int()) + " " +
                    std::string(res.reason()) + ")");
            }
        } else {
            auto& ws = *ws_plain_;
            ws.set_option(
                boost::beast::websocket::stream_base::timeout::suggested(
                    boost::beast::role_type::client));
            ws.set_option(boost::beast::websocket::stream_base::decorator(
                [](boost::beast::websocket::request_type& req) {
                    req.set(boost::beast::http::field::user_agent,
                            "discord-ext-voice/0.1.0");
                }));
            ws.read_message_max(0);
            boost::beast::websocket::response_type res;
            ws.handshake(res, host_header, target, ec);
            if (ec) {
                throw std::runtime_error(
                    "WebSocket handshake failed: " + ec.message() +
                    " (HTTP " + std::to_string(res.result_int()) + " " +
                    std::string(res.reason()) + ")");
            }
        }

        connected_.store(true);
        close_notified_.store(false);
        write_queue_ = {};
        writing_ = false;
        read_buffer_.consume(read_buffer_.size());

        start_read();
        work_guard_.emplace(io_context_.get_executor());
        io_thread_ = std::thread([this]() {
            io_context_.run();
        });
    } catch (...) {
        close();
        throw;
    }
}

void VoiceWebSocket::send_text(const std::string& text) {
    if (!connected_.load()) {
        throw std::runtime_error("WebSocket is not connected");
    }

    OutgoingMessage message{text, false};
    auto strand = *strand_;
    boost::asio::post(strand,
                      [this, msg = std::move(message)]() mutable {
                          if (!connected_.load()) {
                              return;
                          }
                          write_queue_.push(std::move(msg));
                          if (!writing_) {
                              do_write();
                          }
                      });
}

void VoiceWebSocket::send_binary(const std::vector<uint8_t>& data) {
    if (!connected_.load()) {
        throw std::runtime_error("WebSocket is not connected");
    }

    std::string payload;
    if (!data.empty()) {
        payload.assign(reinterpret_cast<const char*>(data.data()), data.size());
    }

    OutgoingMessage message{std::move(payload), true};
    auto strand = *strand_;
    boost::asio::post(strand,
                      [this, msg = std::move(message)]() mutable {
                          if (!connected_.load()) {
                              return;
                          }
                          write_queue_.push(std::move(msg));
                          if (!writing_) {
                              do_write();
                          }
                      });
}

void VoiceWebSocket::close(uint16_t code, const std::string& reason) {
    (void)code;
    (void)reason;

    connected_.store(false);

    if (io_thread_.joinable() && strand_.has_value()) {
        boost::asio::post(*strand_, [this]() {
            close_lowest_layer();
            io_context_.stop();
        });
    } else {
        close_lowest_layer();
        io_context_.stop();
    }

    if (work_guard_) {
        work_guard_.reset();
    }

    if (io_thread_.joinable()) {
        if (io_thread_.get_id() == std::this_thread::get_id()) {
            io_thread_.detach();
        } else {
            io_thread_.join();
        }
    }

    ws_ssl_.reset();
    ws_plain_.reset();
    ssl_ctx_.reset();

    write_queue_ = {};
    writing_ = false;
    read_buffer_.consume(read_buffer_.size());
}

bool VoiceWebSocket::is_connected() const {
    return connected_.load();
}

void VoiceWebSocket::close_lowest_layer() {
    boost::system::error_code ec;

    if (ws_ssl_) {
        auto& socket = boost::beast::get_lowest_layer(*ws_ssl_).socket();
        socket.cancel(ec);
        ec.clear();
        socket.shutdown(Tcp::socket::shutdown_both, ec);
        ec.clear();
        socket.close(ec);
    } else if (ws_plain_) {
        auto& socket = boost::beast::get_lowest_layer(*ws_plain_).socket();
        socket.cancel(ec);
        ec.clear();
        socket.shutdown(Tcp::socket::shutdown_both, ec);
        ec.clear();
        socket.close(ec);
    }
}

void VoiceWebSocket::start_read() {
    auto strand = *strand_;
    boost::asio::post(strand, [this]() {
        do_read();
    });
}

void VoiceWebSocket::do_read() {
    if (!connected_.load()) {
        return;
    }

    auto handler = [this](boost::beast::error_code ec, std::size_t) {
        if (ec) {
            connected_.store(false);
            int code = 1006;
            std::string reason = ec.message();
            const auto& cr = ws_ssl_ ? ws_ssl_->reason() : ws_plain_->reason();
            if (cr.code != boost::beast::websocket::close_code::none) {
                code = static_cast<int>(cr.code);
                if (!cr.reason.empty()) {
                    reason = std::string(cr.reason);
                }
            } else if (ec == boost::beast::websocket::error::closed) {
                code = 1000;
            }
            notify_close(code, std::move(reason));
            return;
        }

        bool is_binary = false;
        if (ws_ssl_) {
            is_binary = ws_ssl_->got_binary();
        } else if (ws_plain_) {
            is_binary = ws_plain_->got_binary();
        }

        if (is_binary) {
            const size_t size = read_buffer_.size();
            std::vector<uint8_t> bytes(size);
            if (size > 0) {
                boost::asio::buffer_copy(boost::asio::buffer(bytes),
                                         read_buffer_.data());
            }
            read_buffer_.consume(size);
            invoke_binary(std::move(bytes));
        } else {
            std::string payload =
                boost::beast::buffers_to_string(read_buffer_.data());
            read_buffer_.consume(read_buffer_.size());
            invoke_text(std::move(payload));
        }

        if (!connected_.load()) {
            return;
        }
        do_read();
    };

    auto strand = *strand_;
    if (ws_ssl_) {
        ws_ssl_->async_read(read_buffer_,
                            boost::asio::bind_executor(strand, std::move(handler)));
    } else if (ws_plain_) {
        ws_plain_->async_read(read_buffer_,
                              boost::asio::bind_executor(strand, std::move(handler)));
    }
}

void VoiceWebSocket::do_write() {
    if (!connected_.load() || write_queue_.empty()) {
        writing_ = false;
        return;
    }

    writing_ = true;
    OutgoingMessage& message = write_queue_.front();

    auto handler = boost::asio::bind_executor(
        *strand_,
        [this](boost::beast::error_code ec, std::size_t) {
            if (ec) {
                writing_ = false;
                write_queue_ = {};
                if (ec != boost::asio::error::operation_aborted) {
                    connected_.store(false);
                    notify_close(1006, ec.message());
                }
                return;
            }

            if (!write_queue_.empty()) {
                write_queue_.pop();
            }
            writing_ = false;
            do_write();
        });

    if (ws_ssl_) {
        ws_ssl_->binary(message.is_binary);
        ws_ssl_->async_write(boost::asio::buffer(message.data), std::move(handler));
    } else if (ws_plain_) {
        ws_plain_->binary(message.is_binary);
        ws_plain_->async_write(boost::asio::buffer(message.data), std::move(handler));
    } else {
        writing_ = false;
    }
}

void VoiceWebSocket::invoke_text(std::string text) {
    TextCallback cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = on_text_;
    }
    if (cb) {
        cb(std::move(text));
    }
}

void VoiceWebSocket::invoke_binary(std::vector<uint8_t> data) {
    BinaryCallback cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = on_binary_;
    }
    if (cb) {
        cb(std::move(data));
    }
}

void VoiceWebSocket::notify_close(int code, std::string reason) {
    if (close_notified_.exchange(true)) {
        return;
    }

    CloseCallback cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = on_close_;
    }
    if (cb) {
        cb(code, std::move(reason));
    }
}

}  // namespace discord_ext_voice
