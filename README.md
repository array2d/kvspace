# kvspace

KVSpace 的存储层实现：一个 `.so`，两个层次，互不越界。

| 层 | 头 | 符号 |
|---|---|---|
| 存储 ABI | `kvspace.h` | 13 个：Connect / Close / XvalueInProcessAddress / ResolveOffset / AnchorOf / Realloc / Free / Cp / Mkindex / Deltree / Cpdir / Listlen / List |
| 字节层 | `kvspace_xvalue.h` | 3 个：XvalueGetAttr / XvalueSetAttr / XvalueHeadEffectiveLen |
| 存储常量 | `const.h` | 1 个：`kvspaceConstStorage` |

**语言层不在这里**：langtype（tag 1）、wire 构造器、坐标段比较器、kind 常量
都在 kvlang 仓的 `libkvlang_xvalue.so`（`kvlangxvalue/kvlangxvalue.h`，常量查询在同头声明）。
**本仓不导出任何 kind 常量**——`const.h` 只有 2 个存储常量（目录索引后缀、成员分隔符），
语言层的 `KVLANG_KIND_*` 一个都不在这里。
kvspace 是存储层，它不认识 langtype 这个词；把语言概念写进存储头，等于让存储层依赖
语言层——那样的 kvspace 就不能被别的语言复用，也不能被独立替换。

## 值在存储层看来是什么

一条 XValue wire 对 kvspace 只是**字节**：

```
[bodylen:u64 LE@0][attrslen:u16 LE@8][padding:6@10-15]
[body @16..16+bodylen][attr @16+bodylen..]

record = [tag:u8][len:u16 LE][data]；attr 区无长度前缀（长度只在 head 里）
```

`tag 1` 在这里只是一个编号，内容对存储层不透明。唯一的例外是 tag 2（已退役的
reallen）：**任何读写路径见到它都必须拒**——那是「写读双方对格式理解不一致」的证据，
属线格式契约而非语言语义。见 `kvspace_xvalue.h` 的 `GetAttr`/`SetAttr` 注释。

## 常量

`include/kvspace/const.h` 是**存储**常量的唯一定义处：目录索引后缀 `/` 与成员分隔符
`·`。`kvspaceConstStorage("KVSPACE_MEMBER_SEP")` → `"·"`，供
Go/Python/Rust 扩展运行期取，免去硬编码裸字面量。运行期成员分隔符 `‥` 属于语言层，
已移到 `kvlangConstLanguage("KVLANG_RUNTIME_MEMBER_SEP")`。

语言常量（`int64`/`char/utf8`/`stringkeymap`/`rwir`/…）走另一个入口
`kvlangConstLanguage`——同一个函数返回两种层的东西，等于把「这个名字属于哪层」
重新变成调用方要猜的问题。

## List 的顺序

`kvspaceList` **按后端顺序返回、不排序**，这是契约，不是实现细节。坐标序（`[2]`
排在 `[10]` 前面）是上层的事：需要它的调用方用 `kvlangCoordCmp`（唯一一份
`cmp_coord`），不要指望存储层给。

## 公共 ABI 约定

- **输入是前置条件**：`handle`、`key`、必须的输出指针不得为 `NULL`；违反是
  undefined behavior，不返回错误码。返回码只描述存储语义。
- **没有错误串**：接口不接收 `(char *err, uint32_t cap)`。失败原因是返回值里的
  负 errno；调用方自己知道 key 与操作，要日志就按这两项拼。
- 返回码：`OK=0`；`INVALID=-EINVAL`、`MISSING=-ENOENT`、
  `ANCHOR_INVALID=-ESTALE`、`CAPACITY=-ENOBUFS`、`NOT_INDEX=-ENOTDIR`、
  `HAS_CHILDREN=-ENOTEMPTY`、`BACKEND=-EIO`。
- **key 语法**：绝对 key 以 `/` 开头；分隔符只有 `/` 与 `·`；末字节是分隔符的
  key 是目录（索引），否则是值；相邻分隔符、长度 ≥1024 一律 `INVALID`。
- `kvspaceResolveOffset`、`kvspaceRealloc`、`kvspaceFree` 的第三个参数均为 `const kvspace_anchor_t *anchor`。
  传入同一存储实例签发的原始锚点，不能自行修改字段。
  空后缀表示目录自身。删除后原锚点仍代表该路径，非空后缀可以创建新成员，不会隐式创建父目录的值。
- **锚点**。传入 `NULL` 时从根解析绝对路径。传入锚点时从 `node_offset` 对应的目录节点
  解析相对后缀，后缀不得以 `/` 开头。`epoch` 记录签发时观察到的全库名称变更计数，
  不控制锚点有效性。节点扩容后旧锚点沿转发关系找到当前节点。偏移越界、标志或深度
  无效返回 `ANCHOR_INVALID`，路径没有绑定返回 `MISSING`。节点冲突由库内部等待并重试。
- **输出有效条件**：`ResolveOffset`/`Realloc`/`Listlen` 入口先将必填输出清零，
  返回 `OK` 时写出有效结果；`AnchorOf` 只在 `OK` 时写 `out_anchor`；`List` 的
  `out_length` 是 NUL 分隔名字的总字节数，`out_names == NULL` 时只查询不写，
  容量不足返回 `CAPACITY` 且 `out_length` 给出所需字节数。`out_count`/`out_generation`
  可为 `NULL`。
- **键值生命周期**。一个 key 存在当且仅当它绑定了一个有效的值。显式目录也有值，空记录占
  16 字节，偏移 0 合法。共享前缀、转发节点和已清空的节点都不能单独表示 key 存在。
  `List` 可以枚举前缀下的名称，只有 `ResolveOffset` 成功才表示该路径自身有值。

## 并发与回收

- 同一连接、不同连接及不同进程共用自适应基数树（ART）的节点读写锁。
  `ResolveOffset`、`AnchorOf` 命中时直接读取原子绑定，遇到写锁才等待重试。
  原地调整和单值删除独占目标节点，新增边独占分支节点，压缩前缀分裂同时独占原节点和父节点。
- `List` 与 `Listlen` 共享读取目录子树。`Cp` 与 `Cpdir` 共享读取源，独占写入目标。
  源和目标共用节点时，只有当前操作是唯一读者才能转为写锁。`Deltree` 和目录判空独占涉及的子树。
  获取节点锁遇到冲突时，先全部释放再等待重试。
- 每个节点用 64 位表示一名写者或一组读者。每个需要读锁的调用在库内占用一个读者槽，
  在所读节点上使用同一位。63 个槽用满后，新的加读锁调用等待空槽。点查询命中和纯写入不占槽。
  子树操作保存的锁随物理节点数增长，包括已清空节点和共享字节前缀的分支。
  根目录操作可以覆盖整个索引，持续竞争可能推迟写入。
- 例如一个线程在锚点 `/1/2/3/` 下调整 `4` 时，另一个线程可以调整已有的 `5`。
  删除 `/1/2/` 必须与这两次调整排定先后。删除完成后，后续写入仍可通过旧锚点重新创建成员。
- 节点锁只保护单次库调用。直接访问值时，调用方从解析或分配前到最后一次访问结束，
  必须排除同一值的冲突读写、替换和删除，也要排除覆盖该值的目录操作。
  删除立即归还分配，扩容搬迁后立即归还旧分配。旧偏移可以马上指向另一个值。
- 建连时用文件锁登记连接，索引文件增长时单独协调扩容，各连接按需映射新增页。
  子进程须重新连接。进程退出后其他连接可接管遗留的节点锁。库不提供中途崩溃的事务回滚。
  关闭连接前须等使用该连接的调用和直接内存访问结束。

## 共享存储布局

主文件保存索引和连接槽，`.values.head` 保存 NSB 元数据，`.values.body` 保存值。
新建库默认正文逻辑容量为 512 GiB，初始索引空间为 64 MiB。使用支持稀疏文件的 64 位环境。
值区容量建库后固定，分配失败返回 `KVSPACE_BACKEND`，原绑定保持有效。键区按需增长。
普通关闭只解除映射，重新连接沿用原有分配状态。

节点锁改变了共享索引布局，不能直接打开 v0.3.34 的库。请为新库使用独立路径，需要保留的数据由旧程序导出后再导入。
新库不创建 `.retirement` 文件，不启动后台回收线程。

## Build

依赖 blockmalloc v0.2.1 和 nestedslotboxmalloc v0.2.1（五参数初始化），采用分离布局与
`NESTEDSLOTBOXMALLOC_BIN_PACKING`。在同级目录有这两个仓库时可直接构建。
独立检出可用 `./ci/deps.sh` 下载头文件，脚本打印实际提交并将头文件放在
`build/dependencies/include`，查找顺序为下载目录、同级源码、系统目录。

```bash
# 生产（17 个导出符号：13 存储 + 3 字节层 + 1 常量；内部符号隐藏）
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build -j

# 测试（额外打开内部观测钩子，并把 kvspaceTest* 放出来供测试直接链接）
cmake -S . -B build-test -DBUILD_TESTING=ON
cmake --build build-test -j && ctest --test-dir build-test
```

**本仓不依赖 kvlang**：测试造值用 `tests/shm/test_wire.h` 里的本地 inline 拼 wire，
不链 `libkvlang_xvalue.so`；CLI 只做存储子命令，也只链 `libkvspace`。所以上面两条
命令都不需要外部路径参数。谁要构造带 langtype 的值，谁就是语言层的消费者——那是
kvlang 仓的 `tutorial-c/` 与 `bindings/{py,rust}/`。

## Install

```bash
cmake --install build                   # libkvspace.so.2 + include/ + kvspace.pc
```

## 目录

```
include/kvspace/kvspace.h          # 权威存储 ABI 头（13 符号）
include/kvspace/kvspace_xvalue.h   # 字节层：head 布局 + attr 读写（3 符号）
include/kvspace/const.h            # 存储常量 + kvspaceConstStorage()
src/kvspace.c                      # 公共存储入口、映射与树级拷贝删除
src/kvspace_key.c                  # key 语法、双分隔符与 ART 寻址/扫描
src/kvspace_xvalue_internal.c      # 值头写入与 NSB 分配释放
src/kvspace_recovery.c             # 跨进程写互斥与失效写者识别
src/xvalue_head.c                  # 字节层实现
src/const.c                        # 存储常量查找表
cli/                               # kvspace CLI（Cargo）——只做存储子命令
tests/                             # 存储契约 + 字节层
```

**不在本仓**（语言层示例与绑定都在 kvlang）：`tutorial-c/`、`py/`、`rust/`。
它们要用 wire 构造器与 langtype 访问器，属语言层；留在这里就是 kvspace 依赖
kvlang，方向反了。见 `array2d/kvlang/tutorial-c/`、`kvlang/bindings/{py,rust}/`。
