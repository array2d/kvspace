import multiprocessing
import os
import signal
import struct
import unittest
from tempfile import TemporaryDirectory
from unittest.mock import patch

from kvspace import KVSpace, configure
import watch
from watch import Counter

processes = multiprocessing.get_context("spawn")
BATCHES = 256


def consume(address):
    configure("build")
    with KVSpace(address) as kvspace:
        published = Counter(kvspace, "/published")
        consumed = Counter(kvspace, "/consumed")
        batch = kvspace.xvalue("/batch").body
        for number in range(1, BATCHES + 1):
            published.wait_reach(number)
            if struct.unpack_from("<QQ", batch) != (number, number**2):
                raise ValueError("incomplete or overwritten batch")
            consumed.store(number)


def publish_without_wake(address, start):
    configure("build")
    with KVSpace(address) as kvspace:
        published = Counter(kvspace, "/published")
        start.wait()
        with patch("watch._wake", lambda address: os.kill(os.getpid(), signal.SIGKILL)):
            published.store(2**32)


class ProcessSync(unittest.TestCase):
    def setUp(self):
        configure("build")
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.address = f"shm://{directory.name}/demo"
        self.kvspace = KVSpace(self.address)
        self.addCleanup(self.kvspace.close)
        for key in ("/published", "/consumed"):
            self.kvspace.allocate(key, 8, {1: b"uint64"})
        self.published = Counter(self.kvspace, "/published")

    def start_worker(self, function, *arguments):
        worker = processes.Process(target=function, args=(self.address, *arguments))
        worker.start()
        self.addCleanup(worker.join)
        self.addCleanup(worker.kill)
        return worker

    def test_reuse_after_consumption(self):
        batch = self.kvspace.allocate("/batch", 16, {1: b"[2]uint64"}).body
        consumed = Counter(self.kvspace, "/consumed")
        reader = self.start_worker(consume)
        for number in range(1, BATCHES + 1):
            consumed.wait_reach(number - 1)
            struct.pack_into("<QQ", batch, 0, number, number**2)
            self.published.store(number)
        self.assertEqual(consumed.wait_reach(BATCHES), BATCHES)
        reader.join(5)
        self.assertEqual(reader.exitcode, 0)

    def test_publisher_death_between_store_and_wake(self):
        start = processes.Event()
        writer = self.start_worker(publish_without_wake, start)
        wait = watch._wait

        def begin_wait(address, current, nanoseconds):
            start.set()
            wait(address, current, nanoseconds)

        with patch("watch._wait", begin_wait):
            self.assertEqual(self.published.wait_reach(1, timeout=5), 2**32)
        writer.join(5)
        self.assertEqual(writer.exitcode, -signal.SIGKILL)

    def test_already_ready_and_no_regression(self):
        self.published.store(2**32)
        with patch("watch._wait", side_effect=AssertionError):
            self.assertEqual(self.published.wait_reach(1), 2**32)
        with self.assertRaises(ValueError):
            self.published.store(1)

    def test_unpublished_target_times_out(self):
        Counter(self.kvspace, "/consumed").store(1)
        with self.assertRaises(TimeoutError):
            self.published.wait_reach(1, timeout=0.02)


if __name__ == "__main__":
    unittest.main()
