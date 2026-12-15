"""Small ASCII control envelope for Aragatz v2. Science payloads follow as binary."""
import socket

CAP_MAX_FRAMES = 131072  # Capture IP N_FRAMES limit


def read_line(stream):
    raw = stream.readline(4097)
    if not raw:
        raise EOFError("connection closed before reply")
    if len(raw) > 4096 or not raw.endswith(b"\n"):
        raise ValueError("invalid reply length")
    return raw[:-1].decode("ascii")


def fields(line, prefix):
    words = line.split()
    if not words or words[0] != prefix:
        raise ValueError(line or "empty reply")
    result = {}
    for word in words[1:]:
        key, value = word.split("=", 1)
        if key in result:
            raise ValueError("duplicate field " + key)
        result[key] = value
    return result


def request(host, port, timeout, tokens):
    wire = " ".join(map(str, tokens)).encode("ascii")
    if len(wire) >= 511 or any(v < 32 or v > 126 for v in wire):
        raise ValueError("invalid command")
    with socket.create_connection((host, port), timeout) as sock, sock.makefile("rb") as stream:
        sock.sendall(wire + b"\n")
        return fields(read_line(stream), "OK")
