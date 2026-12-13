# IO 线程池与 RocksDB 持久化：设计记录

> 环境：Ubuntu 25.10，4 vCPU / 7.2 GiB，ext4；压测为单机（客户端与服务同机）。
> 代码位置：`src/core/thread_pool.c`、`src/network/reactor.c`、`src/persist/kvs_rocksdb.c`。

## 0. 概览

| 特性 | 解决的问题 | 关键取舍 |
|---|---|---|
| IO 线程池 | 单线程里 recv + RESP 解析 + 执行串行，深 pipeline 下解析成为瓶颈 | 只并行 recv/解析，执行仍在主线程；默认关闭 |
| RocksDB 状态持久化 | AOF 按命令追加，重复 SET 堆积历史；无 rewrite/fsync，崩溃恢复不可控 | 用 LSM 存"最新状态"而不是"命令"，内存仍全量服务 |

---

## 一、IO 线程池（FEAT-002）

### 1.1 问题

原始 Reactor 是单线程模型：`epoll_wait → recv → 解析 RESP → 执行 → 发送`。
在 pipeline=160 的压测里，单条命令的执行只需要几百纳秒，但 RESP 解析要做
token 分配、参数拷贝、类型判断；解析和执行在同一条时间线上，CPU 被解析吃掉，
QPS 卡在约 36 万。

要提升吞吐，有两条路：

1. 让多个线程**同时解析**，把解析从主线程摘出去；
2. 把**执行**也并行化。

第二条不可行：命令执行会修改同一份内存数据结构（hash/rbtree/list），要保证
同一 key 的写顺序、BLPOP 唤醒、复制 backlog 顺序，必须串行。因此只并行
"读 + 解析"。

### 1.2 备选方案

| 方案 | 优点 | 缺点 | 结论 |
|---|---|---|---|
| 保持单线程 | 零同步开销、语义最简单 | 解析占满 CPU，深 pipeline 上不去 | 作为默认 |
| 通用线程池（任务队列 + 全局锁 + 每任务 malloc） | 现成库多 | 每轮只有几十微秒，入队/唤醒/malloc 会吃掉收益 | 放弃 |
| 多 Reactor（每个线程独立 epoll + 独立执行） | 扩展性好 | 共享数据结构要加锁/分片，改动大 | 超出范围 |
| **固定 fork-join 池：worker 只做 recv+解析，主线程执行** | 语义不变，顺序天然保证，零每任务分配 | 跨线程 barrier 有固定成本，核少时可能负收益 | **采用** |

选型依据：目标只是把解析搬走，执行必须保持单线程语义；fork-join 每轮同步一次，
比通用任务队列的"每任务一次同步"便宜得多。

### 1.3 实现细节

#### 1.3.1 一轮请求的四个阶段

```
阶段1  epoll_wait 收集本轮有数据的连接（fds[]，顺序固定）
阶段2  tp_run：worker 0..N-1 按 stride 分片，各自 recv + 解析到私有缓冲区
阶段3  主线程按 fds[] 原顺序 execute_parsed()：执行业务、写 RocksDB、入响应队列
阶段4  按 fds[] 顺序发送响应；需要继续读的连接重新注册 EPOLLIN
```

- `g_io_threads = 1` 时跳过线程池，直接在调用线程执行阶段 2；
- worker 数量 = `IO_THREADS - 1`（`IO_THREADS` 含主线程）；
- stride 分片（`i = wid; i < n; i += nthreads`）比连续分片更均匀，避免某个 worker
  拿到一批大包。

#### 1.3.2 线程池：一次原子自增 + 条件变量

`thread_pool.c` 约 200 行，没有任务队列：

```c
struct tp_pool {
  _Atomic uint64_t gen;   /* 每轮 +1：发布 fn/ctx */
  _Atomic int pending;    /* 本轮未完成的 worker 数 */
  tp_task_fn fn;
  void *ctx;
};
```

- 派发：主线程写 `fn/ctx`、`pending = nworkers`，`gen++`（release），广播条件变量；
- worker：先自旋约 2 万次（几十微秒），观察到新 `gen` 就执行任务，`pending--`；
- 主线程也执行 `fn(ctx, 0)`（worker 0），然后自旋等待 `pending==0`；自旋超时转
  条件变量睡眠，避免空闲时白烧 CPU；
- `tp_run` 返回时所有 worker 都已完成，天然形成一轮 barrier；
- 无每任务 `malloc`，热路径只有一次原子操作和一次广播。

#### 1.3.3 解析缓冲区：每 worker 私有、零全局锁

```c
typedef struct {
  resp_cmd_t cmds[RESP_BATCH_MAX_CMDS];  /* 1024 */
  char *toks[RESP_BATCH_MAX_TOKS];       /* 20480 = 1024 * 20 */
  char arena[RESP_BATCH_ARENA];          /* 1 MiB */
  resp_batch_t batch;
} io_ctx_t;
```

- 每个 worker 一份 `io_ctx_t`，下标 0 固定给主线程；
- 解析器把 token 连续拷贝进 arena，不碰旧的全局 token 池，不产生 `malloc`；
- 每轮把本轮解析出的 `(off, consumed, tok_idx, argc)` 追加进 `batch`。

#### 1.3.4 解析预算与兜底

一轮最多解析 1024 条命令 / 20480 个 token / 1 MiB arena。用尽时：

- 未解析的字节留在连接接收缓冲区，`rpos` 不前进；
- 主线程用同一套解析器串行补处理（`process_buffered`），保证不丢命令；
- 只有"预算用尽"和"连接带标记"的连接会走兜底，正常路径不触发。

#### 1.3.5 顺序与阻塞语义

- 同一连接一轮内只属于一个 worker，不会两个线程同时读同一个 fd；
- 主线程按 `fds[]` 原顺序执行，同一连接的响应顺序与命令顺序一致；
- 执行到 BLPOP/BRPOP 挂起时，`execute_parsed` 立即返回，剩余已解析命令丢弃，
  未执行字节留在缓冲区，连接解除阻塞后重新解析；
- 复制交接的暂停屏障在阶段 1 检查（`g_pause_request/g_paused`），暂停时整个
  轮次跳过执行，保证同步表与增量命令的边界清晰；
- 每个连接只在自己被执行的时刻写响应，不存在跨线程写同一连接。

#### 1.3.6 配置

```conf
IO_THREADS 1   # 含主线程；N>1 时启动 N-1 个 worker
```

默认 1（关闭）。原因见下一节。

### 1.4 效果与结论

4 vCPU 共享 VM、客户端与服务同机、`redis-benchmark`、c30/P16、预填 10 万 key：

| 配置 | SET QPS | GET QPS |
|---|---:|---:|
| 单线程 | **116.3 万** | **99.8 万** |
| IO_THREADS=4 | 70.3 万 | 74.0 万 |

- 本机多线程解析是**负收益**：客户端与服务抢同一批 vCPU，跨线程 barrier 的
  唤醒延迟大于解析本身，因此默认关闭；
- 客户端在远端、核数充裕时，把 `IO_THREADS` 设为核数再压测，才有收益；
- 这套实现保留下来作为可配置能力，不改变默认路径的正确性和性能。

### 1.5 经验

- 线程池的收益取决于"任务粒度 / 同步成本"：本场景每轮只有几十微秒，通用
  任务队列的入队、互斥锁、任务 malloc 会吃掉全部收益；
- 只要执行必须串行，就只并行"纯函数"部分（recv + 解析），顺序由主线程的
  `fds[]` 决定，比"多线程执行 + 加锁"简单得多。

---

## 二、RocksDB 状态持久化

### 2.1 问题：AOF 命令日志的四个硬伤

旧实现把每条写命令的原始 RESP 追加到 `log/icr.aof`，重启时 mmap 后逐条回放。
实测和代码审计发现四个问题：

1. **从不 fsync**：写走 buffered write，进程崩溃不丢（page cache 还在），
   但主机掉电/内核崩溃会丢最多约 30 秒的脏页；
2. **崩溃尾部会永久截断恢复**：写到一半崩溃会留下半条 RESP；重放解析到
   不完整记录返回 0，回放直接 `break`，而服务继续在尾部 append，之后的数据
   永远恢复不了；日志没有 CRC，无法判断坏记录；
3. **没有 rewrite/轮转**：日志大小 = 历史写命令总量。重复 SET 同一个 key
   10 万次就占 10 万条记录，重启要回放 10 万条，恢复时间与"历史"而不是
   "当前数据量"成正比；
4. **RDB + AOF 双开时重复回放**：先加载 RDB 再全量回放 AOF，而 PUSH 不幂等，
   数据会重复，因此 AOF 一直不敢默认开。

结论：问题不在"追加"本身，而在**用命令历史表达当前状态**。

### 2.2 备选方案

| 方案 | 做法 | 优点 | 缺点 | 结论 |
|---|---|---|---|---|
| A. 修 AOF | appendfsync + BGREWRITEAOF + CRC + 尾部截断 | 无新依赖，纯 C，改动约 200 行 | 三件套都要自己写对；重写期间缓冲、双写、回滚容易出 bug | 备选 |
| B. RocksDB 当日志 | key=递增序号，value=命令；SAVE 后 DeleteRange 裁剪 | 保留命令回放语义，WAL/checksum 白送 | LSM 当 append log 用，写放大；仍需自己做快照+裁剪；收益主要来自"少写文件代码" | 放弃 |
| C. RocksDB 当状态库 | key=用户 key，value=最新值；启动全量遍历重建内存 | 重复 SET 天然去重；无需回放/重写；WAL+checksum+compaction 全托管 | 引入 C++ 依赖；磁盘写放大；内存仍全量 | **采用** |
| D. RocksDB 当唯一存储 | 去掉内存结构，读写全走 RocksDB | 内存可裁剪、容量大 | 读延迟上升，rbtree/skiplist/list 语义要重做 | 超出范围 |

选型依据：目标不是"更快的 AOF"，而是把持久化生命周期（崩溃一致性、去重、
空间回收、恢复上界）交给成熟引擎。方案 C 保留内存服务层，重启时只做一次
顺序扫描，改动集中在持久化层。

### 2.3 微基准（选型时的依据）

100 万条写命令、71 B/条、单线程、ext4；A 组是当时的 AOF 写路径，C 组是
RocksDB 状态写：

| 写法 | 吞吐 | 单条成本 |
|---|---:|---:|
| io_uring 每命令 submit（旧 AOF 路径） | 314k ops/s | 3.18 µs |
| RocksDB 逐条 Put，sync=false | 379k ops/s | 2.64 µs |
| RocksDB WriteBatch(100)，sync=false | **1.22M ops/s** | **0.82 µs** |
| RocksDB WriteBatch(100)，sync=true（组提交） | 237k ops/s | 4.2 µs |
| RocksDB 逐条 Put，sync=true（每条 fdatasync） | 3.3k ops/s | 300 µs |

补充：同一时期对比过 `writev` 与 io_uring——单文件小记录顺序追加时，
`writev` 约 0.06 µs/条；io_uring 一次 submit 带 256 个单-iovec 写请求时
约 1.97 µs/条（每个 SQE 仍是一个独立内核请求）。这说明旧 AOF 的瓶颈是
"每命令一个内核请求"，而不是"追加"这种形式。
最终选择 RocksDB 的核心原因是**可靠性**（fsync/checksum/尾部截断/去重），
不是吞吐；吞吐只要按命令数写、不做每条 fsync 就不会成为瓶颈。

### 2.4 实现细节

#### 2.4.1 数据模型：key 编码

RocksDB 里一个 key 对应内存里的一个"状态单元"：

```
key = type(1B) | klen(2B, 大端) | key [| pos(8B, 大端)]
```

| type | 结构 | value |
|---|---|---|
| 2 | rbtree | 原始值 |
| 3 | hash（主 KV：SET/GET/DEL/MOD/EXIST） | 原始值 |
| 4 | skiplist | 原始值 |
| 5 | list meta | 24 B：head/tail/len（小端） |
| 5 | list element | 元素原始字节 |

- 加 `klen` 是为了让 list 的 `meta + pos` 与普通 key 无歧义，同时让同一列表的
  元素在字典序上连续；
- 旧版本 type 1（array）在加载时并入 hash，兼容历史数据；旧 RDB 的 `array`
  段同样并入 hash。

#### 2.4.2 List：位置编码让"字典序 = 链表顺序"

- 新列表：`head=0, tail=-1, len=0`；
- `RPUSH`：`pos = ++tail`；`LPUSH`：`pos = --head`；
- `LPOP`：删 `head` 后 `head++`；`RPOP`：删 `tail` 后 `tail--`；
- 位置编码为 `(uint64_t)pos + 2^63` 的大端 8 字节，负位置排在正位置之前，
  字典序遍历就是 head → tail；
- 一次 push/pop 只改一个元素 + meta，用同一个 `WriteBatch` 原子提交，
  不重写整个列表。

#### 2.4.3 写路径：先改内存，再写状态，最后回包

```
命令解析 → 内存执行（hash_set/list_push/...）
        → kvs_rocks_set / kvs_rocks_del / kvs_rocks_list_push / pop
        → 回包
```

- 持久化在命令执行成功路径里同步完成（主线程串行，无并发问题）；
- 写失败时模块置失败标记，reactor 在回包前把响应改成 `-ERR persistence failed`，
  不会出现"内存改了、磁盘没落、却回 +OK"；
- `BLPOP/BRPOP` 在真正弹出后记录一次 pop；`FLUSHALL` 用
  `DeleteRange("", "\xff")` 清空整个 key 空间；
- 每条命令一次 RocksDB 写（list 用 batch），不为性能做跨命令攒批——当前
  网络路径下写成本不是瓶颈；需要时可以在事件循环末尾做组批。

#### 2.4.4 启动恢复：不回放命令

```
rocksdb_open()
  ├─ 重放 WAL（checksum 校验，尾部不完整记录自动截断）
  └─ 加载已有 SST
kvs_rocks_load_all()
  └─ 一次正向迭代：逻辑 key → 重建 hash/rbtree/skiplist/list
```

- iterator 返回的是"合并后的逻辑视图"：同一 key 的旧版本被 sequence 过滤，
  只返回最新值，不需要自己处理重复；
- list 的 meta 在元素前、元素按 pos 升序，因此逐个 RPUSH 即可还原顺序；
- 恢复时间只与"活 key 数"有关，与历史写命令数无关。

#### 2.4.5 SAVE 与 compaction

- `SAVE` 在 RocksDB 模式下会触发一次 `rocksdb_compact_range(NULL, NULL)`：
  flush memtable、合并各层、丢弃被覆盖的旧版本；
- 这是阻塞调用，几十 MB 数据耗时很短；数据更大时应改为后台触发，避免卡住
  事件循环；
- 不调用 compaction 时，旧版本也会被自动 compaction 慢慢回收，只是磁盘和
  扫描量下降得慢一些。

#### 2.4.6 同步策略

| `ROCKSDB_SYNC` | 行为 | 适用 |
|---|---|---|
| `no` | 不主动 fsync，依赖页缓存 | 只防进程崩溃 |
| `everysec`（默认） | 每秒 `flush_wal(sync=1)` 一次 | 掉电最多丢 1 秒 |
| `always` | 每条写 `sync=true` | 强持久化，约 3.3k ops/s |

#### 2.4.7 配置与调优

```conf
ENABLE_ROCKSDB_PERSIST yes
ROCKSDB_PATH "./log/rocksdb"
ROCKSDB_SYNC everysec
```

RocksDB 是唯一的增量持久化；RDB 仍保留，用于 `SAVE` 和主从全量同步。
4 vCPU 小机器上的参数：

- `max_background_jobs=2`：限制 compaction 线程，避免抢主循环 CPU；
- `write_buffer_size=64MB`、`max_write_buffer_number=3`；
- `max_open_files=256`、`keep_log_file_num=3`。

#### 2.4.8 代码结构

| 文件 | 作用 |
|---|---|
| `src/persist/kvs_rocksdb.c/.h` | 打开/关闭、key 编码、KV 与 list 写入、全量加载、FLUSHALL、compaction、失败标记 |
| `src/engine/kvstore.c` | 每条写命令成功后调用持久化接口 |
| `src/network/reactor.c` | 持久化失败时改回包；AOF 路径已移除 |
| `src/replication/master_service.c` | 启动时优先从 RocksDB 加载 |
| `src/persist/kvs_persist.c` | RDB 快照与复制表的命令应用（与 RocksDB 无关） |

### 2.5 效果

- 200k key × 128 B（约 36 MB 写入）：批量写入 0.88 s（约 22.6 万 ops/s，
  500 条一批）；
- `kill -9` 后重启：200k key **153 ms** 恢复，抽样值全部正确；
- 覆盖写 10 万 key 后 `SAVE`：磁盘 **78 MB → 6.4 MB**（compaction 丢弃旧版本）；
- `FLUSHALL` 后重启仍为空；list/rbtree/hash/skiplist 均能正确恢复；
- `FLUSHALL` 后 RSS：51.6 MB → 27.5 MB（jemalloc arena purge）；
- 1M 条记录冷开 + 全量遍历：0.34–0.48 s。

### 2.6 代价与边界

1. 内存仍保存全量数据（服务层），RocksDB 是 durable mirror；重启要全量扫回内存；
2. LSM 写放大：磁盘占用约为 AOF 的 1.0–1.35 倍（compaction 前可能更高）；
3. compaction 占 CPU/IO，4 vCPU 上必须限制后台线程数；
4. `SAVE` 的 compaction 目前是同步的，大数据量下会卡主循环；
5. 每条命令一次 RocksDB 写，`sync=always` 只有约 3.3k ops/s，强持久化要接受
   这个成本或改用组提交；
6. key 长度上限 64 KiB（`klen` 是 2 字节）。

### 2.7 验证

- `test/test_list_persist.py`：21/21（RDB 用例 + RocksDB 崩溃恢复 / FLUSHALL）；
- `test/test_list_acceptance.py`：69/69；
- 单元测试：`list-unit`、`repl-unit`、`repl-table-unit`；
- 手工：`kill -9`、RDB-only 恢复、1800 字节长 value、`HSET` 已下线等。

---

## 三、两个特性的协同

```
worker 线程：recv + RESP 解析（只读 socket，不碰数据结构）
      │ 解析结果写入每 worker 私有 batch
      ▼
主线程   ：按连接顺序执行命令
      ├─ 改内存结构（hash/rbtree/skiplist/list）
      ├─ 写 RocksDB（同步、单线程、顺序确定）
      └─ 写复制 backlog
      ▼
发送响应
```

- 顺序由主线程保证：同一连接的命令按接收顺序执行，RocksDB 的写入顺序与内存
  修改顺序一致；
- RocksDB 从不在 worker 线程里被调用，所以不需要任何锁；
- IO 线程池只影响延迟/吞吐，不影响持久化语义；关掉线程池（默认）时，
  所有路径退化为单线程，行为不变。

---

## 四、后续可做

1. RocksDB 写组批：事件循环末尾把本轮所有写合成一个 `WriteBatch`，
   `sync=always` 下可用组提交换吞吐；
2. `SAVE` compaction 移到后台线程，避免阻塞主循环；
3. 主从全量同步改用 RocksDB `Checkpoint`，替代 RDB 序列化；
4. 按 key 懒加载 + 淘汰，把"内存全量"改为"内存缓存"，进一步降低 RSS；
5. IO 线程池在远端客户端场景重新压测，给出按核数的推荐配置。
