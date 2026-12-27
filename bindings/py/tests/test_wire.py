import ctypes
import errno
import mmap
import struct
import tempfile
import unittest
from pathlib import Path

import kvspace as kvspace_binding


class Storage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.library = kvspace_binding.configure(Path(__file__).resolve().parents[3] / "build")

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.address = f"shm://{directory.name}/store"

    def test_reopen(self):
        attributes = bytes([9, 2, 0, 17, 18])
        with kvspace_binding.KVSpace(self.address) as kvspace:
            for storage in range(7):
                kvspace.set("/x", b"a\x00b", attributes, storage)
                head = struct.pack("<QHB5x", 3, len(attributes), storage)
                self.assertEqual(kvspace.get("/x"), head + b"a\x00b" + attributes)
            with self.assertRaises(ValueError):
                kvspace.set("/x", b"", storage=7)
            kvspace.copy("/x", "/y")
        with kvspace_binding.KVSpace(self.address) as kvspace:
            self.assertEqual(kvspace.get("/y"), head + b"a\x00b" + attributes)
            kvspace.free("/x")
            self.assertIsNone(kvspace.get("/x"))

    def test_binary_root(self):
        root = kvspace_binding.key_encode("/")
        self.assertEqual(root, b"\x80\x00")
        self.assertEqual(kvspace_binding.key_to_text(root), "/")
        self.assertEqual(len(kvspace_binding.key_decode(root)), 0)
        with self.assertRaises(ValueError):
            kvspace_binding.key_to_text(b"")
        with kvspace_binding.KVSpace(self.address) as kvspace:
            anchor = kvspace.anchor_of(root)
            self.assertEqual(kvspace.list(root), [])
            kvspace.set("a", root, anchor=anchor)
            self.assertEqual(kvspace.list(root), ["a"])
            self.assertEqual(kvspace.list(root), kvspace.list("/"))
            self.assertEqual(kvspace.resolve_offset(b"", anchor), kvspace.resolve_offset("/"))
            self.assertEqual(kvspace.get("/a")[kvspace_binding.KVSPACE_XVALUE_HEAD_LEN:], root)
        with kvspace_binding.KVSpace(self.address) as reopened:
            self.assertEqual(reopened.resolve_offset("a", anchor), reopened.resolve_offset("/a"))

    def test_clear_root(self):
        with kvspace_binding.KVSpace(self.address) as space:
            space.set("/", b"root", bytes([9, 2, 0, 17, 18]))
            root = space.anchor_of("/")
            offset = space.resolve_offset("/")
            value = space.get("/")
            binary = kvspace_binding.key_encode("/")
            segments = kvspace_binding.key_decode(binary)
            for remove in (space.free, space.delete_tree):
                for key, anchor in (("/", None), (binary, None), (segments, None), (b"", root)):
                    space.make_index("/child/")
                    child = space.anchor_of("/child/")
                    space.set("child", b"leaf", anchor=root)
                    space.set("@uint32:3/nested", b"data", anchor=child)
                    with self.assertRaises(OSError) as error:
                        space.free(b"", anchor=child)
                    self.assertEqual(error.exception.errno, errno.ENOTEMPTY)
                    remove(key, anchor=anchor)
                    self.assertEqual(space.list("/"), [])
                    with self.assertRaises(OSError) as error:
                        space.resolve_offset(b"", child)
                    self.assertEqual(error.exception.errno, errno.ESTALE)
                    remove(key, anchor=anchor)
                    self.assertEqual(space.resolve_offset(b"", root), offset)
                    self.assertEqual(space.get("/"), value)
        with kvspace_binding.KVSpace(self.address) as reopened:
            self.assertEqual(reopened.get(b"", root), value)
            self.assertEqual(reopened.list("/"), [])

    def test_subtree_preserves_same_name_siblings(self):
        with kvspace_binding.KVSpace(self.address) as space:
            for path in ("/data", "/data/", "/data/x", "/data/x/", "/data/x/y", "/out", "/out/", "/out/old"):
                space.set(path, path.encode())
            siblings = {path: (space.resolve_offset(path), space.get(path)) for path in ("/data", "/out")}
            for source, target in (("/data", "/out/"), ("/data/", "/out"), ("/data", "/data/")):
                with self.assertRaises(OSError) as error:
                    space.copy_tree(source, target)
                self.assertEqual(error.exception.errno, errno.EINVAL)
            self.assertIsNotNone(space.get("/out/old"))
            source = space.anchor_of("/data/")
            target = space.anchor_of("/out/")
            space.copy_tree(b"", b"", source, target)
            for suffix in ("/", "/x", "/x/", "/x/y"):
                self.assertEqual(space.get("/out" + suffix), space.get("/data" + suffix))
            self.assertIsNone(space.get("/out/old"))
            space.delete_tree(b"", source)
            with self.assertRaises(OSError) as error:
                space.resolve_offset(b"", source)
            self.assertEqual(error.exception.errno, errno.ESTALE)
            for missing in ("/data/", "/missing/"):
                with self.assertRaises(FileNotFoundError):
                    space.copy_tree(missing, "/out/")
            self.assertCountEqual(space.list("/"), ["data", "out", "out/"])
            self.assertCountEqual(space.list("/out/"), ["x", "x/"])
            self.assertIsNotNone(space.get("/out/x/y"))
            for path, original in siblings.items():
                self.assertEqual((space.resolve_offset(path), space.get(path)), original)

    def test_binary_directory_bit(self):
        with kvspace_binding.KVSpace(self.address) as space:
            leaf = kvspace_binding.key_encode("/@uint8:47")
            directory = kvspace_binding.key_encode("/@uint8:47/")
            space.set(leaf, b"keep")
            space.make_index(directory)
            for plain in (leaf, kvspace_binding.key_decode(leaf)):
                with self.assertRaises(OSError) as error:
                    space.delete_tree(plain)
                self.assertEqual(error.exception.errno, errno.EINVAL)
            space.delete_tree(kvspace_binding.key_decode(directory))
            self.assertIsNone(space.get(directory))
            self.assertEqual(space.get(leaf)[kvspace_binding.KVSPACE_XVALUE_HEAD_LEN:], b"keep")

    def test_anchor_and_key_formats(self):
        with kvspace_binding.KVSpace(self.address) as kvspace:
            kvspace.make_index("/model/")
            anchor = kvspace.anchor_of("/model/")
            key = kvspace_binding.key_encode("layer/@uint64:4", anchor)
            segments = kvspace_binding.key_decode(key, anchor)
            self.assertEqual(segments[1].type, kvspace_binding.KVSPACE_UINT64)
            self.assertEqual(kvspace_binding.key_to_text(segments, anchor), "layer/@uint64:4")
            offset = kvspace.realloc(segments, 8, anchor=anchor)
            self.assertEqual(offset, kvspace.resolve_offset(key, anchor))
            self.assertEqual(offset, kvspace.resolve_offset("/model/layer/@uint64:4"))
            kvspace.copy(key, "copied", anchor, anchor)
            kvspace.free("copied", anchor)
            kvspace.delete_tree("/model/")
            kvspace.make_index("/model/")
            with self.assertRaises(OSError) as error:
                kvspace.resolve_offset(key, anchor)
            self.assertEqual(error.exception.errno, errno.ESTALE)

    def test_shared_body_and_attributes(self):
        with kvspace_binding.KVSpace(self.address) as kvspace:
            value = kvspace.allocate("/x", 8, {3: b"tensor", 1: b"uint64"}, kvspace_binding.KVSPACE_STORAGE_DEVICE_MEMORY)
            self.assertEqual(value.head_effective_len(), 8)
            self.assertEqual(value.body_address, kvspace.xvalue_in_process_address() + value.offset + 16)
            self.assertEqual(ctypes.addressof(ctypes.c_uint64.from_buffer(value.body)), value.body_address)
            value.body[:] = b"abcdefgh"
            value.set_attr(1, b"short")
            self.assertEqual(kvspace.xvalue("/x").get_attr(1), b"short")
            self.assertEqual(value.storage, kvspace_binding.KVSPACE_STORAGE_DEVICE_MEMORY)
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
                kvspace.set("/x", b"", b"\x02\x00\x00")
            view = kvspace.xvalue("/x").body[2:6]
        del value
        view[:] = b"WXYZ"
        with kvspace_binding.KVSpace(self.address) as kvspace:
            self.assertEqual(kvspace.xvalue("/x").body, b"abWXYZgh")
            del view
            kvspace.realloc("/x", 16)
            self.assertEqual(kvspace.xvalue("/x").storage, kvspace_binding.KVSPACE_STORAGE_INLINE)

    def test_body_mappings(self):
        with kvspace_binding.KVSpace(self.address) as kvspace:
            kvspace.set("/left", b"a")
            kvspace.set("/right", b"b" * 8192)
            values = {key: kvspace.xvalue(key) for key in ("/left", "/right")}
            shared = kvspace.map_bodies(values, mmap.ACCESS_WRITE)
            private = kvspace.map_bodies(values, mmap.ACCESS_COPY)
            self.assertIs(shared["/left"].obj, shared["/right"].obj)
            self.assertEqual(kvspace.list_length("/"), (2, 5))
        del values
        shared["/right"][-1] = 99
        private["/left"][0] = 100
        with kvspace_binding.KVSpace(self.address) as kvspace:
            self.assertEqual(kvspace.xvalue("/left").body, b"a")
            self.assertEqual(kvspace.xvalue("/right").body[-1], 99)
            self.assertEqual(private["/left"], b"d")

    def test_header_functions(self):
        self.assertEqual(self.library.kvspaceConstStorage(b"KVSPACE_DIR_INDEX_SUF"), b"/")
        handle = self.library.kvspaceConnect(self.address.encode())
        self.assertTrue(handle)
        self.addCleanup(self.library.kvspaceClose, handle)
        with kvspace_binding.KVSpace(self.address) as kvspace:
            kvspace.set("/name", b"data")
            listing = kvspace.list_members("/")
            self.assertEqual(listing.count, 1)
            self.assertEqual(listing.maximum, 4)
            member = listing.members[0]
            self.assertEqual(ctypes.string_at(member.data, member.length), b"name")
            names = ctypes.create_string_buffer(5)
            generation = ctypes.c_uint64()
            status = self.library.kvspaceList(handle, b"/", 1, None, kvspace_binding.KVSPACE_TEXT_STRICT,
                                              names, len(names), None, None, ctypes.byref(generation))
            self.assertEqual(status, kvspace_binding.KVSPACE_OK)
            self.assertEqual(names.raw, b"name\x00")
            self.assertEqual(generation.value, listing.generation)

    def test_mixed_members(self):
        keys = ["65", "@int64:65", "%40int64:65", "@bool:true", "@float64.e11m52:0x8000000000000000"]
        with kvspace_binding.KVSpace(self.address) as kvspace:
            kvspace.make_index("/mixed/")
            for key in keys:
                path = "/mixed/" + key
                kvspace.set(path, kvspace_binding.key_encode(path))
            kvspace.copy_tree("/mixed/", "/copy/")
            kvspace.delete_tree("/mixed/")
            self.assertCountEqual(kvspace.list("/copy/"), keys)
            for key in keys:
                value = kvspace.get("/copy/" + key)
                self.assertEqual(value[kvspace_binding.KVSPACE_XVALUE_HEAD_LEN:], kvspace_binding.key_encode("/mixed/" + key))
            with self.assertRaises(ValueError):
                kvspace_binding.key_encode("/@uint8:256")


if __name__ == "__main__":
    unittest.main()
