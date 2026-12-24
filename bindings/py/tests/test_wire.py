import ctypes
import errno
import mmap
import struct
import tempfile
import unittest
from pathlib import Path

import kvspace


class Storage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.library = kvspace.configure(Path(__file__).resolve().parents[3] / "build")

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
            space.free("/x")
            self.assertIsNone(space.get("/x"))

    def test_anchor_and_key_formats(self):
        with kvspace.KVSpace(self.address) as space:
            space.make_index("/model/")
            anchor = space.anchor_of("/model/")
            key = kvspace.key_encode("layer/@uint64:4", anchor)
            segments = kvspace.key_decode(key, anchor)
            self.assertEqual(segments[1].type, kvspace.KVSPACE_UINT64)
            self.assertEqual(kvspace.key_to_text(segments, anchor), "layer/@uint64:4")
            offset = space.realloc(segments, 8, anchor=anchor)
            self.assertEqual(offset, space.resolve_offset(key, anchor))
            self.assertEqual(offset, space.resolve_offset("/model/layer/@uint64:4"))
            space.copy(key, "copied", anchor, anchor)
            space.free("copied", anchor)
            space.delete_tree("/model/")
            space.make_index("/model/")
            with self.assertRaises(OSError) as error:
                space.resolve_offset(key, anchor)
            self.assertEqual(error.exception.errno, errno.ESTALE)

    def test_shared_body_and_attributes(self):
        with kvspace.KVSpace(self.address) as space:
            value = space.allocate("/x", 8, {3: b"tensor", 1: b"uint64"}, kvspace.KVSPACE_STORAGE_DEVICE_MEMORY)
            self.assertEqual(value.head_effective_len(), 8)
            self.assertEqual(value.body_address, space.xvalue_in_process_address() + value.offset + 16)
            self.assertEqual(ctypes.addressof(ctypes.c_uint64.from_buffer(value.body)), value.body_address)
            value.body[:] = b"abcdefgh"
            value.set_attr(1, b"short")
            self.assertEqual(space.xvalue("/x").get_attr(1), b"short")
            self.assertEqual(value.storage, kvspace.KVSPACE_STORAGE_DEVICE_MEMORY)
            with self.assertRaises(ValueError):
                value.set_attr(1, b"too long")
            value.set_attr(3, None)
            with self.assertRaises(ValueError):
                value.get_attr(3)
            value.set_attr(3, b"")
            self.assertEqual(value.get_attr(3), b"")
            for tag in (0, 2, 257):
                with self.assertRaises(ValueError):
                    value.set_attr(tag, b"invalid")
            self.assertEqual(value.get_attr(1), b"short")
            with self.assertRaises(ValueError):
                space.set("/x", b"", b"\x02\x00\x00")
            view = space.xvalue("/x").body[2:6]
        del value
        view[:] = b"WXYZ"
        with kvspace.KVSpace(self.address) as space:
            self.assertEqual(space.xvalue("/x").body, b"abWXYZgh")
            del view
            space.realloc("/x", 16)
            self.assertEqual(space.xvalue("/x").storage, kvspace.KVSPACE_STORAGE_INLINE)

    def test_body_mappings(self):
        with kvspace.KVSpace(self.address) as space:
            space.set("/left", b"a")
            space.set("/right", b"b" * 8192)
            values = {key: space.xvalue(key) for key in ("/left", "/right")}
            shared = space.map_bodies(values, mmap.ACCESS_WRITE)
            private = space.map_bodies(values, mmap.ACCESS_COPY)
            self.assertIs(shared["/left"].obj, shared["/right"].obj)
            self.assertEqual(space.list_length("/"), (2, 5))
        del values
        shared["/right"][-1] = 99
        private["/left"][0] = 100
        with kvspace.KVSpace(self.address) as space:
            self.assertEqual(space.xvalue("/left").body, b"a")
            self.assertEqual(space.xvalue("/right").body[-1], 99)
            self.assertEqual(private["/left"], b"d")

    def test_header_functions(self):
        self.assertEqual(self.library.kvspaceConstStorage(b"KVSPACE_DIR_INDEX_SUF"), b"/")
        handle = self.library.kvspaceConnect(self.address.encode())
        self.assertTrue(handle)
        self.addCleanup(self.library.kvspaceClose, handle)
        with kvspace.KVSpace(self.address) as space:
            space.set("/name", b"data")
            listing = space.list_members("/")
            self.assertEqual(listing.count, 1)
            self.assertEqual(listing.maximum, 4)
            member = listing.members[0]
            self.assertEqual(ctypes.string_at(member.data, member.length), b"name")
            names = ctypes.create_string_buffer(5)
            generation = ctypes.c_uint64()
            status = self.library.kvspaceList(handle, b"/", 1, None, kvspace.KVSPACE_TEXT_STRICT,
                                              names, len(names), None, None, ctypes.byref(generation))
            self.assertEqual(status, kvspace.KVSPACE_OK)
            self.assertEqual(names.raw, b"name\x00")
            self.assertEqual(generation.value, listing.generation)

    def test_mixed_members(self):
        keys = ["65", "@int64:65", "%40int64:65", "@bool:true", "@float64.e11m52:0x8000000000000000"]
        with kvspace.KVSpace(self.address) as space:
            space.make_index("/mixed/")
            for key in keys:
                path = "/mixed/" + key
                space.set(path, kvspace.key_encode(path))
            space.copy_tree("/mixed/", "/copy/")
            space.delete_tree("/mixed/")
            self.assertCountEqual(space.list("/copy/"), keys)
            for key in keys:
                value = space.get("/copy/" + key)
                self.assertEqual(value[kvspace.KVSPACE_XVALUE_HEAD_LEN:], kvspace.key_encode("/mixed/" + key))
            with self.assertRaises(ValueError):
                kvspace.key_encode("/@uint8:256")


if __name__ == "__main__":
    unittest.main()
