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
- `kvspaceResolveOffset`、`kvspaceRealloc`、`kvspaceFree` 的第三个参数均为 `const kvspace_anchor_t *anchor`。
  写接口的二进制签名已变化，所有调用方需要用新头文件重新编译。传入同一存储实例签发的原始锚点，不能自行修改字段。
  空后缀表示目录自身。删除后原锚点仍代表该路径，非空后缀可以创建新成员，不会隐式创建父目录的值。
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
- **键值生命周期**。一个 key 存在当且仅当它绑定了一个有效的值。显式目录也有值，空记录占
  16 字节，偏移 0 合法。共享前缀、转发节点和已清空的节点都不能单独表示 key 存在。
  `List` 可以枚举前缀下的名称，只有 `ResolveOffset` 成功才表示该路径自身有值。
- **跨进程同步**。一条充分的规则是调用方为整个库共享一把读写锁。解析、获取锚点和列举在
  共享锁内执行，取值时一直持有到最后一次读完。创建、更新、复制和删除在排他锁内执行，
  写值时一直持有到最后一次写完。不同路径也可能共用同一段树前缀。严格分阶段访问也可以。
- **偏移访问**。调用方从解析前到最后一次访问结束，必须排除删除、替换和冲突写入。
  这条规则跨线程、跨连接、跨进程。删除立即把分配还给 Nested Slot Boxes（NSB），
  扩容搬迁时以新值替换旧值并立即归还旧分配。原偏移可以立即指向别的 key。
  连接只登记写锁所有者身份，子进程须重新连接。
- **树级删除**。`kvspaceDeltree` 在一个结构写入区间内遍历子树，直接解除命中节点的绑定。
  不复制整棵子树的键名，不从根逐条查找。各值仍为独立分配，只把真实分配的起始偏移交给 NSB。
  树节点保留供路径复用。该操作不提供写进程崩溃时的事务回滚。

## 共享存储布局

主文件保存索引和连接槽，`.values.head` 保存 NSB 元数据，`.values.body` 保存值。
新建库默认正文逻辑容量为 512 GiB，节点池预算 20 GiB。使用支持稀疏文件的 64 位环境。
值区容量建库后固定，分配失败返回 `KVSPACE_BACKEND`，原绑定保持有效。键区按需增长。
普通关闭只解除映射，重新连接沿用原有分配状态。

旧库的布局不兼容。请为新库使用独立路径，需要保留的数据由旧程序导出后再导入。
新库不创建 `.retirement` 文件，不启动后台回收线程。

## Build

依赖 blockmalloc v0.2.1 和 nestedslotboxmalloc v0.2.1（五参数初始化），采用分离布局与
`NESTEDSLOTBOXMALLOC_BIN_PACKING`。在同级目录有这两个仓库时可直接构建。
独立检出可用 `./ci/deps.sh` 下载头文件，脚本打印实际提交并将头文件放在
`build/dependencies/include`，查找顺序为下载目录、同级源码、系统目录。

```bash
# 生产（基础 17 个导出符号，启用显存共享时共 21 个；内部符号隐藏）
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
