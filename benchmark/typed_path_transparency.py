import base64
import json
import runpy
import struct
import subprocess
import sys
from collections import Counter
from tempfile import TemporaryDirectory

from kvspace import KVSpace, configure, key_encode, key_to_text

LANGTYPE = 1
FIELD_LENGTHS = struct.Struct("<HHI")
NUMBER_FORMATS = {b"[3]float32": "<3f", b"float32": "<f", b"uint32": "<I", b"uint64": "<Q"}


def write_control(space, layout, fields):
    space.allocate("/", 0, {LANGTYPE: b"index"})
    if layout == "flat":
        for path, (language_type, body) in fields.items():
            name = base64.urlsafe_b64encode(key_encode(path)).decode()
            space.allocate("/" + name, len(body), {LANGTYPE: language_type}).body[:] = body
        return
    records = bytearray()
    for path, (language_type, body) in fields.items():
        name = key_encode(path)
        records.extend(FIELD_LENGTHS.pack(len(name), len(language_type), len(body)))
        records.extend(name + language_type + body)
    space.allocate("/records", len(records), {LANGTYPE: b"[]uint8"}).body[:] = records


def unpack_fields(records):
    position = 0
    while position < len(records):
        name_size, type_size, body_size = FIELD_LENGTHS.unpack_from(records, position)
        name = position + FIELD_LENGTHS.size
        language_type = name + name_size
        body = language_type + type_size
        position = body + body_size
        yield key_to_text(records[name:language_type]), records[language_type:body], records[body:position]
    assert position == len(records)


def walk(space, directory, anchor):
    listing = space.list_members("", anchor)
    for index in range(listing.count):
        member = listing.members[index]
        path = directory + key_to_text(member, anchor)
        value = space.xvalue(member, anchor)
        assert value.offset == space.resolve_offset(path)
        yield path, value
        if member.directory:
            yield from walk(space, path, space.anchor_of(member, anchor))


def fields_in(space, layout, prefix, offsets):
    start = prefix if layout == "tree" else "/"
    for path, value in walk(space, start, space.anchor_of(start)):
        language_type = value.get_attr(LANGTYPE)
        offsets[path] = (value.offset, len(value))
        if path.endswith("/"):
            assert language_type == b"index" and value.body_length == 0
        elif layout == "packed":
            assert path == "/records" and language_type == b"[]uint8"
            for field in unpack_fields(bytes(value.body)):
                yield value.offset, *field
        else:
            if layout == "flat":
                path = key_to_text(base64.urlsafe_b64decode(path[1:]))
            yield value.offset, path, language_type, bytes(value.body)


def observe(space, layout):
    root = space.xvalue("/")
    assert root.get_attr(LANGTYPE) == b"index" and root.body_length == 0
    offsets = {"/": (root.offset, len(root))}
    found = {}
    direct = set()
    owners = Counter()
    for offset, path, language_type, body in fields_in(space, layout, "/", offsets):
        assert path not in found
        if language_type == b"[]char/utf8":
            body.decode()
        else:
            struct.unpack(NUMBER_FORMATS[language_type], body)
        found[path] = language_type.decode(), body.hex()
        owners[offset] += 1
        try:
            binding = space.xvalue(path)
        except FileNotFoundError:
            continue
        assert binding.offset == offset and binding.get_attr(LANGTYPE) == language_type
        assert bytes(binding.body) == body
        direct.add(offset)
    independent = sum(count == 1 for count in owners.values())
    return found, independent, len(direct), offsets


def select(space, layout, prefix):
    selected = []
    visited = 0
    for _, path, _, _ in fields_in(space, layout, prefix, {}):
        visited += 1
        if path.startswith(prefix):
            selected.append(path)
    return sorted(selected), visited


def measure(space, address, layout, expected, prefix):
    command = [sys.executable, __file__, "--observe", address, layout]
    found, independent, direct, offsets = json.loads(subprocess.check_output(command))
    assert found == {path: [kind.decode(), body.hex()] for path, (kind, body) in expected.items()}
    for path, (offset, size) in offsets.items():
        assert offset == space.resolve_offset(path) and size == len(space.xvalue(path))
    selected, visited = json.loads(subprocess.check_output(command + [prefix]))
    assert selected == sorted(path for path in expected if path.startswith(prefix))
    count = len(expected)
    assert independent == (0 if layout == "packed" else count)
    assert direct == (count if layout == "tree" else 0)
    assert visited == (len(selected) if layout == "tree" else count)
    wire_bytes = sum(size for _, size in offsets.values())
    print(layout, count, len(found), independent, direct, len(selected), visited, len(offsets), wire_bytes)


def compare(tutorial, prefix):
    populate = runpy.run_path(f"tutorial/{tutorial}/main.py")["populate"]
    with TemporaryDirectory() as directory:
        address = f"shm://{directory}/tree"
        with KVSpace(address) as space:
            expected = populate(space)
            print(tutorial, "payload bytes", sum(len(body) for _, body in expected.values()))
            print("layout fields recovered independent direct selected visited bindings wire_bytes")
            measure(space, address, "tree", expected, prefix)
        for layout in ("flat", "packed"):
            address = f"shm://{directory}/{layout}"
            with KVSpace(address) as space:
                write_control(space, layout, expected)
                measure(space, address, layout, expected, prefix)


if __name__ == "__main__":
    configure("build")
    if sys.argv[1:2] == ["--observe"]:
        with KVSpace(sys.argv[2]) as observer:
            operation = observe if len(sys.argv) == 4 else select
            print(json.dumps(operation(observer, *sys.argv[3:])))
    else:
        compare("4-database-table", "/inventory/@[2]uint32:7,17/")
        compare("3-scene-graph", "/scene/objects/@uint32:12/spheres/")
