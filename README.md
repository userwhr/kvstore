# KVStore

用 C 语言编写的高性能键值存储引擎，兼容 Redis RESP 协议。

> 性能数据：[最新 QPS](#性能测试) · [完整测试说明](docs/BENCHMARK.md)

## 特性

- **数据结构**：哈希表（主 KV）+ 红黑树 + 跳表 + 列表（List）
- **高性能 Reactor**：epoll 事件循环 + io_uring 异步 I/O
- **Redis 兼容**：完整 RESP 协议，可直接用 `redis-cli` 连接
- **持久化**：RocksDB 状态持久化 + RDB 快照
- **主从复制**：RDMA 全量同步 + eBPF/XDP 增量同步
- **Pipeline**：批量命令执行
- **大 key / 大 value**：默认单条命令/响应上限 16MB，`MAX_BULK_LEN` 可调；大 bulk 精确读取 + 零拷贝解析
- **可观测性**：启动横幅、Boot ID、结构化启动/退出日志
- **内存优化**：jemalloc + FLUSHALL 时 arena purge

## 支持的命令

| 类别 | 命令 |
|------|------|
| **主 KV（hash）** | `SET`, `GET`, `DEL`, `MOD`, `EXIST` |
| **红黑树** | `RSET`, `RGET`, `RDEL`, `RMOD`, `REXIST` |
| **跳表** | `SKSET`, `SKGET`, `SKDEL`, `SKMOD`, `SKEXIST` |
| **列表/队列** | `LPUSH`, `RPUSH`, `LPOP`, `RPOP`, `BLPOP`, `BRPOP`, `LLEN`, `LRANGE` |
| **工具命令** | `SAVE`, `FLUSHALL`, `DBCOUNT`, `ECHO`, `COMMAND`, `SYNC` |

## 快速开始

### 依赖

```bash
sudo apt-get update
sudo apt-get install -y build-essential clang llvm \
    liburing-dev libibverbs-dev librdmacm-dev \
    libbpf-dev libelf-dev zlib1g-dev \
    libjemalloc-dev librocksdb-dev libhiredis-dev
```

需要 Linux 内核 >= 5.1、GCC >= 9，eBPF 部分需要 Clang/LLVM。

### 编译

```bash
mkdir -p build log
make
```

其他目标：`make debug`、`make nojemalloc`、`make bench`、`make test`。

### 启动

```bash
./kvstore
redis-cli -p 6379 ping
```

默认读取当前目录的 `kvstore.yaml`。

### Docker

`docker/` 目录提供 `Dockerfile`、`docker-compose.yml` 和 `Dockerfile.dockerignore`，构建上下文是仓库根目录。镜像内已包含 `kvstore.yaml`，数据目录 `/app/log`（RocksDB + RDB）挂载到命名卷 `kvstore-data`。

```bash
docker compose -f docker/docker-compose.yml up -d --build
docker compose -f docker/docker-compose.yml ps
docker compose -f docker/docker-compose.yml logs -f kvstore
redis-cli -p 6379 PING
docker compose -f docker/docker-compose.yml down
```

- `docker compose down` 不会删除数据；需要清空时加 `-v`。
- 默认把容器 6379 映射到宿主机 6379；只允许本机访问时改成 `127.0.0.1:6379:6379`。
- 启动前确保宿主机 6379 没有被其他 KVStore 占用。
- 容器需要 io_uring，compose 已设置 `seccomp:unconfined`。
- `Dockerfile.dockerignore` 依赖 BuildKit（Docker 23+ 默认启用）。
- 也可以使用 `make docker-up` / `make docker-down`。

也可以单独构建并运行：

```bash
docker build -f docker/Dockerfile -t kvstore:local .
docker run -d --name kvstore \
    --restart unless-stopped \
    --security-opt seccomp=unconfined \
    -p 6379:6379 \
    -v kvstore-data:/app/log \
    kvstore:local
```

## 配置

常用配置项（完整配置见 [`kvstore.yaml`](kvstore.yaml)）：

| 配置项 | 默认值 | 说明 |
|---|---|---|
| `server.port` | `6379` | 服务端口 |
| `server.io_threads` | `1` | IO 线程数（含主线程），1 = 串行 |
| `server.max_bulk_len` | `16mb` | 单条命令/响应上限，支持 `k/kb/m/mb/g/gb` |
| `persistence.rdb` | `yes` | RDB 全量快照 |
| `persistence.rocksdb` | `yes` | RocksDB 状态持久化 |
| `persistence.rocksdb_sync` | `everysec` | `no` / `everysec` / `always` |
| `replication.enabled` | `no` | 从节点模式 |

## 启动与日志

- 启动时打印产品横幅、版本、本次进程唯一的 Boot ID 和配置摘要；
- 日志格式：`YYYY-MM-DD HH:MM:SS.mmm [INFO|WARN|ERROR]`；
- Boot ID 每次进程启动生成，便于区分重启和多实例日志。

## 性能测试

4 vCPU 共享虚拟机，客户端与服务同机，3 轮中位数：

| 场景 | kvstore SET | kvstore GET | Redis 8.0.2 SET | Redis 8.0.2 GET |
|---|---:|---:|---:|---:|
| c1 / P1 | 5,940 | 5,851 | 5,678 | 5,812 |
| c30 / P1 | 88,574 | 93,284 | 95,602 | 98,522 |
| c30 / P16 | 1,190,476 | 1,108,648 | 1,033,058 | 1,116,071 |
| c10 / P160 | 2,444,988 | 2,132,196 | 1,934,236 | 2,136,752 |

测试环境、方法和复现命令见 [性能测试说明](docs/BENCHMARK.md)。

## 文档

- [List 数据结构与队列命令](docs/LIST.md)
- [RDMA 主从配置](docs/RDMA.md)
- [性能测试说明](docs/BENCHMARK.md)
- [设计记录：IO 线程池与 RocksDB 持久化](docs/feat-io-threadpool-and-rocksdb.md)

## 项目结构

```
kvstore/
├── main.c
├── docker/
│   ├── Dockerfile
│   ├── Dockerfile.dockerignore
│   └── docker-compose.yml
├── src/
│   ├── core/          # 配置、mempool、io_uring、线程池
│   ├── engine/        # hash、rbtree、skiplist、list、命令分发
│   ├── network/       # reactor、RESP 解析
│   ├── persist/       # RDB、RocksDB
│   └── replication/   # RDMA、eBPF、主从
├── docs/              # 设计文档与测试说明
├── test/              # 单元/验收/性能工具
├── scripts/           # 辅助脚本
├── kvstore.yaml
└── makefile
```

## 测试

```bash
make list-unit                 # List 单元测试
make test-list                 # List 功能/并发/持久化一键验收
python3 test/test_list_persist.py ./kvstore
```

性能测试见 [docs/BENCHMARK.md](docs/BENCHMARK.md)。
