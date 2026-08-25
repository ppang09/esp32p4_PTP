import unittest
from remote_protocol import *


class ProtocolTests(unittest.TestCase):
    def setUp(self):
        self.key = b"test-secret"
        self.packet = encode_command(3, 0x11223344, 0xFFFFFFFE, 0x55667788, self.key)

    def test_command_layout_and_network_order(self):
        self.assertEqual(len(self.packet), 36)
        self.assertEqual(self.packet[:20].hex(), "503452430103000011223344fffffffe55667788")
        self.assertEqual(decode_command(self.packet, self.key),
                         (3, 0, 0x11223344, 0xFFFFFFFE, 0x55667788))

    def test_hmac_deterministic_and_tamper_rejected(self):
        self.assertEqual(self.packet, encode_command(3, 0x11223344, 0xFFFFFFFE,
                                                     0x55667788, self.key))
        changed = bytearray(self.packet); changed[16] ^= 1
        with self.assertRaises(ValueError): decode_command(bytes(changed), self.key)

    def test_ack_round_trip(self):
        ack = encode_ack(0, 3, 0x11223344, 0xFFFFFFFE, self.key)
        self.assertEqual(len(ack), 32)
        self.assertEqual(decode_ack(ack, self.key), (0, 3, 0x11223344, 0xFFFFFFFE))

    def test_bad_ack_length_magic_version_hmac(self):
        ack = bytearray(encode_ack(0, 3, 1, 2, self.key))
        for mutation in (lambda p: p.pop(), lambda p: p.__setitem__(0, 0),
                         lambda p: p.__setitem__(4, 2), lambda p: p.__setitem__(31, p[31] ^ 1)):
            candidate = bytearray(ack); mutation(candidate)
            with self.assertRaises(ValueError): decode_ack(bytes(candidate), self.key)

    def test_sequence_wrap_reference(self):
        sequence = 0xFFFFFFFF
        self.assertEqual((sequence + 1) & 0xFFFFFFFF, 0)


if __name__ == "__main__": unittest.main()
