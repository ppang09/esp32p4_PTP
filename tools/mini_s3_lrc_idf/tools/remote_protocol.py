"""Reference implementation of the P4RC v1 wire protocol (standard library only)."""
import hashlib
import hmac
import struct

COMMAND_MAGIC = b"P4RC"
ACK_MAGIC = b"P4RA"
VERSION = 1
COMMAND_FORMAT = "!4sBBHIII16s"
ACK_FORMAT = "!4sBBBBII16s"
COMMAND_SIZE = struct.calcsize(COMMAND_FORMAT)
ACK_SIZE = struct.calcsize(ACK_FORMAT)


def tag(key: bytes, data: bytes) -> bytes:
    return hmac.new(key, data, hashlib.sha256).digest()[:16]


def encode_command(command: int, sender_id: int, sequence: int,
                   timestamp_ms: int, key: bytes, flags: int = 0) -> bytes:
    head = struct.pack("!4sBBHIII", COMMAND_MAGIC, VERSION, command, flags,
                       sender_id, sequence, timestamp_ms)
    return head + tag(key, head)


def decode_command(packet: bytes, key: bytes):
    if len(packet) != COMMAND_SIZE:
        raise ValueError("invalid command length")
    magic, version, command, flags, sender, sequence, timestamp, auth = struct.unpack(
        COMMAND_FORMAT, packet)
    if magic != COMMAND_MAGIC or version != VERSION or command not in (1, 2, 3):
        raise ValueError("invalid command header")
    if not hmac.compare_digest(auth, tag(key, packet[:20])):
        raise ValueError("command authentication failed")
    return command, flags, sender, sequence, timestamp


def encode_ack(result: int, command: int, sender_id: int,
               sequence: int, key: bytes) -> bytes:
    head = struct.pack("!4sBBBBII", ACK_MAGIC, VERSION, result, command, 0,
                       sender_id, sequence)
    return head + tag(key, head)


def decode_ack(packet: bytes, key: bytes):
    if len(packet) != ACK_SIZE:
        raise ValueError("invalid ACK length")
    values = struct.unpack(ACK_FORMAT, packet)
    if values[0] != ACK_MAGIC or values[1] != VERSION or values[3] not in (1, 2, 3):
        raise ValueError("invalid ACK header")
    if not hmac.compare_digest(values[-1], tag(key, packet[:16])):
        raise ValueError("ACK authentication failed")
    return values[2], values[3], values[5], values[6]
