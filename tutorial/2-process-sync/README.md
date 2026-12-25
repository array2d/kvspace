# Share one batch between two processes

In [the first tutorial](../1-shared-weights/main.py), the parent waits for the child to exit. Here both processes stay alive and exchange 256 batches through the same 16 bytes.

KVSpace allocates each value and resolves its key. The example supplies [Counter](watch.py) and defines when each process may touch the batch. The Python binding and the C library have no knowledge of this protocol.

## Run

Use Python 3.9+ on 64-bit Linux (x86-64 or AArch64 with `libatomic.so.1`) or macOS 14.4+. Build `libkvspace` as in the [root instructions](../../README.md#try-it-with-two-processes), then run from the repository root.

```sh
PYTHONPATH=bindings/py python3 tutorial/2-process-sync/test_watch.py -v
```

[The test](test_watch.py) starts a separate interpreter. Each process opens its own connection to the same local `shm://` address. Only the producer allocates the three values, once, before starting the consumer.

```text
/
├── batch       [2]uint64    number and its square
├── published   uint64       last complete batch, written by the producer
└── consumed    uint64       last finished read, written by the consumer
```

Both counters start at zero. Each counter has exactly one writer and only increases. In each process, resolve the keys once before entering the loop.

```python
import struct
from watch import Counter

batch = kvspace.xvalue("/batch").body
published = Counter(kvspace, "/published")
consumed = Counter(kvspace, "/consumed")
```

## Transfer ownership

The producer waits for the previous read to finish before reusing the batch.

```python
for number in range(1, 257):
    consumed.wait_reach(number - 1)
    struct.pack_into("<QQ", batch, 0, number, number**2)
    published.store(number)
consumed.wait_reach(256)
```

The consumer waits for a complete batch and acknowledges it after the last read.

```python
for number in range(1, 257):
    published.wait_reach(number)
    assert struct.unpack_from("<QQ", batch) == (number, number**2)
    consumed.store(number)
```

A release store publishes preceding writes. An acquire load that sees that publication makes those writes visible to the consumer. The acknowledgement provides the same ordering in reverse. If a GPU reads the batch asynchronously, wait for its completion event before acknowledging. Multiple readers need separate acknowledgements before reuse.

## Wait on a value

`Counter` retains the XValue and its mapping. Each process uses its own address for the same shared bytes. Never pass a pointer between processes. Keep all three allocations fixed until both processes have released their views. A mapping alone cannot prevent another process from freeing or moving an allocation.

`wait_reach(target)` returns the observed counter when it reaches or exceeds the target. The ready path needs one atomic load. Otherwise the operating system compares the observed value before sleeping, so an update between the load and the wait can prevent sleep. A store wakes waiters on that counter. Every wake leads to another acquire load.

Linux uses a shared futex on the low 32 bits of the aligned counter. macOS uses a shared 64-bit address wait. The full 64-bit value decides readiness on both platforms. Linux can miss a change of exactly a multiple of 2³² in the comparison word. The bounded wait handles this case too.

## Publisher failure

- **Before publication**, a partial batch stays unreadable. If the target never arrives, the caller gets `TimeoutError` after the configured timeout (30 seconds by default).
- **After publication but before wake**, the reader can already see the complete batch. Each sleep lasts at most 100 ms before another check, even if the publisher dies. The test injects `SIGKILL` in this interval.
- **Before acknowledgement**, the producer cannot safely overwrite the batch. A timeout leaves ownership unchanged. The application decides how to restart the reader and whether processing the same batch twice is safe.
