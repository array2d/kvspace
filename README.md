# KVSpace

**KVSpace allocates shared memory at typed paths.** Processes on one host can access a value in place by full key or by anchor and subkey.

Load model weights once. A separate inspector can open layer 3 without importing the model, rereading a checkpoint or copying the tensor.

## Two paths to the same bytes

Open `kvspace` as in the [example](tutorial/1-shared-weights/main.py). Allocate through an anchor and read through the full key.

```python
import struct

for directory in ("/", "/model/", "/model/layers/", "/model/layers/@uint32:3/"):
    kvspace.allocate(directory, 0, {1: b"index"})
layers = kvspace.anchor_of("/model/layers/")
weight = kvspace.allocate("@uint32:3/weight", 16, {1: b"[4]float32"}, anchor=layers)
struct.pack_into("<4f", weight.body, 0, 1, 2, 3, 4)

view = kvspace.xvalue("/model/layers/@uint32:3/weight")
assert view.offset == weight.offset
assert view.get_attr(1) == b"[4]float32"
assert struct.unpack_from("<f", view.body, 4)[0] == 2
```

- **Typed keys** map paths to offsets. The integer `@uint32:3` and the string `3` are distinct keys. Reuse `layers` to skip the shared prefix on later lookups.
- **Typed values** pair a body with attributes. Attribute `1`, named `langtype`, describes these 16 bytes as four float32 values. Each process adds the same offset to its own mapping base.

Combine integer indices, named fields, scalars and tensors to store configuration, weights and optimizer state in one tree.

Every new space starts with a bound root directory `/`. Absolute paths start there by default. You can also take `root = kvspace.anchor_of("/")` immediately and read the same layer with `kvspace.xvalue("model/layers/@uint32:3/weight", anchor=root)`.

Both `kvspaceFree` and `kvspaceDeleteTree` on `/` clear **all descendants**. The root keeps its value, attributes, offset and anchors. Anchors to removed directories expire. For any other nonempty directory, `kvspaceFree` returns `KVSPACE_HAS_CHILDREN`.

The absolute root has zero segments and encodes as two bytes, `80 00` in hexadecimal. This marker is valid only as a complete path without an anchor. An empty binary key requires an anchor and addresses that anchor itself, including when the anchor points to the root.

## Managed external resources

A process can delete a GPU tensor without loading a GPU driver. The resource owner first allocates and exports the tensor, then publishes a descriptor at a typed path. Deletion removes the binding and queues the exact allocation for its owner. A successful deletion means the release is recorded. The physical release may happen later.

**Upgrade all processes together and use a fresh shared space.** The key region now holds a recovery journal and tagged bindings. Opening an older key region fails with `EINVAL`. Drain old workloads and migrate their data before retiring their files. The 96-byte index node and 16-byte XValue header are unchanged. This contract applies to shared memory.

### Publish and open

The public declarations are in [kvspace.h](include/kvspace/kvspace.h). Include [kvspace_xvalue.h](include/kvspace/kvspace_xvalue.h) for storage constants.

- `kvspaceBindResource` takes the usual key, length, anchor and format, a `kvspace_resource_t` and an expected old identity. Use `NULL` for creation. An unbound slot or an empty inline directory marker, including a fresh root, accepts creation. To replace an owner, supply its full identity. Conflicts return `KVSPACE_CONFLICT`. A missing expected path returns `KVSPACE_MISSING`.
- The reclaimer and allocation identifiers are nonempty binary strings. A provider must never reuse the pair, even after acknowledgement. A live or pending pair cannot be published twice in the same space. Keep a provider's allocation log until publication is certain. On failure, roll back only resources that were never handed over. Use `kvspaceResourceState` to distinguish `ABSENT`, `BOUND` and `PENDING` after an interrupted call. An absent record can also mean an already acknowledged release.
- The XValue body contains the opaque descriptor. Its length is the descriptor size. Choose a non-inline storage medium and supply ordinary encoded attributes, including `langtype` at tag 1 when used. Storage alone never transfers ownership. Unmanaged descriptors remain byte-copyable.
- `kvspaceReadResource` with a null buffer and zero capacity reports lengths, storage and required bytes. Provide a private buffer to receive a coherent copy of both identifiers, the descriptor and attributes under one read lock. Pointers in the result refer to that buffer. Retry with the reported size on `KVSPACE_CAPACITY`. A missing or unmanaged key returns `KVSPACE_MISSING`. Open the external mapping after the call. If revocation wins the race, the provider must report a stale mapping.
- For a managed binding, `kvspaceResolveOffset` returns `KVSPACE_MANAGED`. Use `kvspaceSetResourceAttributes` with the current identity to replace attributes. The provider can mutate its external payload independently. Raw writes to the mapping cannot publish or transfer ownership. Processes with write access to the shared files must be trusted.

### Release from the holder process

Register a local function with `kvspaceRegisterResourceExtension(space, reclaimer, release, context)`, or pass a trusted library path to `kvspaceLoadResourceExtension(space, reclaimer, library_path, context)`. KVSpace loads that file locally and looks for the C symbol `int kvspaceResourceExtensionRelease(void *context, const kvspace_resource_identity_t *identity)`. No path is derived from shared data. Providers such as `deepx-heap-cuda` implement the adapter in their own libraries.

One worker per registered reclaimer on the connection checks pending records. It invokes the function outside the index lock, acknowledges on zero and retries after a nonzero result. Return zero only after revocation or confirmation that this allocation is already gone. **Delivery is at least once.** Multiple holders or a crash after release can replay the same identity. Make revocation idempotent. Keep the callback and context alive until `kvspaceUnregisterResourceExtension` or `kvspaceClose` returns. Both wait for in-flight callbacks. Do not close or unregister the holder from its callback. Reconnect in child processes after a fork.

For a provider with its own event loop, `kvspaceNextResourceRelease` copies a pending allocation identifier for one reclaimer. A null buffer with zero capacity probes its length. A short buffer returns `KVSPACE_CAPACITY`, an empty queue returns `KVSPACE_MISSING`, and reads never consume entries. Call `kvspaceAcknowledgeResourceRelease` with the complete pair after release. Repeated acknowledgements succeed. A live binding rejects acknowledgement. Never re-resolve a path to select a release target.

Use a CUDA endpoint and allocation identifier to revoke an export. Closing existing mappings is a separate provider operation. For object storage, explicitly select the owned resource, such as a cache entry or one immutable object generation. Deleting an index entry alone grants no authority to delete a persistent object.

### Two-process example

Run this program with a fresh `shm:///absolute/path` as its only argument. The parent owns a simulated device allocation. The child deletes the key while the holder is offline. Registering later drains the pending release and prints `live=0`.

```c
#include <kvspace/kvspace.h>
#include <kvspace/kvspace_xvalue.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int release(void *context, const kvspace_resource_identity_t *identity) {
    uint64_t number;
    if (identity->allocation.length != sizeof number)
        return -1;
    memcpy(&number, identity->allocation.data, sizeof number);
    if (number != 42)
        return -1;
    *(int *)context = 0;
    return 0;
}

int main(int count, char **arguments) {
    if (count != 2)
        return 1;
    void *space = kvspaceConnect(arguments[1]);
    int live = 1;
    uint64_t number = 42;
    uint8_t attributes[] = {1, 3, 0, 'g', 'p', 'u'};
    kvspace_resource_t resource = {
        .identity = {{"mock", 4}, {&number, sizeof number}},
        .descriptor = {"handle", 6}, .attributes = {attributes, sizeof attributes},
        .storage = KVSPACE_STORAGE_DEVICE_MEMORY
    };
    const char key[] = "/model/weight";
    if (!space || kvspaceBindResource(space, key, sizeof key - 1, NULL, KVSPACE_TEXT_STRICT, &resource, NULL))
        return 1;
    pid_t child = fork();
    if (!child) {
        void *other = kvspaceConnect(arguments[1]);
        int failed = !other || kvspaceFree(other, key, sizeof key - 1, NULL, KVSPACE_TEXT_STRICT);
        _exit(failed);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return 1;
    kvspace_bytes_t reclaimer = resource.identity.reclaimer;
    if (kvspaceRegisterResourceExtension(space, reclaimer, release, &live))
        return 1;
    kvspace_resource_state_t state;
    do {
        if (kvspaceResourceState(space, &resource.identity, &state))
            return 1;
        if (state == KVSPACE_RESOURCE_PENDING)
            usleep(1000);
    } while (state == KVSPACE_RESOURCE_PENDING);
    kvspaceClose(space);
    printf("live=%d\n", live);
    return live || state != KVSPACE_RESOURCE_ABSENT;
}
```

### Commit and recovery

A managed slot refers to a shared control record reserved at publication. The record stores the binary identity independently of the reusable XValue. Unlinking needs no new allocation. Pending records have their own reclaimer index. Ordinary lookups never invoke extensions. A released identity survives connection closure and process exit as long as the shared files survive.

The writer stages a complete XValue and records one change under the index write lock. The atomic transition from prepared to committed is the commit point. After a writer dies, the next index operation takes the write lock before admitting readers, discards a prepared change or completes a committed change. Replay writes the same slot, ancestor counts and release links. Recovery applies to individual bindings, including changes inside a tree operation. A tree operation interrupted by process death can be partially complete. This protocol does not cover power loss or transactions with external storage.

`kvspaceFree` and `kvspaceDeleteTree` retire only removed owners. Clearing the root preserves its binding. `kvspaceRealloc` retires the old owner even when the offset stays the same. Copying a managed source fails with `KVSPACE_MANAGED`, including a managed member of a source tree. Self-copy is a no-op. Copying ordinary data over a managed target retires the replaced owners. See the [multiprocess tests](tests/shm/test_resource.c) for failure injection and retry cases.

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

## Inspect a scene or an inventory table

The [scene graph](tutorial/3-scene-graph/main.py) stores translations and local sphere radii. A child process follows the hierarchy, reads sphere centers from `[3]int32` keys and publishes two world-space bounds. The [inventory table](tutorial/4-database-table/main.py) uses one `[2]uint32` segment per warehouse and product pair. The child updates one quantity. After the parent recreates the same path, a lookup through the old row anchor fails with `ESTALE`.

```sh
PYTHONPATH=bindings/py python3 tutorial/3-scene-graph/main.py
PYTHONPATH=bindings/py python3 tutorial/4-database-table/main.py
PYTHONPATH=bindings/py python3 benchmark/typed_path_transparency.py
```

Both examples and every comparison layout require a nonempty `langtype` at XValue attribute tag 1. The writers explicitly initialize the root and directories with `index`, use `[]char/utf8` for text and put numeric values directly in little-endian bodies. Path types identify a binding. Its `langtype` describes the bytes in that binding. The low-level allocator leaves attribute selection to its caller. Initialize a fresh space before publishing it to readers.

The [measurement](benchmark/typed_path_transparency.py) compares the tree with one reversible key per field in a flat directory and a packed binary record carrying every path, type and body. A fresh interpreter receives only the address and layout. It reports its fields and physical offsets to the writer for verification. Another process gets a prefix and enumerates matching fields without a previous scan.

- `recovered` counts input leaves with exact names, types and body bytes. Duplicate or extra fields fail the run.
- `independent` counts fields with their own XValue. `direct` also requires a lookup at the original typed path. Flat keys support independent lookups after encoding.
- `selected` and `visited` count matches and examined logical leaves for one prefix query. The two controls have no extra prefix index.
- `bindings` and `wire_bytes` count physical XValues and their combined lengths, including the root and directories. Packed paths occupy body bytes. Key memory, allocator rounding and process memory are outside this measure.

## Inference and training

[deepx-infer](https://github.com/array2d/deepx-infer) addresses weights, execution plans and session caches by key. [kvtorch](https://github.com/array2d/kvtorch) adds versioned publication and reader protection so samplers and checkpoint writers can read a complete training step.
