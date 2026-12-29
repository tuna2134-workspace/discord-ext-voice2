"""Playable audio source descriptors for the native voice engine."""

from __future__ import annotations

from typing import Callable, Optional

from . import _native

FinishCallback = Callable[[Optional[str]], None]


class AudioSource:
    """Base class for something that can be played by :class:`NativeVoiceClient`."""

    def __init__(self, *, volume: float = 1.0, bitrate: int = 128000) -> None:
        self.volume = float(volume)
        self.bitrate = int(bitrate)

    def start(
        self,
        engine: "_native.VoiceEngine",
        on_finish: Optional[FinishCallback] = None,
    ) -> bool:
        """Start playback on the native engine. Returns ``True`` on success."""
        raise NotImplementedError


class FileSource(AudioSource):
    """Play a local media file through FFmpeg."""

    def __init__(
        self,
        path: str,
        volume: float = 1.0,
        bitrate: int = 128000,
        av_options: Optional[dict[str, str]] = None,
    ) -> None:
        super().__init__(volume=volume, bitrate=bitrate)
        self.path = path
        self.av_options: dict[str, str] = dict(av_options) if av_options else {}

    def start(
        self,
        engine: "_native.VoiceEngine",
        on_finish: Optional[FinishCallback] = None,
    ) -> bool:
        return bool(
            engine.play_file(
                self.path,
                av_options=dict(self.av_options),
                bitrate=self.bitrate,
                volume=self.volume,
                on_finish=on_finish,
            )
        )


class URLSource(AudioSource):
    """Play a remote media URL through FFmpeg with optional reconnect handling."""

    def __init__(
        self,
        url: str,
        volume: float = 1.0,
        bitrate: int = 128000,
        reconnect: bool = True,
        av_options: Optional[dict[str, str]] = None,
    ) -> None:
        super().__init__(volume=volume, bitrate=bitrate)
        self.url = url
        self.reconnect = bool(reconnect)
        options: dict[str, str] = dict(av_options) if av_options else {}
        if self.reconnect:
            options.setdefault("reconnect", "1")
            options.setdefault("reconnect_streamed", "1")
            options.setdefault("reconnect_delay_max", "5")
        self.av_options = options

    def start(
        self,
        engine: "_native.VoiceEngine",
        on_finish: Optional[FinishCallback] = None,
    ) -> bool:
        return bool(
            engine.play_file(
                self.url,
                av_options=dict(self.av_options),
                bitrate=self.bitrate,
                volume=self.volume,
                on_finish=on_finish,
            )
        )


class PCMSource(AudioSource):
    """Stream raw 48 kHz stereo S16LE PCM into the native encoder."""

    def __init__(self, bitrate: int = 128000, volume: float = 1.0) -> None:
        super().__init__(volume=volume, bitrate=bitrate)
        self._engine: Optional["_native.VoiceEngine"] = None

    def start(
        self,
        engine: "_native.VoiceEngine",
        on_finish: Optional[FinishCallback] = None,
    ) -> bool:
        ok = bool(
            engine.play_pcm_stream(
                bitrate=self.bitrate,
                volume=self.volume,
                on_finish=on_finish,
            )
        )
        self._engine = engine if ok else None
        return ok

    def push_pcm(self, data: bytes) -> None:
        """Queue raw 48 kHz stereo S16LE PCM bytes."""
        if self._engine is None:
            raise RuntimeError("PCMSource is not currently playing")
        self._engine.push_pcm(data)

    def mark_eof(self) -> None:
        """Signal that no more PCM will be pushed."""
        if self._engine is not None:
            self._engine.mark_pcm_eof()

    def detach(self) -> None:
        self._engine = None
