import ctypes
import os
import sys
from pathlib import Path
from typing import Optional

_EXT = ".dylib" if sys.platform == "darwin" else ".so"
_lib = None
HEAD_LENGTH = 16
KVSPACE_OK = 0
KVSPACE_MISSING = -2


def configure(lib_directory) -> None:
    global _lib
    _lib = ctypes.CDLL(str(Path(lib_directory).resolve() / f"libkvspace{_EXT}"))
    _bind_all()


def _L():
    if _lib is None:
        raise RuntimeError("Call kvspace.configure(lib_directory) before connecting")
    return _lib


def _bind(fn, argtypes, restype):
    fn.argtypes = argtypes
    fn.restype = restype


_U8P = ctypes.POINTER(ctypes.c_uint8)
_U64P = ctypes.POINTER(ctypes.c_uint64)

class Segment(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("length", ctypes.c_uint64),
                ("kind", ctypes.c_int), ("directory", ctypes.c_uint32)]


class Listing(ctypes.Structure):
    _fields_ = [("members", ctypes.POINTER(Segment)), ("member_capacity", ctypes.c_uint64),
                ("data", ctypes.c_void_p), ("data_capacity", ctypes.c_uint64),
                ("count", ctypes.c_uint64), ("size", ctypes.c_uint64),
                ("maximum", ctypes.c_uint64), ("generation", ctypes.c_uint64)]


KVSPACE_KEY_SEGMENTS = 2
KVSPACE_TEXT_STRICT = 4
KEY_ARGUMENTS = (ctypes.c_char_p, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int)


def key_arguments(path):
    encoded = path.encode()
    return encoded, len(encoded), None, KVSPACE_TEXT_STRICT


def _bind_all():
    _bind(_L().kvspaceKeyEncode, [*KEY_ARGUMENTS, ctypes.c_void_p, ctypes.c_uint64, _U64P], ctypes.c_int)
    _bind(_L().kvspaceConnect, [ctypes.c_char_p], ctypes.c_void_p)
    _bind(_L().kvspaceClose, [ctypes.c_void_p], None)
    _bind(_L().kvspaceXvalueInProcessAddress, [ctypes.c_void_p], _U8P)
    _bind(_L().kvspaceResolveOffset, [ctypes.c_void_p, *KEY_ARGUMENTS, _U64P], ctypes.c_int)
    _bind(_L().kvspaceRealloc, [ctypes.c_void_p, *KEY_ARGUMENTS, ctypes.c_uint64, ctypes.c_uint64, _U64P], ctypes.c_int)
    _bind(_L().kvspaceFree, [ctypes.c_void_p, *KEY_ARGUMENTS], ctypes.c_int)
    _bind(_L().kvspaceMakeIndex, [ctypes.c_void_p, *KEY_ARGUMENTS], ctypes.c_int)
    _bind(_L().kvspaceDeleteTree, [ctypes.c_void_p, *KEY_ARGUMENTS], ctypes.c_int)
    _bind(_L().kvspaceCopy, [ctypes.c_void_p, *KEY_ARGUMENTS, *KEY_ARGUMENTS], ctypes.c_int)
    _bind(_L().kvspaceCopyTree, [ctypes.c_void_p, *KEY_ARGUMENTS, *KEY_ARGUMENTS], ctypes.c_int)
    _bind(_L().kvspaceListMembers, [ctypes.c_void_p, *KEY_ARGUMENTS, ctypes.POINTER(Listing)], ctypes.c_int)
    _bind(_L().kvspaceKeyToText, [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int,
                                  ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64, _U64P], ctypes.c_int)


def binary_path(path: str) -> bytes:
    arguments = key_arguments(path)
    length = ctypes.c_uint64()
    encode = _L().kvspaceKeyEncode
    if encode(*arguments, None, 0, ctypes.byref(length)) or not length.value:
        raise ValueError(path)
    data = ctypes.create_string_buffer(length.value)
    if encode(*arguments, data, len(data), ctypes.byref(length)):
        raise ValueError(path)
    return data.raw


class KVSpace:
    def __init__(self, address: str):
        self._kv = _L().kvspaceConnect(address.encode())
        if not self._kv:
            raise RuntimeError(f"kvspaceConnect({address}) failed")

    def close(self):
        if self._kv:
            _L().kvspaceClose(self._kv)
            self._kv = None

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    def _address(self, offset):
        base = _L().kvspaceXvalueInProcessAddress(self._kv)
        return ctypes.cast(base, ctypes.c_void_p).value + offset

    def get(self, key: str) -> Optional[bytes]:
        offset = ctypes.c_uint64()
        status = _L().kvspaceResolveOffset(self._kv, *key_arguments(key), ctypes.byref(offset))
        if status == KVSPACE_MISSING:
            return None
        if status != KVSPACE_OK:
            raise RuntimeError(f"get({key}) failed: {os.strerror(-status)}")
        address = self._address(offset.value)
        head = ctypes.string_at(address, HEAD_LENGTH)
        length = int.from_bytes(head[:8], "little") + int.from_bytes(head[8:10], "little")
        return ctypes.string_at(address, HEAD_LENGTH + length)

    def set(self, key: str, body: bytes, attributes: bytes = b"", storage: int = 0):
        if not isinstance(storage, int) or storage not in range(7) or len(attributes) > 65535:
            raise ValueError(key)
        offset = ctypes.c_uint64()
        status = _L().kvspaceRealloc(self._kv, *key_arguments(key), len(body), len(attributes),
                                     ctypes.byref(offset))
        if status != KVSPACE_OK:
            raise RuntimeError(f"set({key}) failed: {os.strerror(-status)}")
        address = self._address(offset.value)
        ctypes.c_uint8.from_address(address + 10).value = storage
        ctypes.memmove(address + HEAD_LENGTH, body, len(body))
        ctypes.memmove(address + HEAD_LENGTH + len(body), attributes, len(attributes))

    def delete(self, key: str):
        rc = _L().kvspaceFree(self._kv, *key_arguments(key))
        if rc != KVSPACE_OK:
            raise RuntimeError(f"free({key}) failed: {os.strerror(-rc)}")

    def delete_tree(self, prefix: str):
        rc = _L().kvspaceDeleteTree(self._kv, *key_arguments(prefix))
        if rc != KVSPACE_OK:
            raise RuntimeError(f"deltree({prefix}) failed: {os.strerror(-rc)}")

    def copy(self, src: str, dst: str):
        rc = _L().kvspaceCopy(self._kv, *key_arguments(src), *key_arguments(dst))
        if rc != KVSPACE_OK:
            raise RuntimeError(f"cp({src},{dst}) failed: {os.strerror(-rc)}")

    def copy_tree(self, src: str, dst: str):
        rc = _L().kvspaceCopyTree(self._kv, *key_arguments(src), *key_arguments(dst))
        if rc != KVSPACE_OK:
            raise RuntimeError(f"cpdir({src},{dst}) failed: {os.strerror(-rc)}")

    def make_index(self, path: str):
        rc = _L().kvspaceMakeIndex(self._kv, *key_arguments(path))
        if rc != KVSPACE_OK:
            raise RuntimeError(f"mkindex({path}) failed: {os.strerror(-rc)}")

    def list(self, prefix: str) -> list[str]:
        listing = Listing()
        while True:
            status = _L().kvspaceListMembers(self._kv, *key_arguments(prefix), ctypes.byref(listing))
            if listing.count <= listing.member_capacity and listing.size <= listing.data_capacity:
                break
            listing.members = (Segment * listing.count)()
            listing.member_capacity = listing.count
            data = ctypes.create_string_buffer(listing.size)
            listing.data = ctypes.cast(data, ctypes.c_void_p)
            listing.data_capacity = listing.size
        if status == KVSPACE_MISSING:
            return []
        if status != KVSPACE_OK:
            raise RuntimeError(f"list({prefix}) failed: {os.strerror(-status)}")
        result = []
        for index in range(listing.count):
            member = listing.members[index]
            args = (ctypes.byref(member), 1, None, KVSPACE_KEY_SEGMENTS, KVSPACE_TEXT_STRICT)
            length = ctypes.c_uint64()
            render = _L().kvspaceKeyToText
            if render(*args, None, 0, ctypes.byref(length)):
                raise ValueError(prefix)
            text = ctypes.create_string_buffer(length.value + 1)
            if render(*args, text, len(text), ctypes.byref(length)):
                raise ValueError(prefix)
            result.append(text.value[1:].decode())
        return result
