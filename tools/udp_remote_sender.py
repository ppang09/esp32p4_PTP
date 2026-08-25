#!/usr/bin/env python3
"""Send authenticated UDP camera commands to the ESP32-P4 remote endpoint."""

import argparse
import pathlib
import socket
import sys
import time

PC_RECEIVER_DIR = pathlib.Path(__file__).resolve().parents[1] / "pc_receiver"
if str(PC_RECEIVER_DIR) not in sys.path:
    sys.path.insert(0, str(PC_RECEIVER_DIR))

# Re-export the protocol API so existing tests and imports remain compatible.
from udp_remote_protocol import *  # noqa: E402,F403


def argparse_u32(value):
    try:
        return parse_u32(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, help="ESP32-P4 IPv4 address")
    parser.add_argument("--port", type=int, default=5002)
    parser.add_argument("--key", required=True, help="HMAC shared secret")
    parser.add_argument("--sender-id", type=argparse_u32, required=True)
    parser.add_argument("--sequence", type=argparse_u32,
                        help="uint32 sequence; defaults to a time-based increasing value")
    parser.add_argument("--command", choices=sorted(COMMANDS), required=True)
    parser.add_argument("--repeat", type=int, choices=(1, 3), default=1,
                        help="send the exact same packet once or three times")
    parser.add_argument("--timeout", type=float, default=1.5)
    args = parser.parse_args()

    if not 1 <= args.port <= 65535:
        parser.error("--port must be between 1 and 65535")
    if len(args.key) < 16 or args.key in ("change-me", "not-configured"):
        parser.error("--key must be a configured secret of at least 16 characters")

    sequence = args.sequence
    if sequence is None:
        sequence = int(time.time() * 1000) & 0xFFFFFFFF
    command = COMMANDS[args.command]
    packet = encode_command(command, args.sender_id, sequence, int(time.time()), args.key)
    target = (args.host, args.port)

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.settimeout(args.timeout)
        for attempt in range(1, args.repeat + 1):
            sock.sendto(packet, target)
            try:
                response, peer = sock.recvfrom(128)
                ack = decode_ack(response, args.key)
                if ack["sender_id"] != args.sender_id or ack["sequence"] != sequence:
                    raise ValueError("ACK does not match the transmitted command")
                print(
                    f"attempt={attempt} peer={peer[0]}:{peer[1]} "
                    f"result={ACK_RESULTS[ack['result']]} "
                    f"command={COMMAND_NAMES.get(ack['command'], ack['command'])} "
                    f"sender=0x{ack['sender_id']:08x} sequence={ack['sequence']}"
                )
            except socket.timeout:
                print(f"attempt={attempt} timeout waiting for ACK")
            if attempt < args.repeat:
                time.sleep(0.15)


if __name__ == "__main__":
    main()
