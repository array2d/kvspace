# 类型化键测量记录

每行一个进程内的计时区间或一个统计量。原始记录由 benchmark/run.py 写到标准输出。论文统计使用同一组九次试验的中位数，四分位数取排序后第 3、7 个值。历史分配器工具有独立的列。

| 字段，按名称升序 | 含义 |
|---|---|
| count | 目录成员数，双进程交接固定 32 |
| format | KVSpace 输入编码，外部原生键记 native |
| implementation | 被测实现 |
| iterations | 区间内操作数、完整列举数、交接轮数或成员数。分位数行的除数是 1 |
| key_depth | 被测输入的段数。双进程交接记录完整路径深度，并发列举记录写者的路径深度 |
| kind | 数据集。并发实验中的 kind 和 format 描述被列举的目录 |
| metric | 批均值、键区增长或单次创建并释放的分位数 |
| notes | 构造排列的随机种子 |
| origin | 根、锚点、交接策略或并发模式 |
| percentile | 并发写入中 512 个样本的百分位，取最近秩 |
| raw_total | 整数纳秒或字节数。分位数行是对应的次序统计量 |
| suite | kvspace |
| threads | 参与的应用执行流数量，双进程记 2 |
| timestamp | 协调世界时 |
| trial | 重复编号。相同 trial、count 的查询共用排列 |
| unit | 每次操作、每次完整列举或每轮交接的纳秒数，或每个成员的字节数 |
| value | raw_total 除以 iterations |
| value_size | 值正文的字节数。外部对照存放整数标识，运行时内部表示由各实现决定 |
| version | 测量时的 KVSpace 库版本 |
| workload | 查询、创建、释放、列举、键区增长、交接和并发写入 |
