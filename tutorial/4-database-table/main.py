import ctypes
import errno
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from kvspace import KVSPACE_UINT32, KVSpace, configure

LANGTYPE = 1


def populate(space):
    for path in ("/", "/inventory/"):
        space.allocate(path, 0, {LANGTYPE: b"index"})
    rows = space.anchor_of("/inventory/")
    expected = {}
    for warehouse, product, name, quantity, price in (
        (7, 17, "copper", 3, 125),
        (7, 28, "steel", 5, 80),
        (9, 17, "copper", 2, 125),
    ):
        primary_key = f"@[2]uint32:{warehouse},{product}/"
        space.allocate(primary_key, 0, {LANGTYPE: b"index"}, anchor=rows)
        row = space.anchor_of(primary_key, rows)
        for column, value_type, body in (
            ("name", b"[]char/utf8", name.encode()),
            ("quantity", b"uint32", struct.pack("<I", quantity)),
            ("price_cents", b"uint64", struct.pack("<Q", price)),
        ):
            value = space.allocate(column, len(body), {LANGTYPE: value_type}, anchor=row)
            value.body[:] = body
            expected["/inventory/" + primary_key + column] = value_type, body
    return expected


def cell(space, row, column, language_type):
    value = space.xvalue(column, row)
    assert value.get_attr(LANGTYPE) == language_type
    return value.body


def warehouse_totals(space):
    rows = space.anchor_of("/inventory/")
    listing = space.list_members("", rows)
    totals = {}
    for index in range(listing.count):
        member = listing.members[index]
        assert member.directory and member.element_type == KVSPACE_UINT32 and member.array_count == 2
        warehouse, _ = struct.unpack("<II", ctypes.string_at(member.data, member.length))
        row = space.anchor_of(member, rows)
        quantity, = struct.unpack("<I", cell(space, row, "quantity", b"uint32"))
        price, = struct.unpack("<Q", cell(space, row, "price_cents", b"uint64"))
        totals[warehouse] = totals.get(warehouse, 0) + quantity * price
    return totals


def sell_one(space):
    assert warehouse_totals(space) == {7: 775, 9: 250}
    row = space.anchor_of("/inventory/@[2]uint32:7,17/")
    quantity = cell(space, row, "quantity", b"uint32")
    previous, = struct.unpack("<I", quantity)
    struct.pack_into("<I", quantity, 0, previous - 1)


def demo(address):
    with KVSpace(address) as space:
        populate(space)
        row = space.anchor_of("/inventory/@[2]uint32:7,17/")
        offset = space.resolve_offset("quantity", row)
        subprocess.run([sys.executable, __file__, address], check=True)
        assert space.resolve_offset("/inventory/@[2]uint32:7,17/quantity") == offset
        totals = warehouse_totals(space)
        assert totals == {7: 650, 9: 250}
        print("Inventory value in cents after sale", sorted(totals.items()))
        space.delete_tree("/inventory/@[2]uint32:7,17/")
        assert warehouse_totals(space) == {7: 400, 9: 250}
        path = "/inventory/@[2]uint32:7,17/"
        space.allocate(path, 0, {LANGTYPE: b"index"})
        replacement = space.allocate(path + "quantity", 4, {LANGTYPE: b"uint32"})
        struct.pack_into("<I", replacement.body, 0, 9)
        assert space.resolve_offset(path + "quantity") == replacement.offset
        assert replacement.get_attr(LANGTYPE) == b"uint32"
        del replacement
        try:
            space.resolve_offset("quantity", row)
        except OSError as error:
            assert error.errno == errno.ESTALE
        else:
            raise AssertionError("A deleted row anchor survived recreation")
        space.delete_tree("/inventory/")


if __name__ == "__main__":
    configure("build")
    if len(sys.argv) == 2:
        with KVSpace(sys.argv[1]) as connection:
            sell_one(connection)
    else:
        with TemporaryDirectory() as directory:
            demo(f"shm://{directory}/table")
