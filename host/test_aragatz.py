"""Portable regressions for the fixed v1 wire format and COUNTER verification."""
import io
import struct
import unittest
import zlib

import aragatz as client


class Fragments:
    """Supply at most three bytes per recv, including split integer fields."""
    def __init__(self, data):
        self.stream = io.BytesIO(data)

    def recv_into(self, view, limit):
        return self.stream.readinto(view[:min(limit, 3)])


class CaptureTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        data = bytearray()
        for fragment in range(16):
            trigger = 128 + fragment * 128
            data += struct.pack("<IIQIIII", 0xc0dec035, fragment, 10 + fragment,
                                trigger, 0x54524752, 0x11223344, 0x55667788)
            data += bytes(24) + struct.pack("<I", 0x12345678) * 18
            for frame in range(trigger - 4, trigger + 76):
                for word in range(96):
                    data += struct.pack("<II", word, frame)
        cls.data = data
        cls.fields = (17, 16, 80, 4, 128, 128, 47, 128, 768, len(data),
                      0x206, zlib.crc32(data), 0, 25)

    def meta(self, **changes):
        h = dict(zip(client.KEYS, self.fields))
        h.update(changes)
        wire = struct.pack(">4sHH14I", b"ARGD", 1, 64, *h.values())
        return client.header(Fragments(wire), 17)

    def test_packet(self):
        client.verify(self.data, self.meta())
        self.assertEqual(len(self.data), 985088)

    def test_error_reply(self):
        wire = struct.pack(">4sHHII", b"ARGC", 1, 0x80ff, 17, 2)
        with self.assertRaisesRegex(ValueError, "occupied.*id=17"):
            client.header(Fragments(wire), None)

    def test_short_reads(self):
        with self.assertRaises(EOFError):
            client.exact(Fragments(b"abc"), 4)
        with self.assertRaisesRegex(ValueError, "extent"):
            self.meta(payload_bytes=0xffffffff)
        with self.assertRaisesRegex(ValueError, "status"):
            self.meta(status=0x306)
        with self.assertRaisesRegex(ValueError, "file size"):
            client.verify(self.data[:-8], self.meta())

    def test_integrity(self):
        modified = self.data.copy()
        modified[-1] ^= 0x40
        with self.assertRaisesRegex(ValueError, "CRC32"):
            client.verify(modified, self.meta())
        with self.assertRaisesRegex(ValueError, "fragment 15, frame 79, word 95"):
            client.verify(modified, self.meta(crc32=zlib.crc32(modified)))
        modified = self.data.copy()
        modified[127] ^= 0x40
        with self.assertRaisesRegex(ValueError, "preamble word 15"):
            client.verify(modified, self.meta(crc32=zlib.crc32(modified)))
        with self.assertRaisesRegex(ValueError, "timestamp"):
            client.verify(self.data, self.meta(timestamp_lo=30))


if __name__ == "__main__":
    unittest.main()
