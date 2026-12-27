import ctypes
import errno
import os
import platform
import sys
from ctypes import c_int, c_long, c_size_t, c_uint32, c_uint64, c_void_p
from time import monotonic_ns

from kvspace import KVSPACE_STORAGE_INLINE

ACQUIRE = 2
RELEASE = 3
RECHECK_NANOSECONDS = 100_000_000
system = ctypes.CDLL(None, use_errno=True)
atomic = ctypes.CDLL("libatomic.so.1") if sys.platform == "linux" else system
_load = atomic.__atomic_load_8
_load.argtypes = [c_void_p, c_int]
_load.restype = c_uint64
_store = atomic.__atomic_store_8
_store.argtypes = [c_void_p, c_uint64, c_int]
_store.restype = None


def _check(result, expected):
    if result < 0:
        error = ctypes.get_errno()
        if error not in expected:
            raise OSError(error, os.strerror(error))


if sys.platform == "linux":
    FUTEX = {"x86_64": 202, "aarch64": 98}[platform.machine()]
    FUTEX_WAIT, FUTEX_WAKE = 0, 1
    syscall = system.syscall
    syscall.argtypes = [c_long, c_void_p, c_int, c_uint32, c_void_p]
    syscall.restype = c_long

    def _wait(address, current, nanoseconds):
        duration = (c_long * 2)(0, nanoseconds)
        _check(syscall(FUTEX, address, FUTEX_WAIT, current, duration),
               (errno.EAGAIN, errno.EINTR, errno.ETIMEDOUT))

    def _wake(address):
        _check(syscall(FUTEX, address, FUTEX_WAKE, 2**31 - 1, None), ())

elif sys.platform == "darwin":
    SHARED = 1
    MACH_ABSOLUTE_TIME = 32
    wait = system.os_sync_wait_on_address_with_timeout
    wait.argtypes = [c_void_p, c_uint64, c_size_t, c_uint32, c_uint32, c_uint64]
    wake = system.os_sync_wake_by_address_all
    wake.argtypes = [c_void_p, c_size_t, c_uint32]

    def _wait(address, current, nanoseconds):
        _check(wait(address, current, 8, SHARED, MACH_ABSOLUTE_TIME, nanoseconds),
               (errno.EINTR, errno.ETIMEDOUT))

    def _wake(address):
        _check(wake(address, 8, SHARED), (errno.ENOENT,))

else:
    raise NotImplementedError(sys.platform)


class Counter:
    def __init__(self, kvspace, key):
        value = kvspace.xvalue(key)
        if (value.storage != KVSPACE_STORAGE_INLINE or value.get_attr(1) != b"uint64"
                or value.body_length != 8 or value.body_address % 8):
            raise ValueError(key)
        self._value = value
        self._address = value.body_address

    def load(self):
        return _load(self._address, ACQUIRE)

    def store(self, number):
        if not self.load() < number < 2**64:
            raise ValueError(number)
        _store(self._address, number, RELEASE)
        _wake(self._address)

    def wait_reach(self, target, timeout=30):
        current = self.load()
        if current >= target:
            return current
        deadline = monotonic_ns() + int(timeout * 1_000_000_000)
        while current < target:
            remaining = deadline - monotonic_ns()
            if remaining <= 0:
                raise TimeoutError(f"expected {target}, observed {current}")
            _wait(self._address, current, min(remaining, RECHECK_NANOSECONDS))
            current = self.load()
        return current
