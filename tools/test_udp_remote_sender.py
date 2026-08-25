import queue
import struct
import unittest

import udp_remote_sender as protocol


class UdpRemoteProtocolTests(unittest.TestCase):
    KEY = "unit-test-secret-key"

    def packet(self, **overrides):
        values = {
            "command": 3,
            "sender_id": 0x12345678,
            "sequence": 0x89ABCDEF,
            "timestamp": 0x10203040,
            "key": self.KEY,
        }
        values.update(overrides)
        return protocol.encode_command(**values)

    def test_command_round_trip_and_network_endian(self):
        packet = self.packet()
        self.assertEqual(len(packet), 36)
        self.assertEqual(packet[:4], b"P4RC")
        self.assertEqual(packet[8:12], bytes.fromhex("12345678"))
        self.assertEqual(packet[12:16], bytes.fromhex("89abcdef"))
        decoded = protocol.decode_command(packet, self.KEY)
        self.assertEqual(decoded["command"], 3)
        self.assertEqual(decoded["sender_id"], 0x12345678)
        self.assertEqual(decoded["sequence"], 0x89ABCDEF)

    def test_one_byte_change_fails_authentication(self):
        packet = bytearray(self.packet())
        packet[19] ^= 1
        with self.assertRaisesRegex(ValueError, "authentication"):
            protocol.decode_command(bytes(packet), self.KEY)

    def test_invalid_lengths_magic_version_and_command_are_rejected(self):
        with self.assertRaisesRegex(ValueError, "length"):
            protocol.decode_command(self.packet()[:-1], self.KEY)

        packet = bytearray(self.packet())
        packet[0] = ord("X")
        with self.assertRaisesRegex(ValueError, "magic"):
            protocol.decode_command(bytes(packet), self.KEY)

        with self.assertRaisesRegex(ValueError, "version"):
            protocol.decode_command(self.packet(version=2), self.KEY)

        with self.assertRaisesRegex(ValueError, "command"):
            protocol.decode_command(self.packet(command=99), self.KEY)

    def test_duplicate_detection_and_sequence_wraparound(self):
        history = protocol.DuplicateHistory(2)
        self.assertTrue(history.remember(1, 0xFFFFFFFF))
        self.assertFalse(history.remember(1, 0xFFFFFFFF))
        self.assertTrue(history.remember(1, 0))
        self.assertFalse(history.remember(1, 0))
        self.assertTrue(history.remember(2, 0))
        self.assertTrue(history.remember(1, 0xFFFFFFFF))

    def test_queue_full_does_not_overwrite_existing_command(self):
        commands = queue.Queue(maxsize=1)
        commands.put_nowait((1, 10))
        with self.assertRaises(queue.Full):
            commands.put_nowait((1, 11))
        self.assertEqual(commands.get_nowait(), (1, 10))

    def test_ack_round_trip_and_authentication(self):
        packet = protocol.encode_ack(1, 3, 0x12345678, 42, self.KEY)
        self.assertEqual(len(packet), 32)
        decoded = protocol.decode_ack(packet, self.KEY)
        self.assertEqual(decoded, {
            "result": 1,
            "command": 3,
            "sender_id": 0x12345678,
            "sequence": 42,
        })
        corrupted = bytearray(packet)
        corrupted[-1] ^= 1
        with self.assertRaisesRegex(ValueError, "authentication"):
            protocol.decode_ack(bytes(corrupted), self.KEY)

    def test_ack_uses_explicit_big_endian_fields(self):
        packet = protocol.encode_ack(0, 1, 0x01020304, 0xA0B0C0D0, self.KEY)
        header = packet[:protocol.ACK_HEADER.size]
        fields = struct.unpack("!4sBBBBII", header)
        self.assertEqual(fields, (b"P4RA", 1, 0, 1, 0, 0x01020304, 0xA0B0C0D0))


if __name__ == "__main__":
    unittest.main()
