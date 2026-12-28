import argparse
import csv
import random
import sys
from collections import Counter, defaultdict
from itertools import product
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from run import grid_cases, programs, representations, workloads


revision = "33a8f0ce24db5d3392735a7efebf1b938b3b4fec"
sizes = (32, 4096, 65536)
implementations = ("ETS", "SQLite", "Tarantool-hash", "Tarantool-tree", "variant", "libart", "libcuckoo")
trials = range(1, 18)
labels = {"gcd": "GCD", "fib": "Fibonacci", "iops": "Increment", "nqueens": "Queens"}


def read_traces(source):
    slots, visits = defaultdict(list), defaultdict(list)
    for row in csv.DictReader(source):
        program = row["program"]
        values = list(map(int, row["values"].split()))
        destination = slots[program] if row["event"] == "slot" else visits[program]
        if int(row["index"]) != len(destination):
            raise ValueError(row)
        if row["event"] == "slot" and len(values) == 3:
            destination.append(tuple(values))
        elif row["event"] == "read" and values:
            destination.extend(values)
        else:
            raise ValueError(row)
    if set(slots) != set(programs) or set(visits) != set(programs):
        raise ValueError("incomplete KVLang traces")
    for name, members in slots.items():
        if len(set(members)) != len(members) or set(visits[name]) != set(range(len(members))):
            raise ValueError(name)
        if {key[0] for key in members} != set(range(2 * len(programs[name][-1]))):
            raise ValueError(name)
        if any(row != 0 or column == 0 for parent, row, column in members if parent % 2):
            raise ValueError(name)
    return slots, visits


def matrix(slots, visits):
    for trial in trials:
        for suite in ("mixed", "grid", "kvlang"):
            for sample in programs if suite == "kvlang" else sizes:
                count = len(slots[sample]) if suite == "kvlang" else sample
                seed = 127533 + trial * 100000 + count
                generator = random.Random(seed)
                operations = 262144
                if suite == "kvlang":
                    length = len(visits[sample])
                    operations = (operations + length - 1) // length * length
                    cases = [("KVSpace", sample, key, "anchor", "lookup") for key in representations]
                    cases.append(("KVLang", sample, "array", "runtime", "call"))
                else:
                    permutation = list(range(count))
                    generator.shuffle(permutation)
                    cases = list((workloads if suite == "mixed" else grid_cases)(count, implementations))
                generator.shuffle(cases)
                for system, kind, form, origin, action in cases:
                    measurements = {action: operations}
                    if action == "directory":
                        batches = (operations // 8 + count - 1) // count
                        measurements.update(create=count * batches, free=count * batches, list=batches)
                        del measurements["directory"]
                        measurements.update(lookup=operations, growth=count)
                    elif action == "scan":
                        measurements = {"mutation50": 1, "mutation99": 1}
                    elif action == "discover":
                        measurements = {"enumerate": 2000, "first": 2000, "exchange": 2000}
                    elif action == "exchange":
                        measurements = {"exchange": 2000}
                    elif action == "call":
                        measurements = {"call": programs[sample][3]}
                    elif system == "KVSpace" and suite != "mixed":
                        measurements["growth"] = count
                    for operation, iterations in measurements.items():
                        yield (suite, system, kind, form, origin, operation, count, trial), (iterations, seed)


def read_results(source, slots, visits):
    expected = dict(matrix(slots, visits))
    groups = defaultdict(dict)
    order = defaultdict(list)
    for key in expected:
        if key[-3] in ("lookup", "call", "exchange", "mutation50"):
            order[key[0], key[-1], key[-2]].append(key)
    for row in csv.DictReader(source):
        key = tuple(row[k] for k in ("suite", "implementation", "kind", "format", "origin", "workload"))
        key += int(row["count"]), int(row["trial"])
        iterations, seed = expected.pop(key)
        operation = row["workload"]
        if operation in ("lookup", "call", "exchange", "mutation50"):
            if order[key[0], key[-1], key[-2]].pop(0) != key:
                raise ValueError(f"wrong schedule {key}")
        unit = {"growth": "bytes/member", "exchange": "ns/frame", "enumerate": "ns/frame",
                "first": "ns/frame", "list": "ns/list", "call": "ns/call"}.get(operation, "ns/op")
        if (row["version"], row["notes"], row["unit"]) != (revision, f"seed={seed}", unit):
            raise ValueError(row)
        percentile = operation[8:] if operation.startswith("mutation") else "-"
        metric = "p" + percentile if percentile != "-" else "growth" if operation == "growth" else "mean"
        if (row["metric"], row["percentile"]) != (metric, percentile):
            raise ValueError(row)
        value = int(row["raw_total"]) / iterations
        if int(row["iterations"]) != iterations or value <= 0 or value != float(row["value"]):
            raise ValueError(row)
        groups[key[:-1]][key[-1]] = value
    if expected or len(groups) != 478:
        raise ValueError(f"{len(expected)} missing results")
    for key, observations in groups.items():
        if key[-2] == "growth" and len(set(observations.values())) != 1:
            raise ValueError(f"non-deterministic key footprint {key}")
    return groups


def emit(name, rows, column=None):
    print(r"\newcommand{\%s}{" % name)
    for row in sorted(rows, key=lambda item: (item[column], item[0])) if column is not None else rows:
        print(" & ".join(f"{value:.1f}" if isinstance(value, float) else str(value) for value in row), r"\\")
    print("}")


def export_reuse(source):
    measurements = {}
    for parents, kind, first, second, third in csv.reader(source):
        key = int(parents), kind
        if key in measurements or int(first) <= 0 or int(second) < int(first) or second != third:
            raise ValueError(key)
        measurements[key] = int(first)
    if len(measurements) != 24:
        raise ValueError("expected twenty-four reuse cases")
    kinds = ("uint64", "shared", "unique", "array", "bracket", "distinct")
    emit("ReuseRows", [[f"{parents:,}", f"{65536 // parents:,}",
                        *(f"{measurements[parents, kind] / 65536:.2f}" for kind in kinds)]
                       for parents in (1, 16, 256, 4096)])


def quartiles(values, divisor=1):
    ordered = sorted(values)
    return [ordered[index] / divisor for index in (8, 4, 12)]


def member_rows(reader_four, reader_six):
    layouts = ("compact", "wide")
    kinds = ("array", "tuple", "packed")
    actions = ("reuse", "filter")
    time_fields = ("list_ns", "filter_ns", "lookup_ns", "total_ns")
    compact_bytes = {count: sum(32 * (1 + (index.bit_length() + 7) // 8) + 62
                                for index in range(1, count // 32 + 1)) for count in sizes}
    groups = defaultdict(list)
    for reader, source in ((4, reader_four), (6, reader_six)):
        expected = set(product(layouts, sizes, kinds, actions, trials))
        for row in csv.DictReader(source):
            layout, kind, action = row["layout"], row["representation"], row["action"]
            count, trial = int(row["bindings"]), int(row["trial"])
            expected.remove((layout, count, kind, action, trial))
            seed = 127533 + trial * 100000 + count
            identity = row["version"], row["writer"], int(row["reader"]), int(row["seed"])
            if identity != (revision[:7], "2", reader, seed):
                raise ValueError(row)
            length = count * 8
            if kind == "tuple":
                length = compact_bytes[count] if layout == "compact" else count * 10
            matches = count if action == "reuse" else count // 4
            input_count = count * int(row["passes"])
            if (input_count, int(row["matched_per_pass"]), int(row["bytes_per_list"])) != (262144, matches, length):
                raise ValueError(row)
            listing, filtering, lookup, total = (int(row[name]) for name in time_fields)
            if listing <= 0 or lookup <= 0 or filtering < 0 or (filtering > 0) != (action == "filter"):
                raise ValueError(row)
            if listing + filtering + lookup != total:
                raise ValueError(row)
            groups[reader, layout, count, kind, action].append(total / input_count)
        if expected:
            raise ValueError(f"{len(expected)} missing member results for reader {reader}")
    rows = []
    for layout, kind in product(layouts, kinds):
        reuse, filtered = [quartiles(groups[4, layout, 65536, kind, action]) for action in actions]
        replication = [quartiles(groups[6, layout, 65536, kind, action])[0] for action in actions]
        rows.append([layout.title(), kind.title(), *reuse, *filtered, *replication])
    return [[*row[:2], *(f"{value:.2f}" for value in row[2:])]
            for row in sorted(rows, key=lambda row: (row[0], row[2]))]


def export(groups, replication, slots, visits):
    def series(count, kind="mixed", form="segments", operation="lookup", origin="anchor", system="KVSpace",
               observations=groups):
        suite = "kvlang" if kind in programs else "grid" if kind == "grid" else "mixed"
        values = observations[suite, system, kind, form, origin, operation, count]
        return [values[trial] for trial in trials]

    def median(*args, **options):
        return sorted(series(*args, **options))[8]

    corpus, populations = [], []
    for name, members in slots.items():
        calls = series(len(members), name, "array", "call", "runtime", "KVLang")
        parameters = sum(members[index][0] % 2 for index in visits[name])
        corpus.append([labels[name], len(members), f"{len(visits[name]) - parameters:,}", f"{parameters:,}",
                       *quartiles(calls, 1000)])
        names = len({(row, column) for _, row, column in members})
        frequent = sum(count for _, count in Counter(visits[name]).most_common(5))
        populations.append([labels[name], len(members), names, 100 * frequent / len(visits[name]),
                            *(median(len(members), name, form, "growth") for form in ("packed", "array", "bracket"))])
    emit("CorpusRows", corpus, 4)
    emit("PopulationRows", populations, 5)
    methods = {"stack": "Array at call", "pack": "Pack at call", "decimal": "Decimal loop",
               "format": r"\texttt{snprintf}", "array": "Array, strided", "bracket": "Text, strided",
               "packed": "Packed, strided", "dense-array": "Array, dense", "dense-bracket": "Text, dense",
               "opaque": "Wrapped bytes", "split": "Two levels", "binary": "Binary path", "strict": "Strict text"}
    replay, grid = [], []
    for form, label in methods.items():
        replay.append([label, *(median(len(slots[name]), name, form) for name in labels)])
        grid.append([label, *(median(count, "grid", form) for count in sizes[:2]),
                     *quartiles(series(65536, "grid", form))])
    emit("ReplayRows", replay, 4)
    emit("GridRows", grid, 3)
    costs = []
    for kind, form, label in [("grid", "array", "Array"), ("grid", "packed", "Packed"),
                              ("grid", "bracket", "Bracket text"), ("grid", "opaque", "Wrapped bytes"),
                              ("uint64", "segments", "Integer"), ("string", "segments", "String"),
                              ("mixed", "segments", "Mixed"), ("tagged", "segments", "Tagged")]:
        costs.append([label, *(median(65536, kind, form, operation) for operation in ("growth", "create", "free")),
                      median(65536, kind, form, "list") / 1000])
    emit("CoordinateCosts", costs[:4], 1)
    emit("ScalarCosts", costs[4:], 1)
    systems = []
    for label, mixed, paired, form in [
        ("Erlang ETS", "ETS", "ETS", "native"), ("KVSpace", "KVSpace", "KVSpace", "segments"),
        ("SQLite", "SQLite", "SQLite", "native"), ("Tarantool hash", "Tarantool-hash", "Tarantool-hash", "native"),
        ("Tarantool tree", "Tarantool-tree", "Tarantool-tree", "native"),
        ("C++ hash map", "variant", "pair", "native"), ("libart", "libart", "libart", "binary"),
        ("libcuckoo", "libcuckoo", "libcuckoo", "binary"), ("KVSpace binary", "KVSpace", "KVSpace", "binary")
    ]:
        row = [label]
        for kind, system in (("mixed", mixed), ("grid", paired)):
            method = "dense-array" if kind == "grid" and form == "segments" else form
            row.extend(median(size, kind, method, system=system) for size in sizes[:2])
            row.extend(quartiles(series(65536, kind, method, system=system)))
        systems.append(row)
    emit("SystemRows", systems[:5], 8)
    emit("ControlRows", systems[5:], 8)
    paths = []
    for origin in ("root", "anchor"):
        for form in ("binary", "segments", "strict"):
            paths.append([f"{origin.title()}, {form}", *(median(count, form=form, origin=origin) for count in sizes)])
    emit("PathRows", paths, 3)
    exchanges = []
    for label, origin in [("Both from root", "root"), ("Reader anchor", "reader"),
                          ("Both anchored", "anchor"), ("Cache per frame", "cached")]:
        exchanges.append([label, *quartiles(series(32, origin=origin, operation="exchange"), 1000)])
    emit("ExchangeRows", exchanges, 1)
    discovery = []
    for kind, label in (("array", "Array"), ("packed", "Packed"), ("opaque", "Wrapped bytes")):
        values = [median(32, kind, origin="once", operation=step) / 1000 for step in ("enumerate", "first")]
        frames = [median(32, kind, origin=mode, operation="exchange") / 1000 for mode in ("once", "repeat", "cached")]
        discovery.append([label, *(f"{value:.2f}" for value in values), *frames])
    emit("DiscoveryRows", discovery, 4)
    contention = []
    for count in sizes:
        values = [median(count, origin=origin, operation=operation) / 1000
                  for origin in ("idle", "scanning") for operation in ("mutation50", "mutation99")]
        contention.append([f"{count:,}", *(f"{value:,.3f}" for value in values)])
    emit("ContentionRows", contention)
    for name, metric, rank in (("Growth", "growth", 8), ("Lookup", "lookup", 8),
                               ("Lower", "lookup", 4), ("Upper", "lookup", 12)):
        points = [sorted(series(4096, "grid", f"width{width}", metric))[rank] for width in range(1, 13)]
        print(r"\newcommand{\Width%s}{" % name,
              " ".join(f"({width},{value:.3f})" for width, value in enumerate(points, 1)), "}")
    for form, name in (("stack", "Array"), ("pack", "Pack"), ("decimal", "Decimal"), ("format", "Format")):
        values = [median(len(slots[key]), key, form) for key in labels]
        print(r"\newcommand{\%sRange}{%.1f--%.1f}" % (name, min(values), max(values)))
    for table, sample in (("PairedRows", groups), ("ReplicationRows", replication)):
        paired = []
        for name in labels:
            row = [labels[name]]
            denominator = series(len(slots[name]), name, "stack", observations=sample)
            for form in ("decimal", "format", "pack"):
                numerator = series(len(slots[name]), name, form, observations=sample)
                row.extend(quartiles([left / right for left, right in zip(numerator, denominator)]))
            paired.append(row)
        emit(table, [[row[0], *(f"{number:.3f}" for number in row[1:])]
                     for row in sorted(paired, key=lambda row: row[1], reverse=True)])
    sensitivity = []
    for label, options in [
        ("Array, strided", (65536, "grid", "array")),
        ("Text, strided", (65536, "grid", "bracket")),
        ("Array, dense", (65536, "grid", "dense-array")),
        ("Text, dense", (65536, "grid", "dense-bracket")),
        ("Array at call", (65536, "grid", "stack")),
        ("Decimal loop", (65536, "grid", "decimal")),
        ("Pack at call", (65536, "grid", "pack"))
    ]:
        sensitivity.append([label, *quartiles(series(*options)), *quartiles(series(*options, observations=replication))])
    emit("SensitivityRows", sensitivity, 1)
    print(r"\newcommand{\TotalVisits}{%s}" % f"{sum(map(len, visits.values())):,}")
    print(r"\newcommand{\TotalSlots}{%s}" % f"{sum(map(len, slots.values())):,}")
    print(r"\newcommand{\TotalRecords}{%s}" % f"{sum(map(len, groups.values())):,}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for argument in ("results", "reuse", "traces", "replication", "members_reader_four", "members_reader_six"):
        parser.add_argument(argument, type=argparse.FileType("r"))
    inputs = parser.parse_args()
    slots, visits = read_traces(inputs.traces)
    groups = read_results(inputs.results, slots, visits)
    replication = read_results(inputs.replication, slots, visits)
    for key in groups:
        if key[-2] == "growth" and groups[key] != replication[key]:
            raise ValueError(f"replication changed key footprint {key}")
    members = member_rows(inputs.members_reader_four, inputs.members_reader_six)
    export(groups, replication, slots, visits)
    export_reuse(inputs.reuse)
    emit("MemberRows", members)
