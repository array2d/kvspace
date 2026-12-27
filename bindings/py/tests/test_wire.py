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

    def test_coordinate_segments(self):
        paths = ("/lib/sum/.text/", "/lib/sum/.param/", "/vthread/@uint64:7/@uint32:1/")
        coordinates = [(0, -1), (0, 1), (0, 0), (1, 0), (47, -2)]
        offsets = {}
        with kvspace_binding.KVSpace(self.address) as space:
            for path in paths:
                space.make_index(path)
                anchor = space.anchor_of(path)
                for row, column in coordinates:
                    part = kvspace_binding.Segment.array(kvspace_binding.KVSPACE_INT32, (ctypes.c_int32 * 2)(row, column))
                    printed = f"[{row},{column}]"
                    strict = f"@[2]int32:{row},{column}"
                    self.assertEqual(kvspace_binding.key_to_text(part, anchor, kvspace_binding.KVSPACE_TEXT_PRINT), printed)
                    self.assertEqual(kvspace_binding.key_to_text(part, anchor), strict)
                    self.assertIsNone(space.get(printed, anchor))
                    space.set(part, strict.encode(), anchor=anchor)
                    offset = space.resolve_offset(part, anchor)
                    offsets[path + strict] = offset
                    self.assertEqual(space.resolve_offset(path + strict), offset)
                    binary = kvspace_binding.key_encode(part, anchor)
                    self.assertEqual(binary, bytes([0, 2, kvspace_binding.KVSPACE_INT32]) + struct.pack("<ii", row, column))
                    self.assertEqual(space.resolve_offset(binary, anchor), offset)
                    decoded = kvspace_binding.key_decode(binary, anchor)
                    self.assertEqual((len(decoded), decoded[0].array_count, decoded[0].element_type), (1, 2, kvspace_binding.KVSPACE_INT32))
                    self.assertEqual(space.resolve_offset(decoded, anchor), offset)
                listing = space.list_members(b"", anchor)
                self.assertEqual((listing.count, listing.bytes, listing.maximum), (len(coordinates), 8 * len(coordinates), 8))
                for index in range(listing.count):
                    member = listing.members[index]
                    self.assertEqual((member.type, member.length, member.directory), (part.type, 8, 0))
                    self.assertEqual(struct.unpack("<ii", ctypes.string_at(member.data, 8)), coordinates[index])
                    self.assertEqual(space.resolve_offset(member, anchor), offsets[path + kvspace_binding.key_to_text(member, anchor)])
        with kvspace_binding.KVSpace(self.address) as space:
            for path, offset in offsets.items():
                self.assertEqual(space.resolve_offset(path), offset)
            space.copy_tree(paths[0], "/copy/")
            space.delete_tree(paths[0])
            self.assertEqual(space.list("/copy/"), space.list(paths[1]))
            self.assertEqual(space.xvalue("/copy/@[2]int32:0,-1").body, b"@[2]int32:0,-1")
            self.assertEqual(space.xvalue(paths[2] + "@[2]int32:0,1").body, b"@[2]int32:0,1")

    def test_array_depth_and_encoding(self):
        path = ("/@[12]int64:" + ",".join(["0"] * 12)) * 32
        binary = kvspace_binding.key_encode(path)
        self.assertEqual(kvspace_binding.key_to_text(binary), path)
        parts = kvspace_binding.key_decode(binary)
        self.assertEqual((len(parts), parts[-1].length, parts[-1].array_count), (32, 96, 12))
        with kvspace_binding.KVSpace(self.address) as space:
            space.set(parts, b"deep")
            self.assertEqual(space.xvalue(path).body, b"deep")
            self.assertEqual(space.xvalue(binary).body, b"deep")
        for size in range(1, 99):
            with self.assertRaises(ValueError):
                kvspace_binding.key_decode(binary[:size])
        with self.assertRaises(ValueError):
            kvspace_binding.key_to_text(binary, output_format=kvspace_binding.KVSPACE_TEXT_LITERAL)

    def test_array_identity(self):
        keys = ["@int32:0", "@[1]int32:0", "@[2]int32:0,1", "@[2]int32:1,0", "@[2]uint32:0,1", "[0,1]",
                "%40[2]int32:0,1", "@[1]uint8:1", "@[2]uint8:1,0", "@[2]uint8:0,47", "@[2]uint8:47,0",
                "@[1]float32.e8m23:0x00000000", "@[1]float32.e8m23:0x80000000",
                "@[1]float32.e8m23:0x7FC00001", "@[1]float32.e8m23:0x7FC00002"]
        with kvspace_binding.KVSpace(self.address) as space:
            for index, name in enumerate(keys):
                space.set("/" + name, bytes([index]))
            space.set("/0/1", b"nested")
            space.set("/@[2]int32:0,1/", b"directory")
            space.set("/@[2]int32:0,1/@[1]uint8:0", b"child")
            self.assertCountEqual(space.list("/"), keys + ["0/", "@[2]int32:0,1/"])
            directory = space.anchor_of("/@[2]int32:0,1/")
            self.assertEqual(space.xvalue(b"", anchor=directory).body, b"directory")
            space.copy_tree(b"", "/target/", source_anchor=directory)
            space.delete_tree(b"", anchor=directory)
            with self.assertRaises(OSError) as error:
                space.resolve_offset(b"", anchor=directory)
            self.assertEqual(error.exception.errno, errno.ESTALE)
            self.assertEqual(space.xvalue("/target/@[1]uint8:0").body, b"child")
            self.assertEqual(space.xvalue("/0/1").body, b"nested")
            for index, name in enumerate(keys):
                self.assertEqual(space.xvalue("/" + name).body, bytes([index]))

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
