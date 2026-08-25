#!/usr/bin/env python3
"""Mock ESP32-P4 UDP receiver for Windows/Linux development."""
import argparse
import random
import socket
import time
from remote_protocol import decode_command, encode_ack

NAMES = {1: "APERTURE_UP", 2: "APERTURE_DOWN", 3: "SHOOT"}
RESULTS = {"accepted": 0, "duplicate": 1, "invalid": 2, "auth-failed": 3,
           "queue-full": 4, "disabled": 5}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=5002)
    parser.add_argument("--key", required=True)
    parser.add_argument("--result", choices=RESULTS, default="accepted")
    parser.add_argument("--drop-rate", type=float, default=0.0)
    parser.add_argument("--delay-ms", type=int, default=0)
    parser.add_argument("--drop-first", action="store_true",
                        help="drop first copy; ACK retransmission as DUPLICATE")
    args = parser.parse_args()
    if not 0 <= args.drop_rate <= 1:
        parser.error("--drop-rate must be between 0 and 1")
    key = args.key.encode()
    seen = set()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.bind, args.port))
    print(f"mock P4 listening on {args.bind}:{args.port}")
    while True:
        packet, peer = sock.recvfrom(2048)
        try:
            command, flags, sender, sequence, timestamp = decode_command(packet, key)
        except ValueError as exc:
            print(f"reject {peer}: {exc}")
            continue
        identity = (sender, sequence)
        duplicate = identity in seen
        seen.add(identity)
        print(f"{peer} sender={sender:08x} seq={sequence} command={NAMES[command]} "
              f"timestamp={timestamp} duplicate={duplicate}")
        if args.drop_first and not duplicate:
            print("dropping first ACK")
            continue
        if random.random() < args.drop_rate:
            print("dropping ACK by configured rate")
            continue
        if args.delay_ms:
            time.sleep(args.delay_ms / 1000)
        result = 1 if duplicate else RESULTS[args.result]
        sock.sendto(encode_ack(result, command, sender, sequence, key), peer)


if __name__ == "__main__":
    main()
