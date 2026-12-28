# Typed coordinates in KVSpace v0.3.46

This directory contains two single-host runs of the original suite and two follow-up runs of the member experiment. The library comes from [33a8f0c](https://github.com/array2d/kvspace/tree/33a8f0ce24db5d3392735a7efebf1b938b3b4fec). The drivers in this checkout use that library without changing it. [KVLang 86002b4b](https://github.com/array2d/kvlang/tree/86002b4bb0c9240dc2f0468f97890238766db479) supplies the layout tool, interpreter and workloads. Its source is read from an independent archive. Nothing in this procedure needs a sibling checkout.

## Verify the published data

Run all blocks from the repository root using Bash. Python 3.10 suffices to regenerate the results. The expected SHA-256 digest of the generated TeX is `908c0c369915fd2dd97119d4f89731175ec5ab69a43ea3d6a512066226536820`. No database, compiler, KVLang installation or network is needed for this check.

```bash
set -eo pipefail
python3 -B benchmark/tools/export_latex.py \
  benchmark/result/csv/results-kvspace-33a8f0c-20261227T145010Z.csv \
  benchmark/result/csv/name-reuse-33a8f0c.csv \
  benchmark/result/csv/kvlang-traces-86002b4b.csv \
  benchmark/result/csv/results-kvspace-33a8f0c-20261227T145432Z.csv \
  benchmark/result/csv/members-kvspace-33a8f0c-20261228T043620Z.csv \
  benchmark/result/csv/members-kvspace-33a8f0c-20261228T043643Z.csv \
  | sha256sum
```

The [schema](csv/SCHEMA.md) describes the six files. Each original timing file has 8,126 observations, 478 measurements for each of 17 trials. The generator rebuilds the expected schedule, checks all trial and operation counts, version, seed, units and raw divisions, and rejects missing or repeated observations. The two independent captures of each program and both runs' complete trace files matched exactly. The reuse files also matched. The paper reports each run separately. The median and lower and upper quartiles are sorted ranks 9, 5 and 13. A paired ratio divides times inside a trial before taking ranks.

## Additional reader runs

The producer stays on processor 2 and the reader uses processor 4 or 6. Each file covers 17 trials of 36 configurations, or 612 rows. The earlier memory readback failure recurred before these runs. A 4 GiB probe observed four mismatches at byte 1888 within one page, with bit 60 set unexpectedly. A temporary process reproduced this pattern on cores 2, 4 and 6 and held its affected 4 KiB page during the experiment. Checks before, between and after these runs each covered 4 GiB with eight patterns and reported zero mismatches. Independent builds of the driver and library matched byte for byte. These checks do not establish hardware integrity.

## Host and build

Host 117 was an Intel Core i9-9900KF with 8 physical cores, 16 hardware threads, 16 MiB last-level cache and 64 GiB of memory, running Ubuntu 22.04.5, Linux 6.8.0-163-generic, GNU C and C++ 11.4.0, Python 3.10, Rust 1.89.0, Erlang 24.2.1, SQLite 3.37.2 and Tarantool 2.6.0. Use a little-endian 64-bit Linux system with shared memory mounted at `/dev/shm` and three distinct physical cores. The primary driver used logical processor 2, the repetition used 6, and the communicating peer used 4 in both. Their hardware siblings are 10, 14 and 12. The governor was powersave. There was no frequency lock or exclusive host reservation.

**Host integrity caveat.** During development a C++ comparison, a KVSpace string lookup assertion, the compiler and Erlang failed in separate invocations. No partial batch contributed to the published results. An independent private-memory readback probe repeatedly observed a one-bit difference at the same word within one page across three cores. The direct cause of each earlier failure is unknown. A separate process held that 4 KiB page using `mlock` for both complete runs. Three bounded 4 GiB checks using eight pattern writes and two reads per pattern, before, between and after the runs, found no mismatches. The rebuilt release library and the two builds of the measurement tools passed byte comparisons. The checks do not establish machine-wide integrity. Replication on a different physical machine remains necessary.

For new runs use a clean checkout of the artifact, the SQLite development package, Tarantool and Erlang on the executable search path, a C++17 compiler, Python 3.10, CMake 3.20 or later, Cargo and Git. `ci/deps.sh` obtains the header-only blockmalloc and nestedslotboxmalloc dependencies at v0.2.1. Disable the KVSpace test hooks for measurement.

```bash
revision=33a8f0ce24db5d3392735a7efebf1b938b3b4fec
git diff --exit-code "$revision" -- include src CMakeLists.txt ci/deps.sh
./ci/deps.sh
cmake -S . -B release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DCARGO_EXECUTABLE=OFF
cmake --build release --target kvspace -j4
mkdir -p build/tools
git clone https://github.com/armon/libart build/libart
git -C build/libart checkout --detach 301046804af165269e37da6725f5a4aec9ecc881
git clone https://github.com/efficient/libcuckoo build/libcuckoo
git -C build/libcuckoo checkout --detach e355176afb3124cced9ca57b2468c2d5a184227f
gcc -O3 -Ibuild/libart/src -c build/libart/src/art.c -o build/tools/art.o
for program in kvspace_bench typed_name_reuse; do
  output=measure
  if test "$program" = typed_name_reuse; then output=reuse; fi
  gcc -std=gnu11 -O3 -Wall -Wextra -Werror -Iinclude -Isrc -isystem build/dependencies/include \
    "benchmark/$program.c" -Lrelease -Wl,-rpath,"$PWD/release" -lkvspace -o "build/tools/$output"
done
g++ -std=c++17 -O3 -Wall -Wextra -Werror -DBYTE_INDEXES -Iinclude \
  -isystem build/libart/src -isystem build/libcuckoo benchmark/typed_index_comparison.cpp \
  build/tools/art.o -Lrelease -Wl,-rpath,"$PWD/release" -lkvspace -lsqlite3 -pthread -o build/tools/compare
erl +S 1:1 -noshell -eval '{ok,typed_term_index}=compile:file("benchmark/typed_term_index.erl", [{outdir,"build/tools"},report]),halt().'
```

## Stock runtime and observer

Build only the runtime library. The temporary CMake input retains the library definition and excludes dependency checks and targets specific to the unused interactive executable. The source, headers and kernel implementations come directly from the pinned archive. The layout binary uses the Cargo lockfile and the same release library. The two C executables use the existing `kvspace_bench.c`. Only `observe` interposes on the public resolve function. Timing runs in `interpret` without this observer.

```bash
git clone --no-checkout https://github.com/array2d/kvlang.git build/language-source
language="$PWD/build/language"
mkdir -p "$language"
git -C build/language-source archive 86002b4bb0c9240dc2f0468f97890238766db479 | tar -xf - -C "$language"
mkdir -p "$language/lib" "$language/bin" "$language/library"
export LD_LIBRARY_PATH="$PWD/release:$language/lib"
export RUSTFLAGS="-Lnative=$PWD/release -C link-arg=-Wl,-rpath,$PWD/release"
cmake -S "$language/kvlangxvalue" -B "$language/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
  -DKVLANG_KVSPACE_INCLUDE_DIRECTORY="$PWD/include" -DKVLANG_KVSPACE_LIB_DIRECTORY="$PWD/release"
cmake --build "$language/build" --target kvlang_xvalue -j4
cp "$language/build/libkvlang_xvalue.so" "$language/lib/"
ln -s "$PWD/release/libkvspace.so" "$language/lib/libkvspace.so"
(cd "$language/layout" && cargo build --release --locked --bin kvlanglayout)
ln -s "$language/layout/target/release/kvlanglayout" "$language/bin/kvlanglayout"
ln -s ../runtimec3/src "$language/library/src"
ln -s ../runtimec3/include "$language/library/include"
sed -e '/^find_package(PkgConfig/,/^find_library(READLINE_LIBRARY/d' -e '/^add_executable(kvlangrun/,$d' \
  "$language/runtimec3/CMakeLists.txt" > "$language/library/CMakeLists.txt"
cmake -S "$language/library" -B "$language/library-build" -DCMAKE_BUILD_TYPE=Release \
  -DKVSPACE_INCLUDE_DIRECTORY="$PWD/include"
cmake --build "$language/library-build" --target runtimec3 -j4
cp "$language/library-build/libruntimec3.so" "$language/lib/"
for program in observe interpret; do
  option=
  if test "$program" = observe; then option=-DKVLANG_RECORD; fi
  gcc -std=gnu11 -O3 -Wall -Wextra -Werror -Iinclude -Isrc -isystem build/dependencies/include \
    -DKVLANG_RUNTIME $option -I"$language/runtimec3/include" benchmark/kvspace_bench.c \
    -Lrelease -L"$language/lib" -Wl,-rpath,"$PWD/release:$language/lib" \
    -lruntimec3 -lkvspace -ldl -o "build/tools/$program"
done
```

## Run both schedules

Create fresh result directories outside the tracked data. The recorded durations on 117 were 239 seconds each for the two runs, excluding setup and memory diagnostics. An incomplete run is an error. Never append recovered rows to a failed schedule.

```bash
for writer in 2 6; do
  directory="$PWD/build/results-$writer"
  mkdir "$directory"
  for suite in mixed grid; do
    python3 -B benchmark/run.py --tools build/tools --version "$revision" --writer "$writer" --reader 4 \
      --comparisons ETS SQLite Tarantool-hash Tarantool-tree variant libart libcuckoo \
      --repeat 17 --suite "$suite" > "$directory/$suite.csv"
  done
  python3 -B benchmark/run.py --tools build/tools --version "$revision" --writer "$writer" --reader 4 \
    --repeat 17 --suite kvlang --kvlang "$language" --trace-output "$directory/traces.csv" > "$directory/kvlang.csv"
  for parents in 1 16 256 4096; do
    for kind in uint64 shared unique array distinct bracket; do
      store=$(mktemp -d /dev/shm/kvspace-names.XXXXXXXX)
      taskset -c "$writer" build/tools/reuse "shm://$store/store" "$parents" "$kind"
      rm -- "$store/store" "$store/store.values.head" "$store/store.values.body"
      rmdir "$store"
    done
  done > "$directory/reuse.csv"
  { cat "$directory/mixed.csv"; tail -n +2 "$directory/grid.csv"; tail -n +2 "$directory/kvlang.csv"; } \
    > "$directory/results.csv"
done
cmp build/results-{2,6}/traces.csv
cmp build/results-{2,6}/reuse.csv
```

## Reproduce the two reader runs and export the tables

Run this from the repository root after building the release library and measure executable. The reader suite needs no language runtime or database server. We use the [FoundationDB 8.0.1 Python tuple layer](https://pypi.org/project/foundationdb/8.0.1/) for input preparation and round-trip checks outside the timer. The last command combines both reader runs with the original suite.

```bash
set -eo pipefail
mkdir -p build/tuple
curl -fsSL https://files.pythonhosted.org/packages/59/1f/5fc6c0564b6dcf188aa517a6b4771c1bcc6f4fc2d888a3dcb2ca2ca820a3/foundationdb-8.0.1.tar.gz -o build/tuple/source.tar.gz
echo '594514e1e4d0291886f6776da8d7b567f20030305821e75c036fb0649945f998  build/tuple/source.tar.gz' | sha256sum -c -
tar -xzf build/tuple/source.tar.gz -C build/tuple --strip-components=1 foundationdb-8.0.1/fdb
for reader in 4 6; do
  PYTHONPATH="$PWD/build/tuple" python3 -B benchmark/run.py --suite members --tools build/tools \
    --writer 2 --reader "$reader" --version 33a8f0c --operations 262144 --repeat 17 > "build/members-$reader.csv"
done
python3 -B benchmark/tools/export_latex.py build/results-2/{results,reuse,traces}.csv \
  build/results-6/results.csv build/members-{4,6}.csv > build/results.tex
```

## Workloads and interpretation

- `mixed` alternates the decimal spelling of 1,000,000,000 + floor(i/2) with its unsigned 64-bit integer. Body identifiers are checked during warm-up. The tagged control stores an explicit string prefix on every integer. The unrelated writer creates and frees `/other/@uint64:3` once per sample while a peer spins or lists the mixed set. A known-name exchange uses 32 bindings per frame and 256 checks. Discovery generates 16 new coordinate names per frame after the fork and creates both a leaf and a directory for each name. The consumer obtains the names from one list call. The 32-bit coverage mask and value checks are independent of listing order.
- `grid` cycles columns 0, −1, −2 and 1, with rows starting at 1 and advancing after four columns. A pair is two signed 32-bit integers. The packed word stores exactly those bytes. The wrapped control stores the 11 bytes of an encoded pair as an 11-element unsigned byte array. Its outer segment carries the binding kind. It still uses the array name pool. Splitting the pair across two directory levels changes the list interface. The width sweep uses 4,096 distinct arrays of consecutive integers starting at member ordinal i for every width.
- `array`, `bracket` and `packed` prepare segment descriptors with payloads at a 64-byte stride. The two `dense-` forms pack payloads consecutively. `strict` and `binary` take prepared paths. `stack` and `pack` construct a local pair and descriptor at lookup time. `decimal` writes signed digits backwards into a stack buffer. `format` uses `snprintf`. Both yield strings such as `[1,-2]`. In all cases the timer includes selection, resolution and an offset check. Allocation, warm-up and trace collection are separate.
- `kvlang` uses the pinned tutorial for the greatest common divisor and the pinned benchmark preparation step for Fibonacci, counter increments and queens. It runs the actual interpreter and checks its return value on each call. The observer records only relative one-component array lookups on the enumerated instruction and parameter directories. Replays use new stores, synthetic directory numbers, the exact observed coordinate sequence and eight-byte ordinal values. They never execute alternative encodings inside the interpreter. The interpreter measures only the native array representation. To measure name sharing, count distinct (row, column) pairs without the directory number within each program. The hot fraction divides the visit count of the five most frequently read directory-specific slots by all observed visits. The reported key bytes come from the reconstructed layouts, with parents excluded.
- The seed is 127,533 + 100,000 times the one-based trial + member count. For synthetic cases, Python shuffles all ordinals once, repeats that permutation to 262,144 reads and then shuffles configurations. The runtime replays repeat whole calls to reach or exceed that count. Each application trace keeps its original access order. A new process and working directory are used for each timed configuration.
- The external controls use pre-built keys, a full verification pass and the same ordinal trace. Erlang ETS uses a public set with a single scheduler. Tarantool uses temporary in-memory hash or tree indexes, a scalar or a two-integer key and at least 4,096 warm-up queries. SQLite uses a prepared statement and a strict table without row identifiers. The C++ hash table uses a variant or an integer pair. libart and libcuckoo accept the identical KVSpace binary suffix. The controls return ordinals and offer different concurrency, ownership and type rules. No server round trip is timed.
- `growth` reports the change in the key allocator frontier after filling an empty parent. It includes reusable internal storage and excludes parents, body storage, client buffers and resident-memory accounting. Mutation times exclude one warm cycle. Listing uses caller-owned buffers without sorting.

The [legacy allocator scripts](../tools/README.md) cover a different experiment and supply no results for this paper.
