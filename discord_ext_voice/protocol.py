"""discord.py VoiceProtocol implementation backed by the native engine."""

from __future__ import annotations

import asyncio
import contextlib
import inspect
import logging
from typing import Any, Callable, Coroutine, Optional

import discord

from . import _native
from .sinks import AudioSink
from .sources import AudioSource, FileSource

logger = logging.getLogger(__name__)

VoiceGateway = _native.VoiceGateway

AfterCallback = Callable[[Optional[str]], Any]


class NativeVoiceClient(discord.VoiceProtocol):
    """A :class:`discord.VoiceProtocol` using the C++ voice engine."""

    def __init__(self, client: discord.Client, channel: discord.abc.Connectable) -> None:
        super().__init__(client, channel)
        self._engine = _native.VoiceEngine()
        self._gateway: Optional[VoiceGateway] = None

        try:
            self._loop: Optional[asyncio.AbstractEventLoop] = asyncio.get_running_loop()
        except RuntimeError:
            self._loop = None

        self._voice_state_event = asyncio.Event()
        self._server_update_event = asyncio.Event()
        self._session_id: Optional[str] = None
        self._token: Optional[str] = None
        self._endpoint: Optional[str] = None

        self._after: Optional[AfterCallback] = None
        self._on_finish_cb: Optional[Callable[[Optional[str]], None]] = None
        self._playback_generation = 0
        self._active_sink: Optional[AudioSink] = None
        self._tasks: set[asyncio.Task[Any]] = set()

    # ------------------------------------------------------------------
    # Voice gateway event callbacks
    # ------------------------------------------------------------------
    @property
    def _self_user_id(self) -> int:
        user = self.client.user
        return int(user.id) if user is not None else 0

    @property
    def _guild(self) -> Any:
        return getattr(self.channel, "guild", None)

    async def on_voice_state_update(self, data: dict[str, Any]) -> None:
        user_id = data.get("user_id")
        if user_id is not None and self._self_user_id:
            if str(user_id) != str(self._self_user_id):
                return
        if data.get("channel_id") is None and self._gateway is not None:
            await self.disconnect(force=True)
            return
        session_id = data.get("session_id")
        if session_id:
            self._session_id = str(session_id)
            self._voice_state_event.set()

    async def on_voice_server_update(self, data: dict[str, Any]) -> None:
        token = data.get("token")
        endpoint = data.get("endpoint")
        if token and endpoint:
            self._token = str(token)
            self._endpoint = str(endpoint)
            self._server_update_event.set()

    # ------------------------------------------------------------------
    # Connection lifecycle
    # ------------------------------------------------------------------
    async def connect(
        self,
        *,
        timeout: float,
        reconnect: bool,
        self_deaf: bool = False,
        self_mute: bool = False,
    ) -> None:
        loop = asyncio.get_running_loop()
        self._loop = loop
        deadline = loop.time() + timeout

        self._voice_state_event = asyncio.Event()
        self._server_update_event = asyncio.Event()
        self._session_id = None
        self._token = None
        self._endpoint = None

        guild = self._guild
        if guild is None:
            raise RuntimeError("NativeVoiceClient requires a guild voice channel")

        await guild.change_voice_state(
            channel=self.channel, self_deaf=self_deaf, self_mute=self_mute
        )

        try:
            await asyncio.wait_for(
                asyncio.gather(
                    self._voice_state_event.wait(),
                    self._server_update_event.wait(),
                ),
                timeout=timeout,
            )
        except asyncio.TimeoutError:
            raise asyncio.TimeoutError(
                "Timed out waiting for Discord voice state/server updates"
            ) from None

        if not self._session_id or not self._token or not self._endpoint:
            raise ConnectionError("Missing voice connection credentials from Discord")

        remaining = deadline - loop.time()
        if remaining <= 0:
            raise asyncio.TimeoutError("Timed out connecting to the voice gateway")

        self._engine.set_speaking_callback(self._on_speaking)

        gateway = VoiceGateway(
            self._engine,
            guild.id,
            self._self_user_id,
            self.channel.id,
            self._session_id,
            self._token,
            self._endpoint,
        )
        self._gateway = gateway
        try:
            await loop.run_in_executor(None, gateway.connect)
            remaining = deadline - loop.time()
            await loop.run_in_executor(
                None, gateway.wait_ready, max(0.0, remaining)
            )
        except BaseException:
            self._gateway = None
            with contextlib.suppress(Exception):
                await self._close_gateway(gateway, loop)
            with contextlib.suppress(Exception):
                self._engine.disconnect()
            raise

    async def disconnect(self, *, force: bool = False) -> None:
        engine = self._engine

        # Stop recording and playback before tearing down the transport.
        if self._active_sink is not None:
            with contextlib.suppress(Exception):
                self.stop_recording()
        with contextlib.suppress(Exception):
            if engine.is_recording():
                engine.stop_recording()
        with contextlib.suppress(Exception):
            engine.stop_playback()
        with contextlib.suppress(Exception):
            engine.set_speaking_callback(None)

        gateway = self._gateway
        self._gateway = None
        if gateway is not None:
            with contextlib.suppress(Exception):
                await self._close_gateway(gateway, asyncio.get_running_loop())

        with contextlib.suppress(Exception):
            engine.disconnect()

        self._after = None
        self._on_finish_cb = None
        self._playback_generation += 1
        self._active_sink = None
        pending = list(self._tasks)
        for task in pending:
            task.cancel()
        if pending:
            await asyncio.gather(*pending, return_exceptions=True)

        guild = self._guild
        try:
            if guild is not None:
                await guild.change_voice_state(channel=None)
        finally:
            self.cleanup()

    # ------------------------------------------------------------------
    # Thread -> event loop bridging
    # ------------------------------------------------------------------
    def _spawn(self, coro: Coroutine[Any, Any, Any]) -> None:
        try:
            task = asyncio.get_running_loop().create_task(coro)
        except RuntimeError:
            coro.close()
            return
        self._tasks.add(task)
        task.add_done_callback(self._on_task_done)

    def _on_task_done(self, task: asyncio.Task[Any]) -> None:
        self._tasks.discard(task)
        if task.cancelled():
            return
        exc = task.exception()
        if exc is not None:
            logger.debug("Voice background task failed", exc_info=exc)

    @staticmethod
    async def _close_gateway(gateway: Any, loop: asyncio.AbstractEventLoop) -> None:
        close = gateway.close
        if inspect.iscoroutinefunction(close):
            await close()
            return
        result = await loop.run_in_executor(None, close)
        if inspect.isawaitable(result):
            await result

    def _on_speaking(self, speaking: bool) -> None:
        gateway = self._gateway
        if gateway is None or gateway.closed or not gateway.ssrc:
            return
        try:
            result = gateway.send_speaking(bool(speaking))
        except Exception:
            logger.debug("Failed to send speaking update", exc_info=True)
            return
        if inspect.isawaitable(result):
            loop = self._loop
            if loop is not None and not loop.is_closed():
                try:
                    loop.call_soon_threadsafe(self._spawn, result)
                except RuntimeError:
                    close = getattr(result, "close", None)
                    if close is not None:
                        close()
            else:
                close = getattr(result, "close", None)
                if close is not None:
                    close()

    def _dispatch_finished(self, generation: int, error: Optional[str]) -> None:
        if generation != self._playback_generation:
            return
        after = self._after
        self._after = None
        self._on_finish_cb = None
        if after is None:
            return
        try:
            result = after(error)
        except Exception:
            logger.exception("Playback after callback raised")
            return
        if inspect.isawaitable(result):
            self._spawn(result)  # type: ignore[arg-type]

    # ------------------------------------------------------------------
    # Playback
    # ------------------------------------------------------------------
    def play(self, source: AudioSource, *, after: Optional[AfterCallback] = None) -> bool:
        """Start playing an :class:`AudioSource`. Returns ``True`` on success."""
        try:
            running = asyncio.get_running_loop()
        except RuntimeError:
            running = None
        loop = self._loop or running
        if loop is not None:
            self._loop = loop

        self._playback_generation += 1
        generation = self._playback_generation
        self._after = after

        def on_finish(error: Optional[str]) -> None:
            if loop is None or loop.is_closed():
                self._dispatch_finished(generation, error)
                return
            try:
                loop.call_soon_threadsafe(self._dispatch_finished, generation, error)
            except RuntimeError:
                pass

        self._on_finish_cb = on_finish
        try:
            ok = bool(source.start(self._engine, on_finish))
        except BaseException:
            self._after = None
            self._on_finish_cb = None
            raise
        if not ok:
            self._after = None
            self._on_finish_cb = None
        return ok

    def play_file(
        self,
        path_or_url: str,
        *,
        volume: float = 1.0,
        bitrate: int = 128000,
        av_options: Optional[dict[str, str]] = None,
        after: Optional[AfterCallback] = None,
    ) -> bool:
        """Play a local file or URL through FFmpeg."""
        source = FileSource(
            path_or_url, volume=volume, bitrate=bitrate, av_options=av_options
        )
        return self.play(source, after=after)

    def pause(self) -> None:
        self._engine.pause()

    def resume(self) -> None:
        self._engine.resume()

    def stop(self) -> None:
        self._engine.stop_playback()

    def is_playing(self) -> bool:
        return bool(self._engine.is_playing())

    def is_paused(self) -> bool:
        return bool(self._engine.is_paused())

    @property
    def volume(self) -> float:
        return float(self._engine.get_volume())

    @volume.setter
    def volume(self, value: float) -> None:
        self._engine.set_volume(float(value))

    def seek_ms(self, ms: int) -> bool:
        return bool(self._engine.seek_ms(int(ms)))

    # Convenience helpers for PCM streaming.
    def push_pcm(self, data: bytes) -> None:
        self._engine.push_pcm(data)

    def mark_pcm_eof(self) -> None:
        self._engine.mark_pcm_eof()

    # ------------------------------------------------------------------
    # Recording
    # ------------------------------------------------------------------
    def start_recording(self, sink: AudioSink) -> None:
        if self._active_sink is not None or self._engine.is_recording():
            with contextlib.suppress(Exception):
                self.stop_recording()
        loop = self._loop
        if loop is None:
            with contextlib.suppress(RuntimeError):
                loop = asyncio.get_running_loop()
                self._loop = loop
        self._active_sink = sink
        try:
            sink.start(self._engine, loop)
        except BaseException:
            self._active_sink = None
            raise

    def stop_recording(self) -> list[str]:
        files: list[str] = []
        try:
            files = list(self._engine.stop_recording())
        finally:
            sink = self._active_sink
            self._active_sink = None
            if sink is not None:
                with contextlib.suppress(Exception):
                    sink.stop(self._engine)
        return files

    def is_recording(self) -> bool:
        return bool(self._engine.is_recording())

    # ------------------------------------------------------------------
    # Utility properties
    # ------------------------------------------------------------------
    def is_connected(self) -> bool:
        gateway = self._gateway
        if gateway is None or gateway.closed:
            return False
        return bool(self._engine.is_connected())

    @property
    def stats(self) -> dict[str, int]:
        return dict(self._engine.get_stats())

    @property
    def engine(self) -> "_native.VoiceEngine":
        return self._engine

    @property
    def latency(self) -> float:
        gateway = self._gateway
        if gateway is None or gateway.closed:
            return 0.0
        return float(gateway.latency)
