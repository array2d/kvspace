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

## Enumeration and field selection

Each `members-kvspace-33a8f0c-*.csv` file contains 612 rows from the separate reader experiment. The filename records the library revision and start time in UTC. The producer stays on processor 2. The first file uses reader 4 and the second uses reader 6.

Each row identifies the library, processors, one-based trial, seed, layout, number of bindings, representation and action. For binding count N in {32, 4096, 65536}, the producer inserts N/2 coordinate pairs in random order, each with a leaf and directory value. The seed is 127533 + 100000 × trial + N. The same generator shuffles the six representation and action combinations after shuffling the pairs. A new store and reader process serve each case. After the fork, the reader reopens the store at a different value base and waits for publication. The producer leaves the bindings stable until the reader exits.

For zero-based ordinal i, compact coordinates are r = 1 + floor(i/16) and c = (i mod 16) − 8. Wide coordinates are r + 2³⁰ and c × 2²⁸ + 2²⁵. Both fields fit signed 32-bit integers. A native pair stores the two integers in one typed array. A packed word uses the same eight bytes with the second field in the high half on this little-endian host. Tuple keys store FoundationDB integer encodings in an unsigned byte array of the actual encoded length. The driver checks each prepared tuple by unpacking it. Each reader knows the homogeneous layout of the directory.

The reuse action resolves every descriptor unchanged. The filter action selects columns below −4 for compact inputs or below −2³⁰ for wide inputs. It records matching member indices before resolving the original descriptors. Both predicates select exactly one quarter of the bindings. The tuple predicate skips the first integer using its type code and compares the ordered bytes of the second with an encoded bound. The producer and all encoding work are outside the timer.

After one warm pass, each trial lists 262144 bindings in total. The last seven fields give passes, matches per pass, payload bytes returned per list, and accumulated nanoseconds for listing, filtering, resolving and reading eight-byte identifiers, and their sum. Divide total, listing or filtering time by passes × bindings. Divide lookup time by passes × matches per pass. The byte count excludes descriptors and allocation overhead. After each pass, outside timing, the reader verifies uniqueness, membership, the binding kind and the original key bytes against the identifier. Report ordered samples 5, 9 and 13 of 17 trials independently for each reader.
