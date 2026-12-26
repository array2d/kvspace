# 类型化路径实验

主实验比较同一父目录里的整数和十进制字符串。相同数字生成两个独立的键，按相同的序号查验结果。完整实验将每个规模的查询排列交给所有实现，每轮随机化实现和编码的运行顺序。对照系统使用各自的本机接口。

## 重放 117 实验

基线为 KVSpace e9813f7639a1d11b7d0d828611325a5b8b848852。117 运行 Ubuntu 22.04.5、Linux 6.8.0-163-generic、GCC 11.4.0，处理器为 Intel Core i9-9900KF。选择两个不同的物理核，原机使用逻辑处理器 2 和 4。测试目录使用 /dev/shm。正式计时要关闭测试钩子。先在仓库根目录运行以下命令。

```bash
./ci/deps.sh
cmake -S . -B release -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DCARGO_EXECUTABLE=OFF
cmake --build release -j4
mkdir -p build/tools
gcc -std=gnu11 -O3 -Wall -Wextra -Werror -Iinclude -Isrc -isystem build/dependencies/include \
  benchmark/kvspace_bench.c -Lrelease -Wl,-rpath,"$PWD/release" -lkvspace -o build/tools/measure
python3 benchmark/run.py --tools build/tools --version "$(git rev-parse --short HEAD)" \
  --writer 2 --reader 4 --counts 32 --operations 8192 --frames 10 --repeat 1 > build/smoke.csv
```

完整对照使用 Ubuntu 的 erlang-base 24.2.1、libsqlite3-dev 3.37.2 和 Tarantool 2.6.0。将 erl、tarantool 加入 PATH。以下两个按字节比较的库只做底层对照，移除编译选项 -DBYTE_INDEXES、两个库的依赖及其运行参数即可只跑类型系统。

```bash
git clone https://github.com/armon/libart build/libart
git -C build/libart checkout --detach 301046804af165269e37da6725f5a4aec9ecc881
git clone https://github.com/efficient/libcuckoo build/libcuckoo
git -C build/libcuckoo checkout --detach e355176afb3124cced9ca57b2468c2d5a184227f
gcc -O3 -Ibuild/libart/src -c build/libart/src/art.c -o build/tools/art.o
g++ -std=c++17 -O3 -DBYTE_INDEXES -Iinclude -isystem build/libart/src -isystem build/libcuckoo \
  benchmark/typed_index_comparison.cpp build/tools/art.o -Lrelease -Wl,-rpath,"$PWD/release" \
  -lkvspace -lsqlite3 -pthread -o build/tools/compare
erl +S 1:1 -noshell -eval '{ok,typed_term_index}=compile:file("benchmark/typed_term_index.erl", [{outdir,"build/tools"},report]),halt().'
python3 benchmark/run.py --tools build/tools --version "$(git rev-parse --short HEAD)" \
  --writer 2 --reader 4 --comparisons ETS SQLite Tarantool-hash Tarantool-tree variant libart libcuckoo > build/measurements.csv
set -e
gcc -std=gnu11 -O3 -Wall -Wextra -Werror -Iinclude -Isrc -isystem build/dependencies/include \
  benchmark/typed_name_reuse.c -Lrelease -Wl,-rpath,"$PWD/release" -lkvspace -o build/name_reuse
for parents in 1 16 256 4096; do
  for kind in uint64 shared unique; do
    directory=$(mktemp -d /dev/shm/kvspace-names.XXXXXXXX)
    taskset -c 2 build/name_reuse "shm://$directory/store" "$parents" "$kind"
    rm -- "$directory/store" "$directory/store.values.head" "$directory/store.values.body"
    rmdir "$directory"
  done
done > build/reuse.csv
python3 benchmark/tools/export_latex.py build/measurements.csv build/reuse.csv > build/results.tex
```

按机器独立保留输出。论文版导出器检查 148 组各 9 次、版本一致、原始值和除数，无缺项才会生成表格。名称复用实验每次独立建库，按父目录数和名称策略记录三次整批创建、释放后键区分配前沿相对空目录的增量，单位为字节。重建论文现有表格时将两个输入依次换成 [117 完整记录](csv/results-kvspace-e9813f7-20261226T061700Z.csv)和[名称复用记录](csv/name-reuse-e9813f7.csv)。小规模的冒烟结果不进入论文。

## 判断边界

- Erlang ETS 使用 set，Tarantool 使用 memtx 的 scalar 主键和两种索引，SQLite 使用严格表的 ANY 主键。浮点数与整数的相等规则存在差异。Tarantool 的探针强制传入 MessagePack 双精度浮点数，输出实际相等性。
- C++ variant 为进程内类型联合。libart 和 libcuckoo 使用预先编码的二进制末段。只有 KVSpace 的跨进程实验涉及值的发布和回收。
- mixed 让十位十进制字符串和无符号 64 位整数共享目录。tagged 使用相同调用路径，把整数替换成含 @uint64: 前缀的字符串。在这个受限输入集里，标签不会与原有的十进制字符串冲突。
- 目录列举复制直接成员的名称、类型和目录标记，复用输出区。键区增长从新建目录后的 used 计到首次填满，包含表扩容后可复用块。驻留内存、值区、输入区及二次分配不在该指标内。
- 在同一个物理核上比较各个单进程实现。另一个物理核用于双进程交接和并发列举。批内缓存仅在写者等待确认的区间有效。
