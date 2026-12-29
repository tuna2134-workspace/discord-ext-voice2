#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct OpusDecoder;

namespace discord_ext_voice {

using PcmCallback = std::function<void(uint64_t user_id,
                                       uint32_t ssrc,
                                       std::vector<int16_t> pcm,
                                       uint32_t rtp_timestamp)>;

// Minimal RIFF/WAVE writer for 48 kHz, 16-bit signed PCM, 2 channels.
class WavWriter {
public:
    WavWriter() = default;
    ~WavWriter();

    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    bool open(const std::string& path);
    void write(const int16_t* data, size_t sample_count);
    void close();

    bool is_open() const;
    const std::string& path() const;

private:
    void write_header(uint32_t data_bytes);

    std::FILE* file_ = nullptr;
    std::vector<char> io_buf_;
    std::string path_;
    uint32_t data_bytes_ = 0;
};

class AudioRecorder {
public:
    AudioRecorder() = default;
    ~AudioRecorder();

    AudioRecorder(const AudioRecorder&) = delete;
    AudioRecorder& operator=(const AudioRecorder&) = delete;

    // Writes <output_dir>/user_<id>.wav per speaking user.
    void start_per_user_wav(const std::string& output_dir);

    // Mixes active users' 20 ms frames into a single WAV file.
    void start_mixed_wav(const std::string& output_path);

    // Optional real-time callback receiving decoded PCM.
    void set_pcm_callback(PcmCallback cb);

    void stop();
    bool is_recording() const;

    std::vector<std::string> get_output_files() const;

    void push_opus_packet(uint64_t user_id,
                          uint32_t ssrc,
                          const uint8_t* opus_data,
                          size_t len,
                          uint32_t rtp_timestamp);

private:
    static constexpr size_t kChannels = 2;
    static constexpr size_t kFrameSamples = 960 * kChannels;      // int16 values
    static constexpr int kMaxOpusFrameSamples = 5760;             // per channel
    static constexpr size_t kMaxDecodedSamples =
        static_cast<size_t>(kMaxOpusFrameSamples) * kChannels;

    OpusDecoder* get_or_create_decoder_locked(uint64_t key);
    void destroy_decoders_locked();

    WavWriter* get_or_create_user_writer_locked(uint64_t key);
    void write_per_user_locked(uint64_t key, const int16_t* pcm, size_t sample_count);

    void mix_available_locked(bool flush);
    void flush_mixed_locked();
    void close_writers_locked();

    mutable std::mutex mutex_;

    bool recording_ = false;
    bool per_user_enabled_ = false;
    bool mixed_enabled_ = false;
    std::string per_user_dir_;
    std::string mixed_path_;

    PcmCallback callback_;

    std::map<uint64_t, OpusDecoder*> decoders_;
    std::map<uint64_t, std::unique_ptr<WavWriter>> user_writers_;
    std::unique_ptr<WavWriter> mixed_writer_;

    // Per-user decoded PCM waiting to be aligned and mixed.
    struct PendingMixBuffer {
        std::vector<int16_t> data;
        size_t offset = 0;
    };
    std::map<uint64_t, PendingMixBuffer> mix_pending_;

    // Reused decode buffer for incoming Opus packets.
    std::vector<int16_t> decode_scratch_;

    std::vector<std::string> output_files_;
};

}  // namespace discord_ext_voice
