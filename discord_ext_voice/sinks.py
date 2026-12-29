"""Recording sinks for the native voice engine."""

from __future__ import annotations

import asyncio
import contextlib
import logging
from typing import Callable, Optional

from . import _native

logger = logging.getLogger(__name__)

PcmCallback = Callable[[int, int, bytes, int], None]


class AudioSink:
    """Base class for recording destinations."""

    def start(
        self,
        engine: "_native.VoiceEngine",
        loop: Optional[asyncio.AbstractEventLoop] = None,
    ) -> None:
        """Attach this sink to the native engine and begin receiving audio."""
        raise NotImplementedError

    def stop(self, engine: "_native.VoiceEngine") -> None:
        """Detach this sink from the native engine."""
        return None


class PerUserWaveSink(AudioSink):
    """Write one WAV file per speaking user into ``output_dir``."""

    def __init__(self, output_dir: str) -> None:
        self.output_dir = output_dir

    def start(
        self,
        engine: "_native.VoiceEngine",
        loop: Optional[asyncio.AbstractEventLoop] = None,
    ) -> None:
        engine.start_recording_per_user_wav(self.output_dir)


class MixedWaveSink(AudioSink):
    """Mix all active speakers into a single WAV file."""

    def __init__(self, output_path: str) -> None:
        self.output_path = output_path

    def start(
        self,
        engine: "_native.VoiceEngine",
        loop: Optional[asyncio.AbstractEventLoop] = None,
    ) -> None:
        engine.start_recording_mixed_wav(self.output_path)


class CallbackSink(AudioSink):
    """Invoke a Python callback with decoded 48 kHz stereo S16LE PCM."""

    def __init__(
        self,
        callback: PcmCallback,
        loop: Optional[asyncio.AbstractEventLoop] = None,
    ) -> None:
        self.callback = callback
        self.loop = loop
        self._dispatch_cb: Optional[PcmCallback] = None

    def _invoke(self, user_id: int, ssrc: int, pcm: bytes, rtp_timestamp: int) -> None:
        try:
            self.callback(user_id, ssrc, pcm, rtp_timestamp)
        except Exception:
            logger.exception("CallbackSink callback raised")

    def _dispatch(self, user_id: int, ssrc: int, pcm: bytes, rtp_timestamp: int) -> None:
        loop = self.loop
        if loop is None:
            self._invoke(user_id, ssrc, pcm, rtp_timestamp)
            return
        if loop.is_closed():
            return
        try:
            loop.call_soon_threadsafe(
                self._invoke, user_id, ssrc, pcm, rtp_timestamp
            )
        except RuntimeError:
            # Loop was closed between the check and the schedule call.
            pass

    def start(
        self,
        engine: "_native.VoiceEngine",
        loop: Optional[asyncio.AbstractEventLoop] = None,
    ) -> None:
        if self.loop is None and loop is not None:
            self.loop = loop
        self._dispatch_cb = self._dispatch
        engine.set_pcm_callback(self._dispatch_cb)

    def stop(self, engine: "_native.VoiceEngine") -> None:
        engine.set_pcm_callback(None)
        self._dispatch_cb = None


class CompositeSink(AudioSink):
    """Fan audio out to multiple sinks simultaneously."""

    def __init__(self, sinks: list[AudioSink]) -> None:
        self.sinks: list[AudioSink] = list(sinks)

    def start(
        self,
        engine: "_native.VoiceEngine",
        loop: Optional[asyncio.AbstractEventLoop] = None,
    ) -> None:
        started: list[AudioSink] = []
        try:
            for sink in self.sinks:
                sink.start(engine, loop)
                started.append(sink)
        except BaseException:
            for sink in reversed(started):
                with contextlib.suppress(Exception):
                    sink.stop(engine)
            raise

    def stop(self, engine: "_native.VoiceEngine") -> None:
        for sink in reversed(self.sinks):
            try:
                sink.stop(engine)
            except Exception:
                logger.exception("CompositeSink failed to stop %r", sink)
