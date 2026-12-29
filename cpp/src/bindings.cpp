#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/functional.h>
#include <sodium.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "discord_ext_voice/rtp_crypto.hpp"
#include "discord_ext_voice/dave_manager.hpp"
#include "discord_ext_voice/audio_decoder.hpp"
#include "discord_ext_voice/audio_recorder.hpp"
#include "discord_ext_voice/voice_engine.hpp"
#include "discord_ext_voice/voice_gateway.hpp"
#include "discord_ext_voice/voice_websocket.hpp"

namespace py = pybind11;
using namespace discord_ext_voice;

namespace {

struct PyFunctionDeleter {
    void operator()(py::function* p) const noexcept {
        if (p) {
            if (Py_IsInitialized()) {
                py::gil_scoped_acquire gil;
                delete p;
            }
            // else leak on interpreter shutdown to avoid crash
        }
    }
};

std::shared_ptr<py::function> wrap_optional_function(
    const std::optional<py::function>& fn) {
    if (!fn.has_value() || !*fn) {
        return nullptr;
    }
    return std::shared_ptr<py::function>(new py::function(*fn),
                                         PyFunctionDeleter{});
}

std::vector<uint8_t> bytes_to_vector(const py::bytes& b) {
    char* buffer = nullptr;
    Py_ssize_t length = 0;
    if (PyBytes_AsStringAndSize(b.ptr(), &buffer, &length) != 0) {
        throw py::error_already_set();
    }
    const auto* begin = reinterpret_cast<const uint8_t*>(buffer);
    return std::vector<uint8_t>(begin, begin + length);
}

const uint8_t* data_ptr(const std::vector<uint8_t>& v) {
    static const uint8_t empty = 0;
    return v.empty() ? &empty : v.data();
}

py::bytes vector_to_bytes(const std::vector<uint8_t>& v) {
    static const char empty = '\0';
    const char* ptr =
        v.empty() ? &empty : reinterpret_cast<const char*>(v.data());
    return py::bytes(ptr, v.size());
}

py::bytes pcm_to_bytes(const std::vector<int16_t>& pcm) {
    static const char empty = '\0';
    const char* ptr =
        pcm.empty() ? &empty : reinterpret_cast<const char*>(pcm.data());
    return py::bytes(ptr, pcm.size() * sizeof(int16_t));
}

template <typename T>
py::list vector_to_list(const std::vector<T>& values) {
    py::list result;
    for (const auto& value : values) {
        result.append(py::cast(value));
    }
    return result;
}

PcmCallback make_pcm_callback(const std::shared_ptr<py::function>& fn) {
    if (!fn) {
        return {};
    }
    return [fn](uint64_t user_id,
                uint32_t ssrc,
                std::vector<int16_t> pcm,
                uint32_t rtp_timestamp) {
        if (!Py_IsInitialized()) {
            return;
        }
        py::gil_scoped_acquire gil;
        try {
            (*fn)(py::int_(user_id), py::int_(ssrc), pcm_to_bytes(pcm),
                  py::int_(rtp_timestamp));
        } catch (py::error_already_set& e) {
            e.discard_as_unraisable(__func__);
        }
    };
}

VoiceEngine::FinishCallback make_finish_callback(
    const std::shared_ptr<py::function>& fn) {
    if (!fn) {
        return {};
    }
    return [fn](std::optional<std::string> error) {
        if (!Py_IsInitialized()) {
            return;
        }
        py::gil_scoped_acquire gil;
        try {
            if (error.has_value()) {
                (*fn)(py::str(*error));
            } else {
                (*fn)(py::none());
            }
        } catch (py::error_already_set& e) {
            e.discard_as_unraisable(__func__);
        }
    };
}

VoiceEngine::SpeakingCallback make_speaking_callback(
    const std::shared_ptr<py::function>& fn) {
    if (!fn) {
        return {};
    }
    return [fn](bool speaking) {
        if (!Py_IsInitialized()) {
            return;
        }
        py::gil_scoped_acquire gil;
        try {
            (*fn)(py::bool_(speaking));
        } catch (py::error_already_set& e) {
            e.discard_as_unraisable(__func__);
        }
    };
}

VoiceWebSocket::TextCallback make_text_callback(
    const std::shared_ptr<py::function>& fn) {
    if (!fn) {
        return {};
    }
    return [fn](std::string text) {
        if (!Py_IsInitialized()) {
            return;
        }
        py::gil_scoped_acquire gil;
        try {
            (*fn)(py::str(text));
        } catch (py::error_already_set& e) {
            e.discard_as_unraisable(__func__);
        }
    };
}

VoiceWebSocket::BinaryCallback make_binary_callback(
    const std::shared_ptr<py::function>& fn) {
    if (!fn) {
        return {};
    }
    return [fn](std::vector<uint8_t> data) {
        if (!Py_IsInitialized()) {
            return;
        }
        py::gil_scoped_acquire gil;
        try {
            (*fn)(vector_to_bytes(data));
        } catch (py::error_already_set& e) {
            e.discard_as_unraisable(__func__);
        }
    };
}

VoiceWebSocket::CloseCallback make_close_callback(
    const std::shared_ptr<py::function>& fn) {
    if (!fn) {
        return {};
    }
    return [fn](int code, std::string reason) {
        if (!Py_IsInitialized()) {
            return;
        }
        py::gil_scoped_acquire gil;
        try {
            (*fn)(py::int_(code), py::str(reason));
        } catch (py::error_already_set& e) {
            e.discard_as_unraisable(__func__);
        }
    };
}

std::array<uint8_t, 32> parse_secret_key(const py::bytes& key,
                                         const std::string& mode,
                                         EncryptionMode& out_mode) {
    std::vector<uint8_t> key_bytes = bytes_to_vector(key);
    if (key_bytes.size() != 32) {
        throw py::value_error("secret key must be exactly 32 bytes");
    }
    auto parsed = encryption_mode_from_string(mode);
    if (!parsed.has_value()) {
        throw py::value_error("invalid encryption mode: " + mode);
    }
    std::array<uint8_t, 32> result{};
    std::copy(key_bytes.begin(), key_bytes.end(), result.begin());
    out_mode = *parsed;
    return result;
}

}  // namespace

PYBIND11_MODULE(_native, m) {
    if (!ensure_sodium_init()) {
        throw std::runtime_error("failed to initialize libsodium");
    }

    m.def("dave_max_supported_protocol_version", []() -> int {
        return static_cast<int>(DaveManager::max_supported_protocol_version());
    });

    m.def("supported_encryption_modes", []() {
        py::list modes;
        modes.append("aead_xchacha20_poly1305_rtpsize");
        if (crypto_aead_aes256gcm_is_available() != 0) {
            modes.append("aead_aes256_gcm_rtpsize");
        }
        return modes;
    });

    py::class_<RtpCrypto>(m, "RtpCrypto")
        .def(py::init<>())
        .def("set_secret_key",
             [](RtpCrypto& self, py::bytes key, const std::string& mode) {
                 EncryptionMode parsed_mode{};
                 auto key_array = parse_secret_key(key, mode, parsed_mode);
                 self.set_secret_key(key_array, parsed_mode);
             },
             py::arg("key"), py::arg("mode"))
        .def("is_ready", &RtpCrypto::is_ready)
        .def("encrypt_packet",
             [](RtpCrypto& self,
                uint16_t sequence,
                uint32_t timestamp,
                uint32_t ssrc,
                py::bytes payload) -> py::bytes {
                 std::vector<uint8_t> input = bytes_to_vector(payload);
                 std::vector<uint8_t> output;
                 {
                     py::gil_scoped_release release;
                     output = self.encrypt_packet(sequence, timestamp, ssrc,
                                                  data_ptr(input),
                                                  input.size());
                 }
                 return vector_to_bytes(output);
             },
             py::arg("sequence"), py::arg("timestamp"), py::arg("ssrc"),
             py::arg("payload"))
        .def("decrypt_packet",
             [](const RtpCrypto& self, py::bytes data) -> py::object {
                 std::vector<uint8_t> input = bytes_to_vector(data);
                 std::optional<RtpPacket> packet;
                 {
                     py::gil_scoped_release release;
                     packet = self.decrypt_packet(data_ptr(input), input.size());
                 }
                 if (!packet.has_value()) {
                     return py::none();
                 }
                 py::dict result;
                 result["sequence"] = packet->sequence;
                 result["timestamp"] = packet->timestamp;
                 result["ssrc"] = packet->ssrc;
                 result["payload_type"] = packet->payload_type;
                 result["payload"] = vector_to_bytes(packet->payload);
                 return result;
             },
             py::arg("data"));

    py::class_<DaveManager>(m, "DaveManager")
        .def(py::init<>())
        .def("init_session",
             [](DaveManager& self, uint16_t protocol_version, uint64_t group_id,
                uint64_t self_user_id) {
                 py::gil_scoped_release release;
                 self.init_session(protocol_version, group_id, self_user_id);
             },
             py::arg("protocol_version"), py::arg("group_id"),
             py::arg("self_user_id"))
        .def("reset_session",
             [](DaveManager& self) {
                 py::gil_scoped_release release;
                 self.reset_session();
             })
        .def("get_protocol_version",
             [](const DaveManager& self) -> int {
                 return static_cast<int>(self.get_protocol_version());
             })
        .def("set_external_sender",
             [](DaveManager& self, py::bytes data) {
                 std::vector<uint8_t> bytes = bytes_to_vector(data);
                 py::gil_scoped_release release;
                 self.set_external_sender(bytes);
             },
             py::arg("data"))
        .def("add_recognized_user", &DaveManager::add_recognized_user,
             py::arg("user_id"))
        .def("remove_recognized_user", &DaveManager::remove_recognized_user,
             py::arg("user_id"))
        .def("get_marshalled_key_package",
             [](DaveManager& self) -> py::bytes {
                 std::vector<uint8_t> result;
                 {
                     py::gil_scoped_release release;
                     result = self.get_marshalled_key_package();
                 }
                 return vector_to_bytes(result);
             })
        .def("process_proposals",
             [](DaveManager& self, py::bytes proposals) -> py::bytes {
                 std::vector<uint8_t> input = bytes_to_vector(proposals);
                 std::vector<uint8_t> output;
                 {
                     py::gil_scoped_release release;
                     output = self.process_proposals(input);
                 }
                 return vector_to_bytes(output);
             },
             py::arg("proposals"))
        .def("process_commit",
             [](DaveManager& self, py::bytes commit) {
                 std::vector<uint8_t> input = bytes_to_vector(commit);
                 DaveManager::CommitOutcome outcome;
                 {
                     py::gil_scoped_release release;
                     outcome = self.process_commit(input);
                 }
                 return py::make_tuple(outcome.failed, outcome.ignored,
                                       vector_to_list(outcome.roster_ids));
             },
             py::arg("commit"))
        .def("process_welcome",
             [](DaveManager& self, py::bytes welcome) {
                 std::vector<uint8_t> input = bytes_to_vector(welcome);
                 std::vector<uint64_t> roster;
                 {
                     py::gil_scoped_release release;
                     roster = self.process_welcome(input);
                 }
                 return vector_to_list(roster);
             },
             py::arg("welcome"))
        .def("setup_encryptor",
             [](DaveManager& self, uint64_t user_id, uint32_t ssrc) {
                 py::gil_scoped_release release;
                 self.setup_encryptor(user_id, ssrc);
             },
             py::arg("user_id"), py::arg("ssrc"))
        .def("setup_decryptor",
             [](DaveManager& self, uint64_t user_id) {
                 py::gil_scoped_release release;
                 self.setup_decryptor(user_id);
             },
             py::arg("user_id"))
        .def("remove_decryptor",
             [](DaveManager& self, uint64_t user_id) {
                 py::gil_scoped_release release;
                 self.remove_decryptor(user_id);
             },
             py::arg("user_id"))
        .def("set_passthrough_mode",
             [](DaveManager& self, bool enabled) {
                 py::gil_scoped_release release;
                 self.set_passthrough_mode(enabled);
             },
             py::arg("enabled"))
        .def("is_passthrough_mode", &DaveManager::is_passthrough_mode)
        .def("encrypt_audio",
             [](DaveManager& self, uint32_t ssrc,
                py::bytes opus_data) -> py::bytes {
                 std::vector<uint8_t> input = bytes_to_vector(opus_data);
                 std::vector<uint8_t> output;
                 {
                     py::gil_scoped_release release;
                     output = self.encrypt_audio(ssrc, data_ptr(input),
                                                 input.size());
                 }
                 return vector_to_bytes(output);
             },
             py::arg("ssrc"), py::arg("opus_data"))
        .def("decrypt_audio",
             [](DaveManager& self, uint64_t user_id,
                py::bytes encrypted_data) -> py::object {
                 std::vector<uint8_t> input = bytes_to_vector(encrypted_data);
                 std::optional<std::vector<uint8_t>> output;
                 {
                     py::gil_scoped_release release;
                     output = self.decrypt_audio(user_id, data_ptr(input),
                                                 input.size());
                 }
                 if (!output.has_value()) {
                     return py::none();
                 }
                 return vector_to_bytes(*output);
             },
             py::arg("user_id"), py::arg("encrypted_data"));

    py::class_<AudioSourceDecoder>(m, "AudioSourceDecoder")
        .def(py::init<>())
        .def("open_file",
             [](AudioSourceDecoder& self, const std::string& path_or_url,
                const std::map<std::string, std::string>& av_options,
                int bitrate) {
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = self.open_file(path_or_url, av_options, bitrate);
                 }
                 return ok;
             },
             py::arg("path_or_url"),
             py::arg("av_options") = std::map<std::string, std::string>{},
             py::arg("bitrate") = 128000)
        .def("open_pcm_stream",
             [](AudioSourceDecoder& self, int bitrate) {
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = self.open_pcm_stream(bitrate);
                 }
                 return ok;
             },
             py::arg("bitrate") = 128000)
        .def("push_pcm",
             [](AudioSourceDecoder& self, py::bytes data) {
                 std::vector<uint8_t> input = bytes_to_vector(data);
                 self.push_pcm(data_ptr(input), input.size());
             },
             py::arg("pcm"))
        .def("mark_pcm_eof", &AudioSourceDecoder::mark_pcm_eof)
        .def("close",
             [](AudioSourceDecoder& self) {
                 py::gil_scoped_release release;
                 self.close();
             })
        .def("is_open", &AudioSourceDecoder::is_open)
        .def("set_volume", &AudioSourceDecoder::set_volume, py::arg("volume"))
        .def("get_volume", &AudioSourceDecoder::get_volume)
        .def("seek_ms",
             [](AudioSourceDecoder& self, int64_t position_ms) {
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = self.seek_ms(position_ms);
                 }
                 return ok;
             },
             py::arg("position_ms"))
        .def("read_opus_frame",
             [](AudioSourceDecoder& self) -> py::object {
                 std::optional<std::vector<uint8_t>> frame;
                 {
                     py::gil_scoped_release release;
                     frame = self.read_opus_frame();
                 }
                 if (!frame.has_value()) {
                     return py::none();
                 }
                 return vector_to_bytes(*frame);
             });

    py::class_<AudioRecorder>(m, "AudioRecorder")
        .def(py::init<>())
        .def("start_per_user_wav",
             [](AudioRecorder& self, const std::string& output_dir) {
                 py::gil_scoped_release release;
                 self.start_per_user_wav(output_dir);
             },
             py::arg("output_dir"))
        .def("start_mixed_wav",
             [](AudioRecorder& self, const std::string& output_path) {
                 py::gil_scoped_release release;
                 self.start_mixed_wav(output_path);
             },
             py::arg("output_path"))
        .def("set_pcm_callback",
             [](AudioRecorder& self,
                const std::optional<py::function>& callback) {
                 auto fn = wrap_optional_function(callback);
                 self.set_pcm_callback(make_pcm_callback(fn));
             },
             py::arg("callback") = py::none())
        .def("stop",
             [](AudioRecorder& self) {
                 py::gil_scoped_release release;
                 self.stop();
             })
        .def("is_recording", &AudioRecorder::is_recording)
        .def("get_output_files",
             [](const AudioRecorder& self) {
                 return vector_to_list(self.get_output_files());
             })
        .def("push_opus_packet",
             [](AudioRecorder& self, uint64_t user_id, uint32_t ssrc,
                py::bytes opus_data, uint32_t rtp_timestamp) {
                 std::vector<uint8_t> input = bytes_to_vector(opus_data);
                 py::gil_scoped_release release;
                 self.push_opus_packet(user_id, ssrc, data_ptr(input),
                                       input.size(), rtp_timestamp);
             },
             py::arg("user_id"), py::arg("ssrc"), py::arg("opus_data"),
             py::arg("rtp_timestamp"));

    py::class_<VoiceEngine>(m, "VoiceEngine")
        .def(py::init<>())
        .def("connect_udp",
             [](VoiceEngine& self, const std::string& host, uint16_t port,
                uint32_t ssrc) {
                 std::pair<std::string, uint16_t> result;
                 {
                     py::gil_scoped_release release;
                     result = self.connect_udp(host, port, ssrc);
                 }
                 return py::make_tuple(result.first, result.second);
             },
             py::arg("host"), py::arg("port"), py::arg("ssrc"))
        .def("disconnect",
             [](VoiceEngine& self) {
                 self.set_pcm_callback(nullptr);
                 self.set_speaking_callback(nullptr);
                 py::gil_scoped_release release;
                 self.disconnect();
             })
        .def("is_connected", &VoiceEngine::is_connected)
        .def("set_secret_key",
             [](VoiceEngine& self, py::bytes key, const std::string& mode) {
                 EncryptionMode parsed_mode{};
                 auto key_array = parse_secret_key(key, mode, parsed_mode);
                 py::gil_scoped_release release;
                 self.set_secret_key(key_array, parsed_mode);
             },
             py::arg("key"), py::arg("mode"))
        .def("register_ssrc",
             [](VoiceEngine& self, uint32_t ssrc, uint64_t user_id) {
                 py::gil_scoped_release release;
                 self.register_ssrc(ssrc, user_id);
             },
             py::arg("ssrc"), py::arg("user_id"))
        .def("unregister_user",
             [](VoiceEngine& self, uint64_t user_id) {
                 py::gil_scoped_release release;
                 self.unregister_user(user_id);
             },
             py::arg("user_id"))
        .def("dave", &VoiceEngine::dave,
             py::return_value_policy::reference_internal)
        .def("play_file",
             [](VoiceEngine& self, const std::string& path_or_url,
                const std::map<std::string, std::string>& av_options,
                int bitrate, float volume,
                const std::optional<py::function>& on_finish) {
                 auto fn = wrap_optional_function(on_finish);
                 auto callback = make_finish_callback(fn);
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = self.play_file(path_or_url, av_options, bitrate,
                                         volume, std::move(callback));
                 }
                 return ok;
             },
             py::arg("path_or_url"),
             py::arg("av_options") = std::map<std::string, std::string>{},
             py::arg("bitrate") = 128000, py::arg("volume") = 1.0f,
             py::arg("on_finish") = py::none())
        .def("play_pcm_stream",
             [](VoiceEngine& self, int bitrate, float volume,
                const std::optional<py::function>& on_finish) {
                 auto fn = wrap_optional_function(on_finish);
                 auto callback = make_finish_callback(fn);
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = self.play_pcm_stream(bitrate, volume,
                                               std::move(callback));
                 }
                 return ok;
             },
             py::arg("bitrate") = 128000, py::arg("volume") = 1.0f,
             py::arg("on_finish") = py::none())
        .def("push_pcm",
             [](VoiceEngine& self, py::bytes data) {
                 std::vector<uint8_t> input = bytes_to_vector(data);
                 self.push_pcm(data_ptr(input), input.size());
             },
             py::arg("pcm"))
        .def("mark_pcm_eof", &VoiceEngine::mark_pcm_eof)
        .def("pause", &VoiceEngine::pause)
        .def("resume", &VoiceEngine::resume)
        .def("stop_playback",
             [](VoiceEngine& self) {
                 py::gil_scoped_release release;
                 self.stop_playback();
             })
        .def("is_playing", &VoiceEngine::is_playing)
        .def("is_paused", &VoiceEngine::is_paused)
        .def("set_volume", &VoiceEngine::set_volume, py::arg("volume"))
        .def("get_volume", &VoiceEngine::get_volume)
        .def("seek_ms",
             [](VoiceEngine& self, int64_t position_ms) {
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = self.seek_ms(position_ms);
                 }
                 return ok;
             },
             py::arg("position_ms"))
        .def("send_opus_frame",
             [](VoiceEngine& self, py::bytes opus_data) {
                 std::vector<uint8_t> input = bytes_to_vector(opus_data);
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = self.send_opus_frame(data_ptr(input), input.size());
                 }
                 return ok;
             },
             py::arg("opus_data"))
        .def("start_recording_per_user_wav",
             [](VoiceEngine& self, const std::string& output_dir) {
                 py::gil_scoped_release release;
                 self.start_recording_per_user_wav(output_dir);
             },
             py::arg("output_dir"))
        .def("start_recording_mixed_wav",
             [](VoiceEngine& self, const std::string& output_path) {
                 py::gil_scoped_release release;
                 self.start_recording_mixed_wav(output_path);
             },
             py::arg("output_path"))
        .def("set_pcm_callback",
             [](VoiceEngine& self,
                const std::optional<py::function>& callback) {
                 auto fn = wrap_optional_function(callback);
                 self.set_pcm_callback(make_pcm_callback(fn));
             },
             py::arg("callback") = py::none())
        .def("stop_recording",
             [](VoiceEngine& self) {
                 std::vector<std::string> files;
                 {
                     py::gil_scoped_release release;
                     files = self.stop_recording();
                 }
                 return vector_to_list(files);
             })
        .def("is_recording", &VoiceEngine::is_recording)
        .def("set_speaking_callback",
             [](VoiceEngine& self,
                const std::optional<py::function>& callback) {
                 auto fn = wrap_optional_function(callback);
                 self.set_speaking_callback(make_speaking_callback(fn));
             },
             py::arg("callback") = py::none())
        .def("get_stats",
             [](const VoiceEngine& self) {
                 auto stats = self.get_stats();
                 py::dict result;
                 result["packets_sent"] = stats.packets_sent;
                 result["packets_received"] = stats.packets_received;
                 result["packets_decrypted"] = stats.packets_decrypted;
                 result["decrypt_errors"] = stats.decrypt_errors;
                 return result;
             });

    py::class_<VoiceGateway>(m, "VoiceGateway")
        .def(py::init<VoiceEngine&, uint64_t, uint64_t, uint64_t, std::string,
                      std::string, std::string, bool, std::string>(),
             py::arg("engine"), py::arg("server_id"), py::arg("user_id"),
             py::arg("channel_id"), py::arg("session_id"), py::arg("token"),
             py::arg("endpoint"), py::arg("verify_ssl") = true,
             py::arg("ca_file") = "",
             py::keep_alive<1, 2>())
        .def("connect",
             [](VoiceGateway& self) {
                 py::gil_scoped_release release;
                 self.connect();
             })
        .def("wait_ready",
             [](VoiceGateway& self, double timeout) {
                 py::gil_scoped_release release;
                 self.wait_ready(timeout);
             },
             py::arg("timeout") = 30.0)
        .def("close",
             [](VoiceGateway& self) {
                 py::gil_scoped_release release;
                 self.close();
             })
        .def("send_speaking",
             [](VoiceGateway& self, bool speaking) {
                 py::gil_scoped_release release;
                 self.send_speaking(speaking);
             },
             py::arg("speaking"))
        .def("send_speaking",
             [](VoiceGateway& self, bool speaking, uint32_t ssrc) {
                 py::gil_scoped_release release;
                 self.send_speaking(speaking, ssrc);
             },
             py::arg("speaking"), py::arg("ssrc"))
        .def_property_readonly("ready", &VoiceGateway::is_ready)
        .def_property_readonly("closed", &VoiceGateway::is_closed)
        .def_property_readonly("latency", &VoiceGateway::latency)
        .def_property_readonly("ssrc", &VoiceGateway::ssrc)
        .def_property_readonly("seq", &VoiceGateway::seq)
        .def_property_readonly("encryption_mode",
                               &VoiceGateway::encryption_mode)
        .def_property_readonly("dave_protocol_version",
                               &VoiceGateway::dave_protocol_version);

    py::class_<VoiceWebSocket>(m, "VoiceWebSocket")
        .def(py::init<>())
        .def("set_on_text",
             [](VoiceWebSocket& self,
                const std::optional<py::function>& callback) {
                 auto fn = wrap_optional_function(callback);
                 self.set_on_text(make_text_callback(fn));
             },
             py::arg("callback") = py::none())
        .def("set_on_binary",
             [](VoiceWebSocket& self,
                const std::optional<py::function>& callback) {
                 auto fn = wrap_optional_function(callback);
                 self.set_on_binary(make_binary_callback(fn));
             },
             py::arg("callback") = py::none())
        .def("set_on_close",
             [](VoiceWebSocket& self,
                const std::optional<py::function>& callback) {
                 auto fn = wrap_optional_function(callback);
                 self.set_on_close(make_close_callback(fn));
             },
             py::arg("callback") = py::none())
        .def("connect",
             [](VoiceWebSocket& self, const std::string& host,
                const std::string& port, const std::string& target,
                bool use_ssl, bool verify_ssl, const std::string& ca_file) {
                 py::gil_scoped_release release;
                 self.connect(host, port, target, use_ssl, verify_ssl, ca_file);
             },
             py::arg("host"), py::arg("port") = "443",
             py::arg("target") = "/?v=8", py::arg("use_ssl") = true,
             py::arg("verify_ssl") = true, py::arg("ca_file") = "")
        .def("send_text",
             [](VoiceWebSocket& self, const std::string& text) {
                 py::gil_scoped_release release;
                 self.send_text(text);
             },
             py::arg("text"))
        .def("send_binary",
             [](VoiceWebSocket& self, py::bytes data) {
                 std::vector<uint8_t> input = bytes_to_vector(data);
                 py::gil_scoped_release release;
                 self.send_binary(input);
             },
             py::arg("data"))
        .def("close",
             [](VoiceWebSocket& self, uint16_t code,
                const std::string& reason) {
                 self.set_on_text(nullptr);
                 self.set_on_binary(nullptr);
                 self.set_on_close(nullptr);
                 py::gil_scoped_release release;
                 self.close(code, reason);
             },
             py::arg("code") = 1000, py::arg("reason") = "")
        .def("is_connected", &VoiceWebSocket::is_connected);
}
