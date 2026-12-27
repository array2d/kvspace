# KVSpace

**KVSpace is a `malloc`-style shared memory allocator with key lookup.** Processes on one host can access a value in place by full key or by anchor and subkey.

Load model weights once. A separate inspector can open layer 3 without importing the model, rereading a checkpoint or copying the tensor.

## Two paths to the same bytes

Open `kvspace` as in the [example](tutorial/1-shared-weights/main.py). Allocate through an anchor and read through the full key.

```python
import struct

kvspace.make_index("/model/layers/")
layers = kvspace.anchor_of("/model/layers/")
weight = kvspace.allocate("@uint32:3/weight", 16, {1: b"[4]float32"}, anchor=layers)
struct.pack_into("<4f", weight.body, 0, 1, 2, 3, 4)

view = kvspace.xvalue("/model/layers/@uint32:3/weight")
assert view.offset == weight.offset
assert struct.unpack_from("<f", view.body, 4)[0] == 2
```

- **Typed keys** map paths to offsets. The integer `@uint32:3` and the string `3` are distinct keys. Reuse `layers` to skip the shared prefix on later lookups.
- **Typed values** pair a body with attributes. Here, attribute `1` describes the 16 bytes as four float32 values. Each process adds the same offset to its own mapping base.

Combine integer indices, named fields, scalars and tensors to store configuration, weights and optimizer state in one tree.

Every new space starts with a bound root directory `/`. Absolute paths start there by default. You can also take `root = kvspace.anchor_of("/")` immediately and read the same layer with `kvspace.xvalue("model/layers/@uint32:3/weight", anchor=root)`.

Both `kvspaceFree` and `kvspaceDeleteTree` on `/` clear **all descendants**. The root keeps its value, attributes, offset and anchors. Anchors to removed directories expire. For any other nonempty directory, `kvspaceFree` returns `KVSPACE_HAS_CHILDREN`.

The absolute root has zero segments and encodes as two bytes, `80 00` in hexadecimal. This marker is valid only as a complete path without an anchor. An empty binary key requires an anchor and addresses that anchor itself, including when the anchor points to the root.

## Fixed-length array keys

An array occupies **one path segment**. For example, the instruction at row 0, column −1 has the strict path `/lib/sum/.text/@[2]int32:0,-1`. Given the anchor for `/lib/sum/.text/`, a caller can look up that instruction directly from two integers.

```c
int lookup_slot(void *space, const kvspace_anchor_t *instructions,
                int32_t row, int32_t column, uint64_t *offset) {
    int32_t coordinate[] = {row, column};
    kvspace_segment_t slot = {
        .data = coordinate, .length = sizeof coordinate,
        .type = kvspaceArrayType(KVSPACE_INT32, 2), .directory = 0
    };
    return kvspaceResolveOffset(space, &slot, 1, instructions, KVSPACE_KEY_SEGMENTS, offset);
}
```

The segment length counts bytes. `kvspaceArrayCount(slot.type)` returns 2 and `kvspaceElementType(slot.type)` returns `KVSPACE_INT32`. The same segment works with allocation, copying and deletion. Set `directory = 1` for the independent directory at the same coordinate.

Use `kvspaceListMembers` for directories with typed keys. Each returned segment can be used directly for a lookup under the same parent. The C functions `kvspaceList` and `kvspaceListLength` accept only directories whose members all have string names.

- Each array contains 1–12 elements of one type. The limit applies per segment. Supported elements are booleans, signed and unsigned integers of 8, 16, 32 or 64 bits, and all KVSpace floating-point formats through 64 bits.
- Elements use consecutive little-endian bytes. Each boolean is one byte, 0 or 1. Floating-point elements use the scalar hexadecimal bit syntax, preserving signed zero and distinct NaN payloads.
- The binary segment starts with `00` for a value or `80` for a directory, then one byte each for the count and scalar type, followed by the payload. For example, `/@[2]uint8:0,47` encodes as `00 02 06 00 2F`. The last byte belongs to the array.
- Arrays of every size share the string name tree. Each distinct array has one record, including its count and element type. Lookups use the caller's bytes directly. Removing the last referencing node returns the record to the key allocator.

`kvspace list` and `kvspace tree` display the coordinate as `[0,-1]`. Use `--strict` for names that can be passed back to the command. In C, `KVSPACE_TEXT_PRINT` is output-only and `KVSPACE_TEXT_STRICT` round-trips. Bare `[0,-1]` always addresses a string. A one-element array, a scalar, a string and a path with multiple segments remain distinct.

Rust callers can use `space.get_array(&instructions, Array::Int32(&[0, -1]))` and `space.set_array` with an anchor from `space.anchor_of`. In Python, pass `Segment.array(KVSPACE_INT32, (ctypes.c_int32 * 2)(0, -1))` directly to `space.resolve_offset` with the anchor.

## Directory operations

`/data` and `/data/` are independent keys. Directory paths must end in `/`, including both paths of `cpdir`. Binary keys and segment arrays select the directory with the last segment's directory bit.

- `kvspace del /data` releases the ordinary key.
- `kvspace rmdir /data/` releases an empty directory. It rejects nonempty directories and the root.
- `kvspace rmtree /data/` deletes the directory and all descendants, including both `/data/x` and `/data/x/`. It preserves `/data`. The same rule applies to `deltree` and `kvspaceDeleteTree`.
- `kvspace cpdir /data/ /out/` replaces the destination subtree, preserving both `/data` and `/out`. A missing source returns `KVSPACE_MISSING` without changing the destination.

With a numeric path such as `/3/`, the command looks for matching directories only. Use `--strict` to select the string directory or spell out an integer type such as `/@uint32:3/`.

## Try it with two processes

Run from the repository root on 64-bit Linux or macOS with sparse file support, Git, a C compiler, CMake and Python 3.9+.

```sh
bash ci/deps.sh
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build --target kvspace -j
PYTHONPATH=bindings/py python3 tutorial/1-shared-weights/main.py
```

The child edits layer 3 and exits. The parent sees the change through its original view and verifies that layer 4 stayed intact.

```text
before (1.0, 2.0, 3.0, 4.0)
after  (1.0, 42.0, 3.0, 4.0)
```

**`weight.body` is a zero-copy view.** `get` and `set` copy data. Coordinate readers and writers, and release all views in every process before resizing or freeing storage. A resize that moves an allocation discards its old contents.

## Synchronize two running processes

The [second tutorial](tutorial/2-process-sync/) shows how to reuse a shared batch while the producer and consumer run concurrently. KVSpace allocates storage and resolves keys. The example implements publication, waiting and acknowledgement in [watch.py](tutorial/2-process-sync/watch.py).

The producer publishes a sequence number after filling the batch. It waits for the consumer to acknowledge that number before overwriting the same bytes. The tests also stop the publisher between the atomic store and the wake.

```sh
PYTHONPATH=bindings/py python3 tutorial/2-process-sync/test_watch.py -v
```

## Inference and training

[deepx-infer](https://github.com/array2d/deepx-infer) addresses weights, execution plans and session caches by key. [kvtorch](https://github.com/array2d/kvtorch) adds versioned publication and reader protection so samplers and checkpoint writers can read a complete training step.
