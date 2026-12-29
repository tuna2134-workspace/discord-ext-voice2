"""End-to-end loopback UDP integration tests for VoiceEngine."""

from __future__ import annotations

import math
import socket
import struct
import threading
import time
import wave

from discord_ext_voice import _native

SAMPLE_RATE = 48000
CHANNELS = 2
FRAME_SAMPLES = 960


def _make_sine_pcm(duration_ms: int, freq: float = 440.0, amp: int = 10000) -> bytes:
    total_frames = int(SAMPLE_RATE * duration_ms / 1000)
    samples = []
    for i in range(total_frames):
        val = int(round(amp * math.sin(2.0 * math.pi * freq * i / SAMPLE_RATE)))
        samples.append(val)
        samples.append(val)
    return struct.pack(f"<{len(samples)}h", *samples)


def test_voice_engine_udp_discovery_playback_and_recording_loopback(tmp_path):
    """Verify real Boost.Asio UDP IP discovery, encrypted playback, and async receive recording."""
    secret_key = bytes(range(32))
    mode = "aead_xchacha20_poly1305_rtpsize"
    peer_crypto = _native.RtpCrypto()
    peer_crypto.set_secret_key(secret_key, mode)

    server_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    server_sock.bind(("127.0.0.1", 0))
    server_sock.settimeout(3.0)
    server_port = server_sock.getsockname()[1]

    received_rtp: list[bytes] = []
    client_addr_holder: list[tuple[str, int]] = []
    stop_server = threading.Event()

    def server_loop() -> None:
        while not stop_server.is_set():
            try:
                data, addr = server_sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) == 74 and data[0] == 0x00 and data[1] == 0x01:
                client_addr_holder.append(addr)
                resp = bytearray(74)
                resp[0:2] = b"\x00\x02"
                resp[2:4] = struct.pack(">H", 70)
                resp[4:8] = data[4:8]
                ip_bytes = b"203.0.113.42"
                resp[8 : 8 + len(ip_bytes)] = ip_bytes
                resp[72:74] = struct.pack(">H", 54321)
                server_sock.sendto(bytes(resp), addr)
            else:
                received_rtp.append(data)

    srv_thread = threading.Thread(target=server_loop, daemon=True)
    srv_thread.start()

    engine = _native.VoiceEngine()
    try:
        ext_ip, ext_port = engine.connect_udp("127.0.0.1", server_port, 7777)
        assert ext_ip == "203.0.113.42"
        assert ext_port == 54321
        assert engine.is_connected() is True
        assert len(client_addr_holder) == 1

        engine.set_secret_key(secret_key, mode)
        engine.register_ssrc(8888, 999999)

        # 1) Test PCM stream playback over UDP (with delayed push_pcm to verify waiting)
        finished = threading.Event()
        assert engine.play_pcm_stream(128000, 1.0, lambda err: finished.set()) is True
        time.sleep(0.05)  # verify engine waits instead of exiting early
        assert engine.is_playing() is True

        pcm_data = _make_sine_pcm(100)  # 5 frames
        engine.push_pcm(pcm_data)
        engine.mark_pcm_eof()
        assert finished.wait(timeout=3.0) is True

        # Wait briefly for UDP packets to arrive at loopback server
        deadline = time.monotonic() + 1.0
        while len(received_rtp) < 5 and time.monotonic() < deadline:
            time.sleep(0.01)

        assert len(received_rtp) >= 5
        decrypted_opus: list[bytes] = []
        for raw_pkt in received_rtp:
            pkt = peer_crypto.decrypt_packet(raw_pkt)
            assert pkt is not None
            assert pkt["ssrc"] == 7777
            decrypted_opus.append(pkt["payload"])

        # 2) Test async UDP receive -> decrypt -> record (per-user WAV + PCM callback)
        callback_chunks: list[tuple[int, int, int, int]] = []
        out_dir = tmp_path / "rec"
        engine.start_recording_per_user_wav(str(out_dir))
        engine.set_pcm_callback(
            lambda uid, ssrc, pcm, ts: callback_chunks.append((uid, ssrc, len(pcm), ts))
        )
        assert engine.is_recording() is True

        client_addr = client_addr_holder[0]
        for idx, opus_frame in enumerate(decrypted_opus[:5]):
            enc = peer_crypto.encrypt_packet(idx, idx * FRAME_SAMPLES, 8888, opus_frame)
            server_sock.sendto(enc, client_addr)

        deadline = time.monotonic() + 2.0
        while len(callback_chunks) < 5 and time.monotonic() < deadline:
            time.sleep(0.01)

        files = engine.stop_recording()
        assert len(callback_chunks) >= 5
        assert all(uid == 999999 and ssrc == 8888 and n > 0 for uid, ssrc, n, _ in callback_chunks)
        assert len(files) == 1

        with wave.open(files[0], "rb") as wf:
            assert wf.getnchannels() == CHANNELS
            assert wf.getframerate() == SAMPLE_RATE
            assert wf.getsampwidth() == 2
            assert wf.getnframes() >= FRAME_SAMPLES * 5

        stats = engine.get_stats()
        assert stats["packets_sent"] >= 5
        assert stats["packets_received"] >= 5
        assert stats["packets_decrypted"] >= 5
    finally:
        engine.disconnect()
        stop_server.set()
        server_sock.close()
        srv_thread.join(timeout=2.0)
