import ctypes
import errno
import mmap
import os
import sys
import weakref
from ctypes import POINTER, byref, c_char_p, c_int, c_int64, c_uint8, c_uint16, c_uint32, c_uint64, c_void_p
from pathlib import Path

KVSPACE_KEY_BINARY, KVSPACE_KEY_SEGMENTS, KVSPACE_TEXT_LITERAL, KVSPACE_TEXT_STRICT, KVSPACE_TEXT_PRINT = range(1, 6)
KVSPACE_ARRAY_MAX_COUNT = 12
(KVSPACE_STORAGE_INLINE, KVSPACE_STORAGE_REGISTER, KVSPACE_STORAGE_CHIP_CACHE,
 KVSPACE_STORAGE_DEVICE_MEMORY, KVSPACE_STORAGE_HOST_MEMORY, KVSPACE_STORAGE_LOCAL,
 KVSPACE_STORAGE_NETWORK) = range(7)
KVSPACE_OK = 0
KVSPACE_INVALID = -errno.EINVAL
KVSPACE_MISSING = -errno.ENOENT
KVSPACE_ANCHOR_INVALID = -errno.ESTALE
KVSPACE_CAPACITY = -errno.ENOBUFS
KVSPACE_NOT_INDEX = -errno.ENOTDIR
KVSPACE_HAS_CHILDREN = -errno.ENOTEMPTY
KVSPACE_BACKEND = -errno.EIO
KVSPACE_ANCHOR_FLAG_INDEX = 1
KVSPACE_XVALUE_ATTR_TAG_RETIRED_REALLEN = 2
(KVSPACE_STRING, KVSPACE_BOOL, KVSPACE_INT8, KVSPACE_INT16, KVSPACE_INT32, KVSPACE_INT64,
 KVSPACE_UINT8, KVSPACE_UINT16, KVSPACE_UINT32, KVSPACE_UINT64, KVSPACE_FLOAT8_E4M3,
 KVSPACE_FLOAT8_E5M2, KVSPACE_FLOAT16_E5M10, KVSPACE_FLOAT16_E8M7, KVSPACE_FLOAT32_E8M23,
 KVSPACE_FLOAT64_E11M52, KVSPACE_FLOAT128_E15M112) = range(17)
_library = None


class Anchor(ctypes.Structure):
    _fields_ = [("node_offset", c_uint64), ("epoch", c_uint64), ("depth", c_uint64), ("flags", c_uint32)]


class Segment(ctypes.Structure):
    _fields_ = [("data", c_void_p), ("length", c_uint64), ("type", c_int), ("directory", c_uint32)]

    @classmethod
    def array(cls, element_type, elements, directory=False):
        if not KVSPACE_BOOL <= element_type <= KVSPACE_FLOAT64_E11M52 or not 1 <= len(elements) <= KVSPACE_ARRAY_MAX_COUNT:
            raise ValueError("invalid array type or count")
        return cls(ctypes.cast(elements, c_void_p), ctypes.sizeof(elements), len(elements) << 4 | element_type, directory)

    @property
    def array_count(self):
        return self.type >> 4 if self.type > KVSPACE_FLOAT128_E15M112 else 0

    @property
    def element_type(self):
        return self.type & 15 if self.array_count else self.type


class Listing(ctypes.Structure):
    _fields_ = [("members", POINTER(Segment)), ("member_capacity", c_uint64),
                ("data", c_void_p), ("data_capacity", c_uint64), ("count", c_uint64),
                ("bytes", c_uint64), ("maximum", c_uint64), ("generation", c_uint64)]


class XvalueHead(ctypes.LittleEndianStructure):
    _fields_ = [("bodylen", c_uint64), ("attrslen", c_uint16), ("storage", c_uint8), ("padding", c_uint8 * 5)]


KVSPACE_XVALUE_HEAD_LEN = ctypes.sizeof(XvalueHead)


def configure(library_directory):
    global _library
    extension = ".dylib" if sys.platform == "darwin" else ".so"
    library = ctypes.CDLL(str(Path(library_directory).resolve() / f"libkvspace{extension}"), use_errno=True)
    key = (c_void_p, c_uint64, POINTER(Anchor), c_int)
    output = POINTER(c_uint64)

    def bind(function, *arguments, result=c_int):
        function.argtypes = arguments
        function.restype = result

    bind(library.kvspaceKeyEncode, *key, c_void_p, c_uint64, output)
    bind(library.kvspaceKeyDecode, *key, POINTER(Segment), c_uint64, output)
    bind(library.kvspaceKeyToText, *key, c_int, c_void_p, c_uint64, output)
    bind(library.kvspaceConnect, c_char_p, result=c_void_p)
    bind(library.kvspaceClose, c_void_p, result=None)
    bind(library.kvspaceXvalueInProcessAddress, c_void_p, result=c_void_p)
    bind(library.kvspaceResolveOffset, c_void_p, *key, output)
    bind(library.kvspaceAnchorOf, c_void_p, *key, POINTER(Anchor))
    bind(library.kvspaceRealloc, c_void_p, *key, c_uint64, c_uint64, output)
    bind(library.kvspaceFree, c_void_p, *key)
    bind(library.kvspaceMakeIndex, c_void_p, *key)
    bind(library.kvspaceDeleteTree, c_void_p, *key)
    bind(library.kvspaceCopy, c_void_p, *key, *key)
    bind(library.kvspaceCopyTree, c_void_p, *key, *key)
    bind(library.kvspaceListMembers, c_void_p, *key, POINTER(Listing))
    bind(library.kvspaceListLength, c_void_p, *key, POINTER(c_int64), output)
    bind(library.kvspaceList, c_void_p, *key, c_void_p, c_uint64, output, output, output)
    bind(library.kvspaceXvalueGetAttr, c_void_p, c_uint64, c_uint8, POINTER(c_void_p), POINTER(c_uint16))
    bind(library.kvspaceXvalueSetAttr, c_void_p, c_uint64, c_uint8, c_void_p, c_uint16, output)
    bind(library.kvspaceXvalueHeadEffectiveLen, c_void_p, c_uint64, output)
    bind(library.kvspaceConstStorage, c_char_p, result=c_char_p)
    _library = library
    return library


def _check(status):
    if status:
        raise OSError(-status, os.strerror(-status))


def _key(key, anchor):
    if isinstance(key, str):
        data = key.encode()
        return data, len(data), anchor, KVSPACE_TEXT_STRICT
    if isinstance(key, bytes):
        return key, len(key), anchor, KVSPACE_KEY_BINARY
    if isinstance(key, Segment):
        return byref(key), 1, anchor, KVSPACE_KEY_SEGMENTS
    if isinstance(key, ctypes.Array) and key._type_ is Segment:
        return key, len(key), anchor, KVSPACE_KEY_SEGMENTS
    raise TypeError("expected a strict text key, binary key, Segment or Segment array")


def _convert(function, arguments, element, terminator=0):
    length = c_uint64()
    if function(*arguments, None, 0, byref(length)):
        raise ValueError("invalid key")
    result = (element * (length.value + terminator))()
    _check(function(*arguments, result, len(result), byref(length)))
    return result


def key_encode(key, anchor=None):
    return bytes(_convert(_library.kvspaceKeyEncode, _key(key, anchor), c_uint8))


def key_decode(key: bytes, anchor=None):
    segments = _convert(_library.kvspaceKeyDecode, _key(key, anchor), Segment)
    segments.source = key
    return segments


def key_to_text(key, anchor=None, output_format=KVSPACE_TEXT_STRICT):
    text = _convert(_library.kvspaceKeyToText, (*_key(key, anchor), output_format), ctypes.c_char, 1)
    return text.value.decode()


def _xvalue_head_effective_len(wire, length):
    result = c_uint64()
    if _library.kvspaceXvalueHeadEffectiveLen(wire, length, byref(result)):
        raise ValueError("invalid XValue")
    return result.value


class Xvalue:
    def __init__(self, connection, offset):
        self._connection = connection
        self.offset = offset
        self._address = connection.base + offset
        self._head = XvalueHead.from_address(self._address)
        self._capacity = len(self)

    def __len__(self):
        return KVSPACE_XVALUE_HEAD_LEN + self.body_length + self._head.attrslen

    @property
    def storage(self):
        return self._head.storage

    @property
    def body_length(self):
        return self._head.bodylen

    @property
    def body_address(self):
        return self._address + KVSPACE_XVALUE_HEAD_LEN

    @property
    def body(self):
        buffer = (c_uint8 * self._head.bodylen).from_address(self.body_address)
        buffer.connection = self._connection
        return memoryview(buffer).cast("B")

    def __bytes__(self):
        return ctypes.string_at(self._address, len(self))

    def head_effective_len(self):
        return _xvalue_head_effective_len(self._address, self._capacity)

    def get_attr(self, tag):
        data, length = c_void_p(), c_uint16()
        if tag not in range(256) or _library.kvspaceXvalueGetAttr(
                self._address, self._capacity, tag, byref(data), byref(length)):
            raise ValueError(tag)
        return ctypes.string_at(data, length.value)

    def set_attr(self, tag, data):
        length = 0 if data is None else len(data)
        total = c_uint64()
        if tag not in range(256) or length > 65535 or _library.kvspaceXvalueSetAttr(
                self._address, self._capacity, tag, data, length, byref(total)):
            raise ValueError(tag)
        return total.value


class _Connection:
    def __init__(self, address):
        self.handle = _library.kvspaceConnect(address.encode())
        if not self.handle:
            status = ctypes.get_errno()
            raise OSError(status, os.strerror(status), address)
        weakref.finalize(self, _library.kvspaceClose, self.handle)
        self.base = _library.kvspaceXvalueInProcessAddress(self.handle)
        self.body_path = Path(address.removeprefix("shm://") + ".values.body").absolute()


class _Mapping(mmap.mmap):
    pass


class KVSpace:
    def __init__(self, address: str):
        if _library is None:
            raise RuntimeError("Call kvspace.configure(library_directory) before connecting")
        self._connection = _Connection(address)

    def close(self):
        self._connection = None

    def __enter__(self):
        return self

    def __exit__(self, *arguments):
        self.close()

    def xvalue_in_process_address(self):
        return self._connection.base

    def resolve_offset(self, key, anchor=None):
        offset = c_uint64()
        _check(_library.kvspaceResolveOffset(self._connection.handle, *_key(key, anchor), byref(offset)))
        return offset.value

    def anchor_of(self, key, anchor=None):
        result = Anchor()
        _check(_library.kvspaceAnchorOf(self._connection.handle, *_key(key, anchor), byref(result)))
        return result

    def realloc(self, key, body_length, attribute_length=0, anchor=None):
        if not 0 <= body_length < 2**64 or not 0 <= attribute_length < 2**16:
            raise ValueError(key)
        offset = c_uint64()
        _check(_library.kvspaceRealloc(self._connection.handle, *_key(key, anchor), body_length,
                                       attribute_length, byref(offset)))
        return offset.value

    def xvalue(self, key, anchor=None):
        value = Xvalue(self._connection, self.resolve_offset(key, anchor))
        value.head_effective_len()
        return value

    def allocate(self, key, body_length, attributes, storage=KVSPACE_STORAGE_INLINE, anchor=None):
        size = 0
        for tag, data in attributes.items():
            if tag not in range(1, 256) or tag == KVSPACE_XVALUE_ATTR_TAG_RETIRED_REALLEN:
                raise ValueError(tag)
            size += 3 + len(data)
        value = self._reserve(key, body_length, size, storage, anchor)
        value._head.attrslen = 0
        for tag, data in attributes.items():
            value.set_attr(tag, data)
        return value

    def _reserve(self, key, body_length, size, storage, anchor):
        if storage not in range(KVSPACE_STORAGE_NETWORK + 1):
            raise ValueError(key)
        offset = self.realloc(key, body_length, size, anchor)
        value = Xvalue(self._connection, offset)
        value._head.storage = storage
        return value

    def get(self, key, anchor=None):
        try:
            return bytes(self.xvalue(key, anchor))
        except FileNotFoundError:
            return None

    def set(self, key, body: bytes, attributes: bytes = b"", storage=KVSPACE_STORAGE_INLINE, anchor=None):
        if attributes:
            record = bytes(XvalueHead(0, len(attributes))) + attributes
            _xvalue_head_effective_len(record, len(record))
        value = self._reserve(key, len(body), len(attributes), storage, anchor)
        value.body[:] = body
        ctypes.memmove(value.body_address + len(body), attributes, len(attributes))

    def map_bodies(self, values, access, owner=None):
        if any(value._connection is not self._connection for value in values.values()):
            raise ValueError("values must belong to this connection")
        ranges = {name: (value.offset + KVSPACE_XVALUE_HEAD_LEN, value.body_length)
                  for name, value in values.items()}
        start = min(offset for offset, _ in ranges.values())
        start -= start % mmap.ALLOCATIONGRANULARITY
        end = max(offset + length for offset, length in ranges.values())
        with self._connection.body_path.open("r+b") as body:
            mapping = _Mapping(body.fileno(), end - start, access=access, offset=start)
        mapping.owner = owner
        view = memoryview(mapping)
        return {name: view[offset - start:offset - start + length] for name, (offset, length) in ranges.items()}

    def free(self, key, anchor=None):
        _check(_library.kvspaceFree(self._connection.handle, *_key(key, anchor)))

    def delete_tree(self, key, anchor=None):
        _check(_library.kvspaceDeleteTree(self._connection.handle, *_key(key, anchor)))

    def copy(self, source, target, source_anchor=None, target_anchor=None):
        _check(_library.kvspaceCopy(self._connection.handle, *_key(source, source_anchor), *_key(target, target_anchor)))

    def copy_tree(self, source, target, source_anchor=None, target_anchor=None):
        _check(_library.kvspaceCopyTree(self._connection.handle, *_key(source, source_anchor), *_key(target, target_anchor)))

    def make_index(self, key, anchor=None):
        _check(_library.kvspaceMakeIndex(self._connection.handle, *_key(key, anchor)))

    def list_length(self, key, anchor=None):
        count, maximum = c_int64(), c_uint64()
        _check(_library.kvspaceListLength(self._connection.handle, *_key(key, anchor), byref(count), byref(maximum)))
        return count.value, maximum.value

    def list_members(self, key, anchor=None):
        listing = Listing()
        arguments = self._connection.handle, *_key(key, anchor), byref(listing)
        _check(_library.kvspaceListMembers(*arguments))
        while listing.count > listing.member_capacity or listing.bytes > listing.data_capacity:
            listing.members = (Segment * listing.count)()
            listing.member_capacity = listing.count
            listing.data = ctypes.cast(ctypes.create_string_buffer(listing.bytes), c_void_p)
            listing.data_capacity = listing.bytes
            status = _library.kvspaceListMembers(*arguments)
            if status != KVSPACE_CAPACITY:
                _check(status)
        return listing

    def list(self, key, anchor=None):
        listing = self.list_members(key, anchor)
        return [key_to_text((Segment * 1)(listing.members[index]))[1:] for index in range(listing.count)]
