"""Tests for the native DAVE (E2EE) manager bindings."""

from __future__ import annotations

from discord_ext_voice import _native, dave_max_supported_protocol_version


def test_dave_max_supported_protocol_version():
    version = dave_max_supported_protocol_version()
    assert version >= 1


def test_dave_manager_lifecycle():
    dave = _native.DaveManager()
    version = dave_max_supported_protocol_version()

    dave.init_session(version, 123456789, 987654321)
    assert dave.get_protocol_version() == version

    dave.add_recognized_user(101)
    dave.add_recognized_user(102)
    dave.remove_recognized_user(101)
    dave.remove_recognized_user(102)

    key_package = dave.get_marshalled_key_package()
    assert isinstance(key_package, (bytes, bytearray))
    assert len(key_package) > 0

    dave.reset_session()
    assert dave.get_protocol_version() == 0


def test_dave_manager_passthrough_toggle_and_encrypt_audio():
    dave = _native.DaveManager()

    assert dave.is_passthrough_mode() is True

    dave.set_passthrough_mode(False)
    assert dave.is_passthrough_mode() is False

    dave.set_passthrough_mode(True)
    assert dave.is_passthrough_mode() is True

    opus = b"\xf8\xff\xfe\x01\x02\x03\x04\x05"
    output = dave.encrypt_audio(4321, opus)
    assert bytes(output) == opus
