"""Run from the KVSpace root with PYTHONPATH=bindings/py after building libkvspace."""

import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

import kvspace


def edit(address):
    with kvspace.KVSpace(address) as space:
        weight = space.xvalue("/model/layers/@uint32:3/weight")
        struct.pack_into("<f", weight.body, 4, 42)


def demo(address):
    with kvspace.KVSpace(address) as space:
        space.make_index("/model/layers/")
        layers = space.anchor_of("/model/layers/")
        names = ("@uint32:3/weight", "@uint32:4/weight")
        # Allocate new storage once. Use xvalue to open an existing allocation.
        first, second = [space.allocate(key, 16, {1: b"[4]float32"}, anchor=layers)
                         for key in names]
        assert first.offset == space.resolve_offset("/model/layers/@uint32:3/weight")
        struct.pack_into("<4f", first.body, 0, 1, 2, 3, 4)
        struct.pack_into("<4f", second.body, 0, 5, 6, 7, 8)
        print("before", struct.unpack_from("<4f", first.body))

        # Wait for the only other user of this allocation before reading or freeing.
        subprocess.run([sys.executable, __file__, address], check=True)
        updated = struct.unpack_from("<4f", first.body)
        assert updated == (1, 42, 3, 4)
        assert struct.unpack_from("<4f", second.body) == (5, 6, 7, 8)
        print("after ", updated)
        del first, second
        for key in names:
            space.free(key, anchor=layers)


if __name__ == "__main__":
    kvspace.configure("build")
    if len(sys.argv) == 2:
        edit(sys.argv[1])
    else:
        with TemporaryDirectory() as tmp:
            demo(f"shm://{tmp}/demo")
