import struct
import tempfile
import unittest
from pathlib import Path

import kvspace


class Storage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        kvspace.configure(Path(__file__).resolve().parents[3] / "build")

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.address = f"shm://{directory.name}/store"

    def test_reopen(self):
        attributes = bytes([9, 2, 0, 17, 18])
        with kvspace.KVSpace(self.address) as space:
            for storage in range(7):
                space.set("/x", b"a\x00b", attributes, storage)
                head = struct.pack("<QHB5x", 3, len(attributes), storage)
                self.assertEqual(space.get("/x"), head + b"a\x00b" + attributes)
            with self.assertRaises(ValueError):
                space.set("/x", b"", storage=7)
            space.copy("/x", "/y")
        with kvspace.KVSpace(self.address) as space:
            self.assertEqual(space.get("/y"), head + b"a\x00b" + attributes)
            space.delete("/x")
            self.assertIsNone(space.get("/x"))

    def test_mixed_members(self):
        keys = ["65", "@int64:65", "%40int64:65", "@bool:true", "@float64.e11m52:0x8000000000000000"]
        with kvspace.KVSpace(self.address) as space:
            space.make_index("/mixed/")
            for key in keys:
                path = "/mixed/" + key
                space.set(path, kvspace.binary_path(path))
            space.copy_tree("/mixed/", "/copy/")
            space.delete_tree("/mixed/")
            self.assertCountEqual(space.list("/copy/"), keys)
            for key in keys:
                value = space.get("/copy/" + key)
                self.assertEqual(value[kvspace.HEAD_LENGTH:], kvspace.binary_path("/mixed/" + key))
            with self.assertRaises(ValueError):
                kvspace.binary_path("/@uint8:256")


if __name__ == "__main__":
    unittest.main()
