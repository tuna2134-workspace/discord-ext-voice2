"""Tests for the voice protocol, gateway dispatch, sources, and sinks."""

from __future__ import annotations

import asyncio
import json
import struct
import types
from types import SimpleNamespace
from unittest.mock import AsyncMock, MagicMock

import pytest

import discord_ext_voice
from discord_ext_voice import (
    CallbackSink,
    CompositeSink,
    FileSource,
    MixedWaveSink,
    NativeVoiceClient,
    PCMSource,
    PerUserWaveSink,
    URLSource,
    VoiceGateway,
)
from discord_ext_voice import gateway as gateway_module
from discord_ext_voice import protocol as protocol_module


class FakeVoiceEngine:
    def __init__(self):
        self.speaking_callback = None
        self.pcm_callback = None
        self.recording = False
        self.connected = True
        self.playing = False
        self.paused = False
        self.volume = 1.0
        self.output_files: list[str] = []
        self.calls: list = []
        self.play_file_calls: list[dict] = []
        self.play_pcm_calls: list[dict] = []
        self.pushed_pcm: list[bytes] = []

    def set_speaking_callback(self, callback):
        self.speaking_callback = callback
        self.calls.append(("set_speaking_callback", callback))

    def disconnect(self):
        self.connected = False
        self.calls.append("disconnect")

    def is_connected(self):
        return self.connected

    def play_file(self, path, *, av_options=None, bitrate=128000, volume=1.0, on_finish=None):
        self.play_file_calls.append(
            {
                "path": path,
                "av_options": dict(av_options or {}),
                "bitrate": bitrate,
                "volume": volume,
                "on_finish": on_finish,
            }
        )
        self.playing = True
        self.volume = float(volume)
        return True

    def play_pcm_stream(self, *, bitrate=128000, volume=1.0, on_finish=None):
        self.play_pcm_calls.append(
            {
                "bitrate": bitrate,
                "volume": volume,
                "on_finish": on_finish,
            }
        )
        self.playing = True
        self.volume = float(volume)
        return True

    def pause(self):
        self.paused = True
        self.calls.append("pause")

    def resume(self):
        self.paused = False
        self.calls.append("resume")

    def stop_playback(self):
        self.playing = False
        self.paused = False
        self.calls.append("stop_playback")

    def is_playing(self):
        return self.playing

    def is_paused(self):
        return self.paused

    def get_volume(self):
        return self.volume

    def set_volume(self, value):
        self.volume = float(value)
        self.calls.append(("set_volume", float(value)))

    def seek_ms(self, ms):
        self.calls.append(("seek_ms", ms))
        return True

    def push_pcm(self, data):
        self.pushed_pcm.append(bytes(data))
        self.calls.append(("push_pcm", bytes(data)))

    def mark_pcm_eof(self):
        self.calls.append("mark_pcm_eof")

    def start_recording_per_user_wav(self, output_dir):
        self.recording = True
        self.calls.append(("start_recording_per_user_wav", output_dir))

    def start_recording_mixed_wav(self, output_path):
        self.recording = True
        self.calls.append(("start_recording_mixed_wav", output_path))

    def set_pcm_callback(self, callback):
        self.pcm_callback = callback
        self.calls.append(("set_pcm_callback", callback))

    def stop_recording(self):
        self.recording = False
        self.calls.append("stop_recording")
        return list(self.output_files)

    def is_recording(self):
        return self.recording

    def get_stats(self):
        return {
            "packets_sent": 1,
            "packets_received": 2,
            "packets_decrypted": 3,
            "decrypt_errors": 0,
        }


@pytest.fixture
def voice_env(monkeypatch):
    engine = FakeVoiceEngine()
    gateways = []

    class FakeGateway:
        def __init__(self, **kwargs):
            self.kwargs = kwargs
            self.closed = False
            self.ssrc = 4321
            self.latency = 0.125
            self.connected = False
            self.ready = False
            self.speaking_calls: list[tuple[bool, int]] = []
            gateways.append(self)

        async def connect(self):
            self.connected = True

        async def wait_ready(self, timeout=None):
            self.ready = True
            self.wait_timeout = timeout

        async def close(self):
            self.closed = True

        async def send_speaking(self, speaking, ssrc):
            self.speaking_calls.append((speaking, ssrc))

    monkeypatch.setattr(
        protocol_module,
        "_native",
        types.SimpleNamespace(VoiceEngine=lambda: engine),
    )
    monkeypatch.setattr(protocol_module, "VoiceGateway", FakeGateway)

    client = MagicMock()
    client.user = SimpleNamespace(id=555)
    client._connection = MagicMock()

    guild = MagicMock()
    guild.id = 111
    guild.change_voice_state = AsyncMock()

    channel = MagicMock()
    channel.id = 222
    channel.guild = guild
    channel._get_voice_client_key.return_value = (111, "guild")

    voice = NativeVoiceClient(client, channel)
    return SimpleNamespace(
        voice=voice,
        client=client,
        guild=guild,
        channel=channel,
        engine=engine,
        gateways=gateways,
    )


async def test_native_voice_client_connect_speaking_and_disconnect(voice_env):
    env = voice_env
    voice = env.voice

    async def change_voice_state(*, channel=None, self_deaf=False, self_mute=False):
        if channel is not None:
            await voice.on_voice_state_update(
                {"user_id": 555, "session_id": "session-1"}
            )
            await voice.on_voice_server_update(
                {"token": "token-1", "endpoint": "voice.example.test"}
            )

    env.guild.change_voice_state.side_effect = change_voice_state

    await voice.connect(timeout=2.0, reconnect=False, self_deaf=True, self_mute=False)

    assert len(env.gateways) == 1
    gateway = env.gateways[0]
    assert gateway.kwargs["client"] is env.client
    assert gateway.kwargs["engine"] is env.engine
    assert gateway.kwargs["server_id"] == 111
    assert gateway.kwargs["user_id"] == 555
    assert gateway.kwargs["channel_id"] == 222
    assert gateway.kwargs["session_id"] == "session-1"
    assert gateway.kwargs["token"] == "token-1"
    assert gateway.kwargs["endpoint"] == "voice.example.test"
    assert gateway.connected and gateway.ready
    assert voice._gateway is gateway
    assert env.engine.speaking_callback is not None
    assert voice.is_connected() is True
    assert voice.latency == pytest.approx(0.125)

    env.engine.speaking_callback(True)
    await asyncio.sleep(0)
    await asyncio.sleep(0)
    if voice._tasks:
        await asyncio.gather(*list(voice._tasks), return_exceptions=True)
    assert gateway.speaking_calls == [(True, gateway.ssrc)]

    await voice.disconnect()
    assert gateway.closed is True
    assert voice._gateway is None
    assert env.engine.speaking_callback is None
    assert env.engine.connected is False
    assert env.guild.change_voice_state.await_count == 2
    assert env.guild.change_voice_state.await_args_list[-1].kwargs == {"channel": None}
    env.client._connection._remove_voice_client.assert_called_once_with(111)


async def test_native_voice_client_voice_state_and_server_updates(voice_env):
    voice = voice_env.voice

    await voice.on_voice_state_update({"user_id": 999, "session_id": "other"})
    assert voice._session_id is None
    assert not voice._voice_state_event.is_set()

    await voice.on_voice_state_update({"user_id": 555, "session_id": "session-9"})
    assert voice._session_id == "session-9"
    assert voice._voice_state_event.is_set()

    await voice.on_voice_server_update({"token": "tok-9", "endpoint": "ep-9"})
    assert voice._token == "tok-9"
    assert voice._endpoint == "ep-9"
    assert voice._server_update_event.is_set()


async def test_native_voice_client_playback_controls_and_recording(voice_env):
    env = voice_env
    voice = env.voice

    after_calls = []
    assert (
        voice.play_file(
            "/tmp/song.ogg",
            volume=0.5,
            bitrate=64000,
            av_options={"probe": "1"},
            after=lambda error: after_calls.append(error),
        )
        is True
    )
    call = env.engine.play_file_calls[-1]
    assert call["path"] == "/tmp/song.ogg"
    assert call["av_options"] == {"probe": "1"}
    assert call["bitrate"] == 64000
    assert call["volume"] == 0.5
    assert callable(call["on_finish"])
    assert voice.is_playing() is True
    assert voice.volume == pytest.approx(0.5)

    voice.volume = 0.8
    assert voice.volume == pytest.approx(0.8)

    voice.pause()
    assert voice.is_paused() is True
    voice.resume()
    assert voice.is_paused() is False
    assert voice.seek_ms(1500) is True
    voice.push_pcm(b"\x01\x02\x03\x04")
    voice.mark_pcm_eof()
    voice.stop()
    assert voice.is_playing() is False

    source = PCMSource(bitrate=96000, volume=0.25)
    assert voice.play(source) is True
    assert env.engine.play_pcm_calls[-1]["bitrate"] == 96000
    assert env.engine.play_pcm_calls[-1]["volume"] == 0.25
    source.push_pcm(b"\x10\x20\x30\x40")
    assert env.engine.pushed_pcm[-1] == b"\x10\x20\x30\x40"
    source.mark_eof()
    assert "mark_pcm_eof" in env.engine.calls

    assert voice.stats == env.engine.get_stats()

    env.engine.output_files = ["/tmp/users/user_101.wav"]
    voice.start_recording(PerUserWaveSink("/tmp/users"))
    assert voice.is_recording() is True
    files = voice.stop_recording()
    assert files == ["/tmp/users/user_101.wav"]
    assert env.engine.is_recording() is False


# ---------------------------------------------------------------------------
# VoiceGateway opcode dispatch
# ---------------------------------------------------------------------------


class FakeWebSocket:
    def __init__(self):
        self.connected = True
        self.closed = False
        self.json_messages: list[dict] = []
        self.binary_messages: list[bytes] = []
        self.on_text = None
        self.on_binary = None
        self.on_close = None
        self.close_calls: list[tuple[int, str]] = []

    def set_on_text(self, callback):
        self.on_text = callback

    def set_on_binary(self, callback):
        self.on_binary = callback

    def set_on_close(self, callback):
        self.on_close = callback

    def is_connected(self):
        return self.connected and not self.closed

    def send_text(self, text):
        self.json_messages.append(json.loads(text))

    def send_binary(self, data):
        self.binary_messages.append(bytes(data))

    def close(self, code=1000, reason=""):
        self.connected = False
        self.closed = True
        self.close_calls.append((code, reason))


def _make_gateway():
    engine = MagicMock()
    dave = MagicMock()
    dave.get_marshalled_key_package.return_value = b"key-package"
    dave.process_proposals.return_value = b"commit-welcome"
    dave.process_commit.return_value = (False, False, [101])
    dave.process_welcome.return_value = [101]
    dave.get_protocol_version.return_value = 1
    engine.dave.return_value = dave
    engine.connect_udp.return_value = ("203.0.113.10", 54321)

    gateway = VoiceGateway(
        client=MagicMock(),
        engine=engine,
        server_id=111,
        user_id=555,
        channel_id=222,
        session_id="session-1",
        token="token-1",
        endpoint="voice.example.test",
    )
    ws = FakeWebSocket()
    gateway.ws = ws
    return gateway, ws, engine, dave


async def test_gateway_hello_sends_identify():
    gateway, ws, _, _ = _make_gateway()

    await gateway._handle_json({"op": 8, "d": {"heartbeat_interval": 60000}})

    assert len(ws.json_messages) == 1
    message = ws.json_messages[0]
    assert message["op"] == 0
    identify = message["d"]
    assert identify["server_id"] == "111"
    assert identify["user_id"] == "555"
    assert identify["session_id"] == "session-1"
    assert identify["token"] == "token-1"
    assert identify["max_dave_protocol_version"] == (
        discord_ext_voice.dave_max_supported_protocol_version()
    )

    await gateway.close()


async def test_gateway_ready_selects_encryption_mode_and_reports_udp():
    gateway, ws, engine, _ = _make_gateway()

    await gateway._handle_json(
        {
            "op": 2,
            "d": {
                "ssrc": 9001,
                "ip": "192.0.2.5",
                "port": 5000,
                "modes": ["unsupported_mode", "aead_xchacha20_poly1305_rtpsize"],
            },
        }
    )

    assert gateway.ssrc == 9001
    assert gateway.ip == "192.0.2.5"
    assert gateway.port == 5000
    assert gateway.encryption_mode == "aead_xchacha20_poly1305_rtpsize"
    engine.connect_udp.assert_called_once_with("192.0.2.5", 5000, 9001)

    message = ws.json_messages[-1]
    assert message["op"] == 1
    assert message["d"]["protocol"] == "udp"
    assert message["d"]["data"] == {
        "address": "203.0.113.10",
        "port": 54321,
        "mode": "aead_xchacha20_poly1305_rtpsize",
    }


async def test_gateway_session_description_initializes_dave_session():
    gateway, ws, engine, dave = _make_gateway()
    secret_key = list(range(32))

    await gateway._handle_json(
        {
            "op": 4,
            "d": {
                "secret_key": secret_key,
                "mode": "aead_xchacha20_poly1305_rtpsize",
                "dave_protocol_version": 1,
            },
        }
    )

    engine.set_secret_key.assert_called_once_with(
        bytes(secret_key), "aead_xchacha20_poly1305_rtpsize"
    )
    dave.init_session.assert_called_once_with(1, 222, 555)
    assert ws.binary_messages == [bytes([26]) + b"key-package"]
    assert gateway.dave_protocol_version == 1
    assert gateway.ready is True
    assert gateway.ready_event.is_set()


async def test_gateway_session_description_without_dave_uses_passthrough():
    gateway, _, engine, dave = _make_gateway()
    secret_key = list(range(32))

    await gateway._handle_json(
        {
            "op": 4,
            "d": {
                "secret_key": secret_key,
                "mode": "aead_xchacha20_poly1305_rtpsize",
                "dave_protocol_version": 0,
            },
        }
    )

    engine.set_secret_key.assert_called_once_with(
        bytes(secret_key), "aead_xchacha20_poly1305_rtpsize"
    )
    dave.set_passthrough_mode.assert_called_once_with(True)
    dave.init_session.assert_not_called()
    assert gateway.dave_protocol_version == 0
    assert gateway.ready is True


async def test_gateway_speaking_and_client_connect_disconnect():
    gateway, ws, engine, dave = _make_gateway()

    await gateway.send_speaking(True, 9001)
    assert ws.json_messages[-1] == {
        "op": 5,
        "d": {"speaking": 1, "delay": 0, "ssrc": 9001},
    }
    await gateway.send_speaking(False, 9001)
    assert ws.json_messages[-1]["d"]["speaking"] == 0

    await gateway._handle_json({"op": 5, "d": {"ssrc": 9001, "user_id": 101}})
    engine.register_ssrc.assert_called_once_with(9001, 101)

    await gateway._handle_json({"op": 11, "d": {"user_ids": ["101", "102"]}})
    assert gateway._recognized_users == {101, 102}
    dave.add_recognized_user.assert_any_call(101)
    dave.add_recognized_user.assert_any_call(102)
    assert dave.add_recognized_user.call_count == 2

    await gateway._handle_json({"op": 13, "d": {"user_id": 101}})
    assert gateway._recognized_users == {102}
    dave.remove_recognized_user.assert_called_once_with(101)
    dave.remove_decryptor.assert_called_once_with(101)
    engine.unregister_user.assert_called_once_with(101)


async def test_gateway_prepare_and_execute_transition():
    gateway, ws, _, dave = _make_gateway()
    gateway.ssrc = 9001

    await gateway._handle_json({"op": 11, "d": {"user_ids": [101, 102]}})
    await gateway._handle_json(
        {"op": 21, "d": {"transition_id": 42, "protocol_version": 1}}
    )

    assert gateway._pending_transitions == {42: 1}
    assert ws.json_messages[-1] == {"op": 23, "d": {"transition_id": 42}}

    await gateway._handle_json({"op": 22, "d": {"transition_id": 42}})

    assert gateway._pending_transitions == {}
    dave.setup_encryptor.assert_called_once_with(555, 9001)
    dave.setup_decryptor.assert_any_call(101)
    dave.setup_decryptor.assert_any_call(102)
    assert dave.setup_decryptor.call_count == 2
    dave.set_passthrough_mode.assert_called_once_with(False)


async def test_gateway_prepare_epoch_reinitializes_dave():
    gateway, ws, _, dave = _make_gateway()

    await gateway._handle_json(
        {"op": 24, "d": {"epoch": 1, "protocol_version": 1}}
    )

    dave.init_session.assert_called_once_with(1, 222, 555)
    assert ws.binary_messages == [bytes([26]) + b"key-package"]
    assert gateway.dave_protocol_version == 1


async def test_gateway_binary_external_sender_and_proposals():
    gateway, ws, _, dave = _make_gateway()

    frame = struct.pack(">H", 7) + bytes([25]) + b"external-sender"
    await gateway._handle_binary_frame(frame)
    assert gateway.seq == 7
    dave.set_external_sender.assert_called_once_with(b"external-sender")

    frame = struct.pack(">H", 8) + bytes([27]) + b"proposals"
    await gateway._handle_binary_frame(frame)
    assert gateway.seq == 8
    dave.process_proposals.assert_called_once_with(b"proposals")
    assert ws.binary_messages[-1] == bytes([28]) + b"commit-welcome"


async def test_gateway_binary_announce_commit_transition():
    gateway, ws, _, dave = _make_gateway()

    payload = struct.pack(">H", 9) + b"commit-bytes"
    frame = struct.pack(">H", 1) + bytes([29]) + payload
    await gateway._handle_binary_frame(frame)

    dave.process_commit.assert_called_once_with(b"commit-bytes")
    assert gateway._pending_transitions == {9: 1}
    assert ws.json_messages[-1] == {"op": 23, "d": {"transition_id": 9}}


async def test_gateway_binary_welcome():
    gateway, ws, _, dave = _make_gateway()

    payload = struct.pack(">H", 10) + b"welcome-bytes"
    frame = struct.pack(">H", 2) + bytes([30]) + payload
    await gateway._handle_binary_frame(frame)

    dave.process_welcome.assert_called_once_with(b"welcome-bytes")
    assert gateway._pending_transitions == {10: 1}
    assert ws.json_messages[-1] == {"op": 23, "d": {"transition_id": 10}}


# ---------------------------------------------------------------------------
# Sources and sinks
# ---------------------------------------------------------------------------


def test_file_source_start():
    engine = MagicMock()
    engine.play_file.return_value = True
    on_finish = MagicMock()
    source = FileSource(
        "/tmp/song.mp3",
        volume=0.5,
        bitrate=64000,
        av_options={"probesize": "1024"},
    )

    assert source.start(engine, on_finish) is True
    engine.play_file.assert_called_once_with(
        "/tmp/song.mp3",
        av_options={"probesize": "1024"},
        bitrate=64000,
        volume=0.5,
        on_finish=on_finish,
    )


def test_url_source_start_and_reconnect_options():
    engine = MagicMock()
    engine.play_file.return_value = True
    on_finish = MagicMock()
    source = URLSource(
        "https://example.test/stream.ogg",
        volume=1.2,
        bitrate=96000,
        reconnect=True,
        av_options={"reconnect": "5"},
    )

    assert source.av_options == {
        "reconnect": "5",
        "reconnect_streamed": "1",
        "reconnect_delay_max": "5",
    }
    assert source.start(engine, on_finish) is True
    engine.play_file.assert_called_once_with(
        "https://example.test/stream.ogg",
        av_options=source.av_options,
        bitrate=96000,
        volume=1.2,
        on_finish=on_finish,
    )

    no_reconnect = URLSource("https://example.test/stream.ogg", reconnect=False)
    assert "reconnect" not in no_reconnect.av_options


def test_pcm_source_start_push_and_eof():
    engine = MagicMock()
    engine.play_pcm_stream.return_value = True
    on_finish = MagicMock()
    source = PCMSource(bitrate=64000, volume=0.75)

    assert source.start(engine, on_finish) is True
    engine.play_pcm_stream.assert_called_once_with(
        bitrate=64000,
        volume=0.75,
        on_finish=on_finish,
    )

    source.push_pcm(b"\x01\x02\x03\x04")
    engine.push_pcm.assert_called_once_with(b"\x01\x02\x03\x04")
    source.mark_eof()
    engine.mark_pcm_eof.assert_called_once_with()

    source.detach()
    with pytest.raises(RuntimeError):
        source.push_pcm(b"\x00\x00")


def test_per_user_and_mixed_wave_sinks():
    engine = MagicMock()

    per_user = PerUserWaveSink("/tmp/users")
    per_user.start(engine)
    engine.start_recording_per_user_wav.assert_called_once_with("/tmp/users")

    mixed = MixedWaveSink("/tmp/mixed.wav")
    mixed.start(engine)
    engine.start_recording_mixed_wav.assert_called_once_with("/tmp/mixed.wav")


def test_callback_sink_dispatches_pcm_and_stops():
    engine = MagicMock()
    received = []
    sink = CallbackSink(
        lambda user_id, ssrc, pcm, timestamp: received.append(
            (user_id, ssrc, pcm, timestamp)
        )
    )

    sink.start(engine)
    dispatch = engine.set_pcm_callback.call_args[0][0]
    assert callable(dispatch)

    dispatch(101, 4321, b"\x01\x02\x03\x04", 960)
    assert received == [(101, 4321, b"\x01\x02\x03\x04", 960)]

    sink.stop(engine)
    engine.set_pcm_callback.assert_called_with(None)


def test_composite_sink_start_stop_and_rollback():
    engine = MagicMock()
    loop = object()
    first = MagicMock()
    second = MagicMock()
    composite = CompositeSink([first, second])

    composite.start(engine, loop)
    first.start.assert_called_once_with(engine, loop)
    second.start.assert_called_once_with(engine, loop)

    composite.stop(engine)
    first.stop.assert_called_once_with(engine)
    second.stop.assert_called_once_with(engine)

    failing = MagicMock()
    failing.start.side_effect = RuntimeError("boom")
    previous = MagicMock()
    with pytest.raises(RuntimeError, match="boom"):
        CompositeSink([previous, failing]).start(engine)
    previous.stop.assert_called_once_with(engine)
