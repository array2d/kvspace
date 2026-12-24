# kvspace

KVSpace 的存储层实现：一个 `.so`，两个层次，互不越界。

| 层 | 头 | 符号 |
|---|---|---|
| 存储 ABI | `kvspace.h` | 17 个，含 11 个键操作、3 个转换接口和 3 个连接及映射接口 |
| 字节层 | `kvspace_xvalue.h` | 3 个：XvalueGetAttr / XvalueSetAttr / XvalueHeadEffectiveLen |
| 存储常量 | `const.h` | 1 个：`kvspaceConstStorage` |

**语言层不在这里**：langtype（tag 1）、wire 构造器、坐标段比较器、kind 常量
都在 kvlang 仓的 `libkvlang_xvalue.so`（`kvlangxvalue/kvlangxvalue.h`，常量查询在同头声明）。
`const.h` 只定义目录索引后缀 `/`。
kvspace 是存储层，它不认识 langtype 这个词；把语言概念写进存储头，等于让存储层依赖
语言层——那样的 kvspace 就不能被别的语言复用，也不能被独立替换。

## 值在存储层看来是什么

一条 XValue wire 对 kvspace 只是**字节**：

```
[bodylen:u64 LE@0][attrslen:u16 LE@8][storage:u8@10][padding:5@11-15]
[body @16..16+bodylen][attr @16+bodylen..]

record = [tag:u8][len:u16 LE][data]；attr 区无长度前缀（长度只在 head 里）
```

值头固定为 16 字节。偏移 11–15 必须全零。`storage` 的取值按编码升序列出。

| 编码 | C 常量 | body 内容 |
|---:|---|---|
| 0 | `KVSPACE_STORAGE_INLINE` | 直接存放的原始数据 |
| 1 | `KVSPACE_STORAGE_REGISTER` | 寄存器句柄，预留 |
| 2 | `KVSPACE_STORAGE_CHIP_CACHE` | 芯片缓存句柄，预留 |
| 3 | `KVSPACE_STORAGE_DEVICE_MEMORY` | 显存句柄 |
| 4 | `KVSPACE_STORAGE_HOST_MEMORY` | 主机内存句柄 |
| 5 | `KVSPACE_STORAGE_LOCAL` | 本地存储句柄 |
| 6 | `KVSPACE_STORAGE_NETWORK` | 网络存储句柄 |

`bodylen` 始终是 body 实际占用的字节数。显存句柄可以是 96 字节，此时
`storage=3`、`bodylen=96`，语言层可写入 `attr.langtype=[96]uint8`。
句柄协议决定显存大小和打开方式。调用方选择具体平台，负责打开、撤销、回收和读者协调。

每次成功的 `kvspaceRealloc` 都重写整个值头，将 `storage` 重置为 0，包括原地覆盖和迁移。
新分配的 body 和属性区清零。原地复用时调用方需重新填写有效内容。
调用方在独占写入期间填写完整句柄和属性，调用
`kvspaceXvalueHeadSetStorage(head, KVSPACE_STORAGE_DEVICE_MEMORY)`，检查返回值为 0 后再允许读者访问。
该操作只设置介质字段。发布时序由调用方同步。`kvspaceXvalueHeadStorage(head)` 返回介质编码。
非法编码或保留字节非零时读取返回 -1，总长度返回 0。设置非法编码或保留字节非零时写入返回 -1。
`kvspaceXvalueSetAttr` 保留介质。`kvspaceCopy` 和 `kvspaceCopyTree` 复制完整记录，外部资源的所有权保持不变。

**联调请使用独立的新存储路径和配套的新库，保留原有存储和常驻进程。**
v0.3.38 的值头校验会拒绝非零 `storage`。只读取偏移或裸字节的旧程序也无法识别句柄。
新版 `kvspace head`、`list` 和 `tree` 在显示值长度时一并输出 `storage`。

`tag 1` 在这里只是一个编号，内容对存储层不透明。唯一的例外是 tag 2（已退役的
reallen）：**任何读写路径见到它都必须拒**——那是「写读双方对格式理解不一致」的证据，
属线格式契约而非语言语义。

## 常量

`include/kvspace/const.h` 定义唯一的路径分隔符 `/`。
`kvspaceConstStorage("KVSPACE_DIR_INDEX_SUF")` 返回 `"/"`，查询未定义的常量返回 `NULL`。

语言常量（`int64`/`char/utf8`/`stringkeymap`/`rwir`/…）走另一个入口
`kvlangConstLanguage`——同一个函数返回两种层的东西，等于把「这个名字属于哪层」
重新变成调用方要猜的问题。

## 路径与目录

文本入口以 `/` 分段，绝对路径从根开始，锚点后缀从目录开始。末尾的 `/` 表示目录。
`/a` 和 `/a/` 可以分别绑定值。`//` 和根下的 `.kvspace-meta` 保留。
没有类型前缀的数字始终是字符串。段长、总长和深度没有 1,024 字节或固定层数限制。

每个父节点按类型和原始字节识别直接成员。普通键和目录共用名字，各有一个值偏移。
只要存在后代，列举就能看到该目录前缀。只有显式绑定值的键可以解析偏移，目录有值后才能签发锚点。
偏移 0 有效。空记录有 16 字节值头。释放最后一个值时立即归还值分配并裁剪无用路由。

一个节点占 96 字节。类型编号占 1 字节。布尔、整数和浮点载荷内联，长度由类型确定。
内部链接使用 32 位块号，每块 32 字节，公开锚点仍保存 64 位字节偏移。

同一共享库中，字节完全相同的字符串段只保存一份，短名和长名都适用。字符串记录保存
64 位字节长度、32 位引用计数和原始字节。名字区有一棵独立的自适应基数树（ART），
以单个字符串段为键。叶子直接引用稳定的名字块。字符串去重不计算哈希，也无需移动全库名字。

内部节点记录分叉字节的位置，按分支数量使用 Node4、Node16、Node48 或 Node256。
查找时只查看分叉字节，抵达候选叶后核对完整字节。插入复用查找停下来的位置。
若完整比较发现新名字在此前跳过的前缀中分叉，就从根重新定位分叉点。
分支以零字节表示名字结束，因此
`a` 和 `ab` 可以并存。名字树不保存目录关系。拆分、扩容或收缩只改变名字树的内部分支，
不改变目录节点持有的名字块号。只剩一条边时直接折叠分支，缩容仅复用已有的空闲块。

每个物理节点持有一份名字引用。同一节点的普通键和目录共用这份引用，调整值大小不改变计数。
不同父目录下的同名节点分别计数，值和子成员各自独立。节点裁剪时减少引用，归零后立即归还名字块。
签发锚点不增加名字引用，也不影响节点裁剪。复制子树只复制可见成员，沿用已有名字块号。
普通查询不搜索全库名字表。传入文本时会对候选节点核对字符串字节，锚点跳过已定位的前缀。
列举长度只读取节点信息，输出成员名时才从共享记录复制字符串。

目录内查找独立于名字去重。小目录按子成员链查找，创建时用已计算的成员哈希排除不匹配项。
第七个成员触发目录哈希索引，命中后核对类型、长度和完整载荷。列举沿直接子成员链遍历，排序由调用方负责。

### 统一的键参数

所有接收键的操作都按 `key, length, anchor, format` 的顺序传入四个独立参数。
`anchor` 为空时从根出发，有锚点时从该目录出发。复制操作先传源键的四个参数，
再传目标键的四个参数，两端可以使用不同的格式和锚点。

| 编号（升序） | `format` | `key` 指向 | `length` 单位 |
|---:|---|---|---|
| 1 | `KVSPACE_KEY_BINARY` | 二进制编码 | 字节 |
| 2 | `KVSPACE_KEY_SEGMENTS` | `kvspace_segment_t` 数组 | 段 |
| 3 | `KVSPACE_TEXT_LITERAL` | 字面文本 | 字节 |
| 4 | `KVSPACE_TEXT_STRICT` | 严格文本 | 字节 |

文本无需以零结尾，长度只包含路径本身。调用方须保证输入指针与格式匹配、长度在有效范围内。
未知格式返回 `KVSPACE_INVALID`。路径格式由 `format` 指定，每段的 `type` 独立描述名字类型。
同一段文本 `@uint32:3/` 在字面模式下表示字符串目录，在严格模式下表示编号为 3 的无符号整数目录。

```c
int find_stack(void *store, const kvspace_anchor_t *thread, uint64_t *offset) {
    return kvspaceResolveOffset(store, "@uint32:3/", 10, thread, KVSPACE_TEXT_STRICT, offset);
}
```

### 分段路径

每个 `kvspace_segment_t` 按顺序提供
数据地址、字节数、类型和目录标记。中间段必须是目录，末段由调用方指定 0 或 1。
零段表示起点自身。输入内存只需在调用期间有效。

| 每段字节数（升序） | 类型 |
|---:|---|
| 1 | BOOL、INT8、UINT8、FLOAT8_E4M3、FLOAT8_E5M2 |
| 2 | INT16、UINT16、FLOAT16_E5M10、FLOAT16_E8M7 |
| 4 | INT32、UINT32、FLOAT32_E8M23 |
| 8 | INT64、UINT64、FLOAT64_E11M52 |
| 16 | FLOAT128_E15M112 |
| 变长 | STRING |

以上枚举统一使用 `KVSPACE_` 前缀。字符串非空，不含零字节或 `/`。标量按小端字节传入，
载荷可以含任意字节，布尔值只允许 0 或 1。整数使用指定位宽，有符号数采用补码。
浮点类型名中的 E 和 M 分别给出指数与小数位数。键按格式和全部位模式判等，不执行数值转换。
正负零可分别寻址，同一非数值（NaN）位模式可查回自身，不同载荷互相独立。

在小端机器上，下面的函数从已签发的 `/vthread/` 锚点直接访问整数编号下的 `state`。

```c
int allocate_state(void *store, const kvspace_anchor_t *threads,
                   uint64_t identifier, uint64_t *offset) {
    kvspace_segment_t parts[] = {
        {&identifier, sizeof identifier, KVSPACE_UINT64, 1},
        {"state", 5, KVSPACE_STRING, 0}
    };
    return kvspaceRealloc(store, parts, 2, threads, KVSPACE_KEY_SEGMENTS, 8, 0, offset);
}
```

使用 `kvspaceMakeIndex` 显式创建编号目录后，`kvspaceAnchorOf` 可签发该目录的锚点。
其余操作包括 `kvspaceResolveOffset`、`kvspaceFree`、`kvspaceCopy`、
`kvspaceCopyTree` 和 `kvspaceDeleteTree`。单键操作区分普通键和目录。
子树操作包含起点的两种绑定及全部后代。复制子树会替换目标，源和目标不得互为祖先。
复制需要临时容纳整份新值，预分配失败保留原目标。

`kvspaceListMembers` 返回直接成员的类型、长度、原始字节和目录标记。第一次传入清零的
`kvspace_listing_t`，按返回的 `count` 和 `bytes` 分配 `members` 数组和 `data` 字节区，
填写 `member_capacity` 和 `data_capacity` 后再次调用。若期间目录变大，容量不足返回
`KVSPACE_CAPACITY` 并给出新的需求量。返回的段只引用调用方的字节区，可以直接用于相对查询。
`maximum` 是最长载荷的字节数。C 接口 `kvspaceList` 和 `kvspaceListLength` 只处理字符串成员，
遇到标量返回 `KVSPACE_INVALID`。命令行使用 `kvspaceListMembers`，支持混合类型目录。

### 命令行选择存储

`kvspace` 根据环境变量 `KVSPACE` 加载一个动态库。`-d` 放在命令前，要求地址使用 S3。脚本中显式指定 `-d` 可以避免在地址误设为本地路径时执行删除等操作。

共享内存支持绝对路径和 `shm:///path`。

```sh
export KVSPACE=/tmp/kvspace.shm
kvspace list /
```

访问 S3 时，将 [KVSpace-Durable](https://github.com/array2d/kvspace-durable/releases) 的 `libkvspace_durable.so` 或 macOS 的 `libkvspace_durable.dylib` 安装到命令所在目录的 `../lib/`，也可以使用系统动态库搜索路径。共享内存模式只需要原有的 `libkvspace`。桶必须存在，请使用该空间专属的前缀。

```sh
export KVSPACE=s3://example-bucket/project/tree
export AWS_DEFAULT_REGION=us-east-1
kvspace -d list /
kvspace -d tree /vthread/
kvspace -d head /vthread/@uint32:3
```

推荐通过凭据提供程序或环境变量 `AWS_ACCESS_KEY_ID` 和 `AWS_SECRET_ACCESS_KEY` 注入凭据。临时凭据同时设置 `AWS_SESSION_TOKEN`。兼容 S3 的服务可设置 `AWS_ENDPOINT`。若端点已包含桶名，设置 `AWS_VIRTUAL_HOSTED_STYLE_REQUEST=true`。

也可由密钥管理工具将 `KVSPACE` 设为 `s3://ACCESS_KEY_ID:SECRET_ACCESS_KEY@bucket/prefix`。凭据内的 `/`、`@`、`%` 等特殊字符需要百分号编码。内嵌凭据优先，限长期密钥。避免将真实凭据写入 shell 历史或脚本。

S3 模式的 `list` 和 `tree` 只显示成员名，不逐项下载值。`head` 和 `attr` 会加载指定的完整对象。修改在关闭连接时提交，提交失败时命令返回非零状态。服务端未执行条件写入检查时，调用方需要串行协调同一空间的写入。

### 命令行路径

默认按父目录的直接成员逐段解析十进制整数。例如 `kvspace head /vthread/3` 在只有 `@uint32:3` 时访问该整数键。若只有字符串 `3` 则访问字符串。没有匹配项时保持字符串语义，创建新整数键需要写明类型。带前导零的 `03` 保持字符串语义。

同一段匹配多个类型时，命令在执行前向标准错误输出候选路径并返回 **退出码 2**。这也适用于两种整数类型同时存在的情况。批量删除会先解析全部参数。叶子和目录仍按末尾的 `/` 区分，`list`、`tree` 和 `mkindex` 自动按目录解析。整棵子树操作同时检查同名叶子和目录。

```sh
kvspace head /vthread/3
kvspace --strict head /vthread/3
kvspace head /vthread/@uint32:3
```

第二条命令明确访问字符串，第三条明确访问无符号 32 位整数。脚本可在命令前加 `--strict` 禁用整条路径的类型推断，也可与 `-d` 组合。严格模式无需列举父目录。

**从 v0.3.38 升级时请先检查删除和复制脚本**。
旧命令行会把 `@uint32:3` 当成字面名字。现在它表示无符号 32 位整数 3，
要操作原来的字符串请写 `%40uint32:3`。普通字符串 `3` 仍是字符串，字面百分号写作 `%25`。
遇到不规范的类型或转义，命令以非零状态退出。

在已设置 `KVSPACE` 的测试库里可以创建三个同级目录。

```sh
thread=/vthread/@uint64:47
kvspace --strict mkindex "$thread/3/"
kvspace mkindex "$thread/@uint32:3/"
kvspace mkindex "$thread/%40uint32:3/"
kvspace list "$thread/"
kvspace tree /vthread/
kvspace head "$thread/@uint32:3/"
```

`list` 和 `ls` 的第一列是可直接拼回原目录的相对名字，保留目录尾斜杠。
`tree` 使用相同的名字编码和后端顺序。遍历复用最近的目录锚点，隐式目录沿用父路径。
共享内存模式下，`head` 和列举只读取值头。`attr` 另读属性区。访问期间，调用方仍需协调其他进程的值修改和释放。

### 二进制路径与文本转换

二进制路径用连续字节表示，锚点单独传入。字节中不保存指针、路径分隔符或
结尾零。无锚点时文本从根 `/` 开始，有锚点时只写相对后缀。零字节编码表示起点自身，
对应根路径 `/` 或相对空串。相同后缀在不同起点下可以表示不同对象。

每段首字节最高位为目录位，中间段必须置位。低七位为 1 至 16 时按
[kvspace.h](include/kvspace/kvspace.h) 中从 `KVSPACE_BOOL` 到 `KVSPACE_FLOAT128_E15M112`
的顺序编码标量，后接固定宽度的小端载荷。低七位为 17 至 127 时减去 16 得到字符串字节数。
更长的名字使用低七位 0，随后为最短的无符号变长长度，每字节从低位起携带七位数值，
最高位表示后续还有字节，最后跟名字原始字节。例子按编码长度升序排列。

| 严格文本 | 编码（十六进制） | 含义 |
|---|---|---|
| `/@uint8:47` | `06 2F` | 整数 47，载荷中的 2F 不分段 |
| `/47` | `12 34 37` | 两个字符的名字 |
| `/@uint32:3/` | `88 03 00 00 00` | 编号 3 的目录 |
| `/%40uint8:47` | `19 40 75 69 6E 74 38 3A 34 37` | 字面名字 `@uint8:47` |

- `kvspaceKeyToText` 可将任意格式的键输出为指定文本格式。`KVSPACE_TEXT_LITERAL` 与
  原字符串路径一致，所有名字按原字节处理，输出遇到标量返回 `KVSPACE_INVALID`。
  `KVSPACE_TEXT_STRICT` 支持类型前缀。整数只接受对应位宽内的最短十进制，布尔值为
  `@bool:true` 和 `@bool:false`。浮点用小写类型名、点号和定宽大写十六进制位模式，
  如 `@float32.e8m23:0x80000000` 表示负零，文本中高位在前。
- 严格文本的字符串按 UTF-8 原样书写。段首的 `@`、所有 `%`、ASCII 控制字节、删除字符
  和无法解码的字节必须使用大写 `%HH`。不允许多余转义、零字节、转义斜杠或空段。
- `kvspaceKeyEncode` 将任意格式的键编码到连续缓冲。`kvspaceKeyDecode` 将二进制路径解码到调用方的段数组，
  载荷直接引用原二进制缓冲，可供 `kvspaceListMembers`、复制和子树操作使用。编码返回字节数，解码返回段数。使用转换结果时须再次传入原锚点。
  列举得到的每个成员是一条单段相对路径，不能把整份成员列表当作一条路径。
- 输入与输出缓冲须分离，传空输出缓冲可探测所需容量。容量不足返回 `KVSPACE_CAPACITY`，
  并报告所需字节数或段数，不写部分结果。文本长度不计结尾零，输出容量需额外留一字节。
  调用方须在使用视图期间保持缓冲和锚点有效，转换本身不访问存储。
- 各操作先完整验证路径，再访问索引。分段路径直接引用输入数组。二进制和文本路径的前八段描述符
  使用栈空间，更深的路径临时分配数组。严格文本直接解析成路径段，可按需提前编码并复用。

下面从已有的线程锚点查询编号为 3 的栈目录。二进制路径可重复使用。

```c
int stack_directory(void *store, const kvspace_anchor_t *thread, kvspace_anchor_t *stack) {
    const char text[] = "@uint32:3/";
    uint8_t data[5];
    uint64_t length;
    int status = kvspaceKeyEncode(text, sizeof text - 1, thread, KVSPACE_TEXT_STRICT,
                                  data, sizeof data, &length);
    return status ? status : kvspaceAnchorOf(store, data, length, thread, KVSPACE_KEY_BINARY, stack);
}
```

## 公共二进制接口

本分支使用 `libkvspace.so.4`。使用第 3 版接口或此前第 4 版开发快照的调用方需要更新声明并重新编译。
旧的分段和二进制操作合并到统一入口。目录、复制及长度查询
使用 `kvspaceMakeIndex`、`kvspaceDeleteTree`、`kvspaceCopy`、`kvspaceCopyTree` 和
`kvspaceListLength`。本次接口统一保持共享文件布局不变。
目录世代改变了共享节点的含义，当前库拒绝打开 v0.3.37 的旧存储。
需要保留旧数据时，请先用对应的旧程序导出，再向独立的新库导入。

- 必填指针须有效。成功返回 `KVSPACE_OK`，错误码见 [kvspace.h](include/kvspace/kvspace.h)。
  查询偏移和重新分配在失败时清零偏移，签发锚点只在成功时写入结果。
- 参数 `anchor` 为空时使用绝对路径，传锚点时使用相对后缀。空后缀表示目录自身。
  编译调用方时设置 `-DKVSPACE_WARN_UNANCHORED_KEY=1`，可提示静态确定从根开始的查询。GCC 需要开启优化以识别常量锚点。
- 仅使用同一存储实例签发的原始锚点。`depth` 计入路径载荷及分隔字节，根为 1。
  目录绑定建立时从全库结构计数器取得非零 `epoch`，解绑时清零。每次相对操作在索引锁内校验
  位置、深度、标志和目录世代。调整值大小、增删子项不改变该目录的世代。解绑、删除子树或替换
  目标子树后，旧锚点返回 `KVSPACE_ANCHOR_INVALID`，同名目录在原位置重建也须重新取得锚点。
  锚点不包含存储身份，调用方须将其与对应的库关联。
- `kvspaceList` 以零字节分隔名字，目录名带尾斜杠。传空名字指针只查询总字节数。
  容量不足时返回 `KVSPACE_CAPACITY` 及所需长度。计数和世代输出可选。
- 索引允许并行读取，写操作串行。写入者等待各连接上正在访问索引的读者退出后，才回收名字和节点。
  子进程须重新连接。写进程崩溃时没有事务回滚。
- 调用方从解析前到最后一次访问值结束，必须跨线程和进程排除删除、替换及冲突写入。
  删除或搬迁立即将旧分配归还 nestedslotboxmalloc，原偏移可以立即用于其他键。

## 共享存储布局

主文件保存索引、名字和连接槽，键区从 64 MiB 按需增长。当前每个连接为主文件预留 64 GiB
虚拟地址，单次名字分配最大为 32 GiB，实际容量还取决于剩余空间、可复用块和系统资源。
`.values.head` 保存 nestedslotboxmalloc 元数据，`.values.body` 保存值，默认逻辑容量
512 GiB。请使用支持稀疏文件的 64 位环境。普通关闭只解除映射，重新连接沿用原有分配状态。

## Build

依赖 blockmalloc v0.2.1 和 nestedslotboxmalloc v0.2.1（五参数初始化），采用分离布局与
`NESTEDSLOTBOXMALLOC_BIN_PACKING`。在同级目录有这两个仓库时可直接构建。
独立检出可用 `./ci/deps.sh` 下载头文件，脚本打印实际提交并将头文件放在
`build/dependencies/include`，查找顺序为下载目录、同级源码、系统目录。

```bash
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build -j

# 测试（额外打开内部观测钩子，并把 kvspaceTest* 放出来供测试直接链接）
cmake -S . -B build-test -DBUILD_TESTING=ON
cmake --build build-test -j && ctest --test-dir build-test
```

## Rust 与 Python 绑定

两个绑定都只链接本仓的 `libkvspace`。通过 `shm://` 地址连接存储，关闭连接保留数据。属性含义由调用方定义。KVLang 的类型构造器和示例保留在 `array2d/kvlang`。

### Python

`kvspace.configure` 返回的动态库对象按 [kvspace.h](include/kvspace/kvspace.h)、[kvspace_xvalue.h](include/kvspace/kvspace_xvalue.h) 和 [const.h](include/kvspace/const.h) 保留 C 函数名、参数顺序和返回值。Python 方法省去 `kvspace` 前缀，以返回值传递输出参数。键可以是严格文本、二进制键或 `Segment` 数组。相对键须传入对应目录的锚点。

```python
from kvspace import KVSpace, configure

library = configure("build")
with KVSpace("shm:///tmp/example") as kvspace:
    weight = kvspace.allocate("/weight", 4096, {1: b"[1024]float32"})
    kvspace.make_index("/model/")
    model = kvspace.anchor_of("/model/")
    value = kvspace.allocate("step", 8, {1: b"uint64"}, anchor=model)
    value.body[:] = (42).to_bytes(8, "little")
    assert kvspace.resolve_offset("step", model) == value.offset
    assert kvspace.xvalue("/model/step").get_attr(1) == b"uint64"
```

- `realloc(key, body_length, attribute_length)` 和 C 一样返回偏移，调用方负责填写属性区。`allocate` 按标签与字节串计算属性长度，初始化属性与介质，返回 XValue 视图。已有记录用 `xvalue(key)` 打开。
- `value.body` 是原地读写的 `memoryview`。`get_attr` 按标签返回属性字节。`set_attr` 在当前容量内更新属性，传入 `None` 删除，传入 `b""` 写入空属性。容量不足会报错。
- `get` 复制完整记录，键缺失时返回 `None`。`set` 复制传入的值体和属性。`free` 释放键对应的分配。`list_members` 保留类型和目录标志，`list` 将成员转换为严格文本。`list_length` 遵循 C 的纯字符串目录限制。
- 直接视图持有连接映射。需要独立映射时，`kvspace.map_bodies({"step": value}, mmap.ACCESS_COPY)` 返回按名称索引的写时复制视图。`mmap.ACCESS_WRITE` 共享写入。可传入 `owner`，由映射持有，直至最后一个视图释放。

**映射的存活只保证地址仍可访问。** 从解析键到最后一个视图释放，调用方必须排除跨线程、跨进程的释放、重新分配和冲突写入。写时复制映射也受此约束。

### 测试

在仓库根目录构建后运行绑定测试。

```bash
RUSTFLAGS="-Lnative=$PWD/build -C link-arg=-Wl,-rpath,$PWD/build" cargo test --locked --manifest-path bindings/rust/Cargo.toml
PYTHONPATH=bindings/py python3 bindings/py/tests/test_wire.py
```

## Install

```bash
cmake --install build                   # libkvspace.so.4 + include/ + kvspace.pc
```

## 目录

```
include/kvspace/kvspace.h          # 权威存储 ABI 头（17 符号）
include/kvspace/kvspace_xvalue.h   # 字节层：head 布局 + attr 读写（3 符号）
include/kvspace/const.h            # 存储常量 + kvspaceConstStorage()
src/kvspace.c                      # 共享存储连接与区域映射
src/kvspace_key.c                  # 目录索引与树操作
src/kvspace_path_encoding.c        # 统一键解析、二进制路径和文本转换
src/kvspace_name_tree.c            # 字符串名字树与引用回收
src/kvspace_xvalue_internal.c      # 值头写入和释放分配
src/kvspace_recovery.c             # 跨进程读写同步和进程失效检测
src/xvalue_head.c                  # 字节层实现
src/const.c                        # 存储常量查找表
bindings/py/
bindings/rust/
cli/                               # kvspace CLI（Cargo）——只做存储子命令
tests/                             # 存储契约 + 字节层
```
