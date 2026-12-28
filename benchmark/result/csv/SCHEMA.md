# Typed key measurements

The two `results-kvspace-33a8f0c-*.csv` files use the same comma-separated header. Each records one complete run on a single writer core. The filename identifies its start time in Coordinated Universal Time. The mapping to processors and all commands are in [the reproduction guide](../README.md). Data files are direct output. Concatenation drops only duplicate headers.

| Field, ascending by name | Meaning |
|---|---|
| count | Number of members. For a runtime case this counts all observed layout slots, for a handoff it counts bindings. |
| format | Input representation. External indexes use native terms or the canonical binary path. |
| implementation | Executable adapter or library tested, including KVLang for whole calls. |
| iterations | Denominator. Counts lookups, members, directory lists, interpreter calls or frames. A selected order statistic uses one. |
| key_depth | Input components. Hand-offs report the full depth, scans the writer path, whole calls use a dash. |
| kind | Synthetic population or KVLang program. A scan describes the directory the reader visits. |
| metric | Batch mean, growth per member, or a nearest-rank percentile of 512 mutation pairs. |
| notes | Seed used for the permutation and configuration order. A recorded program keeps its visit order. |
| origin | Starting point, peer protocol or interpreter. For discovery, once, repeat and cached refer to the reader strategy. |
| percentile | 50 or 99 for mutation pairs, otherwise a dash. |
| raw_total | Integer nanoseconds or bytes before division. For mutation pairs it holds one selected duration. |
| suite | mixed, grid or kvlang. |
| threads | Number of participating application execution streams. A handoff or a scan uses two processes. Internal engine workers are excluded. |
| timestamp | Time when the coordinator emitted a result, in Coordinated Universal Time. |
| trial | One-based repetition within this run. Compare representations at equal suite, population and trial. |
| unit | Bytes per member, or nanoseconds per operation, whole list, frame or call. |
| value | raw_total divided by iterations, with no overhead subtraction. |
| value_size | Eight-byte logical identifier, with engine-specific physical representation. Whole calls use a dash. |
| version | Full revision of the KVSpace library under test, including for a comparison row. |
| workload | lookup, growth, create, free, list, exchange, enumerate, first, mutation50, mutation99 or call. |

## Ordered traces

`kvlang-traces-86002b4b.csv` has the header `program,event,index,values`. Each program has its own zero-based slot and visit indexes. A slot stores three space-separated signed decimal integers giving directory number, row and column. In the function order in `benchmark/run.py`, function number i uses directory 2i for instructions and 2i+1 for parameters. A read record starts at visit index `index` and contains up to 128 ordered slot numbers. Concatenating all read records in file order reconstructs one complete observed call. The instrumented trace is never timed.

## Reuse records

`name-reuse-33a8f0c.csv` has no header. Its columns are parent count, naming rule, then three cumulative key-region high-water increments in bytes, each relative to the same pre-populated parents. Each cycle inserts and removes 65,536 children. The first increment divided by 65,536 is the plotted cost. The last two must agree. Arrays and bracket strings reuse the same coordinates in each parent. Distinct arrays use disjoint coordinates. Decimal names either repeat across parents or are unique. Integer and decimal populations shift by 65,536 each cycle. Historical allocator experiments use a separate schema.
