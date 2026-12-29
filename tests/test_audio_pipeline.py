"""Tests for the native audio decode and recording pipeline."""

from __future__ import annotations

import array
import math
import sys
import wave

import pytest

from discord_ext_voice import _native

SAMPLE_RATE = 48000
CHANNELS = 2
FRAME_SAMPLES = 960  # 20 ms at 48 kHz


def _make_sine_pcm(
    duration_ms: int,
    *,
    freq: float = 440.0,
    amplitude: int = 12000,
    sample_rate: int = SAMPLE_RATE,
) -> bytes:
    num_samples = sample_rate * duration_ms // 1000
    samples = array.array("h")
    for i in range(num_samples):
        value = int(amplitude * math.sin(2.0 * math.pi * freq * i / sample_rate))
        samples.extend((value, value))
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes()


def _write_wav(path, pcm_bytes: bytes, *, sample_rate: int = SAMPLE_RATE) -> None:
    with wave.open(str(path), "wb") as wav:
        wav.setnchannels(CHANNELS)
        wav.setsampwidth(2)
        wav.setframerate(sample_rate)
        wav.writeframes(pcm_bytes)


def _drain_opus_frames(decoder) -> list[bytes]:
    frames: list[bytes] = []
    while True:
        frame = decoder.read_opus_frame()
        if frame is None:
            break
        frames.append(bytes(frame))
    return frames


def _encode_opus_frames(freq: float, frame_count: int = 5) -> list[bytes]:
    decoder = _native.AudioSourceDecoder()
    assert decoder.open_pcm_stream(128000) is True
    try:
        pcm = _make_sine_pcm(frame_count * 20, freq=freq)
        decoder.push_pcm(pcm)
        decoder.mark_pcm_eof()
        return _drain_opus_frames(decoder)
    finally:
        decoder.close()


def _pcm_bytes(pcm) -> bytes:
    if isinstance(pcm, (bytes, bytearray, memoryview)):
        return bytes(pcm)
    samples = array.array("h", pcm)
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes()


def _decode_opus_frames(frames: list[bytes]) -> bytes:
    chunks: list[bytes] = []
    recorder = _native.AudioRecorder()
    recorder.set_pcm_callback(
        lambda user_id, ssrc, pcm, timestamp: chunks.append(_pcm_bytes(pcm))
    )
    for index, frame in enumerate(frames):
        recorder.push_opus_packet(101, 4321, frame, index * FRAME_SAMPLES)
    return b"".join(chunks)


def _peak_amplitude(pcm: bytes) -> int:
    if len(pcm) % 2:
        pcm = pcm[:-1]
    samples = array.array("h")
    samples.frombytes(pcm)
    if sys.byteorder != "little":
        samples.byteswap()
    return max((abs(sample) for sample in samples), default=0)


def test_audio_source_decoder_pcm_stream():
    decoder = _native.AudioSourceDecoder()
    assert not decoder.is_open()
    assert decoder.open_pcm_stream(128000) is True
    assert decoder.is_open()

    pcm = _make_sine_pcm(100, freq=440.0)
    assert len(pcm) == 100 * 48 * CHANNELS * 2  # 100 ms of 48 kHz stereo S16LE

    decoder.push_pcm(pcm)
    decoder.mark_pcm_eof()

    frames = _drain_opus_frames(decoder)
    assert len(frames) == 5
    for frame in frames:
        assert len(frame) > 0
        assert len(frame) <= 1275  # Maximum Opus packet size.
    assert decoder.read_opus_frame() is None

    decoder.close()
    assert not decoder.is_open()


def test_audio_source_decoder_open_file_seek_and_volume(tmp_path):
    wav_path = tmp_path / "sine.wav"
    _write_wav(wav_path, _make_sine_pcm(200, freq=440.0, amplitude=12000))

    decoder = _native.AudioSourceDecoder()
    assert decoder.open_file(str(wav_path), {}, 128000) is True
    assert decoder.is_open()

    frames_full = _drain_opus_frames(decoder)
    assert len(frames_full) == 10  # 200 ms / 20 ms
    for frame in frames_full:
        assert len(frame) > 0
        assert len(frame) <= 1275
    assert decoder.read_opus_frame() is None

    decoder.set_volume(0.5)
    assert decoder.get_volume() == pytest.approx(0.5)
    assert decoder.seek_ms(0) is True

    frames_half = _drain_opus_frames(decoder)
    assert len(frames_half) == 10

    full_peak = _peak_amplitude(_decode_opus_frames(frames_full))
    half_peak = _peak_amplitude(_decode_opus_frames(frames_half))
    assert full_peak > 1000
    assert 0.25 * full_peak <= half_peak <= 0.75 * full_peak

    decoder.close()


def test_audio_recorder_per_user_mixed_and_callback(tmp_path):
    frames_by_user = {
        101: _encode_opus_frames(440.0, frame_count=5),
        102: _encode_opus_frames(660.0, frame_count=5),
    }
    ssrc_by_user = {101: 5001, 102: 5002}
    for frames in frames_by_user.values():
        assert len(frames) == 5

    recorder = _native.AudioRecorder()
    recorder.start_per_user_wav(str(tmp_path))
    recorder.start_mixed_wav(str(tmp_path / "mixed.wav"))
    assert recorder.is_recording() is True

    received: list[tuple[int, int, bytes, int]] = []

    def on_pcm(user_id, ssrc, pcm, rtp_timestamp):
        assert isinstance(pcm, (bytes, bytearray))
        assert len(pcm) > 0
        received.append((user_id, ssrc, bytes(pcm), rtp_timestamp))

    recorder.set_pcm_callback(on_pcm)

    for frame_index in range(5):
        for user_id in (101, 102):
            recorder.push_opus_packet(
                user_id,
                ssrc_by_user[user_id],
                frames_by_user[user_id][frame_index],
                frame_index * FRAME_SAMPLES,
            )

    recorder.stop()
    assert recorder.is_recording() is False

    assert len(received) == 10
    assert {entry[0] for entry in received} == {101, 102}
    for user_id, ssrc, pcm, timestamp in received:
        assert ssrc == ssrc_by_user[user_id]
        assert pcm and len(pcm) % 4 == 0
        assert timestamp % FRAME_SAMPLES == 0

    expected_files = [
        tmp_path / "user_101.wav",
        tmp_path / "user_102.wav",
        tmp_path / "mixed.wav",
    ]
    for path in expected_files:
        assert path.exists()
        with wave.open(str(path), "rb") as wav:
            assert wav.getnchannels() == 2
            assert wav.getsampwidth() == 2
            assert wav.getframerate() == 48000
            assert wav.getcomptype() == "NONE"
            assert wav.getnframes() > 0
            data = wav.readframes(wav.getnframes())
            assert len(data) == wav.getnframes() * 2 * 2
