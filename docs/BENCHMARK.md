# 性能测试

## 环境

- 4 vCPU 共享虚拟机，`redis-benchmark` 客户端与服务同机；
- kvstore：当前 master 构建，`IO_THREADS=1`，RDB/RocksDB 关闭，`MAX_BULK_LEN=16mb`；
- Redis 8.0.2：`save ""`、`appendonly no`；
- `redis-benchmark 8.0.2`。

## 方法

- 预填 100,000 个 key（`key:%012d`，value 16B），避免 GET 未命中产生 `-KEY NO EXIST`；
- 每个场景先预热 1 轮，再测 3 轮，取中位数；
- 命令模板：

```bash
redis-benchmark -h 127.0.0.1 -p <port> \
  -t set,get -d 16 -r 100000 -q \
  -c <clients> -P <pipeline> -n <requests>
```

| 场景 | clients | pipeline | requests |
|---|---:|---:|---:|
| c1 / P1 | 1 | 1 | 20,000 |
| c30 / P1 | 30 | 1 | 100,000 |
| c30 / P16 | 30 | 16 | 500,000 |
| c10 / P160 | 10 | 160 | 1,000,000 |

## 结果

3 轮中位数，QPS：

| 场景 | kvstore SET | kvstore GET | Redis 8.0.2 SET | Redis 8.0.2 GET |
|---|---:|---:|---:|---:|
| c1 / P1 | 5,940 | 5,851 | 5,678 | 5,812 |
| c30 / P1 | 88,574 | 93,284 | 95,602 | 98,522 |
| c30 / P16 | 1,190,476 | 1,108,648 | 1,033,058 | 1,116,071 |
| c10 / P160 | 2,444,988 | 2,132,196 | 1,934,236 | 2,136,752 |

共享虚拟机存在约 ±10% 的抖动，以上数据仅代表本次测试环境。
