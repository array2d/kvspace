# kvspace

KVSpace 的存储层实现：一个 `.so`，两个层次，互不越界。

| 层 | 头 | 符号 |
|---|---|---|
| 存储 ABI | `kvspace.h` | 13 个：Connect / Close / XvalueInProcessAddress / ResolveOffset / AnchorOf / Realloc / Free / Cp / Mkindex / Deltree / Cpdir / Listlen / List |
| 显存共享 | `kvspace_device.h` | Linux 检测到 CUDA 开发头和驱动库时导出 DeviceAllocate / DevicePublish / DeviceOpen / DeviceClose |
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
[bodylen:u64 LE@0][attrslen:u16 LE@8][body_storage:u8@10][padding:5@11-15]
[body @16..16+bodylen][attr @16+bodylen..]

record = [tag:u8][len:u16 LE][data]；attr 区无长度前缀（长度只在 head 里）
```

`tag 1` 在这里只是一个编号，内容对存储层不透明。唯一的例外是 tag 2（已退役的
reallen）：**任何读写路径见到它都必须拒**——那是「写读双方对格式理解不一致」的证据，
属线格式契约而非语言语义。见 `kvspace_xvalue.h` 的 `GetAttr`/`SetAttr` 注释。

## 显存共享

Linux 构建自动检测 `CUDA_HOME/include/cuda.h` 和 `libcuda`。在同一主机、同一用户、同一网络命名空间中，使用同一块支持 CUDA 虚拟内存管理的设备。每个调用线程先设置当前 CUDA 上下文。

`body_storage = 0` 表示内联字节，`1` 表示 CUDA 显存。显存 body 固定 96 字节，包含 64 字节的 KVSpace 跨进程句柄、16 字节设备标识、8 字节偏移和 8 字节逻辑长度。句柄定位发布连接持有的分配。Linux 通过本地套接字传递文件描述符。设备地址只在当前映射内有效。

1. `kvspaceDeviceAllocate` 分配清零的共享显存，返回本地映射。写入后调用 `kvspaceDevicePublish` 发布到新键。发布会等待当前上下文的工作完成。
2. `kvspaceDeviceOpen` 从键获得独立映射。调用方协调发布后的跨进程读写。可将映射显式发布到另一个新键。普通 `Realloc`、`Cp`、`Cpdir` 遇到显存值返回 `KVSPACE_STORAGE_MISMATCH`。
3. 每个映射都要在原上下文调用一次 `kvspaceDeviceClose`。关闭前停止提交使用该地址的工作。关闭会等待已提交工作完成，映射独立于存储连接。
4. `kvspaceFree`、`kvspaceDeltree` 和发布连接正常关闭会撤下相应键。已打开的映射继续有效。最后一个发布引用和本地映射释放后，驱动回收显存。
5. 发布进程异常退出后，残留键的打开请求返回 `KVSPACE_DEVICE_EXPIRED`。用 `kvspaceFree` 清除残留键后可重新发布。直接复制描述符无法续期。进程启动应使用独立可执行程序，避免在初始化 CUDA 后通过 fork 继承运行状态。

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
- **anchor**：`NULL` 表示按绝对 key 从根解析；非空表示从 `node_offset` 指向的
  目录节点按**相对后缀**解析，key 不得再以 `/` 开头。`epoch` 用于观测结构世代，
  `flags` 必须含 `KVSPACE_ANCHOR_FLAG_INDEX`。偏移不属于当前 ART 已分配区、
  标志不符、或目标不是节点返回 `ANCHOR_INVALID`；目录或成员不存在返回 `MISSING`
  （删除目录不会让锚点失效）。并发结构变化下解析自动等待并重试，仍不稳定返回
  `ANCHOR_INVALID`——此时锚点本身仍然有效，重试或重新 `kvspaceAnchorOf` 即可。
- **输出有效条件**：`ResolveOffset`/`Realloc`/`Listlen` 入口先将必填输出清零，
  返回 `OK` 时写出有效结果；`AnchorOf` 只在 `OK` 时写 `out_anchor`；`List` 的
  `out_length` 是 NUL 分隔名字的总字节数，`out_names == NULL` 时只查询不写，
  容量不足返回 `CAPACITY` 且 `out_length` 给出所需字节数。`out_count`/`out_generation`
  可为 `NULL`。
- **并发**：偏移与值字节都在同一张共享映射里，跨进程直接寻址；引擎内部通过共享写锁与
  `structure_epoch` 顺序锁保护树结构读写，删除走退役环按屏障代延迟回收，读方在当次操作
  返回后至下次进入存储接口前可安全读取已拿到的偏移。同一 key 值区字节的并发原地写由调用方串行化。

## 兼容性

本分支有三类不兼容变化，旧环境必须重建或同步升级：

- **shm store 布局**：共享头字段、退役环侧车 `.retirement` 与旧版本不同；旧 store
  不能打开。magic 不承载版本号，按「只有一个 version、不向后兼容」处理：删除旧
  store 后重建。
- **`.gen` 旁路文件删除**：节点级 generation 是只写不读的死状态，连同
  `generations_grow` / `generations_at` 一并移除；旧 store 遗留的 `.gen` 文件可以
  直接删掉。anchor 用的版本号改由共享头的 `structure_epoch` 承担。
- **anchor ABI**：`kvspaceResolveOffset` 的 anchor 参数由整数改为
  `const kvspace_anchor_t *`。`NULL` 表示从根按绝对 key 解析；非零 anchor 表示从
  该目录节点按相对后缀解析。跨仓调用方必须同步声明与调用点。
- **常量归属**：`KVSPACE_PATH_SEP` 删除（与 `KVSPACE_DIR_INDEX_SUF` 重复）；
  `KVSPACE_RUNTIME_MEMBER_SEP` 移到 `kvlangConstLanguage("KVLANG_RUNTIME_MEMBER_SEP")`；
  两条 `KVSPACE_ERR_*` 删除——接口不再接收错误缓冲，错误信息由调用方按 return code
  与自己的操作上下文组织。
- **错误缓冲**：10 个存储符号删除 `(char *err, uint32_t cap)` 形参；输入指针改为
  前置条件；`KVSPACE_CAPACITY` 的 errno 从 `ENOSPC` 改为 `ENOBUFS`。

合并顺序：kvlang 的常量迁移与 anchor ABI 迁移先落地，再合并 kvspace，避免 kvlang
的扩展与绑定点查询已删除的常量或按旧参数调用。

## Build

```bash
# 生产（基础 17 个导出符号，启用显存共享时共 21 个）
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
cmake --install build                   # libkvspace.so.1 + include/ + kvspace.pc
```

## 目录

```
include/kvspace/kvspace.h          # 权威存储 ABI 头（13 符号）
include/kvspace/kvspace_xvalue.h   # 字节层：head 布局 + attr 读写（3 符号）
include/kvspace/const.h            # 存储常量 + kvspaceConstStorage()
src/kvspace.c                      # 公共存储入口、映射与树级拷贝删除
src/kvspace_key.c                  # key 语法、双分隔符与 ART 寻址/扫描
src/kvspace_xvalue_internal.c      # 值区分配回收（slotsbox）与退役环
src/kvspace_recovery.c             # 跨进程槽位、写互斥与回收屏障
src/xvalue_head.c                  # 字节层实现
src/const.c                        # 存储常量查找表
cli/                               # kvspace CLI（Cargo）——只做存储子命令
tests/                             # 存储契约 + 字节层
```

**不在本仓**（语言层示例与绑定都在 kvlang）：`tutorial-c/`、`py/`、`rust/`。
它们要用 wire 构造器与 langtype 访问器，属语言层；留在这里就是 kvspace 依赖
kvlang，方向反了。见 `array2d/kvlang/tutorial-c/`、`kvlang/bindings/{py,rust}/`。
