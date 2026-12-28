import argparse
import array
import csv
import datetime
import os
import random
import struct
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
        for kind in ("array", "packed", "opaque"):
            for mode in ("once", "repeat", "cached"):
                yield "KVSpace", kind, "segments", mode, "discover"
    for implementation in comparisons:
        representation = "binary" if implementation in ("libart", "libcuckoo") else "native"
        yield implementation, "mixed", representation, "anchor", "lookup"


representations = ("array", "bracket", "packed", "dense-array", "dense-bracket", "stack", "pack",
                   "decimal", "format", "opaque", "split", "binary", "strict")
single_level = ("array", "bracket", "packed", "opaque")


def grid_cases(count, comparisons):
    for name in representations:
        action = "directory" if name in single_level else "lookup"
        yield "KVSpace", "grid", name, "anchor", action
    if count == 4096:
        for width in range(1, 13):
            yield "KVSpace", "grid", f"width{width}", "anchor", "directory"
    for implementation in comparisons:
        name = "pair" if implementation == "variant" else implementation
        representation = "binary" if name in ("libart", "libcuckoo") else "native"
        yield name, "grid", representation, "anchor", "lookup"


def execute(options, temporary, trace, count, case, operations, parents, interpreter):
    implementation, kind, representation, origin, action = case
    tools = options.tools
    source = trace
    expected = {action}
    if action == "directory":
        expected = {"lookup", "growth", "create", "list", "free"}
    if action == "discover":
        expected = {"exchange", "enumerate", "first"}
    if action == "scan":
        expected = {"mutation50", "mutation99"}
    if action == "call":
        command = interpreter
    elif implementation == "KVSpace":
        if options.suite == "mixed":
            command = [tools / "measure", kind, representation, origin, count, operations, action, options.reader]
        else:
            source = temporary / "coordinates"
            command = [tools / "measure", representation, "coordinates", origin, count, operations, action, parents]
            expected.add("growth")
    elif implementation == "ETS":
        command = ["erl", "+S", "1:1", "-noshell", "-pa", tools, "-run", "typed_term_index", "main",
                   count, trace, kind]
    elif implementation.startswith("Tarantool"):
        command = ["tarantool", Path(__file__).resolve().with_name("typed_scalar_index.lua"),
                   count, trace, implementation.split("-")[1], kind]
    else:
        command = [tools / "compare", implementation, count, operations, kind]
    with tempfile.TemporaryDirectory(dir=temporary) as directory, source.open("rb") as stream:
        result = subprocess.run(["taskset", "-c", str(options.writer), *map(str, command)],
                                cwd=directory, stdin=stream, text=True, stdout=subprocess.PIPE,
                                check=True, timeout=120)
    for line in result.stdout.splitlines():
        operation, iterations, elapsed = line.split(",")
        expected.remove(operation)
        if operation in ("lookup", "exchange", "enumerate", "first", "call") and int(iterations) != operations:
            raise ValueError(line)
        if int(iterations) <= 0 or int(elapsed) <= 0:
            raise ValueError(line)
        yield operation, int(iterations), int(elapsed)
    if expected:
        raise ValueError(expected)


def measure(options, output, temporary, trial, count, order, cases, generator, seed,
            coordinates=(), interpreter=None):
    trace = temporary / "order"
    with trace.open("wb") as destination:
        order.tofile(destination)
    parents = 0
    if coordinates:
        parents = len({key[0] for key in coordinates})
        if len(set(coordinates)) != count or set(order) != set(range(count)):
            raise ValueError("trace did not cover the coordinate set")
        with (temporary / "coordinates").open("wb") as destination:
            for key in coordinates:
                destination.write(struct.pack("<Iii", *key))
            order.tofile(destination)
    generator.shuffle(cases)
    for case in cases:
        implementation, kind, representation, origin, action = case
        operations = len(order)
        if action in ("exchange", "discover"):
            operations = options.frames
        if action == "call":
            operations = interpreter[4]
        records = execute(options, temporary, trace, count, case, operations, parents, interpreter)
        for operation, iterations, elapsed in records:
            timestamp = datetime.datetime.now(datetime.timezone.utc).isoformat()
            unit = {"list": "ns/list", "exchange": "ns/frame", "enumerate": "ns/frame",
                    "first": "ns/frame", "growth": "bytes/member",
                    "call": "ns/call"}.get(operation, "ns/op")
            metric = {"mutation50": "p50", "mutation99": "p99", "growth": "growth"}.get(operation, "mean")
            depth = 2 if action == "scan" or representation == "split" else 1
            if origin == "root" or action in ("exchange", "discover"):
                depth = 5
            output.writerow([options.suite, implementation, operation, metric, elapsed / iterations,
                             unit, options.version, timestamp, f"seed={seed}", "-" if action == "call" else 8,
                             "-" if action == "call" else depth, 2 if action in ("exchange", "discover", "scan") else 1,
                             metric[1:] if metric.startswith("p") else "-", trial, count, kind,
                             representation, origin, iterations, elapsed])
        sys.stdout.flush()


programs = {
    "gcd": (0, [48, 18], 6, 2048, ["gcd"]),
    "fib": (10, [10], 55, 32, ["fib", "fibonacci_arguments"]),
    "nqueens": (6, [0, 0, 0, 63], 4, 16, ["nq", "finish_placement"]),
    "iops": (500, [500], 500, 16, ["iops", "increment_counters"]),
}


def capture(options, program, prepared, directory):
    scale, inputs, expected, calls, functions = programs[program]
    root = options.kvlang
    layout = root / "bin/kvlanglayout"
    kernels = sorted(path.relative_to(root) for path in (root / "rwkernel").rglob("_*.c"))
    address = "shm://" + str(directory / "store")
    source = prepared / "cases" / program / (program + ".kv") if scale else root / "tutorial/runtimec/06-algo/gcd.kv"
    subprocess.run([layout, "rwkernel", address, "clang", *kernels], check=True,
                   stdout=subprocess.DEVNULL, cwd=root)
    subprocess.run([layout, "/dev/stdin", address], input=source.read_text().replace("__SCALE__", str(scale)),
                   check=True, text=True, stdout=subprocess.DEVNULL, cwd=root)
    arguments = [address, functions[0], expected, 1, len(inputs), *inputs, *functions]
    raw = subprocess.check_output([options.tools / "observe", *map(str, arguments)], text=True)
    coordinates, reads = [], array.array("I")
    for row in csv.reader(raw.splitlines()):
        if row[0] == "slot":
            coordinates.append(tuple(map(int, row[1:])))
        elif row[0] == "read":
            reads.append(int(row[1]))
        else:
            raise ValueError(row)
    if {key[0] for key in coordinates} != set(range(2 * len(functions))):
        raise ValueError(program)
    arguments[3] = calls
    return coordinates, reads, [options.tools / "interpret", *arguments]


def run_language(options, output, traces, prepared):
    subprocess.run([sys.executable, "-B", options.kvlang / "benchmark/run.py", "--prepare", prepared], check=True)
    traces.writerow(["program", "event", "index", "values"])
    for name in programs:
        with tempfile.TemporaryDirectory(dir="/dev/shm") as temporary:
            directory = Path(temporary)
            slots, reads, interpreter = capture(options, name, prepared, directory)
            with tempfile.TemporaryDirectory(dir=directory) as repeat:
                if capture(options, name, prepared, Path(repeat))[:2] != (slots, reads):
                    raise ValueError(f"two executions disagreed for {name}")
            for index, slot in enumerate(slots):
                traces.writerow([name, "slot", index, " ".join(map(str, slot))])
            for start in range(0, len(reads), 128):
                traces.writerow([name, "read", start, " ".join(map(str, reads[start:start + 128]))])
            repetitions = (options.operations + len(reads) - 1) // len(reads)
            for trial in range(1, options.repeat + 1):
                seed = 127533 + trial * 100000 + len(slots)
                cases = [("KVSpace", name, key, "anchor", "lookup") for key in representations]
                cases.append(("KVLang", name, "array", "runtime", "call"))
                measure(options, output, directory, trial, len(slots), reads * repetitions, cases,
                        random.Random(seed), seed, slots, interpreter)


def inspect_members(options):
    import fdb.tuple

    output = csv.writer(sys.stdout, lineterminator="\n")
    output.writerow("version writer reader trial seed layout bindings representation action passes matched_per_pass bytes_per_list list_ns filter_ns lookup_ns total_ns".split())
    for count in options.counts:
        assert count % 32 == 0
        for layout in ("compact", "wide"):
            wide = layout == "wide"
            boundary = -(1 << 30) if wide else -4
            header = struct.pack("<i5s", boundary, fdb.tuple.pack((boundary,)))
            records = []
            for ordinal in range(count // 2):
                row, column = ordinal // 16 + 1, ordinal % 16 - 8
                if wide:
                    row += 1 << 30
                    column = (column << 28) + (1 << 25)
                encoded = fdb.tuple.pack((row, column))
                assert 2 <= len(encoded) <= 10 and fdb.tuple.unpack(encoded) == (row, column)
                assert (column < boundary) == (ordinal % 16 < 4)
                records.append(struct.pack("<IiiB10s", ordinal, row, column, len(encoded), encoded))
            for trial in range(1, options.repeat + 1):
                seed = 127533 + trial * 100000 + count
                generator = random.Random(seed)
                permutation = list(records)
                generator.shuffle(permutation)
                payload = header + b"".join(permutation)
                cases = [(kind, action) for kind in ("array", "tuple", "packed") for action in ("reuse", "filter")]
                generator.shuffle(cases)
                for kind, action in cases:
                    with tempfile.TemporaryDirectory(dir="/dev/shm") as temporary:
                        command = ["taskset", "-c", str(options.writer), str(options.tools / "measure"),
                                   kind, "segments", action, str(count), str(options.operations), "members", str(options.reader)]
                        result = subprocess.check_output(command, input=payload, cwd=temporary)
                    matched, size, listing, filtering, lookup = map(int, result.split(b","))
                    assert matched == (count if action == "reuse" else count // 4)
                    assert listing > 0 and lookup > 0 and (filtering > 0) == (action == "filter")
                    output.writerow([options.version, options.writer, options.reader, trial, seed, layout, count, kind,
                                     action, options.operations // count, matched, size, listing, filtering, lookup,
                                     listing + filtering + lookup])
                    sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--writer", type=int, required=True)
    parser.add_argument("--reader", type=int, required=True)
    parser.add_argument("--repeat", type=int, default=17)
    parser.add_argument("--counts", nargs="+", type=int, default=[32, 4096, 65536])
    parser.add_argument("--operations", type=int, default=262144)
    parser.add_argument("--frames", type=int, default=2000)
    parser.add_argument("--comparisons", nargs="*", default=[],
                        choices=["ETS", "SQLite", "Tarantool-hash", "Tarantool-tree", "variant", "libart", "libcuckoo"])
    parser.add_argument("--suite", choices=["mixed", "grid", "kvlang", "members"], default="mixed")
    parser.add_argument("--kvlang", type=Path)
    parser.add_argument("--trace-output", type=Path)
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
    if options.suite == "members":
        inspect_members(options)
        return
    output = csv.writer(sys.stdout, lineterminator="\n")
    output.writerow("suite implementation workload metric value unit version timestamp notes value_size key_depth threads percentile trial count kind format origin iterations raw_total".split())
    if options.suite == "kvlang":
        if not options.kvlang or not options.trace_output:
            parser.error("supply --kvlang and --trace-output")
        options.kvlang = options.kvlang.resolve()
        with tempfile.TemporaryDirectory() as prepared, options.trace_output.open("w") as stream:
            run_language(options, output, csv.writer(stream, lineterminator="\n"), Path(prepared))
        return
    for trial in range(1, options.repeat + 1):
        for count in options.counts:
            seed = 127533 + trial * 100000 + count
            generator = random.Random(seed)
            permutation = list(range(count))
            generator.shuffle(permutation)
            order = array.array("I", permutation) * (options.operations // count)
            coordinates = []
            cases = workloads
            if options.suite == "grid":
                cases = grid_cases
                columns = (0, -1, -2, 1)
                coordinates = [(0, index // 4 + 1, columns[index % 4]) for index in range(count)]
            with tempfile.TemporaryDirectory(dir="/dev/shm") as temporary:
                measure(options, output, Path(temporary), trial, count, order,
                        list(cases(count, options.comparisons)), generator, seed, coordinates)


if __name__ == "__main__":
    main()
