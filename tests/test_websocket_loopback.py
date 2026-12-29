"""Real Boost.Beast + OpenSSL WSS/WS loopback integration tests."""

from __future__ import annotations

import base64
import hashlib
import json
import socket
import ssl
import struct
import subprocess
import threading
import time

from discord_ext_voice import _native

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


def _do_server_handshake(conn: socket.socket) -> str:
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = conn.recv(4096)
        if not chunk:
            raise EOFError("No HTTP upgrade request")
        data += chunk
    lines = data.decode("utf-8", errors="replace").split("\r\n")
    request_line = lines[0]
    headers = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    key = headers["sec-websocket-key"]
    accept = base64.b64encode(
        hashlib.sha1((key + WS_GUID).encode("ascii")).digest()
    ).decode("ascii")
    resp = (
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
    )
    conn.sendall(resp.encode("ascii"))
    return request_line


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


def test_boost_beast_wss_tls_text_binary_and_close_code(tmp_path):
    """End-to-end TLS (OpenSSL) + Boost.Beast WebSocket test with cert verification."""
    cert_path, key_path = _generate_self_signed_cert(tmp_path)

    server_ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    server_ssl_ctx.load_cert_chain(certfile=str(cert_path), keyfile=str(key_path))

    listen_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listen_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listen_sock.bind(("127.0.0.1", 0))
    listen_sock.listen(1)
    listen_sock.settimeout(5.0)
    port = listen_sock.getsockname()[1]

    server_received: list[tuple[int, bytes]] = []
    request_lines: list[str] = []

    def server_worker() -> None:
        raw_conn, _ = listen_sock.accept()
        raw_conn.settimeout(5.0)
        with server_ssl_ctx.wrap_socket(raw_conn, server_side=True) as conn:
            request_lines.append(_do_server_handshake(conn))
            # Send Hello JSON text frame
            _send_ws_frame(conn, 0x1, json.dumps({"op": 8, "d": {"heartbeat_interval": 10000}}).encode("utf-8"))
            # Read client's text response
            op1, payload1 = _read_ws_frame(conn)
            server_received.append((op1, payload1))
            # Send binary DAVE frame
            _send_ws_frame(conn, 0x2, b"\x00\x01\x19external-sender-bytes")
            # Read client's binary response
            op2, payload2 = _read_ws_frame(conn)
            server_received.append((op2, payload2))
            # Close with custom Discord DAVE close code 4017
            close_payload = struct.pack(">H", 4017) + b"DAVE required"
            _send_ws_frame(conn, 0x8, close_payload)
            time.sleep(0.1)

    t = threading.Thread(target=server_worker, daemon=True)
    t.start()

    got_text: list[str] = []
    got_binary: list[bytes] = []
    got_close: list[tuple[int, str]] = []
    text_ev = threading.Event()
    bin_ev = threading.Event()
    close_ev = threading.Event()

    ws = _native.VoiceWebSocket()
    try:
        ws.set_on_text(lambda s: (got_text.append(s), text_ev.set()))
        ws.set_on_binary(lambda b: (got_binary.append(b), bin_ev.set()))
        ws.set_on_close(lambda code, reason: (got_close.append((code, reason)), close_ev.set()))

        ws.connect("127.0.0.1", str(port), "/?v=8", True, True, str(cert_path))
        assert ws.is_connected() is True

        assert text_ev.wait(timeout=3.0)
        assert json.loads(got_text[0]) == {"op": 8, "d": {"heartbeat_interval": 10000}}

        ws.send_text(json.dumps({"op": 0, "d": {"token": "abc"}}))

        assert bin_ev.wait(timeout=3.0)
        assert got_binary[0] == b"\x00\x01\x19external-sender-bytes"

        ws.send_binary(b"\x1a\xde\xad\xbe\xef")

        assert close_ev.wait(timeout=3.0)
        assert got_close[0][0] == 4017
        assert got_close[0][1] == "DAVE required"
        assert ws.is_connected() is False
    finally:
        ws.close()
        t.join(timeout=3.0)
        listen_sock.close()

    assert request_lines and "/?v=8" in request_lines[0]
    assert server_received[0][0] == 0x1
    assert json.loads(server_received[0][1].decode("utf-8")) == {"op": 0, "d": {"token": "abc"}}
    assert server_received[1] == (0x2, b"\x1a\xde\xad\xbe\xef")
