"""Tests for the voice protocol, native gateway integration, sources, and sinks."""

from __future__ import annotations

import asyncio
import base64
import contextlib
import hashlib
import json
import socket
import ssl
import struct
import subprocess
import threading
import time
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
    _native,
)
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
        def __init__(
            self,
            engine,
            server_id,
            user_id,
            channel_id,
            session_id,
            token,
            endpoint,
            verify_ssl=True,
            ca_file="",
        ):
            self.engine = engine
            self.server_id = server_id
            self.user_id = user_id
            self.channel_id = channel_id
            self.session_id = session_id
            self.token = token
            self.endpoint = endpoint
            self.verify_ssl = verify_ssl
            self.ca_file = ca_file
            self.closed = False
            self.ssrc = 4321
            self.latency = 0.125
            self.connected = False
            self.ready = False
            self.speaking_calls: list[tuple[bool, int]] = []
            gateways.append(self)

        def connect(self):
            self.connected = True

        def wait_ready(self, timeout=None):
            self.ready = True
            self.wait_timeout = timeout

        def close(self):
            self.closed = True

        def send_speaking(self, speaking, ssrc=None):
            if ssrc is None:
                ssrc = self.ssrc
            self.speaking_calls.append((bool(speaking), ssrc))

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
    assert gateway.engine is env.engine
    assert gateway.server_id == 111
    assert gateway.user_id == 555
    assert gateway.channel_id == 222
    assert gateway.session_id == "session-1"
    assert gateway.token == "token-1"
    assert gateway.endpoint == "voice.example.test"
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
# Native VoiceGateway loopback integration
# ---------------------------------------------------------------------------

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def _recv_exact(conn: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise EOFError("Connection closed prematurely")
        buf.extend(chunk)
    return bytes(buf)


def _read_ws_frame(conn: socket.socket) -> tuple[int, bytes]:
    hdr = _recv_exact(conn, 2)
    opcode = hdr[0] & 0x0F
    masked = (hdr[1] & 0x80) != 0
    length = hdr[1] & 0x7F
    if length == 126:
        length = struct.unpack(">H", _recv_exact(conn, 2))[0]
    elif length == 127:
        length = struct.unpack(">Q", _recv_exact(conn, 8))[0]
    mask = _recv_exact(conn, 4) if masked else b""
    payload = bytearray(_recv_exact(conn, length))
    if masked:
        for i in range(length):
            payload[i] ^= mask[i % 4]
    return opcode, bytes(payload)


def _send_ws_frame(conn: socket.socket, opcode: int, payload: bytes) -> None:
    header = bytearray([0x80 | (opcode & 0x0F)])
    n = len(payload)
    if n < 126:
        header.append(n)
    elif n < 65536:
        header.append(126)
        header.extend(struct.pack(">H", n))
    else:
        header.append(127)
        header.extend(struct.pack(">Q", n))
    conn.sendall(bytes(header) + payload)


def _send_json_frame(conn: socket.socket, message: dict) -> None:
    _send_ws_frame(conn, 0x1, json.dumps(message).encode("utf-8"))


def _do_server_handshake(conn: socket.socket) -> str:
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = conn.recv(4096)
        if not chunk:
            raise EOFError("No HTTP upgrade request")
        data += chunk
    lines = data.decode("utf-8", errors="replace").split("\r\n")
    headers = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    key = headers["sec-websocket-key"]
    accept = base64.b64encode(
        hashlib.sha1((key + WS_GUID).encode("ascii")).digest()
    ).decode("ascii")
    response = (
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
    )
    conn.sendall(response.encode("ascii"))
    return lines[0]


def _generate_self_signed_cert(tmp_path):
    cert_path = tmp_path / "cert.pem"
    key_path = tmp_path / "key.pem"
    subprocess.run(
        [
            "openssl",
            "req",
            "-x509",
            "-newkey",
            "rsa:2048",
            "-keyout",
            str(key_path),
            "-out",
            str(cert_path),
            "-days",
            "1",
            "-nodes",
            "-subj",
            "/CN=localhost",
            "-addext",
            "subjectAltName=DNS:localhost,IP:127.0.0.1",
        ],
        check=True,
        capture_output=True,
    )
    return cert_path, key_path


def _read_json_until(conn, expected_op: int, binary_frames=None) -> dict:
    while True:
        opcode, payload = _read_ws_frame(conn)
        if opcode == 0x1:
            message = json.loads(payload.decode("utf-8"))
            if message.get("op") == expected_op:
                return message
            if message.get("op") == 3:
                continue
            raise AssertionError(
                f"Unexpected JSON message while waiting for op {expected_op}: {message!r}"
            )
        if opcode == 0x2:
            if binary_frames is not None:
                binary_frames.append(payload)
                continue
            raise AssertionError(
                f"Unexpected binary frame while waiting for op {expected_op}"
            )
        if opcode == 0x9:
            _send_ws_frame(conn, 0xA, payload)
            continue
        if opcode == 0xA:
            continue
        if opcode == 0x8:
            raise EOFError("WebSocket closed")
        raise AssertionError(
            f"Unexpected WebSocket opcode {opcode} while waiting for op {expected_op}"
        )


def _read_binary_frame(conn) -> bytes:
    while True:
        opcode, payload = _read_ws_frame(conn)
        if opcode == 0x2:
            return payload
        if opcode == 0x1:
            message = json.loads(payload.decode("utf-8"))
            if message.get("op") == 3:
                continue
            raise AssertionError(
                f"Unexpected JSON message while waiting for binary frame: {message!r}"
            )
        if opcode == 0x9:
            _send_ws_frame(conn, 0xA, payload)
            continue
        if opcode == 0xA:
            continue
        if opcode == 0x8:
            raise EOFError("WebSocket closed")
        raise AssertionError(
            f"Unexpected WebSocket opcode {opcode} while waiting for binary frame"
        )


class _UdpDiscoveryServer:
    def __init__(self, external_ip: str = "203.0.113.9", external_port: int = 55555):
        self.external_ip = external_ip
        self.external_port = external_port
        self.received: list[bytes] = []
        self._stop = threading.Event()
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> "_UdpDiscoveryServer":
        self.thread.start()
        return self

    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                data, addr = self.sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) == 74 and data[0] == 0 and data[1] == 1:
                self.received.append(data)
                response = bytearray(74)
                response[0:2] = b"\x00\x02"
                response[2:4] = struct.pack(">H", 70)
                response[4:8] = data[4:8]
                ip_bytes = self.external_ip.encode("ascii")
                response[8 : 8 + len(ip_bytes)] = ip_bytes
                response[72:74] = struct.pack(">H", self.external_port)
                try:
                    self.sock.sendto(bytes(response), addr)
                except OSError:
                    break

    def close(self) -> None:
        self._stop.set()
        with contextlib.suppress(OSError):
            self.sock.close()
        self.thread.join(timeout=2.0)


def _make_wss_listener(tmp_path):
    cert_path, key_path = _generate_self_signed_cert(tmp_path)
    ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ssl_ctx.load_cert_chain(certfile=str(cert_path), keyfile=str(key_path))

    listen_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listen_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listen_sock.bind(("127.0.0.1", 0))
    listen_sock.listen(1)
    listen_sock.settimeout(5.0)
    port = listen_sock.getsockname()[1]
    return cert_path, listen_sock, ssl_ctx, port


def _start_wss_server(listen_sock, ssl_ctx, handler, errors: list[BaseException]):
    def run() -> None:
        try:
            raw_conn, _ = listen_sock.accept()
            raw_conn.settimeout(5.0)
            with ssl_ctx.wrap_socket(raw_conn, server_side=True) as conn:
                conn.settimeout(5.0)
                _do_server_handshake(conn)
                handler(conn)
        except Exception as exc:
            errors.append(exc)

    thread = threading.Thread(target=run, daemon=True)
    thread.start()
    return thread


def _wait_for(predicate, timeout: float = 3.0) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.01)
    return bool(predicate())


def test_native_voice_gateway_full_handshake_loopback(tmp_path):
    mode = "aead_xchacha20_poly1305_rtpsize"
    secret_key = list(range(32))
    cert_path, listen_sock, ssl_ctx, ws_port = _make_wss_listener(tmp_path)
    udp_server = _UdpDiscoveryServer().start()

    events = {
        name: threading.Event()
        for name in (
            "identify",
            "select_protocol",
            "key_package",
            "transition_ack",
            "op22_sent",
            "speaking",
        )
    }
    allow_execute = threading.Event()
    finish = threading.Event()
    received: dict[str, object] = {}
    server_errors: list[BaseException] = []

    def handler(conn) -> None:
        try:
            _send_json_frame(conn, {"op": 8, "d": {"heartbeat_interval": 1000}})

            identify = _read_json_until(conn, 0)
            received["identify"] = identify
            events["identify"].set()

            _send_json_frame(
                conn,
                {
                    "op": 2,
                    "d": {
                        "ssrc": 9001,
                        "ip": "127.0.0.1",
                        "port": udp_server.port,
                        "modes": [mode],
                    },
                },
            )

            select_protocol = _read_json_until(conn, 1)
            received["select_protocol"] = select_protocol
            events["select_protocol"].set()

            _send_json_frame(
                conn,
                {
                    "op": 4,
                    "d": {
                        "secret_key": secret_key,
                        "mode": mode,
                        "dave_protocol_version": 1,
                    },
                },
            )

            key_package = _read_binary_frame(conn)
            received["key_package"] = key_package
            events["key_package"].set()

            _send_json_frame(conn, {"op": 11, "d": {"user_ids": ["101", "102"]}})
            _send_json_frame(conn, {"op": 5, "d": {"ssrc": 9002, "user_id": "101"}})
            _send_json_frame(
                conn,
                {"op": 21, "d": {"transition_id": 42, "protocol_version": 0}},
            )

            transition_ack = _read_json_until(conn, 23)
            received["transition_ack"] = transition_ack
            events["transition_ack"].set()

            if not allow_execute.wait(timeout=5.0):
                raise TimeoutError("Timed out waiting to execute DAVE transition")
            _send_json_frame(conn, {"op": 22, "d": {"transition_id": 42}})
            events["op22_sent"].set()

            speaking = _read_json_until(conn, 5)
            received["speaking"] = speaking
            events["speaking"].set()
            finish.wait(timeout=5.0)
        finally:
            for event in events.values():
                event.set()

    server_thread = _start_wss_server(listen_sock, ssl_ctx, handler, server_errors)

    def wait_event(name: str, timeout: float = 3.0) -> None:
        assert events[name].wait(timeout), f"Timed out waiting for {name}"
        if server_errors:
            raise AssertionError(
                f"Loopback WSS server failed: {server_errors[0]!r}"
            ) from server_errors[0]

    engine = _native.VoiceEngine()
    gateway = None
    try:
        gateway = VoiceGateway(
            engine,
            111,
            555,
            222,
            "session-1",
            "token-1",
            f"wss://127.0.0.1:{ws_port}",
            True,
            str(cert_path),
        )
        gateway.connect()
        gateway.wait_ready(5.0)

        assert gateway.ready is True
        assert gateway.ssrc == 9001
        assert gateway.dave_protocol_version == 1
        assert gateway.encryption_mode == mode

        wait_event("identify")
        identify = received["identify"]
        assert identify["op"] == 0
        assert identify["d"] == {
            "server_id": "111",
            "user_id": "555",
            "session_id": "session-1",
            "token": "token-1",
            "max_dave_protocol_version": (
                discord_ext_voice.dave_max_supported_protocol_version()
            ),
        }
        assert identify["d"]["max_dave_protocol_version"] >= 1

        wait_event("select_protocol")
        assert received["select_protocol"] == {
            "op": 1,
            "d": {
                "protocol": "udp",
                "data": {
                    "address": "203.0.113.9",
                    "port": 55555,
                    "mode": mode,
                },
            },
        }
        assert udp_server.received
        assert len(udp_server.received[0]) == 74
        assert struct.unpack(">I", udp_server.received[0][4:8])[0] == 9001

        wait_event("key_package")
        key_package = received["key_package"]
        assert key_package[0] == 26
        assert len(key_package) > 1

        wait_event("transition_ack")
        assert received["transition_ack"] == {
            "op": 23,
            "d": {"transition_id": 42},
        }

        engine.dave().set_passthrough_mode(False)
        assert engine.dave().is_passthrough_mode() is False
        allow_execute.set()
        wait_event("op22_sent")
        assert _wait_for(lambda: engine.dave().is_passthrough_mode() is True)
        assert engine.dave().is_passthrough_mode() is True

        gateway.send_speaking(True)
        wait_event("speaking")
        assert received["speaking"] == {
            "op": 5,
            "d": {"speaking": 1, "delay": 0, "ssrc": 9001},
        }

        gateway.close()
        assert gateway.closed is True
    finally:
        finish.set()
        allow_execute.set()
        if gateway is not None:
            with contextlib.suppress(Exception):
                gateway.close()
        with contextlib.suppress(Exception):
            engine.disconnect()
        udp_server.close()
        with contextlib.suppress(OSError):
            listen_sock.close()
        server_thread.join(timeout=3.0)


def test_native_voice_gateway_session_description_without_dave(tmp_path):
    mode = "aead_xchacha20_poly1305_rtpsize"
    secret_key = list(range(32))
    cert_path, listen_sock, ssl_ctx, ws_port = _make_wss_listener(tmp_path)
    udp_server = _UdpDiscoveryServer().start()

    events = {
        name: threading.Event()
        for name in ("speaking",)
    }
    finish = threading.Event()
    received: dict[str, object] = {}
    binary_frames: list[bytes] = []
    server_errors: list[BaseException] = []

    def handler(conn) -> None:
        try:
            _send_json_frame(conn, {"op": 8, "d": {"heartbeat_interval": 1000}})
            _read_json_until(conn, 0)

            _send_json_frame(
                conn,
                {
                    "op": 2,
                    "d": {
                        "ssrc": 9001,
                        "ip": "127.0.0.1",
                        "port": udp_server.port,
                        "modes": [mode],
                    },
                },
            )
            _read_json_until(conn, 1)

            _send_json_frame(
                conn,
                {
                    "op": 4,
                    "d": {
                        "secret_key": secret_key,
                        "mode": mode,
                        "dave_protocol_version": 0,
                    },
                },
            )

            speaking = _read_json_until(conn, 5, binary_frames=binary_frames)
            received["speaking"] = speaking
            events["speaking"].set()
            finish.wait(timeout=5.0)
        finally:
            for event in events.values():
                event.set()

    server_thread = _start_wss_server(listen_sock, ssl_ctx, handler, server_errors)

    def wait_event(name: str, timeout: float = 3.0) -> None:
        assert events[name].wait(timeout), f"Timed out waiting for {name}"
        if server_errors:
            raise AssertionError(
                f"Loopback WSS server failed: {server_errors[0]!r}"
            ) from server_errors[0]

    engine = _native.VoiceEngine()
    engine.dave().set_passthrough_mode(False)
    gateway = None
    try:
        gateway = VoiceGateway(
            engine,
            111,
            555,
            222,
            "session-1",
            "token-1",
            f"wss://127.0.0.1:{ws_port}",
            True,
            str(cert_path),
        )
        gateway.connect()
        gateway.wait_ready(5.0)

        assert gateway.ready is True
        assert gateway.ssrc == 9001
        assert gateway.encryption_mode == mode
        assert gateway.dave_protocol_version == 0
        assert engine.dave().is_passthrough_mode() is True

        gateway.send_speaking(True)
        wait_event("speaking")
        assert received["speaking"] == {
            "op": 5,
            "d": {"speaking": 1, "delay": 0, "ssrc": 9001},
        }
        assert binary_frames == []

        gateway.close()
        assert gateway.closed is True
    finally:
        finish.set()
        if gateway is not None:
            with contextlib.suppress(Exception):
                gateway.close()
        with contextlib.suppress(Exception):
            engine.disconnect()
        udp_server.close()
        with contextlib.suppress(OSError):
            listen_sock.close()
        server_thread.join(timeout=3.0)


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
