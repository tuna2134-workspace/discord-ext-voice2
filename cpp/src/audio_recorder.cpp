#include "discord_ext_voice/audio_recorder.hpp"

#include "discord_ext_voice/audio_decoder.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>

#include <opus/opus.h>

namespace discord_ext_voice {

namespace {

constexpr uint16_t kWavChannels = 2;
constexpr uint32_t kWavSampleRate = 48000;
constexpr uint16_t kWavBitsPerSample = 16;

void put_u16(uint8_t* dst, uint16_t value) {
    dst[0] = static_cast<uint8_t>(value & 0xFFu);
    dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
}

void put_u32(uint8_t* dst, uint32_t value) {
    dst[0] = static_cast<uint8_t>(value & 0xFFu);
    dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

}  // namespace

WavWriter::~WavWriter() {
    close();
}

void WavWriter::write_header(uint32_t data_bytes) {
    if (!file_) {
        return;
    }

    uint8_t header[44] = {};
    const uint32_t riff_size = 36u + data_bytes;
    const uint16_t block_align = static_cast<uint16_t>(kWavChannels * (kWavBitsPerSample / 8));
    const uint32_t byte_rate = kWavSampleRate * static_cast<uint32_t>(block_align);

    std::memcpy(header + 0, "RIFF", 4);
    put_u32(header + 4, riff_size);
    std::memcpy(header + 8, "WAVE", 4);
    std::memcpy(header + 12, "fmt ", 4);
    put_u32(header + 16, 16);
    put_u16(header + 20, 1);  // PCM
    put_u16(header + 22, kWavChannels);
    put_u32(header + 24, kWavSampleRate);
    put_u32(header + 28, byte_rate);
    put_u16(header + 32, block_align);
    put_u16(header + 34, kWavBitsPerSample);
    std::memcpy(header + 36, "data", 4);
    put_u32(header + 40, data_bytes);

    std::fseek(file_, 0, SEEK_SET);
    std::fwrite(header, 1, sizeof(header), file_);
}

bool WavWriter::open(const std::string& path) {
    close();

    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) {
        return false;
    }
    file_ = file;
    path_ = path;
    data_bytes_ = 0;
    io_buf_.resize(65536);
    std::setvbuf(file_, io_buf_.data(), _IOFBF, io_buf_.size());
    write_header(0);
    if (std::ferror(file_)) {
        std::fclose(file_);
        file_ = nullptr;
        path_.clear();
        return false;
    }
    return true;
}

void WavWriter::write(const int16_t* data, size_t sample_count) {
    if (!file_ || !data || sample_count == 0) {
        return;
    }

    const uint64_t byte_count = static_cast<uint64_t>(sample_count) * sizeof(int16_t);
    const uint64_t max_data_bytes =
        static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) - 36u;
    if (byte_count > max_data_bytes - data_bytes_) {
        return;
    }

    if (std::fwrite(data, sizeof(int16_t), sample_count, file_) != sample_count) {
        return;
    }
    data_bytes_ += static_cast<uint32_t>(byte_count);
}

void WavWriter::close() {
    if (!file_) {
        return;
    }
    write_header(data_bytes_);
    std::fflush(file_);
    std::fclose(file_);
    file_ = nullptr;
    data_bytes_ = 0;
    path_.clear();
}

bool WavWriter::is_open() const {
    return file_ != nullptr;
}

const std::string& WavWriter::path() const {
    return path_;
}

AudioRecorder::~AudioRecorder() {
    stop();
}

void AudioRecorder::start_per_user_wav(const std::string& output_dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_) {
        output_files_.clear();
    }

    std::error_code ec;
    if (!output_dir.empty()) {
        std::filesystem::create_directories(output_dir, ec);
    }

    user_writers_.clear();
    per_user_dir_ = output_dir;
    per_user_enabled_ = true;
    recording_ = true;
}

void AudioRecorder::start_mixed_wav(const std::string& output_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_) {
        output_files_.clear();
    }

    const std::filesystem::path path(output_path);
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    auto writer = std::make_unique<WavWriter>();
    if (!writer->open(output_path)) {
        mixed_writer_.reset();
        mixed_enabled_ = false;
        return;
    }

    mixed_writer_ = std::move(writer);
    mixed_path_ = output_path;
    mixed_enabled_ = true;
    recording_ = true;
    output_files_.push_back(output_path);
}

void AudioRecorder::set_pcm_callback(PcmCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = std::move(cb);
}

void AudioRecorder::stop() {
    std::lock_guard<std::mutex> lock(mutex_);

    flush_mixed_locked();
    close_writers_locked();
    destroy_decoders_locked();
    mix_pending_.clear();

    per_user_enabled_ = false;
    mixed_enabled_ = false;
    recording_ = false;
    callback_ = nullptr;
    per_user_dir_.clear();
    mixed_path_.clear();
}

bool AudioRecorder::is_recording() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return recording_ || static_cast<bool>(callback_);
}

std::vector<std::string> AudioRecorder::get_output_files() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return output_files_;
}

OpusDecoder* AudioRecorder::get_or_create_decoder_locked(uint64_t key) {
    auto it = decoders_.find(key);
    if (it != decoders_.end()) {
        return it->second;
    }

    int error = 0;
    OpusDecoder* decoder = opus_decoder_create(kWavSampleRate, kWavChannels, &error);
    if (error != OPUS_OK || !decoder) {
        if (decoder) {
            opus_decoder_destroy(decoder);
        }
        return nullptr;
    }
    decoders_[key] = decoder;
    return decoder;
}

void AudioRecorder::destroy_decoders_locked() {
    for (auto& entry : decoders_) {
        if (entry.second) {
            opus_decoder_destroy(entry.second);
        }
    }
    decoders_.clear();
}

WavWriter* AudioRecorder::get_or_create_user_writer_locked(uint64_t key) {
    auto it = user_writers_.find(key);
    if (it != user_writers_.end()) {
        return it->second.get();
    }

    const std::string filename = "user_" + std::to_string(key) + ".wav";
    const std::string path =
        per_user_dir_.empty() ? filename
                              : (std::filesystem::path(per_user_dir_) / filename).string();

    auto writer = std::make_unique<WavWriter>();
    if (!writer->open(path)) {
        return nullptr;
    }
    WavWriter* raw = writer.get();
    user_writers_[key] = std::move(writer);
    output_files_.push_back(path);
    return raw;
}

void AudioRecorder::write_per_user_locked(uint64_t key, const int16_t* pcm, size_t sample_count) {
    if (!pcm || sample_count == 0) {
        return;
    }
    WavWriter* writer = get_or_create_user_writer_locked(key);
    if (writer) {
        writer->write(pcm, sample_count);
    }
}

void AudioRecorder::mix_available_locked(bool flush) {
    if (!mixed_enabled_ || !mixed_writer_ || !mixed_writer_->is_open()) {
        if (flush) {
            mix_pending_.clear();
        }
        return;
    }

    for (;;) {
        for (auto it = mix_pending_.begin(); it != mix_pending_.end();) {
            if (it->second.data.size() - it->second.offset == 0) {
                it = mix_pending_.erase(it);
            } else {
                ++it;
            }
        }
        if (mix_pending_.empty()) {
            break;
        }

        if (!flush) {
            bool all_have_frame = true;
            for (const auto& entry : mix_pending_) {
                if (entry.second.data.size() - entry.second.offset < kFrameSamples) {
                    all_have_frame = false;
                    break;
                }
            }
            if (!all_have_frame) {
                break;
            }
        }

        size_t chunk = kFrameSamples;
        if (flush) {
            size_t max_pending = 0;
            for (const auto& entry : mix_pending_) {
                const size_t available = entry.second.data.size() - entry.second.offset;
                max_pending = std::max(max_pending, available);
            }
            chunk = std::min(kFrameSamples, max_pending);
        }
        if (chunk == 0) {
            break;
        }

        std::vector<int32_t> accumulator(chunk, 0);
        for (const auto& entry : mix_pending_) {
            const PendingMixBuffer& buffer = entry.second;
            const size_t available = buffer.data.size() - buffer.offset;
            const size_t count = std::min(chunk, available);
            for (size_t i = 0; i < count; ++i) {
                accumulator[i] += static_cast<int32_t>(buffer.data[buffer.offset + i]);
            }
        }

        std::vector<int16_t> mixed(chunk, 0);
        for (size_t i = 0; i < chunk; ++i) {
            const int32_t value = std::clamp(accumulator[i], -32768, 32767);
            mixed[i] = static_cast<int16_t>(value);
        }
        mixed_writer_->write(mixed.data(), mixed.size());

        for (auto& entry : mix_pending_) {
            PendingMixBuffer& buffer = entry.second;
            const size_t available = buffer.data.size() - buffer.offset;
            const size_t count = std::min(chunk, available);
            buffer.offset += count;
            if (buffer.offset >= buffer.data.size()) {
                buffer.data.clear();
                buffer.offset = 0;
            } else if (buffer.offset >= 4096) {
                buffer.data.erase(
                    buffer.data.begin(),
                    buffer.data.begin() + static_cast<std::ptrdiff_t>(buffer.offset));
                buffer.offset = 0;
            }
        }
    }
}

void AudioRecorder::flush_mixed_locked() {
    mix_available_locked(true);
}

void AudioRecorder::close_writers_locked() {
    user_writers_.clear();
    if (mixed_writer_) {
        mixed_writer_->close();
        mixed_writer_.reset();
    }
}

void AudioRecorder::push_opus_packet(uint64_t user_id,
                                     uint32_t ssrc,
                                     const uint8_t* opus_data,
                                     size_t len,
                                     uint32_t rtp_timestamp) {
    PcmCallback callback_copy;
    std::vector<int16_t> callback_pcm;
    bool invoke_callback = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!recording_ && !callback_) {
            return;
        }
        if (len > 0 && !opus_data) {
            return;
        }

        const uint64_t key = user_id != 0 ? user_id : static_cast<uint64_t>(ssrc);
        OpusDecoder* decoder = get_or_create_decoder_locked(key);
        if (!decoder) {
            return;
        }

        if (decode_scratch_.size() < kMaxDecodedSamples) {
            decode_scratch_.resize(kMaxDecodedSamples);
        }
        const int decoded_per_channel = opus_decode(
            decoder,
            opus_data,
            static_cast<opus_int32>(len),
            decode_scratch_.data(),
            kMaxOpusFrameSamples,
            0);
        if (decoded_per_channel <= 0) {
            return;
        }

        const size_t decoded_samples =
            static_cast<size_t>(decoded_per_channel) * kChannels;

        if (recording_) {
            if (per_user_enabled_) {
                write_per_user_locked(key, decode_scratch_.data(), decoded_samples);
            }
            if (mixed_enabled_ && mixed_writer_ && mixed_writer_->is_open()) {
                auto& pending = mix_pending_[key];
                pending.data.insert(pending.data.end(),
                                    decode_scratch_.begin(),
                                    decode_scratch_.begin() +
                                        static_cast<std::ptrdiff_t>(decoded_samples));
                mix_available_locked(false);
            }
        }

        if (callback_) {
            callback_copy = callback_;
            callback_pcm.assign(
                decode_scratch_.begin(),
                decode_scratch_.begin() + static_cast<std::ptrdiff_t>(decoded_samples));
            invoke_callback = true;
        }
    }

    if (invoke_callback && callback_copy) {
        callback_copy(user_id, ssrc, std::move(callback_pcm), rtp_timestamp);
    }
}

}  // namespace discord_ext_voice
