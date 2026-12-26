import argparse
import array
import csv
import datetime
import os
import random
import subprocess
import sys
import tempfile
from pathlib import Path


def workloads(count, comparisons):
    for kind in ("string", "uint64", "mixed"):
        formats = ["segments", "binary", "strict"]
        if kind == "string":
            formats.append("literal")
        for representation in formats:
            for origin in ("root", "anchor"):
                action = "directory" if representation == "segments" and origin == "anchor" else "lookup"
                yield "KVSpace", kind, representation, origin, action
    yield "KVSpace", "tagged", "segments", "anchor", "directory"
    for origin in ("idle", "scanning"):
        yield "KVSpace", "mixed", "segments", origin, "scan"
    if count == 32:
        for origin in ("root", "reader", "anchor", "cached"):
            yield "KVSpace", "mixed", "segments", origin, "exchange"
    for implementation in comparisons:
        representation = "binary" if implementation in ("libart", "libcuckoo") else "native"
        yield implementation, "mixed", representation, "anchor", "lookup"


def execute(options, directory, trace, count, case):
    implementation, kind, representation, origin, action = case
    operations = options.frames if action == "exchange" else options.operations
    tools = options.tools
    if implementation == "KVSpace":
        command = [tools / "measure", kind, representation, origin, count, operations, action, options.reader]
    elif implementation == "ETS":
        command = ["erl", "+S", "1:1", "-noshell", "-pa", tools, "-run", "typed_term_index", "main", count, trace]
    elif implementation.startswith("Tarantool"):
        command = ["tarantool", Path(__file__).resolve().with_name("typed_scalar_index.lua"),
                   count, trace, implementation.split("-")[1]]
    else:
        command = [tools / "compare", implementation, count, operations]
    with trace.open("rb") as source:
        result = subprocess.run(["taskset", "-c", str(options.writer), *map(str, command)],
                                cwd=directory, stdin=source, text=True, stdout=subprocess.PIPE,
                                check=True, timeout=120)
    expected = {"lookup", "growth", "create", "list", "free"} if action == "directory" else {action}
    if action == "scan":
        expected = {"mutation50", "mutation99"}
    for line in result.stdout.splitlines():
        operation, iterations, elapsed = line.split(",")
        expected.remove(operation)
        if operation in ("lookup", "exchange") and int(iterations) != operations:
            raise ValueError(line)
        if int(iterations) <= 0 or int(elapsed) <= 0:
            raise ValueError(line)
        yield operation, int(iterations), int(elapsed)
    if expected:
        raise ValueError(expected)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--writer", type=int, required=True)
    parser.add_argument("--reader", type=int, required=True)
    parser.add_argument("--repeat", type=int, default=9)
    parser.add_argument("--counts", nargs="+", type=int, default=[32, 4096, 65536])
    parser.add_argument("--operations", type=int, default=262144)
    parser.add_argument("--frames", type=int, default=2000)
    parser.add_argument("--comparisons", nargs="*", default=[],
                        choices=["ETS", "SQLite", "Tarantool-hash", "Tarantool-tree", "variant", "libart", "libcuckoo"])
    options = parser.parse_args()
    options.tools = options.tools.resolve()
    if sys.byteorder != "little" or array.array("I").itemsize != 4:
        parser.error("the trace requires little-endian 32-bit unsigned integers")
    if options.reader == options.writer or options.frames < 1 or options.repeat < 1:
        parser.error("choose distinct processors and positive trial counts")
    if any(count <= 0 or count % 2 or options.operations < count or options.operations % count
           for count in options.counts):
        parser.error("each even member count must divide the number of operations")
    if not set([options.writer, options.reader]) <= os.sched_getaffinity(0):
        parser.error("both processors must be available")
    output = csv.writer(sys.stdout, lineterminator="\n")
    output.writerow("suite implementation workload metric value unit version timestamp notes value_size key_depth threads percentile trial count kind format origin iterations raw_total".split())
    for trial in range(1, options.repeat + 1):
        for count in options.counts:
            seed = 127533 + trial * 100000 + count
            generator = random.Random(seed)
            order = list(range(count))
            generator.shuffle(order)
            cases = list(workloads(count, options.comparisons))
            generator.shuffle(cases)
            with tempfile.TemporaryDirectory(dir="/dev/shm") as temporary:
                trace = Path(temporary) / "order"
                with trace.open("wb") as destination:
                    (array.array("I", order) * (options.operations // count)).tofile(destination)
                for case in cases:
                    implementation, kind, representation, origin, action = case
                    with tempfile.TemporaryDirectory(dir=temporary) as directory:
                        for operation, iterations, elapsed in execute(options, directory, trace, count, case):
                            timestamp = datetime.datetime.now(datetime.timezone.utc).isoformat()
                            unit = {"list": "ns/list", "exchange": "ns/frame", "growth": "bytes/member"}.get(operation, "ns/op")
                            metric = {"mutation50": "p50", "mutation99": "p99", "growth": "growth"}.get(operation, "mean")
                            output.writerow(["kvspace", implementation, operation, metric, elapsed / iterations,
                                             unit, options.version, timestamp, f"seed={seed}", 8,
                                             2 if action == "scan" else 5 if origin == "root" or action == "exchange" else 1,
                                             2 if action in ("exchange", "scan") else 1, metric[1:] if metric.startswith("p") else "-", trial, count, kind,
                                             representation, origin, iterations, elapsed])
                        sys.stdout.flush()


if __name__ == "__main__":
    main()
