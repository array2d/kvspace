import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from kvspace import KVSpace, configure


def edit(address):
    with KVSpace(address) as kvspace:
        weight = kvspace.xvalue("/model/layers/@uint32:3/weight")
        struct.pack_into("<f", weight.body, 4, 42)


def demo(address):
    with KVSpace(address) as kvspace:
        kvspace.make_index("/model/layers/")
        layers = kvspace.anchor_of("/model/layers/")
        names = ("@uint32:3/weight", "@uint32:4/weight")
        first, second = [kvspace.allocate(key, 16, {1: b"[4]float32"}, anchor=layers)
                         for key in names]
        assert first.offset == kvspace.resolve_offset("/model/layers/@uint32:3/weight")
        struct.pack_into("<4f", first.body, 0, 1, 2, 3, 4)
        struct.pack_into("<4f", second.body, 0, 5, 6, 7, 8)
        print("before", struct.unpack_from("<4f", first.body))

        subprocess.run([sys.executable, __file__, address], check=True)
        updated = struct.unpack_from("<4f", first.body)
        assert updated == (1, 42, 3, 4)
        assert struct.unpack_from("<4f", second.body) == (5, 6, 7, 8)
        print("after ", updated)
        del first, second
        for key in names:
            kvspace.free(key, anchor=layers)


if __name__ == "__main__":
    configure("build")
    if len(sys.argv) == 2:
        edit(sys.argv[1])
    else:
        with TemporaryDirectory() as directory:
            demo(f"shm://{directory}/demo")
