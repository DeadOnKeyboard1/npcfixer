import importlib.util
import struct
import tempfile
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("native", Path(__file__).resolve().parents[1] / "build-hooks/validate_native.py")
native = importlib.util.module_from_spec(spec)
spec.loader.exec_module(native)


class ReferenceDecoderTests(unittest.TestCase):
    def decode(self, data):
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "reference.bin"
            file.write_bytes(data)
            return native.library(file)

    def test_sparse_header_and_pointer_scaled_deltas(self):
        name = b"SkyrimSE.exe"
        for fmt in (1, 2):
            header = struct.pack("<6I", fmt, 1, 5, 97, 0, len(name)) + name + struct.pack("<2I", 8, 3)
            body = b"\x00" + struct.pack("<QQ", 10, 0x1000)
            body += b"\x11"  # next ID, next byte
            body += b"\xA2\x03\x02"  # ID +3, (previous offset /8 +2)*8
            self.assertEqual(self.decode(header + body), ((1, 5, 97, 0), {10: 0x1000, 11: 0x1001, 14: 0x1010}))
            for bad in (header + body[:-1], header + body + b"extra"):
                with self.assertRaises((ValueError, struct.error)):
                    self.decode(bad)

    def test_dense_header_and_zero_entries(self):
        header = struct.pack("<5I", 5, 1, 7, 104, 0) + b"SkyrimSE.exe".ljust(64, b"\0") + struct.pack("<3I", 8, 0, 3)
        self.assertEqual(self.decode(header + struct.pack("<3I", 0, 0x1234, 0x5678)), ((1, 7, 104, 0), {1: 0x1234, 2: 0x5678}))
        with self.assertRaises(ValueError):
            self.decode(header + b"short")


if __name__ == "__main__": unittest.main()
