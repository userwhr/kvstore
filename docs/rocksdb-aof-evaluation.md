# AOF 现状评估 & RocksDB 承接方案

> 结论先行：**技术上可行，而且这台机器上已经装好 RocksDB 9.10 + C API + 开发头文件**。
> 但"用 RocksDB 承接 AOF"有三种截然不同的做法，收益和代价差很多：
> 只把文件层换成 RocksDB 的 `Put` 是最不划算的一种。
> 本文先盘点现有 AOF 的硬伤，再给压测数据，最后给三种承接方案和推荐路径。

---

## 1. 现有 AOF 实现盘点

### 1.1 写入路径

```
reactor 主循环
  └─ execute_one_cmd()                       src/reactor.c:492
       ├─ kvs_aof_prelog(tokens, argc, msg)  src/kvstore.c:349
       │    ├─ cmdNeedsAof()/cmdAofArityOk() 过滤            src/kvstore.c:290,315
       │    ├─ malloc 拷贝整条原始 RESP 报文
       │    ├─ uringAsyncWrite(Icr_log->file_fd, ...)        src/kvstore.c:369
       │    └─ uringFlush()  ← 每条命令一次 io_uring_enter   src/kvstore.c:376
       ├─ kvs_filter_protocol()  ← 真正改内存
       └─ 兜底：预写失败时执行后再写一次                     src/reactor.c:506
```

- 文件在 `fcInit()` 里以 `O_RDWR|O_CREAT|O_APPEND` 打开：`src/kvs_persist.c:75`
- 记录格式就是**原始客户端 RESP 报文**（文本），没有长度前缀、没有 CRC/checksum
- `BLPOP/BRPOP` 不能回放（会再次阻塞），执行后改写成 `LPOP/RPOP` 再写：`src/reactor.c:256`、`src/kvstore.c:919`

### 1.2 恢复路径

```
start_master()                                   src/master_service.c:15
  ├─ enable_full_persist  → fcInit + mmap + snapshot_restore_from_mmap()   :18
  └─ enable_incremental_persist → fcInit + mmap + AOF_commands_from_mmap() :32
        └─ 逐条 parseRespKvOnePass() → mmapProtocal() → array_set/hash_set/...
```

- `mmap` 只用于启动期读取，映射大小在打开时由 `fstat` 固定：`src/kvs_persist.c:104`
- 默认关闭：`ENABLE_INCREMENTAL_PERSIST no`（`kvstore.conf:3`，`src/config.c:114`）

### 1.3 现存问题（按严重度）

| # | 问题 | 位置 | 后果 |
|---|------|------|------|
| P0-1 | **从不 fsync**：`uringAsyncFsync()` 写了但全仓库没有调用点 | `src/io_uringTodesk.c:57` | 进程崩溃能活（页缓存还在），**掉电/宿主机崩溃丢数据**；README 里 "AOF 开启 -7.6%" 其实是"写页缓存"的代价 |
| P0-2 | **崩溃后半条记录会永久截断恢复**：解析到不完整记录返回 `0`，重放直接 `break` | `src/kvs_persist.c:306`，`src/resp.c:406-437` | 重启后日志尾部残留半条报文；服务继续 `O_APPEND` 往后写 → 下次重启重放到断点就停，**断点之后所有已确认写入静默丢失**，且没有 CRC 能判断是坏记录 |
| P0-3 | **没有 rewrite/轮转**：没有 `BGREWRITEAOF`，也没有截断逻辑 | 全仓库 | 日志大小 = 历史写总量；重启时间是 O(历史写量) 而不是 O(活数据量)。跑一天 1000 万次 SET，重启就要重放 1000 万条 |
| P1-4 | **RDB + AOF 同时开时重复回放**：先加载 RDB，再从 AOF 第一条开始全量重放；`PUSH` 非幂等 | `src/master_service.c:18-37`，README 226 行已注明 | list 数据重复；这也是 AOF 不敢默认开的原因之一 |
| P2-5 | **回放错误被忽略**：`AOF_commands_from_mmap()` 返回 `-1` 时调用方不检查 | `src/master_service.c:36` | 日志格式错误时带病启动，数据静默缺失 |
| P2-6 | `mmap` + 自研 RESP 解析，每条命令 3~4 次 `tokenPoolAlloc/malloc` | `src/kvs_persist.c:315-324` | 100 万条回放要多花几百毫秒到 1 秒的纯分配/解析成本 |

**这 6 条里，P0-1/P0-2/P0-3 正是 RocksDB 的 WAL + compaction + checksum 天然解决的。**

---

## 2. 压测：现有 AOF 路径 vs RocksDB

### 2.1 环境

- Ubuntu 25.10，4 vCPU，7.2 GiB，ext4（LVM，真实块设备，非 tmpfs）
- gcc 15.2，RocksDB 9.10（`librocksdb-dev`，C API，so 12 MB）
- 单线程、无网络：1,000,000 条写命令，key `key:%08d`（12 B），value 32 B
- AOF 记录（RESP `SET`）实测 **71 B/条**，文件 68 MB
- RocksDB：16 B 大端序号 key + 71 B 记录值，逻辑 87 B/条
- 压测程序：`/home/wanghuiran/kvbench/bench_aof_vs_rocksdb.c`

### 2.2 结果

只看最基础的三个数（同机、100 万条、71 B/条、单线程、无网络）：

| 方案 | 吞吐 | 单条成本 |
|------|-----:|---------:|
| 现有 AOF（io_uring 每命令 submit） | 314k ops/s | 3.18 µs |
| RocksDB 逐条 `Put` | 379k ops/s | 2.64 µs |
| RocksDB `WriteBatch(100)`（每轮事件循环一批） | 1.22M ops/s | 0.82 µs |

**基础层面 RocksDB 不比现有 AOF 慢；按事件循环组批后快约 4 倍。**
这个对比只说明"换过去不会掉吞吐"，真正的收益在可靠性和重启时间，见下表的 fsync / 冷启动两行。

完整场景：

| 场景 | 吞吐 (ops/s) | 单条成本 | 100 万条耗时 | 落盘体积 |
|------|-------------:|---------:|-------------:|---------:|
| A. `write()` 追加，无 fsync（理论上限） | 1,094,245 | 0.91 µs | 914 ms | 68 MB |
| **B. io_uring 每命令 submit（= 现有 AOF 路径）** | **314,497** | **3.18 µs** | **3,180 ms** | 68 MB |
| C. io_uring 每 256 条 submit（每条仍 malloc） | 485,109 | 2.06 µs | 2,061 ms | 68 MB |
| D. RocksDB `Put` 逐条，`sync=false` | 378,630 | 2.64 µs | 2,641 ms | 91 MB |
| E. RocksDB `WriteBatch(100)`，`sync=false` | **1,221,510** | **0.82 µs** | **819 ms** | 83 MB |
| F. RocksDB `WriteBatch(100)`，`sync=true`（组提交 + fdatasync） | 237,193 | 4.2 µs | 4,216 ms | 83 MB |
| G. RocksDB `Put` 逐条，`sync=true`（5 万条） | 3,331 | 300 µs | 15.0 s | 5 MB |
| H. RocksDB 冷启动：open + 全量遍历 100 万条 | — | — | **343~478 ms**（峰值 RSS 48 MB） | — |

### 2.3 怎么读这组数

1. **逐条 RocksDB Put 并不比现有 AOF 路径慢**（379k vs 314k）。原因不是 RocksDB 快，而是现有路径每条命令一次 `io_uring_enter` + 一次 `malloc` + CQE 回收，成本已经被放大到 3.2 µs。RocksDB 的 WAL 是进程内缓冲、按需 write，反而省掉每命令一次系统调用。
2. **一旦按事件循环组批**，RocksDB（E，0.82 µs/条）比现有 AOF 路径快 4 倍；纯 `write()` 的上限（A，0.91 µs/条）也在同一量级。
3. **要求每条命令真下盘，只有 3.3k ops/s**（G）。想兼顾持久化和吞吐必须组提交：`WriteBatch(100) + sync=true` 仍有 **237k ops/s**（F），远超你们单连接 2k、也接近 pipeline=160 的 305k。
4. 冷启动 100 万条 **0.35~0.48 s**，且只与**活数据量**有关；AOF 的重放时间与**历史写总量**有关，没有上限。
5. 磁盘占用 RocksDB 是 AOF 的 **1.0~1.35 倍**（写完后 83~91 MB；clean 重开后压缩到 52 MB），不是问题。

> 注意：这是单机单线程微基准，不含网络和 RESP 解析；C 组每条记录有 `malloc` 噪声，所以 485k 低于 A 的 1.09M 属于实现问题，不是 io_uring 的上限。结论看**量级对比**，不要抠小数点。

---

## 3. 三种承接方式

### 方案 A：RocksDB 作为"命令日志"（推荐第一步）

把 `log/icr.aof` 换成一个 RocksDB 实例，AOF 的语义（WAL-before-apply + 顺序重放）原样保留：

```
CF "log":  key = 8B 大端单调 seq
           value = 二进制命令记录： opcode(1B) | argc(2B) | {len(2B)|bytes}*
CF "meta": key = "snap_seq" → 最近一次 SAVE 覆盖到的 seq
```

- **写**：每个事件循环轮次攒一个 `WriteBatch`，轮末 `rocksdb_write()`；`sync` 三档配置
  （`no` / `everysec`（定时 `rocksdb_flush_wal(db,1)`）/ `always`），对应 Redis 的 `appendfsync`
- **恢复**：`rocksdb_open()` 自动回放 WAL，并**截断不完整尾记录**（checksum 校验）→ 加载 RDB 快照 → 从 `snap_seq+1` 开始迭代 `log` CF，逐条喂给现有 `mmapProtocal()`
- **裁剪**：`SAVE` 成功后写 `meta.snap_seq`，再 `DeleteRange(log, 0, snap_seq)` + 后台 `CompactRange`。回放窗口从"全部历史"变成"上次 SAVE 之后的增量"
- **可删除**：`fcInit/map_file_to_struct/AOF_commands_from_mmap` 里与 AOF 相关的部分、mmap 映射、RESP 日志解析

改动量：新增 `src/kvs_rocksdb.c`（约 300~400 行）+ 改 `kvs_aof_prelog()`、`start_master()`、`SAVE` 分支 + makefile 加 `-lrocksdb`。
建议工作量：**2~3 天**（含 kill -9 恢复测试）。

收益：一次性消掉 P0-1/2/3 和 P2-5/6；`FLUSHALL` 也终于能进日志（你们现在 AOF 不写 FLUSHALL，README 227 行让人手工删文件）。
代价：C++ 依赖、磁盘 1.3 倍、仍需保留 SAVE + trim 逻辑。

### 方案 B：RocksDB 作为"状态存储"（终态）

不再记命令，直接记**最终状态**：

```
a:<key> -> value        r:<key> -> value        h:<key> -> value
s:<key> -> value        l:<key> -> meta{head,tail,len}
le:<key>:<8B 有序 seq> -> element
```

- **写**：执行成功后，把"状态增量"写进 `WriteBatch`（组提交同上），**写完再回包**
- **恢复**：全量迭代重建内存结构，**没有命令回放，也就没有 rewrite/裁剪**；重启时间 = 活数据量
- **内存**：仍然全量驻留（读路径不动），RocksDB 只当"durable mirror"；额外 RSS 约 150~250 MB
- **复制**：全量同步可以改用 `Checkpoint` 生成一致快照（但 RDMA 现在传单文件，需要打包或保留 RDB 序列化专门给复制用）
- **BLPOP 改写逻辑可以删掉**（不再回放命令），list 的 head/tail 元数据 + 元素 key 天然支持 O(1) push/pop

改动量：每种结构一套编解码 + 加载器 + list 编码 + 写路径改造。
建议工作量：**1.5~2 周**（含主从同步回归）。

收益：AOF/RDB/rewrite 三块代码全部消失，崩溃恢复由 LSM 保证，重启时间有界且与历史无关。
代价：编码复杂度、list 语义要重新设计、内存占用略增、写路径变成"内存 + RocksDB"双写。

### 方案 C：不引入 RocksDB，按 Redis 的三件套补齐 AOF（对照组）

如果目标是"保持纯 C、少依赖"，RocksDB 并不是唯一答案。150~250 行就能补上：

1. `appendfsync` 三档：定时 `uringAsyncFsync(Icr_log->file_fd, ...)`（函数已经写好了，只是没人调）
2. `BGREWRITEAOF`：遍历内存导出成一批 `SET/RPUSH` 写成新文件，`rename()` 原子替换；重写期间的写入用"重写缓冲区"补写
3. 启动时扫描尾部：解析到不完整记录就 `ftruncate()`，并给每条记录加 4B CRC32

收益：无新依赖，AOF 语义完整；代价：这些都是存储引擎里最容易写错的部分，需要自己维护和测试。

> 参考：Redis 的 AOF 就是 `appendfsync` + `BGREWRITEAOF` + `aof-load-truncated`，三件事缺一不可。

---

## 4. 推荐

**如果这个项目的目标是"把持久化这摊事交给成熟引擎、少写容易出错的代码"——用 RocksDB，走方案 A，再视需要演进到 B。**

理由：
- 方案 A 保留了你们刚修好的 **WAL-before-apply** 语义（`203bda2 fix: write AOF before mutating the store`），改动集中在持久化层，不动存储引擎和协议；
- 实测写入成本不升反降（3.18 µs → 0.82 µs/条，组批后），而持久化能力从"页缓存级"提升到"可选每条 fdatasync"；
- 崩溃安全、尾部截断、checksum、顺序保证都是白送的，正好是 P0 的三条。

**如果项目的卖点是"纯 C 手写存储引擎"——不要引入 RocksDB，走方案 C。** 为一条只追加、只顺序读的日志引入 LSM，属于用错工具：LSM 是为随机点查/范围查 + 覆盖写设计的，拿它当 append log 要额外付写放大和 compaction 的 CPU，收益只是省掉自己写 WAL 的功夫。

**不建议的做法**：保持现有"每条命令 `Put` 一次"的写法直接替换 AOF 文件。它只解决了 P0-1/2，P0-3（无限增长）和 P1-4（快照重复回放）还在，而且把一次 `write()` 换成了 LSM 写入路径。

---

## 5. 方案 A 落地清单（按顺序）

1. **构建**：makefile 链接加 `-lrocksdb`；新增 `src/kvs_rocksdb.c` + `include/kvs_rocksdb.h`；C 代码直接用 `rocksdb/c.h`（已有 `extern "C"`，gcc 链接 C++ 共享库无需额外处理）
2. **打开**：`ROCKSDB_PATH`（默认 `./log/rocksdb`）、`WAL_DIR` 可选独立盘、`AOF_SYNC=no|everysec|always`；4 vCPU 上把 `max_background_jobs` 压到 2，避免 compaction 抢事件循环的 CPU
3. **写**：`kvs_aof_prelog()` 改成"分配 seq → `rocksdb_writebatch_put_cf(log, seq, record)`"，轮末在 `reactor.c:1187` 附近统一 `rocksdb_write()`；`sync=always` 时在 write 后 `rocksdb_flush_wal()`（`everysec` 用定时器）
4. **恢复**：`start_master()` 里 `rocksdb_open()` → 读 `meta.snap_seq` → RDB 加载 → 从 `snap_seq` 之后迭代 → `mmapProtocal()` 复用现有执行逻辑（不再解析 RESP 日志）
5. **裁剪**：`SAVE` 成功后更新 `snap_seq` + `DeleteRange` + `CompactRange`（放到后台线程/`SAVE` 之后，别在主循环里同步做）
6. **BLPOP**：保留 `aof_write_rewritten()` 的 LPOP/RPOP 改写
7. **FLUSHALL**：写一条 FLUSHALL 记录（`mmapProtocal` 已支持），或直接 trim + 重建快照
8. **配置默认值**：`ENABLE_INCREMENTAL_PERSIST` 可以保持默认关，但打开后行为要可预期
9. **测试**：
   - `kill -9` 在写中途，重启后数据完整、无半条记录残留
   - 手工把日志文件尾部截断 10 字节，重启不丢断点之前的数据
   - 100 万条 AOF 重启计时（对照现在的 mmap 重放）
   - `pipeline=160` 下开启 AOF 的 QPS 对比（现在理论上限被 3.2 µs/条卡住）

---

## 6. 坑

- **C++ 依赖**：`librocksdb.so` 自带 `libstdc++` 依赖，gcc 链接没问题；但打包部署要带上 so（12 MB）
- **CPU**：compaction 后台线程默认会吃满核；4 vCPU 上务必限 `max_background_jobs`，必要时加 `rate_limiter`
- **内存**：memtable + block cache 要显式设上限（例如 write buffer 64 MB × 3、block cache 64 MB），否则 RSS 不可控；你们已有 jemalloc，注意别和 RocksDB 自己的 arena 调参打架
- **WAL 与数据同盘**：WAL 顺序写、SST 随机写，条件允许把 `wal_dir` 放独立盘
- **复制 backlog 不要混用**：复制走 `repl_backlog`，RocksDB 日志是本地恢复用的，两者生命周期不同，别互相替代
- **不要开 `disableWAL`**：那就等于把持久化又扔了
- **RDB 与 RocksDB 日志的边界**：`snap_seq` 必须和 RDB 文件"同一时刻"，否则会漏/重放；建议把 `snap_seq` 写进 RDB 文件头，而不是单独存 meta（避免两个文件不同步）
- **DeleteRange 不是立刻回收空间**：要等 compaction；短时间磁盘会先涨后降，监控留余量
- **主从全量同步**：如果以后删掉 RDB，`Checkpoint` 产出的是目录，RDMA 那边要改成分发多文件或打包

---

## 7. 附：复现压测

```bash
# 依赖：librocksdb-dev、liburing-dev
gcc -O2 -o bench_aof_vs_rocksdb bench_aof_vs_rocksdb.c \
    -luring -lrocksdb -lpthread -ldl -lm -lz -lbz2 -lsnappy -llz4 -lzstd

./bench_aof_vs_rocksdb ./data A       # 纯 write 上限
./bench_aof_vs_rocksdb ./data B       # 现有 AOF 路径（io_uring 每命令 submit）
./bench_aof_vs_rocksdb ./data D       # RocksDB 逐条 Put
./bench_aof_vs_rocksdb ./data E       # RocksDB WriteBatch(100)
./bench_aof_vs_rocksdb ./data F       # RocksDB WriteBatch(100) + sync
./bench_aof_vs_rocksdb ./data G       # RocksDB 逐条 Put + sync（慢，5 万条）
./bench_aof_vs_rocksdb ./data H       # 冷启动 + 全量遍历
```

源码在 `/home/wanghuiran/kvbench/bench_aof_vs_rocksdb.c`（未放进仓库，避免污染）。
