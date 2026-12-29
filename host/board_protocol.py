"""Small ASCII control envelope for Aragatz v2. Science payloads follow as binary."""
import secrets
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


def reboot(host, port, timeout):
    """Confirm once on the same connection. Never retransmit a reset request."""
    nonce = secrets.token_hex(8)
    with socket.create_connection((host, port), timeout) as sock, sock.makefile("rb") as stream:
        sock.sendall(f"reboot prepare {nonce}\n".encode("ascii"))
        ticket = fields(read_line(stream), "OK").get("challenge", "")
        if (len(ticket) != 24 or not ticket.startswith(nonce)
                or any(c not in "0123456789abcdef" for c in ticket)):
            raise ValueError("Invalid reboot challenge. Reset not requested.")
        try:
            sock.sendall(f"reboot confirm {ticket}\n".encode("ascii"))
            line = read_line(stream)
            if line == f"OK accepted=1 reboot=1 ticket={ticket}":
                return {"accepted": "1", "reboot": "1"}
            if not line.startswith("ERR "):
                raise ValueError("Invalid reboot acknowledgement")
        except (OSError, EOFError, ValueError) as exc:
            raise RuntimeError("Reboot unconfirmed. Check TFTP logs before retrying.") from exc
        raise ValueError(line)
