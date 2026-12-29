#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct AVCodecContext;
struct AVFormatContext;
struct AVFrame;
struct AVPacket;
struct OpusEncoder;
struct SwrContext;

namespace discord_ext_voice {

inline constexpr int SAMPLE_RATE = 48000;
inline constexpr int CHANNELS = 2;
inline constexpr int FRAME_SAMPLES = 960;  // 20 ms at 48 kHz
inline constexpr int PCM_FRAME_BYTES = FRAME_SAMPLES * CHANNELS * 2;  // S16

class AudioSourceDecoder {
public:
    AudioSourceDecoder() = default;
    ~AudioSourceDecoder();

    AudioSourceDecoder(const AudioSourceDecoder&) = delete;
    AudioSourceDecoder& operator=(const AudioSourceDecoder&) = delete;
    AudioSourceDecoder(AudioSourceDecoder&&) = delete;
    AudioSourceDecoder& operator=(AudioSourceDecoder&&) = delete;

    // Opens a file path or URL through FFmpeg and prepares it for Opus encoding.
    bool open_file(const std::string& path_or_url,
                   const std::map<std::string, std::string>& av_options = {},
                   int bitrate = 128000);

    // Opens the decoder in raw 48 kHz stereo S16LE PCM queue mode.
    bool open_pcm_stream(int bitrate = 128000);

    // Appends raw 48 kHz stereo S16LE bytes to the PCM queue.
    void push_pcm(const uint8_t* data, size_t len);

    // Signals that no more PCM will be pushed. Any remaining partial frame is
    // zero-padded and emitted once before read calls return std::nullopt.
    void mark_pcm_eof();

    void close();
    bool is_open() const;
    bool is_pcm_waiting() const;

    // 0.0 to 2.0, clamped. Applied to S16 PCM before Opus encoding.
    void set_volume(float volume);
    float get_volume() const;

    // Seeks an FFmpeg-backed source. Returns false for PCM queue sources.
    bool seek_ms(int64_t position_ms);

    // Decodes enough PCM for one 20 ms frame (960 stereo samples), applies
    // volume scaling, and encodes it as an Opus packet.
    std::optional<std::vector<uint8_t>> read_opus_frame();

    // Returns one 20 ms frame of 48 kHz stereo S16 PCM (960 * 2 int16 values)
    // without volume scaling. The final partial frame at EOF is zero-padded.
    std::optional<std::vector<int16_t>> read_pcm_frame();

    // Encodes the provided interleaved S16 PCM as-is (no volume scaling).
    std::optional<std::vector<uint8_t>> encode_pcm_to_opus(
        const int16_t* pcm, size_t samples_per_channel);

private:
    bool init_encoder_locked(int bitrate);
    bool init_swr_locked();
    void close_locked();

    void append_decoded_frame_locked(const AVFrame* frame);
    void flush_resampler_locked();

    std::optional<std::vector<int16_t>> read_pcm_frame_locked();
    std::optional<std::vector<uint8_t>> encode_pcm_locked(
        const int16_t* pcm, size_t samples_per_channel) const;

    mutable std::mutex mutex_;

    bool is_open_ = false;
    bool pcm_mode_ = false;
    float volume_ = 1.0f;

    // FFmpeg playback state.
    AVFormatContext* fmt_ctx_ = nullptr;
    AVCodecContext* codec_ctx_ = nullptr;
    SwrContext* swr_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    int stream_index_ = -1;
    bool demux_eof_ = false;
    bool source_eof_ = false;

    // Decoded/resampled 48 kHz stereo S16 samples awaiting framing.
    std::vector<int16_t> sample_buffer_;
    size_t sample_read_pos_ = 0;

    // Raw PCM queue mode (S16LE bytes).
    std::vector<uint8_t> pcm_input_;
    size_t pcm_read_pos_ = 0;
    bool pcm_eof_ = false;

    // Reused scratch buffers to avoid per-frame heap allocations.
    std::vector<int16_t> resample_scratch_;
    mutable std::vector<uint8_t> opus_scratch_;

    OpusEncoder* encoder_ = nullptr;
};

}  // namespace discord_ext_voice
