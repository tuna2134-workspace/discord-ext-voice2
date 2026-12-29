#include "discord_ext_voice/audio_decoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <opus/opus.h>

namespace discord_ext_voice {

namespace {

constexpr size_t kFrameSamples =
    static_cast<size_t>(FRAME_SAMPLES) * static_cast<size_t>(CHANNELS);

}  // namespace

AudioSourceDecoder::~AudioSourceDecoder() {
    close();
}

bool AudioSourceDecoder::init_encoder_locked(int bitrate) {
    if (encoder_) {
        opus_encoder_destroy(encoder_);
        encoder_ = nullptr;
    }

    int error = 0;
    encoder_ = opus_encoder_create(SAMPLE_RATE, CHANNELS, OPUS_APPLICATION_AUDIO, &error);
    if (error != OPUS_OK || !encoder_) {
        if (encoder_) {
            opus_encoder_destroy(encoder_);
            encoder_ = nullptr;
        }
        return false;
    }

    if (bitrate > 0) {
        opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(bitrate));
    }
    return true;
}

bool AudioSourceDecoder::init_swr_locked() {
    if (!codec_ctx_) {
        return false;
    }

    AVChannelLayout out_layout;
    av_channel_layout_default(&out_layout, CHANNELS);

    int result = swr_alloc_set_opts2(&swr_,
                                     &out_layout,
                                     AV_SAMPLE_FMT_S16,
                                     SAMPLE_RATE,
                                     &codec_ctx_->ch_layout,
                                     codec_ctx_->sample_fmt,
                                     codec_ctx_->sample_rate,
                                     0,
                                     nullptr);
    av_channel_layout_uninit(&out_layout);

    if (result < 0 || !swr_) {
        if (swr_) {
            swr_free(&swr_);
        }
        return false;
    }

    if (swr_init(swr_) < 0) {
        swr_free(&swr_);
        return false;
    }
    return true;
}

void AudioSourceDecoder::close_locked() {
    if (encoder_) {
        opus_encoder_destroy(encoder_);
        encoder_ = nullptr;
    }
    if (swr_) {
        swr_free(&swr_);
    }
    if (frame_) {
        av_frame_free(&frame_);
    }
    if (pkt_) {
        av_packet_free(&pkt_);
    }
    if (codec_ctx_) {
        avcodec_free_context(&codec_ctx_);
    }
    if (fmt_ctx_) {
        avformat_close_input(&fmt_ctx_);
    }

    stream_index_ = -1;
    demux_eof_ = false;
    source_eof_ = false;
    pcm_eof_ = false;
    pcm_mode_ = false;
    is_open_ = false;
    sample_buffer_.clear();
    sample_read_pos_ = 0;
    pcm_input_.clear();
    pcm_read_pos_ = 0;
}

void AudioSourceDecoder::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    close_locked();
}

bool AudioSourceDecoder::is_open() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return is_open_;
}

bool AudioSourceDecoder::is_pcm_waiting() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return is_open_ && pcm_mode_ && !pcm_eof_;
}

void AudioSourceDecoder::set_volume(float volume) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!std::isfinite(volume)) {
        return;
    }
    volume_ = std::clamp(volume, 0.0f, 2.0f);
}

float AudioSourceDecoder::get_volume() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return volume_;
}

bool AudioSourceDecoder::open_file(const std::string& path_or_url,
                                   const std::map<std::string, std::string>& av_options,
                                   int bitrate) {
    std::lock_guard<std::mutex> lock(mutex_);
    close_locked();

    AVDictionary* options = nullptr;
    for (const auto& entry : av_options) {
        av_dict_set(&options, entry.first.c_str(), entry.second.c_str(), 0);
    }

    AVFormatContext* fmt = nullptr;
    int result = avformat_open_input(&fmt, path_or_url.c_str(), nullptr, &options);
    av_dict_free(&options);
    if (result < 0 || !fmt) {
        if (fmt) {
            avformat_close_input(&fmt);
        }
        return false;
    }
    fmt_ctx_ = fmt;

    if (avformat_find_stream_info(fmt_ctx_, nullptr) < 0) {
        close_locked();
        return false;
    }

    int stream_index = av_find_best_stream(fmt_ctx_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (stream_index < 0) {
        close_locked();
        return false;
    }

    AVStream* stream = fmt_ctx_->streams[stream_index];
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder) {
        close_locked();
        return false;
    }

    codec_ctx_ = avcodec_alloc_context3(decoder);
    if (!codec_ctx_) {
        close_locked();
        return false;
    }

    if (avcodec_parameters_to_context(codec_ctx_, stream->codecpar) < 0) {
        close_locked();
        return false;
    }
    codec_ctx_->pkt_timebase = stream->time_base;

    if (avcodec_open2(codec_ctx_, decoder, nullptr) < 0) {
        close_locked();
        return false;
    }

    stream_index_ = stream_index;

    pkt_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    if (!pkt_ || !frame_) {
        close_locked();
        return false;
    }

    if (codec_ctx_->ch_layout.nb_channels <= 0 ||
        codec_ctx_->sample_rate <= 0 ||
        codec_ctx_->sample_fmt == AV_SAMPLE_FMT_NONE) {
        close_locked();
        return false;
    }

    if (!init_swr_locked() || !init_encoder_locked(bitrate)) {
        close_locked();
        return false;
    }

    pcm_mode_ = false;
    pcm_eof_ = false;
    demux_eof_ = false;
    source_eof_ = false;
    is_open_ = true;
    return true;
}

bool AudioSourceDecoder::open_pcm_stream(int bitrate) {
    std::lock_guard<std::mutex> lock(mutex_);
    close_locked();

    pcm_mode_ = true;
    pcm_eof_ = false;
    if (!init_encoder_locked(bitrate)) {
        close_locked();
        return false;
    }
    is_open_ = true;
    return true;
}

void AudioSourceDecoder::push_pcm(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_open_ || !pcm_mode_ || pcm_eof_ || !data || len == 0) {
        return;
    }
    pcm_input_.insert(pcm_input_.end(), data, data + len);
}

void AudioSourceDecoder::mark_pcm_eof() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pcm_mode_) {
        return;
    }
    pcm_eof_ = true;
}

void AudioSourceDecoder::append_decoded_frame_locked(const AVFrame* frame) {
    if (!swr_ || !codec_ctx_ || !frame || frame->nb_samples <= 0) {
        return;
    }

    const int in_rate = codec_ctx_->sample_rate > 0 ? codec_ctx_->sample_rate : SAMPLE_RATE;
    const int64_t delay = swr_get_delay(swr_, in_rate);
    const int out_capacity = static_cast<int>(
        av_rescale_rnd(delay + frame->nb_samples, SAMPLE_RATE, in_rate, AV_ROUND_UP));
    if (out_capacity <= 0) {
        return;
    }

    resample_scratch_.resize(static_cast<size_t>(out_capacity) *
                             static_cast<size_t>(CHANNELS));
    uint8_t* out_ptr = reinterpret_cast<uint8_t*>(resample_scratch_.data());

    int converted = swr_convert(swr_,
                                &out_ptr,
                                out_capacity,
                                const_cast<const uint8_t**>(frame->extended_data),
                                frame->nb_samples);
    if (converted <= 0) {
        return;
    }

    const size_t sample_count =
        static_cast<size_t>(converted) * static_cast<size_t>(CHANNELS);
    sample_buffer_.insert(sample_buffer_.end(),
                          resample_scratch_.begin(),
                          resample_scratch_.begin() + static_cast<std::ptrdiff_t>(sample_count));
}

void AudioSourceDecoder::flush_resampler_locked() {
    if (!swr_) {
        return;
    }

    for (;;) {
        constexpr int kFlushFrames = 256;
        resample_scratch_.resize(static_cast<size_t>(kFlushFrames) *
                                 static_cast<size_t>(CHANNELS));
        uint8_t* out_ptr = reinterpret_cast<uint8_t*>(resample_scratch_.data());
        int converted = swr_convert(swr_, &out_ptr, kFlushFrames, nullptr, 0);
        if (converted <= 0) {
            break;
        }
        const size_t sample_count =
            static_cast<size_t>(converted) * static_cast<size_t>(CHANNELS);
        sample_buffer_.insert(sample_buffer_.end(),
                              resample_scratch_.begin(),
                              resample_scratch_.begin() + static_cast<std::ptrdiff_t>(sample_count));
    }
}

std::optional<std::vector<int16_t>> AudioSourceDecoder::read_pcm_frame_locked() {
    if (!is_open_) {
        return std::nullopt;
    }

    auto sample_available = [this]() {
        return sample_buffer_.size() - sample_read_pos_;
    };

    auto pop_frame = [this](bool pad_partial) -> std::optional<std::vector<int16_t>> {
        const size_t available_now = sample_buffer_.size() - sample_read_pos_;
        if (available_now == 0) {
            return std::nullopt;
        }
        std::vector<int16_t> frame(kFrameSamples, 0);
        const size_t available = std::min(available_now, kFrameSamples);
        std::copy_n(sample_buffer_.begin() + static_cast<std::ptrdiff_t>(sample_read_pos_),
                    static_cast<std::ptrdiff_t>(available),
                    frame.begin());
        sample_read_pos_ += available;
        if (sample_read_pos_ >= sample_buffer_.size()) {
            sample_buffer_.clear();
            sample_read_pos_ = 0;
        } else if (sample_read_pos_ >= 4096) {
            sample_buffer_.erase(
                sample_buffer_.begin(),
                sample_buffer_.begin() + static_cast<std::ptrdiff_t>(sample_read_pos_));
            sample_read_pos_ = 0;
        }
        if (available < kFrameSamples && !pad_partial) {
            // Should not happen: caller only requests a partial frame at EOF.
            return std::nullopt;
        }
        return frame;
    };

    if (pcm_mode_) {
        while (sample_available() < kFrameSamples) {
            const size_t pcm_available = pcm_input_.size() - pcm_read_pos_;
            if (pcm_available == 0) {
                break;
            }
            const size_t needed_samples = kFrameSamples - sample_available();
            size_t take_bytes = std::min(pcm_available, needed_samples * 2);
            take_bytes -= take_bytes % 2;
            if (take_bytes == 0) {
                break;
            }

            const size_t samples_to_add = take_bytes / 2;
            const size_t old_size = sample_buffer_.size();
            sample_buffer_.resize(old_size + samples_to_add);
            for (size_t i = 0; i < samples_to_add; ++i) {
                const size_t pcm_index = pcm_read_pos_ + i * 2;
                const uint16_t lo = pcm_input_[pcm_index];
                const uint16_t hi = pcm_input_[pcm_index + 1];
                const uint16_t raw = static_cast<uint16_t>(lo | (hi << 8));
                sample_buffer_[old_size + i] = static_cast<int16_t>(raw);
            }
            pcm_read_pos_ += take_bytes;
            if (pcm_read_pos_ >= pcm_input_.size()) {
                pcm_input_.clear();
                pcm_read_pos_ = 0;
            } else if (pcm_read_pos_ >= 4096) {
                pcm_input_.erase(
                    pcm_input_.begin(),
                    pcm_input_.begin() + static_cast<std::ptrdiff_t>(pcm_read_pos_));
                pcm_read_pos_ = 0;
            }
        }

        if (sample_available() >= kFrameSamples) {
            return pop_frame(true);
        }
        if (pcm_eof_ && sample_available() > 0) {
            return pop_frame(true);
        }
        return std::nullopt;
    }

    // FFmpeg-backed source.
    while (sample_available() < kFrameSamples && !source_eof_) {
        if (!fmt_ctx_ || !codec_ctx_ || !pkt_ || !frame_) {
            source_eof_ = true;
            break;
        }

        if (!demux_eof_) {
            int read_result = av_read_frame(fmt_ctx_, pkt_);
            if (read_result < 0) {
                demux_eof_ = true;
                avcodec_send_packet(codec_ctx_, nullptr);
            } else {
                const bool is_audio = (pkt_->stream_index == stream_index_);
                if (is_audio) {
                    avcodec_send_packet(codec_ctx_, pkt_);
                }
                av_packet_unref(pkt_);
                if (!is_audio) {
                    continue;
                }
            }
        }

        bool reached_decoder_eof = false;
        for (;;) {
            int receive_result = avcodec_receive_frame(codec_ctx_, frame_);
            if (receive_result == AVERROR(EAGAIN)) {
                break;
            }
            if (receive_result == AVERROR_EOF || receive_result < 0) {
                reached_decoder_eof = true;
                break;
            }
            append_decoded_frame_locked(frame_);
            av_frame_unref(frame_);
        }

        if (reached_decoder_eof || (demux_eof_ && sample_available() < kFrameSamples)) {
            flush_resampler_locked();
            source_eof_ = true;
        }
    }

    if (sample_available() >= kFrameSamples) {
        return pop_frame(false);
    }
    if (source_eof_ && sample_available() > 0) {
        return pop_frame(true);
    }
    return std::nullopt;
}

std::optional<std::vector<int16_t>> AudioSourceDecoder::read_pcm_frame() {
    std::lock_guard<std::mutex> lock(mutex_);
    return read_pcm_frame_locked();
}

std::optional<std::vector<uint8_t>> AudioSourceDecoder::encode_pcm_locked(
    const int16_t* pcm, size_t samples_per_channel) const {
    if (!encoder_ || !pcm || samples_per_channel == 0 ||
        samples_per_channel > 5760) {
        return std::nullopt;
    }

    constexpr size_t kOpusScratchSize = 4096;
    if (opus_scratch_.size() != kOpusScratchSize) {
        opus_scratch_.resize(kOpusScratchSize);
    }
    const opus_int32 encoded = opus_encode(
        encoder_,
        pcm,
        static_cast<int>(samples_per_channel),
        opus_scratch_.data(),
        static_cast<opus_int32>(opus_scratch_.size()));
    if (encoded < 0) {
        return std::nullopt;
    }
    return std::vector<uint8_t>(
        opus_scratch_.begin(),
        opus_scratch_.begin() + static_cast<std::ptrdiff_t>(encoded));
}

std::optional<std::vector<uint8_t>> AudioSourceDecoder::encode_pcm_to_opus(
    const int16_t* pcm, size_t samples_per_channel) {
    std::lock_guard<std::mutex> lock(mutex_);
    return encode_pcm_locked(pcm, samples_per_channel);
}

std::optional<std::vector<uint8_t>> AudioSourceDecoder::read_opus_frame() {
    std::lock_guard<std::mutex> lock(mutex_);

    auto pcm_frame = read_pcm_frame_locked();
    if (!pcm_frame || pcm_frame->size() != kFrameSamples) {
        return std::nullopt;
    }

    const float volume = volume_;
    if (volume != 1.0f) {
        for (int16_t& sample : *pcm_frame) {
            const long scaled = std::lround(static_cast<float>(sample) * volume);
            sample = static_cast<int16_t>(std::clamp(scaled, -32768L, 32767L));
        }
    }

    return encode_pcm_locked(pcm_frame->data(), FRAME_SAMPLES);
}

bool AudioSourceDecoder::seek_ms(int64_t position_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_open_ || pcm_mode_ || !fmt_ctx_ || position_ms < 0) {
        return false;
    }

    const int64_t target = position_ms * 1000;  // AV_TIME_BASE is 1e6
    int result = avformat_seek_file(fmt_ctx_,
                                    -1,
                                    std::numeric_limits<int64_t>::min(),
                                    target,
                                    std::numeric_limits<int64_t>::max(),
                                    AVSEEK_FLAG_BACKWARD);
    if (result < 0) {
        return false;
    }

    if (codec_ctx_) {
        avcodec_flush_buffers(codec_ctx_);
    }
    if (swr_) {
        swr_init(swr_);
    }
    if (encoder_) {
        opus_encoder_ctl(encoder_, OPUS_RESET_STATE);
    }
    sample_buffer_.clear();
    sample_read_pos_ = 0;
    pcm_read_pos_ = 0;
    demux_eof_ = false;
    source_eof_ = false;
    if (pkt_) {
        av_packet_unref(pkt_);
    }
    if (frame_) {
        av_frame_unref(frame_);
    }
    return true;
}

}  // namespace discord_ext_voice
