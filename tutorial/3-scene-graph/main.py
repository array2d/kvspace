import ctypes
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from kvspace import KVSPACE_INT32, KVSPACE_UINT32, KVSpace, configure

LANGTYPE = 1


def populate(space) -> dict[str, tuple[bytes, bytes]]:
    leaves = {}
    for path in ("/", "/scene/", "/scene/objects/"):
        space.allocate(path, 0, {LANGTYPE: b"index"})

    def add_object(group, identifier, translation, centers, radius):
        path = f"{group}@uint32:{identifier}/"
        for suffix in ("", "children/", "spheres/"):
            space.allocate(path + suffix, 0, {LANGTYPE: b"index"})
        leaves[path + "translation"] = b"[3]float32", struct.pack("<3f", *translation)
        for x, y, z in centers:
            key = f"{path}spheres/@[3]int32:{x},{y},{z}"
            leaves[key] = b"float32", struct.pack("<f", radius)
        return path + "children/"

    wheels = [(-2, -1, 0), (-2, 1, 0), (2, -1, 0), (2, 1, 0)]
    chassis_children = add_object("/scene/objects/", 12, (10, 20, 0.5), wheels, 0.5)
    elbow_children = add_object(chassis_children, 35, (1, 2, 2), [(0, 0, 0)], 0.75)
    add_object(elbow_children, 81, (2, -2, 1), [(0, -1, 0), (0, 1, 0)], 0.25)
    for path, (language_type, body) in leaves.items():
        space.allocate(path, len(body), {LANGTYPE: language_type}).body[:] = body
    return leaves


def members(space, directory):
    listing = space.list_members(b"", anchor=directory)
    for index in range(listing.count):
        yield listing.members[index]


def read_vector(space, directory, name):
    value = space.xvalue(name, anchor=directory)
    assert value.get_attr(LANGTYPE) == b"[3]float32"
    return struct.unpack("<3f", value.body)


def world_corners(space, group, parent_origin):
    for identifier in members(space, group):
        assert identifier.directory and identifier.type == KVSPACE_UINT32
        node = space.anchor_of(identifier, anchor=group)
        translation = read_vector(space, node, "translation")
        origin = tuple(base + shift for base, shift in zip(parent_origin, translation))
        spheres = space.anchor_of("spheres/", anchor=node)
        for center in members(space, spheres):
            assert (center.element_type, center.array_count) == (KVSPACE_INT32, 3)
            coordinates = struct.unpack("<3i", ctypes.string_at(center.data, center.length))
            value = space.xvalue(center, anchor=spheres)
            assert value.get_attr(LANGTYPE) == b"float32"
            radius, = struct.unpack("<f", value.body)
            for extent in (-radius, radius):
                yield tuple(base + local + extent for base, local in zip(origin, coordinates))
        yield from world_corners(space, space.anchor_of("children/", anchor=node), origin)


def measure(address, path):
    with KVSpace(address) as space:
        scene = space.anchor_of(path)
        objects = space.anchor_of("objects/", anchor=scene)
        axes = tuple(zip(*world_corners(space, objects, (0, 0, 0))))
        for name, limit in (("minimum", min), ("maximum", max)):
            value = space.allocate(name, 12, {LANGTYPE: b"[3]float32"}, anchor=scene)
            struct.pack_into("<3f", value.body, 0, *map(limit, axes))


def demo(address):
    with KVSpace(address) as space:
        populate(space)
        subprocess.run([sys.executable, __file__, address, "/scene/"], check=True)
        scene = space.anchor_of("/scene/")
        minimum = read_vector(space, scene, "minimum")
        maximum = read_vector(space, scene, "maximum")
        assert minimum == (7.5, 18.5, 0.0)
        assert maximum == (13.25, 22.75, 3.75)
        print("world bounds", minimum, maximum)
        space.delete_tree("/scene/")
        assert space.list("/") == []


if __name__ == "__main__":
    configure("build")
    if len(sys.argv) == 3:
        measure(*sys.argv[1:])
    else:
        with TemporaryDirectory() as directory:
            demo(f"shm://{directory}/scene")
