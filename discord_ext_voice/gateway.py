"""Async Discord Voice Gateway v8 client with DAVE (E2EE) support."""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import struct
import time
from typing import TYPE_CHECKING, Any, Optional

from . import _native

if TYPE_CHECKING:
    import discord

logger = logging.getLogger(__name__)

# Voice gateway opcodes.
OP_IDENTIFY = 0
OP_SELECT_PROTOCOL = 1
OP_READY = 2
OP_HEARTBEAT = 3
OP_SESSION_DESCRIPTION = 4
OP_SPEAKING = 5
OP_HEARTBEAT_ACK = 6
OP_HELLO = 8
OP_CLIENTS_CONNECT = 11
OP_CLIENT_DISCONNECT = 13

# DAVE protocol opcodes.
OP_DAVE_PREPARE_TRANSITION = 21
OP_DAVE_EXECUTE_TRANSITION = 22
OP_DAVE_TRANSITION_READY = 23
OP_DAVE_PREPARE_EPOCH = 24
OP_DAVE_EXTERNAL_SENDER = 25
OP_DAVE_MLS_KEY_PACKAGE = 26
OP_DAVE_MLS_PROPOSALS = 27
OP_DAVE_MLS_COMMIT_WELCOME = 28
OP_DAVE_MLS_ANNOUNCE_COMMIT_TRANSITION = 29
OP_DAVE_MLS_WELCOME = 30
OP_DAVE_MLS_INVALID_COMMIT_WELCOME = 31


def _parse_endpoint(endpoint: str) -> tuple[str, str, bool]:
    """Parse a voice gateway endpoint into ``(host, port, use_ssl)``."""
    raw = endpoint.strip()
    use_ssl = True
    if raw.startswith("wss://"):
        raw = raw[len("wss://") :]
    elif raw.startswith("ws://"):
        raw = raw[len("ws://") :]
        use_ssl = False
    elif raw.startswith("https://"):
        raw = raw[len("https://") :]

    # Strip any path, query, or trailing slash.
    raw = raw.split("/", 1)[0].split("?", 1)[0]
    default_port = "443" if use_ssl else "80"

    if raw.startswith("["):
        end = raw.find("]")
        if end != -1:
            host = raw[1:end]
            remainder = raw[end + 1 :]
            port = remainder[1:] if remainder.startswith(":") else default_port
            return host, port or default_port, use_ssl

    if raw.count(":") == 1:
        host, port = raw.rsplit(":", 1)
        return host, port or default_port, use_ssl

    return raw, default_port, use_ssl


class VoiceGateway:
    """Client for the Discord Voice Gateway (v8) including DAVE opcodes."""

    def __init__(
        self,
        client: "discord.Client",
        engine: "_native.VoiceEngine",
        server_id: int,
        user_id: int,
        channel_id: int,
        session_id: str,
        token: str,
        endpoint: str,
    ) -> None:
        self.client = client
        self.engine = engine
        self.server_id = int(server_id)
        self.user_id = int(user_id)
        self.channel_id = int(channel_id)
        self.session_id = session_id
        self.token = token
        self.endpoint = endpoint

        self.ws: Optional[_native.VoiceWebSocket] = None
        self.seq: int = -1
        self.ssrc: int = 0
        self.ip: str = ""
        self.port: int = 0
        self.encryption_mode: str = ""
        self.dave_protocol_version: int = 0

        self.ready_event = asyncio.Event()
        self.ready = False

        self._dave = engine.dave()
        self._recognized_users: set[int] = set()
        self._pending_transitions: dict[int, int] = {}
        self._heartbeat_task: Optional[asyncio.Task[None]] = None
        self._receive_task: Optional[asyncio.Task[None]] = None
        self._heartbeat_nonce = 0
        self._last_heartbeat_sent: Optional[float] = None
        self._latency: float = 0.0
        self._send_lock = asyncio.Lock()
        self._incoming_queue: asyncio.Queue[tuple[str, Any]] = asyncio.Queue()
        self._closed = False
        self._close_started = False
        self._error: Optional[BaseException] = None

    # ------------------------------------------------------------------
    # State helpers
    # ------------------------------------------------------------------
    @property
    def closed(self) -> bool:
        if self._closed:
            return True
        ws = self.ws
        return ws is None or not ws.is_connected()

    @property
    def latency(self) -> float:
        """Last measured heartbeat round-trip latency in seconds."""
        return self._latency

    # ------------------------------------------------------------------
    # Connection lifecycle
    # ------------------------------------------------------------------
    async def connect(self) -> None:
        """Open the WebSocket connection and start the receive loop."""
        if self.ws is not None and self.ws.is_connected():
            return
        self._closed = False
        self._close_started = False
        self._error = None
        self.ready = False
        self.ready_event = asyncio.Event()

        host, port, use_ssl = _parse_endpoint(self.endpoint)
        loop = asyncio.get_running_loop()
        queue: asyncio.Queue[tuple[str, Any]] = asyncio.Queue()
        self._incoming_queue = queue

        def enqueue(item: tuple[str, Any]) -> None:
            if loop.is_closed():
                return
            try:
                loop.call_soon_threadsafe(queue.put_nowait, item)
            except RuntimeError:
                pass

        def on_text(message: str) -> None:
            enqueue(("text", message))

        def on_binary(data: bytes) -> None:
            enqueue(("binary", data))

        def on_close(code: int, reason: str) -> None:
            enqueue(("close", (int(code), str(reason))))

        ws = _native.VoiceWebSocket()
        self.ws = ws
        ws.set_on_text(on_text)
        ws.set_on_binary(on_binary)
        ws.set_on_close(on_close)
        try:
            await loop.run_in_executor(
                None, ws.connect, host, port, "/?v=8", use_ssl, True, ""
            )
        except BaseException:
            with contextlib.suppress(Exception):
                ws.set_on_text(None)
            with contextlib.suppress(Exception):
                ws.set_on_binary(None)
            with contextlib.suppress(Exception):
                ws.set_on_close(None)
            self.ws = None
            raise
        self._receive_task = asyncio.create_task(
            self._receive_loop(), name="discord-ext-voice-receive"
        )

    async def wait_ready(self, timeout: Optional[float] = None) -> None:
        """Wait until the voice session description has been processed."""
        await asyncio.wait_for(self.ready_event.wait(), timeout=timeout)
        if not self.ready:
            if self._error is not None:
                raise ConnectionError("Voice gateway closed before becoming ready") from self._error
            raise ConnectionError("Voice gateway closed before becoming ready")

    async def close(self) -> None:
        """Cancel background tasks and close the WebSocket and session."""
        if self._close_started:
            return
        self._close_started = True
        self._closed = True

        current = asyncio.current_task()
        tasks = [
            task
            for task in (self._heartbeat_task, self._receive_task)
            if task is not None and task is not current
        ]
        self._heartbeat_task = None
        self._receive_task = None
        for task in tasks:
            task.cancel()
        if tasks:
            await asyncio.gather(*tasks, return_exceptions=True)

        ws = self.ws
        self.ws = None
        if ws is not None:
            with contextlib.suppress(Exception):
                ws.set_on_text(None)
            with contextlib.suppress(Exception):
                ws.set_on_binary(None)
            with contextlib.suppress(Exception):
                ws.set_on_close(None)
            loop = asyncio.get_running_loop()
            with contextlib.suppress(Exception):
                await loop.run_in_executor(None, ws.close)

        if not self.ready_event.is_set():
            self.ready_event.set()

    # ------------------------------------------------------------------
    # Low-level send helpers
    # ------------------------------------------------------------------
    async def _send_json(self, payload: dict[str, Any]) -> None:
        ws = self.ws
        if ws is None or not ws.is_connected():
            raise ConnectionError("Voice gateway WebSocket is not connected")
        async with self._send_lock:
            ws.send_text(json.dumps(payload))

    async def _send_binary(self, opcode: int, payload: bytes = b"") -> None:
        ws = self.ws
        if ws is None or not ws.is_connected():
            raise ConnectionError("Voice gateway WebSocket is not connected")
        data = bytes((opcode & 0xFF,)) + bytes(payload)
        async with self._send_lock:
            ws.send_binary(data)

    async def send_speaking(self, speaking: bool, ssrc: int) -> None:
        """Send an Op 5 SPEAKING update for the given SSRC."""
        await self._send_json(
            {
                "op": OP_SPEAKING,
                "d": {
                    "speaking": 1 if speaking else 0,
                    "delay": 0,
                    "ssrc": int(ssrc),
                },
            }
        )

    # ------------------------------------------------------------------
    # Receive / heartbeat loops
    # ------------------------------------------------------------------
    async def _receive_loop(self) -> None:
        try:
            while True:
                kind, payload = await self._incoming_queue.get()
                if kind == "text":
                    await self._handle_json(json.loads(payload))
                elif kind == "binary":
                    await self._handle_binary_frame(payload)
                elif kind == "close":
                    code, reason = payload
                    logger.debug(
                        "Voice gateway WebSocket closed (code=%s, reason=%s)",
                        code,
                        reason,
                    )
                    if self._error is None:
                        self._error = ConnectionError(
                            "Voice gateway WebSocket closed"
                        )
                    break
                else:
                    logger.debug("Ignoring unknown voice gateway frame %r", kind)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            logger.exception("Voice gateway receive loop failed")
            self._error = exc
        finally:
            self._closed = True
            if not self.ready_event.is_set():
                self.ready_event.set()

    async def _heartbeat_loop(self, interval_ms: float) -> None:
        interval = max(interval_ms, 1000.0) / 1000.0
        try:
            while not self._closed:
                await asyncio.sleep(interval)
                if self._closed:
                    break
                self._heartbeat_nonce += 1
                self._last_heartbeat_sent = time.monotonic()
                await self._send_json(
                    {
                        "op": OP_HEARTBEAT,
                        "d": {
                            "t": self._heartbeat_nonce,
                            "seq_ack": self.seq,
                        },
                    }
                )
        except asyncio.CancelledError:
            raise
        except Exception:
            logger.exception("Voice gateway heartbeat loop failed")
            if self._error is None:
                self._error = ConnectionError("Voice gateway heartbeat failed")

    # ------------------------------------------------------------------
    # JSON dispatch
    # ------------------------------------------------------------------
    async def _handle_json(self, data: dict[str, Any]) -> None:
        seq = data.get("seq")
        if seq is not None:
            with contextlib.suppress(TypeError, ValueError):
                self.seq = int(seq)

        op = data.get("op")
        payload = data.get("d") or {}

        if op == OP_HELLO:
            await self._on_hello(payload)
        elif op == OP_HEARTBEAT_ACK:
            self._on_heartbeat_ack()
        elif op == OP_READY:
            await self._on_ready(payload)
        elif op == OP_SESSION_DESCRIPTION:
            await self._on_session_description(payload)
        elif op == OP_SPEAKING:
            self._on_speaking(payload)
        elif op == OP_CLIENTS_CONNECT:
            self._on_clients_connect(payload)
        elif op == OP_CLIENT_DISCONNECT:
            self._on_client_disconnect(payload)
        elif op == OP_DAVE_PREPARE_TRANSITION:
            await self._on_prepare_transition(payload)
        elif op == OP_DAVE_EXECUTE_TRANSITION:
            self._on_execute_transition(payload)
        elif op == OP_DAVE_PREPARE_EPOCH:
            await self._on_prepare_epoch(payload)
        else:
            logger.debug("Ignoring unhandled voice gateway opcode %r", op)

    async def _on_hello(self, payload: dict[str, Any]) -> None:
        interval = float(payload.get("heartbeat_interval", 13750))
        if self._heartbeat_task is None or self._heartbeat_task.done():
            self._heartbeat_task = asyncio.create_task(
                self._heartbeat_loop(interval), name="discord-ext-voice-heartbeat"
            )
        await self._send_json(
            {
                "op": OP_IDENTIFY,
                "d": {
                    "server_id": str(self.server_id),
                    "user_id": str(self.user_id),
                    "session_id": self.session_id,
                    "token": self.token,
                    "max_dave_protocol_version": int(
                        _native.dave_max_supported_protocol_version()
                    ),
                },
            }
        )

    def _on_heartbeat_ack(self) -> None:
        if self._last_heartbeat_sent is not None:
            self._latency = max(0.0, time.monotonic() - self._last_heartbeat_sent)

    async def _on_ready(self, payload: dict[str, Any]) -> None:
        self.ssrc = int(payload["ssrc"])
        self.ip = str(payload["ip"])
        self.port = int(payload["port"])

        server_modes = [str(mode) for mode in payload.get("modes", [])]
        supported = list(_native.supported_encryption_modes())
        supported_set = set(supported)
        chosen = next((mode for mode in server_modes if mode in supported_set), None)
        if chosen is None:
            raise RuntimeError(
                f"No mutually supported encryption mode: server={server_modes!r} "
                f"supported={supported!r}"
            )
        self.encryption_mode = chosen

        loop = asyncio.get_running_loop()
        external_ip, external_port = await loop.run_in_executor(
            None, self.engine.connect_udp, self.ip, self.port, self.ssrc
        )
        await self._send_json(
            {
                "op": OP_SELECT_PROTOCOL,
                "d": {
                    "protocol": "udp",
                    "data": {
                        "address": str(external_ip),
                        "port": int(external_port),
                        "mode": self.encryption_mode,
                    },
                },
            }
        )

    async def _on_session_description(self, payload: dict[str, Any]) -> None:
        secret_key = bytes(payload["secret_key"])
        mode = str(payload["mode"])
        dave_version = int(payload.get("dave_protocol_version", 0) or 0)

        self.engine.set_secret_key(secret_key, mode)

        if dave_version > 0:
            self.dave_protocol_version = dave_version
            await self._init_dave_session(dave_version)
        else:
            self.dave_protocol_version = 0
            self._dave.set_passthrough_mode(True)

        self.ready = True
        self.ready_event.set()

    async def _init_dave_session(self, protocol_version: int) -> None:
        version = int(protocol_version)
        if version <= 0:
            version = int(self.dave_protocol_version or self._dave.get_protocol_version())
        self.dave_protocol_version = version
        self._dave.init_session(version, self.channel_id, self.user_id)
        key_package = bytes(self._dave.get_marshalled_key_package())
        await self._send_binary(OP_DAVE_MLS_KEY_PACKAGE, key_package)

    def _on_speaking(self, payload: dict[str, Any]) -> None:
        ssrc = int(payload["ssrc"])
        user_id = int(payload["user_id"])
        self.engine.register_ssrc(ssrc, user_id)

    def _on_clients_connect(self, payload: dict[str, Any]) -> None:
        for raw_uid in payload.get("user_ids", []):
            uid = int(raw_uid)
            self._recognized_users.add(uid)
            self._dave.add_recognized_user(uid)

    def _on_client_disconnect(self, payload: dict[str, Any]) -> None:
        raw_uid = payload.get("user_id")
        if raw_uid is None:
            return
        uid = int(raw_uid)
        self._recognized_users.discard(uid)
        self._dave.remove_recognized_user(uid)
        self._dave.remove_decryptor(uid)
        self.engine.unregister_user(uid)

    # ------------------------------------------------------------------
    # DAVE JSON transition handling
    # ------------------------------------------------------------------
    def _apply_transition(self, protocol_version: int) -> None:
        if protocol_version == 0:
            self._dave.set_passthrough_mode(True)
            return
        self._dave.setup_encryptor(self.user_id, self.ssrc)
        for uid in sorted(self._recognized_users):
            if uid != self.user_id:
                self._dave.setup_decryptor(uid)
        self._dave.set_passthrough_mode(False)

    async def _send_transition_ready(self, transition_id: int) -> None:
        if transition_id != 0:
            await self._send_json(
                {
                    "op": OP_DAVE_TRANSITION_READY,
                    "d": {"transition_id": int(transition_id)},
                }
            )

    async def _send_invalid_commit_welcome(self, transition_id: int) -> None:
        await self._send_json(
            {
                "op": OP_DAVE_MLS_INVALID_COMMIT_WELCOME,
                "d": {"transition_id": int(transition_id)},
            }
        )

    async def _on_prepare_transition(self, payload: dict[str, Any]) -> None:
        transition_id = int(payload.get("transition_id", 0))
        protocol_version = int(payload.get("protocol_version", 0))
        self._pending_transitions[transition_id] = protocol_version
        if protocol_version == 0:
            self._dave.set_passthrough_mode(True)
        if transition_id != 0:
            await self._send_transition_ready(transition_id)

    def _on_execute_transition(self, payload: dict[str, Any]) -> None:
        transition_id = int(payload.get("transition_id", 0))
        protocol_version = self._pending_transitions.pop(
            transition_id, int(self._dave.get_protocol_version())
        )
        logger.debug(
            "Executing DAVE transition %s (protocol version %s)",
            transition_id,
            protocol_version,
        )
        self._apply_transition(protocol_version)

    async def _on_prepare_epoch(self, payload: dict[str, Any]) -> None:
        epoch = int(payload.get("epoch", 0))
        protocol_version = int(payload.get("protocol_version", 0) or 0)
        if epoch == 1:
            await self._init_dave_session(protocol_version)

    # ------------------------------------------------------------------
    # Binary DAVE frame handling
    # ------------------------------------------------------------------
    async def _handle_binary_frame(self, raw: bytes) -> None:
        if len(raw) < 3:
            return
        seq = struct.unpack_from(">H", raw, 0)[0]
        self.seq = seq
        opcode = raw[2]
        payload = raw[3:]
        await self._handle_binary(opcode, payload)

    async def _handle_binary(self, opcode: int, payload: bytes) -> None:
        if opcode == OP_DAVE_EXTERNAL_SENDER:
            self._dave.set_external_sender(payload)
        elif opcode == OP_DAVE_MLS_PROPOSALS:
            commit_welcome = bytes(self._dave.process_proposals(payload))
            if commit_welcome:
                await self._send_binary(OP_DAVE_MLS_COMMIT_WELCOME, commit_welcome)
        elif opcode == OP_DAVE_MLS_ANNOUNCE_COMMIT_TRANSITION:
            await self._on_announce_commit_transition(payload)
        elif opcode == OP_DAVE_MLS_WELCOME:
            await self._on_welcome(payload)
        else:
            logger.debug("Ignoring unhandled DAVE binary opcode %r", opcode)

    async def _on_announce_commit_transition(self, payload: bytes) -> None:
        if len(payload) < 2:
            logger.warning("Ignoring truncated DAVE announce commit transition payload")
            return
        transition_id = struct.unpack_from(">H", payload, 0)[0]
        commit = payload[2:]
        failed, ignored, roster = self._dave.process_commit(commit)
        if failed:
            await self._send_invalid_commit_welcome(transition_id)
            await self._init_dave_session(
                self.dave_protocol_version or self._dave.get_protocol_version()
            )
            return
        if ignored:
            return
        for uid in roster:
            self._recognized_users.add(int(uid))
        protocol_version = int(self._dave.get_protocol_version())
        await self._handle_commit_welcome_transition(transition_id, protocol_version)

    async def _on_welcome(self, payload: bytes) -> None:
        if len(payload) < 2:
            logger.warning("Ignoring truncated DAVE welcome payload")
            return
        transition_id = struct.unpack_from(">H", payload, 0)[0]
        welcome = payload[2:]
        roster = self._dave.process_welcome(welcome)
        if not roster:
            await self._send_invalid_commit_welcome(transition_id)
            await self._init_dave_session(
                self.dave_protocol_version or self._dave.get_protocol_version()
            )
            return
        for uid in roster:
            self._recognized_users.add(int(uid))
        protocol_version = int(self._dave.get_protocol_version())
        await self._handle_commit_welcome_transition(transition_id, protocol_version)

    async def _handle_commit_welcome_transition(
        self, transition_id: int, protocol_version: int
    ) -> None:
        self._pending_transitions[transition_id] = protocol_version
        if transition_id != 0:
            await self._send_transition_ready(transition_id)
        else:
            self._pending_transitions.pop(transition_id, None)
            self._apply_transition(protocol_version)
