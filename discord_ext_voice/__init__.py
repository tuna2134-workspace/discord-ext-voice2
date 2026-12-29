"""High-performance C++ backed voice support for discord.py.

The package provides :class:`NativeVoiceClient`, a :class:`discord.VoiceProtocol`
implementation backed by the ``discord_ext_voice._native`` pybind11 extension.
"""

from __future__ import annotations

from . import _native
from .protocol import NativeVoiceClient
from .sinks import (
    AudioSink,
    CallbackSink,
    CompositeSink,
    MixedWaveSink,
    PerUserWaveSink,
)
from .sources import AudioSource, FileSource, PCMSource, URLSource

VoiceGateway = _native.VoiceGateway
VoiceWebSocket = _native.VoiceWebSocket

__version__ = "0.1.0"


def dave_max_supported_protocol_version() -> int:
    """Return the highest DAVE protocol version supported by the native library."""
    return int(_native.dave_max_supported_protocol_version())


def supported_encryption_modes() -> list[str]:
    """Return the voice encryption modes supported by the native library."""
    return list(_native.supported_encryption_modes())


__all__ = [
    "__version__",
    "AudioSink",
    "AudioSource",
    "CallbackSink",
    "CompositeSink",
    "FileSource",
    "MixedWaveSink",
    "NativeVoiceClient",
    "PCMSource",
    "PerUserWaveSink",
    "URLSource",
    "VoiceGateway",
    "VoiceWebSocket",
    "dave_max_supported_protocol_version",
    "supported_encryption_modes",
]
