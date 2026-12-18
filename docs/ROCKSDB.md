# RocksDB 持久化梳理

## 1. 定位

RocksDB 在本项目里承担 **状态持久化**，不是命令日志：

- 每条写命令在内存结构执行成功后，把 **这个 key 的最终状态** 写入 RocksDB；
- 同一个 key 反复 `SET/RSET/SKSET`，RocksDB 里只保留最新版本；
- 启动时 `rocksdb_open()` 自动重放 WAL，再全量遍历逻辑 key 重建内存结构，**不回放历史命令**；
- RDB 只用于 `SAVE` 和主从全量同步，不参与 RocksDB 开启时的启动恢复。

写路径由主线程串行调用，RocksDB 自己的 compaction 在后台线程。

## 2. 配置

`kvstore.yaml`：

```yaml
persistence:
  rocksdb: yes
  rocksdb_path: "./log/rocksdb"
  rocksdb_sync: everysec   # no | everysec | always
```

| 配置 | 含义 |
|---|---|
| `rocksdb` | 是否启用；关闭时所有 `kvs_rocks_*` 调用直接返回 0 |
| `rocksdb_path` | DB 目录；SST/WAL/MANIFEST 都在这里，相对路径按进程工作目录解析 |
| `rocksdb_sync` | `always`：每次写 fsync；`everysec`：写路径上最多每秒 `flush_wal(sync)` 一次；`no`：不主动 fsync，仅 close 时 flush |

`everysec` 没有独立定时线程：只有发生写操作时才会检查“距上次超过 1 秒”，然后 `rocksdb_flush_wal(..., 1)`。

## 3. 启动恢复流程

`master_service.c: start_master()`：

```text
if persistence.rocksdb == yes:
    kvs_rocks_init()          // open/create DB，自动重放 WAL
    kvs_rocks_load_all()      // 全量遍历，重建 hash/rbtree/skiplist/list
else if persistence.rdb == yes:
    加载 RDB 快照
```

`kvs_rocks_init()` 的关键 options：

- `create_if_missing = 1`
- `max_background_jobs = 2`
- `write_buffer_size = 64MB`
- `max_write_buffer_number = 3`
- `max_open_files = 256`
- `keep_log_file_num = 3`

`kvs_rocks_load_all()` 遍历整个 DB，按 key 首字节的 type 分发：

| type | 结构 |
|---:|---|
| 1 | 旧版 array，加载时并入 hash |
| 2 | rbtree |
| 3 | hash |
| 4 | skiplist |
| 5 | list（meta + 元素） |

## 4. Key / Value 编码

### 4.1 KV（hash / rbtree / skiplist）

```text
key   = type(1B) | klen(2B, big-endian) | key bytes
value = value bytes（原始字节，可为二进制）
```

- `klen` 最大 `65535`（2 字节）；
- 复用的全局缓冲：`g_kbuf` / `g_ebuf`，主线程串行写；
- SDS 改造后，key/value 都按显式长度写入，支持内嵌 `\0`。

### 4.2 List

List 用两类 key：

```text
meta key    = type(5) | klen(2B BE) | key
meta value  = head(8B LE) | tail(8B LE) | len(8B LE)   // 24B

element key = type(5) | klen(2B BE) | key | pos(8B BE)
element val = 元素原始字节
```

- `pos_encode` 给 `int64_t` 加 `0x8000000000000000` 后按大端写，保证字典序就是 head→tail；
- `LPUSH` 递减 `head`，`RPUSH` 递增 `tail`；
- push/pop 用 `WriteBatch` 一次提交“元素 + meta”，避免只写一半；
- 空列表删除 meta key。

当前 List 的 **RocksDB 路径仍按 C 字符串处理 key 和元素**（`strlen`），List 的二进制 key/value 还没有 SDS 化。

## 5. 写路径

### 5.1 KV

`SET/MOD/DEL/RSET/RMOD/RDEL/SKSET/SKMOD/SKDEL`：

1. 先改内存结构；
2. 再调用 `kvs_rocks_set_len()` / `kvs_rocks_del_len()`；
3. 写入失败只置 `g_failed=1`，**不回滚内存**。

`kvs_rocks_set_len` 只做单 key `rocksdb_put`，没有跨 key 批量。

### 5.2 List

`LPUSH/RPUSH/LPOP/RPOP`：

- 先改内存 list；
- 再 `kvs_rocks_list_push/pop`；
- 单次操作内的元素和 meta 用 `WriteBatch` 原子提交；
- 失败同样不回滚内存。

### 5.3 同步策略

- `always`：`rocksdb_writeoptions_set_sync(1)`，每次 put/delete/write 都 fsync；
- `everysec`：write options 不 sync，`kvs_rocks_tick()` 在写后最多每秒 `flush_wal(sync=1)`；
- `no`：不主动 flush，`kvs_rocks_close()` 时 `flush_wal(sync=1)`。

## 6. 错误处理

`g_failed` 是粘性标记，`kvs_rocks_take_error()` 读取并清除：

- 写失败 → `reactor` 在命令执行后把响应替换为 `-ERR persistence failed`；
- 但此时 **内存已经改了**，没有回滚；
- 另外 `need_repl` 标志没有被清除，复制 backlog 仍可能追加这条命令，存在“本地写失败但复制出去”的风险。

## 7. SAVE / FLUSHALL / 关闭

- `SAVE`：
  - 如果 RDB 开启，写 RDB 快照；
  - 不触发 RocksDB compaction，旧版本交给 RocksDB 后台自动回收。
- `FLUSHALL`：
  - 清空内存结构；
  - `kvs_rocks_flushall()` 用 `DeleteRange("", "\xff")` 清空整个 key 空间；
  - 进入复制 backlog。
- `kvs_rocks_close()`：
  - `flush_wal(sync=1)`；
  - `rocksdb_close()`；
  - 释放 options / writeoptions / readoptions。

## 8. 与 RDB、复制的关系

- RocksDB 开启时，启动以 RocksDB 为准，RDB 不参与启动恢复；
- RDB 仍用于：`SAVE`、主从全量同步；
- 默认配置两者都开：**RocksDB 负责启动恢复，RDB 负责快照/全量同步**；
- 从节点模式在配置解析末尾强制关闭 RDB 和 RocksDB；
- 增量复制走 eBPF 转发的原始命令，不经过 RocksDB；从节点按命令重建内存。

## 9. 已知限制/风险

1. **内存先改、RocksDB 后写**：写失败不回滚，客户端收到错误但内存已变。
2. **持久化失败仍可能进复制 backlog**：`need_repl` 未清除。
3. **`load_all()` 返回值被忽略**：iterator 创建失败返回 -1，但 `start_master()` 不检查，可能以空库启动。
4. **部分加载**：加载中 malloc 失败会 `break`，已加载部分保留，函数仍返回 0。
5. **`everysec` 不是严格 1 秒定时**：只有写操作触发 tick；空闲时不会主动 flush。
6. **List 仍是非二进制安全路径**：RocksDB list key/元素用 `strlen`。
7. **List 与 KV 的跨结构操作不是全局事务**；单结构单次 push/pop 内部是批量的。
8. **key 上限 65535**（2 字节长度）；超长 key 直接置失败。

## 10. 代码入口

| 位置 | 作用 |
|---|---|
| `src/persist/kvs_rocksdb.c/.h` | 全部 RocksDB 封装 |
| `kvs_rocks_init/close` | 打开/关闭、sync 选项 |
| `kvs_rocks_set_len/del_len` | KV 写入/删除 |
| `kvs_rocks_list_push/pop` | List 批量写 |
| `kvs_rocks_load_all` | 启动全量重建 |
| `kvs_rocks_flushall` | FLUSHALL 清空 |
| `kvstore.c` | 各命令调用上述接口 |
| `master_service.c` | 启动时 init/load |
| `main.c` | 退出时 close |

## 11. 排查

```bash
# 当前路径和文件
grep -A3 '^persistence:' kvstore.yaml
readlink /proc/$(pgrep -x kvstore)/cwd
ls -lah ./log/rocksdb

# 找 SST
find ./log/rocksdb -maxdepth 2 -name '*.sst' -ls

# RocksDB 自己的日志
tail -50 ./log/rocksdb/LOG

# 确认是否加载成功
grep 'State loaded from RocksDB' test/run/server.log
```
