"""Tests for the native RTP encryption implementation."""

from __future__ import annotations

import ctypes
import ctypes.util
import struct

import pytest

from discord_ext_voice import _native, supported_encryption_modes

XCHACHA_MODE = "aead_xchacha20_poly1305_rtpsize"
AES_GCM_MODE = "aead_aes256_gcm_rtpsize"


def _get_packet_field(packet, name):
    if isinstance(packet, dict):
        return packet[name]
    return getattr(packet, name)


def _make_crypto(key: bytes, mode: str):
    crypto = _native.RtpCrypto()
    crypto.set_secret_key(key, mode)
    assert crypto.is_ready() is True
    return crypto


def _encrypt(crypto, *, sequence=1, timestamp=960, ssrc=1234, payload=b"opus"):
    packet = crypto.encrypt_packet(sequence, timestamp, ssrc, payload)
    packet = bytes(packet)
    assert len(packet) == 12 + len(payload) + 16 + 4
    return packet


def _load_sodium_encrypt():
    lib = ctypes.CDLL(ctypes.util.find_library("sodium") or "libsodium.so")
    assert lib.sodium_init() >= 0
    encrypt = lib.crypto_aead_xchacha20poly1305_ietf_encrypt
    encrypt.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_ulonglong),
        ctypes.c_void_p,
        ctypes.c_ulonglong,
        ctypes.c_void_p,
        ctypes.c_ulonglong,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_void_p,
    ]
    encrypt.restype = ctypes.c_int
    return encrypt


def _seal_xchacha(key: bytes, nonce: bytes, plaintext: bytes, aad: bytes) -> bytes:
    encrypt = _load_sodium_encrypt()
    output = ctypes.create_string_buffer(len(plaintext) + 16)
    output_len = ctypes.c_ulonglong(0)
    key_buf = ctypes.create_string_buffer(key, len(key))
    nonce_buf = ctypes.create_string_buffer(nonce, len(nonce))
    plaintext_buf = ctypes.create_string_buffer(plaintext, max(1, len(plaintext)))
    aad_buf = ctypes.create_string_buffer(aad, max(1, len(aad)))
    rc = encrypt(
        output,
        ctypes.byref(output_len),
        plaintext_buf,
        len(plaintext),
        aad_buf,
        len(aad),
        None,
        nonce_buf,
        key_buf,
    )
    assert rc == 0
    return output.raw[: output_len.value]


def _craft_packet(
    key: bytes,
    *,
    sequence=7,
    timestamp=1920,
    ssrc=4321,
    payload_type=0x78,
    payload=b"opus-payload",
    ext_body=b"",
    padding=b"",
    nonce_counter=9,
) -> bytes:
    """Craft an encrypted RTP packet with optional extension header and padding."""
    assert len(ext_body) % 4 == 0

    first = 0x80
    if ext_body:
        first |= 0x10  # X bit
    if padding:
        first |= 0x20  # P bit

    header = struct.pack(
        ">BBHII", first, payload_type, sequence, timestamp, ssrc
    )
    if ext_body:
        ext_header = struct.pack(">HH", 0xBEDE, len(ext_body) // 4)
    else:
        ext_header = b""

    aad = header + ext_header
    plaintext = ext_body + payload + padding
    nonce = struct.pack(">I", nonce_counter) + b"\x00" * 20
    ciphertext = _seal_xchacha(key, nonce, plaintext, aad)
    return aad + ciphertext + struct.pack(">I", nonce_counter)


def test_supported_encryption_modes_includes_xchacha20():
    modes = supported_encryption_modes()
    assert XCHACHA_MODE in modes


@pytest.mark.parametrize("mode", [XCHACHA_MODE, AES_GCM_MODE])
def test_rtp_crypto_roundtrip(mode):
    if mode not in supported_encryption_modes():
        pytest.skip(f"{mode} is not supported by the native library")

    key = bytes(range(32))
    payload = b"\xf8\xff\xfe" + bytes(range(40))
    crypto = _make_crypto(key, mode)

    sequence = 321
    timestamp = 48000
    ssrc = 0x11223344
    packet = _encrypt(
        crypto,
        sequence=sequence,
        timestamp=timestamp,
        ssrc=ssrc,
        payload=payload,
    )

    assert packet[0] == 0x80
    assert packet[1] == 0x78

    decoded = crypto.decrypt_packet(packet)
    assert decoded is not None
    assert _get_packet_field(decoded, "sequence") == sequence
    assert _get_packet_field(decoded, "timestamp") == timestamp
    assert _get_packet_field(decoded, "ssrc") == ssrc
    assert _get_packet_field(decoded, "payload_type") == 0x78
    assert bytes(_get_packet_field(decoded, "payload")) == payload


def test_rtp_crypto_wrong_key_returns_none():
    key = bytes(range(32))
    other_key = bytes((b + 1) & 0xFF for b in key)
    writer = _make_crypto(key, XCHACHA_MODE)
    packet = _encrypt(writer, payload=b"secret opus frame")

    reader = _make_crypto(other_key, XCHACHA_MODE)
    assert reader.decrypt_packet(packet) is None


def test_rtp_crypto_tampered_ciphertext_returns_none():
    key = bytes(range(32))
    crypto = _make_crypto(key, XCHACHA_MODE)
    packet = bytearray(_encrypt(crypto, payload=b"secret opus frame"))

    packet[12] ^= 0x01  # First ciphertext byte, covered by the Poly1305 tag.

    assert crypto.decrypt_packet(bytes(packet)) is None


@pytest.mark.parametrize("cut", [0, 15, 20, -1])
def test_rtp_crypto_truncated_packet_returns_none(cut):
    key = bytes(range(32))
    crypto = _make_crypto(key, XCHACHA_MODE)
    packet = _encrypt(crypto, payload=b"secret opus frame")

    truncated = b"" if cut == 0 else packet[:cut]
    assert crypto.decrypt_packet(truncated) is None


@pytest.mark.parametrize("payload_type", range(200, 205))
def test_rtp_crypto_rtcp_packet_returns_none(payload_type):
    key = bytes(range(32))
    crypto = _make_crypto(key, XCHACHA_MODE)

    rtcp = bytes([0x80, payload_type]) + b"\x00" * 40
    assert crypto.decrypt_packet(rtcp) is None


def test_rtp_crypto_skips_header_extension_body():
    key = bytes(range(32))
    crypto = _make_crypto(key, XCHACHA_MODE)

    ext_body = b"\x01\x02\x03\x04\x05\x06\x07\x08"
    payload = b"opus-after-extension"
    packet = _craft_packet(
        key,
        payload=payload,
        ext_body=ext_body,
        payload_type=0x78,
    )

    assert packet[0] & 0x10

    decoded = crypto.decrypt_packet(packet)
    assert decoded is not None
    assert bytes(_get_packet_field(decoded, "payload")) == payload


def test_rtp_crypto_strips_padding():
    key = bytes(range(32))
    crypto = _make_crypto(key, XCHACHA_MODE)

    payload = b"opus-with-padding"
    padding = b"\x00\x00\x03"  # Last byte is the total padding length (3).
    packet = _craft_packet(key, payload=payload, padding=padding)

    assert packet[0] & 0x20

    decoded = crypto.decrypt_packet(packet)
    assert decoded is not None
    assert bytes(_get_packet_field(decoded, "payload")) == payload


def test_rtp_crypto_rejects_invalid_padding_length():
    key = bytes(range(32))
    crypto = _make_crypto(key, XCHACHA_MODE)

    bad_padding = b"\x00\x00\x00"  # Padding length byte cannot be zero.
    packet = _craft_packet(key, padding=bad_padding)

    assert crypto.decrypt_packet(packet) is None
