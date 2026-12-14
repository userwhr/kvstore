# List 数据结构与队列命令

FEAT-001 新增第 5 种数据结构 **List**：`哈希索引 + 双向链表`，用于「多 worker 抢任务、
FIFO 执行、无任务时不空转」的队列场景，可直接被 `redis-cli` 使用。

## 命令一览

| 命令 | 说明 | 复杂度 |
|---|---|---|
| `LPUSH key element [element ...]` | 头部插入，返回新长度 | O(1)/元素 |
| `RPUSH key element [element ...]` | 尾部插入，返回新长度 | O(1)/元素 |
| `LPOP key` | 头部弹出，空返回 nil | O(1) |
| `RPOP key` | 尾部弹出，空返回 nil | O(1) |
| `BLPOP key [key ...] timeout` | 头部弹出，无数据则阻塞 | O(1) |
| `BRPOP key [key ...] timeout` | 尾部弹出，无数据则阻塞 | O(1) |
| `LLEN key` | 列表长度 | O(1) |
| `LRANGE key start stop` | 范围查询，支持负索引 | O(返回元素数) |

## 使用示例

```bash
# 生产者
127.0.0.1:6379> RPUSH jobs t1 t2 t3
(integer) 3
127.0.0.1:6379> LRANGE jobs 0 -1
1) "t1"
2) "t2"
3) "t3"

# LPUSH 逐个头插：LPUSH k a b c => c b a
127.0.0.1:6379> LPUSH jobs hi
(integer) 4
127.0.0.1:6379> LRANGE jobs 0 -1
1) "hi"
2) "t1"
3) "t2"
4) "t3"

# 消费者（无任务时阻塞，timeout=0 表示永久阻塞）
127.0.0.1:6379> BLPOP jobs 5
1) "jobs"
2) "hi"
127.0.0.1:6379> BRPOP jobs 1
1) "jobs"
2) "t3"

# 超时返回 nil 数组（空 key 才会超时）
127.0.0.1:6379> BLPOP empty_jobs 1
(nil)
```

## 阻塞模型（BLPOP/BRPOP）

单线程 reactor 内实现，**不阻塞线程，只挂起连接**：

- 等待者按**阻塞先后**（FIFO）挂在全局链表上；push 成功后由事件循环统一唤醒，
  保证「先阻塞者先被服务」，多 key 时按**参数顺序**选择第一个非空列表；
- `epoll_wait` 的超时取「最近 deadline - now」（毫秒级，兜底 1000ms），
  因此超时精度不劣于 ±100ms，且空闲等待时进程不空转（CPU < 1%）；
- 阻塞期间不写任何响应、不解析该连接后续命令（pipeline 顺序保持），
  数据先留在接收缓冲区，解除阻塞后继续处理；
- 连接断开（EOF/RDHUP）时自动从等待链表摘除并释放 key 拷贝，不泄漏、不误唤醒。

## 持久化与复制

- **RocksDB 状态持久化（默认开启）**：每个写命令在内存执行成功后按 key 写入 RocksDB
  （编码 `type|klen|key[|pos]`），重复 `SET` 同一 key 只保留最新版本，不再按历史命令
  堆积；启动时 `rocksdb_open()` 自动重放 WAL，再全量遍历逻辑 key 重建内存结构，
  **不回放命令**。`SAVE` 会顺带触发一次全量 compaction 回收被覆盖的旧版本；
  `ROCKSDB_SYNC` 支持 `no / everysec / always`，默认 `everysec`。RocksDB 与内存结构是
  「durable mirror + 内存服务层」的关系。
- **RDB 全量快照**：用于 `SAVE`、退出落盘和主从全量同步；`list` 段格式为
  `[4B klen][4B 元素个数][key][4B elen][elem]...`，元素按 head → tail 顺序写入，
  恢复时追加到尾部，顺序完整；
- **FLUSHALL** 释放全部链表节点与索引，同时清空 RocksDB 状态库（DeleteRange）；
  **DBCOUNT** 输出 `rbtree:<n> hash:<n> skiplist:<n> list:<n> total:<n>`；
- **主从**：全量同步走 RDB（含 list 段）；增量同步由 eBPF forwarder 按写命令白名单
  转发，8 条 list 命令已加入白名单；从节点上来自 Master 的复制连接遇到 BLPOP
  **不会阻塞**（避免复制流停摆；客户端直连从节点的 BLPOP 仍可正常阻塞）。

## 兼容性说明与已知差异

1. **key 命名空间独立**：`SET k v` 与 `LPUSH k a` 可以共存（沿用现有每种结构独立
   命名空间的设计），而 Redis 会报 `WRONGTYPE`；
2. **单条命令元素 / key 上限 18**（受 `tokens[20]` 解析上限约束），超出返回
   `-ERR too many arguments`，需要拆成多条命令；Redis 上限为 1024×1024；
3. 不支持 `LPOP/RPOP key count`（Redis 6.2+）、`LINDEX/LSET/LINSERT/LREM/LTRIM`、
   `LMOVE/RPOPLPUSH/BLMOVE/BRPOPLPUSH`、`LMPOP/BLMPOP`；
4. `LRANGE` 单次响应受连接发送缓冲区剩余空间限制（约 4~9KB），超出时只返回能放下的
   前缀（返回的 `*count` 仍然合法），请用 `start/stop` 分批读取；
5. 启动时以 RocksDB 为准；RDB 只用于 `SAVE` 和主从全量同步，不再参与启动恢复
   （旧版本遗留的 AOF 文件不会再被读取，可以删除）；
6. `FLUSHALL` 会同时清空 RocksDB 状态库，重启不会复活已删除数据；
7. 主从复制走「XDP 抓包 + eBPF forwarder 转发原始命令」：`LPUSH/RPUSH/LPOP/RPOP`
   以及「有数据时立即返回的 BLPOP/BRPOP」可正常同步；但当 `BLPOP/BRPOP` 在 Master
   上真阻塞、随后被 PUSH 唤醒时，从节点只会应用那条 PUSH，**不会同步唤醒时的这次弹出**，
   因此该场景下主从可能短暂不一致。需要严格一致的场景建议用 `RPUSH` + 轮询 `LPOP`，
   或在后续版本为「唤醒弹出」补发一条复制的 `LPOP`。

## 配置项

```conf
# kvstore.yaml
structures:
  list: yes   # 默认开启；关闭后 list 命令返回 -ERR list storage is disabled
```

## 测试与压测

```bash
make list-unit        # list.c 单元测试（100 万次 push/pop）
make list-unit-asan   # 同上，ASAN + LeakSanitizer 无泄漏
make test-list        # 一键验收：功能/并发/阻塞 + RDB/RocksDB 持久化 + Redis 差分
python3 test/test_list_acceptance.py 6390   # 也可对已启动的服务单独跑
```

`test/test_list_vs_redis.py` 会把同一串命令分别发给 kvstore 与本机真实的
`redis-server`（8.x）逐条比对响应；本机实测 52 条用例全部一致（仅按附录差异
排除了 `LPOP count`、`DBCOUNT` 等命令）。

本机（4 vCPU 共享虚拟机，单连接、无 pipeline，`redis-benchmark -n 200000`）实测：

| 指标 | 结果 |
|---|---|
| SET 基线 / LPUSH / RPUSH | 18.5k / 18.2k（98%）/ 18.3k rps |
| LPOP / RPOP | 18.3k / 18.4k rps |
| Pipeline（LPUSH，P=10 / P=100） | 185k / 1.23M rps |
| p50 延迟 | 0.047 ms |
| p99 延迟 | 0.079 ~ 0.127 ms（随宿主机调度抖动；安静时 0.079ms） |
| 唤醒延迟（push → BLPOP 收到响应） | p50 0.12ms，p99 0.21ms，max 0.27ms |
| 空闲阻塞 CPU | 0.000%（目标 < 1%） |
| 100 万元素（32B）内存 | RSS 增量 77.6 MB，81.4 B/元素（目标 < 120MB） |
| 全部弹出后 RSS | 回落到 8.6 MB（jemalloc 归还） |
| 并发 exactly-once | 10 消费者 × BRPOP × 10000 任务，0 重复 0 丢失 |

> 说明：LPUSH 吞吐约为 SET 的 98%~100%，满足「≥ SET 的 80%」；p99 受共享 VM 的
> 宿主机调度影响会有波动（本机偶见 10ms+ 的 max 尖刺，与 SET/GET 基线一致，
> 说明不是 List 路径引入的开销）。
