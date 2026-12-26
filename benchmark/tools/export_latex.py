import argparse
import csv
import statistics
from collections import defaultdict


def read_results(source):
    groups = defaultdict(dict)
    versions = set()
    for record in csv.DictReader(source):
        versions.add(record["version"])
        key = tuple(record[column] for column in ("implementation", "kind", "format", "origin", "workload", "count"))
        trial = int(record["trial"])
        value = float(record["value"])
        if trial in groups[key] or value <= 0 or value != int(record["raw_total"]) / int(record["iterations"]):
            raise ValueError(record)
        groups[key][trial] = value
    if len(versions) != 1 or len(groups) != 148:
        raise ValueError("expected a single version and the complete 148-case paper matrix")
    for key, trials in groups.items():
        if set(trials) != set(range(1, 10)):
            raise ValueError(f"incomplete nine-trial block {key}")
    return groups


def emit(name, rows, column):
    print(r"\newcommand{\%s}{" % name)
    for label, *values in sorted(rows, key=lambda row: row[column]):
        print(label, "&", " & ".join(f"{value:.1f}" for value in values), r"\\")
    print("}")


def export(groups):
    def series(count, system="KVSpace", kind="mixed", representation="segments", origin="anchor", operation="lookup"):
        return list(groups[system, kind, representation, origin, operation, str(count)].values())

    def median(*arguments, **keywords):
        return statistics.median(series(*arguments, **keywords))

    counts = [32, 4096, 65536]
    systems = []
    for label, system, representation in [
        ("Erlang ETS", "ETS", "native"), ("KVSpace", "KVSpace", "segments"),
        ("SQLite", "SQLite", "native"), ("Tarantool hash", "Tarantool-hash", "native"),
        ("Tarantool tree", "Tarantool-tree", "native")
    ]:
        values = [median(count, system, representation=representation) for count in counts]
        lower, _, upper = statistics.quantiles(series(65536, system, representation=representation), method="inclusive")
        systems.append([label, *values, lower, upper])
    emit("SystemRows", systems, 3)
    controls = []
    for label, system, representation in [
        ("C++ variant", "variant", "native"), ("libart", "libart", "binary"),
        ("libcuckoo", "libcuckoo", "binary"), ("KVSpace binary", "KVSpace", "binary")
    ]:
        controls.append([label, *[median(count, system, representation=representation) for count in counts]])
    emit("ControlRows", controls, 3)
    paths = []
    for origin in ["root", "anchor"]:
        for representation in ["binary", "segments", "strict"]:
            paths.append([f"{origin.title()}, {representation}",
                          *[median(count, representation=representation, origin=origin) for count in counts]])
    emit("PathRows", paths, 3)
    sizes = []
    for kind in ["mixed", "tagged", "string", "uint64"]:
        sizes.append([kind, *[median(65536, kind=kind, operation=operation)
                              for operation in ("growth", "lookup", "create", "free")],
                      median(65536, kind=kind, operation="list") / 1000])
    emit("StorageRows", sizes, 1)
    exchanges = []
    for label, origin in [("Both from root", "root"), ("Reader anchor", "reader"),
                          ("Both anchored", "anchor"), ("Cache within frame", "cached")]:
        values = [value / 1000 for value in series(32, origin=origin, operation="exchange")]
        lower, middle, upper = statistics.quantiles(values, method="inclusive")
        exchanges.append([label, middle, lower, upper])
    emit("ExchangeRows", exchanges, 1)
    contention = []
    for count in counts:
        contention.append([f"{count:,}", *[median(count, origin=origin, operation=operation) / 1000
                            for origin in ("idle", "scanning") for operation in ("mutation50", "mutation99")]])
    print(r"\newcommand{\ContentionRows}{")
    for count, *values in contention:
        print(count, "&", " & ".join(f"{value:.3f}" for value in values), r"\\")
    print("}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("results", type=argparse.FileType("r"))
    export(read_results(parser.parse_args().results))
