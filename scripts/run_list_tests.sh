#!/usr/bin/env bash
# ============================================================================
# FEAT-001 List 一键验收：单元 / 功能 / 并发 / 阻塞 / 持久化 / Redis 差分
#
# 用法：
#   ./scripts/run_list_tests.sh            # 全部
#   ./scripts/run_list_tests.sh --unit     # 只跑 list.c 单元测试
#   ./scripts/run_list_tests.sh --keep     # 跑完保留服务进程（调试用）
#
# 说明：
#   - 需要 python3（仅标准库）；redis-cli 可选；
#   - 服务端口 6390（test/run/kvstore.conf，缺失时自动生成），持久化用例使用 6395；
#   - 若本机安装了 redis-server 且 6399 空闲，会额外做一次与真实 Redis 的差分对比；
#   - 退出码 0 表示全部通过。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
RUN_DIR="$ROOT/test/run"
BIN="$ROOT/kvstore"
PORT=6390
REDIS_PORT=6399

RED='\033[31m'; GREEN='\033[32m'; YELLOW='\033[33m'; BOLD='\033[1m'; NC='\033[0m'
[ -t 1 ] || { RED=''; GREEN=''; YELLOW=''; BOLD=''; NC=''; }

RC_TOTAL=0
MODE="${1:-all}"
KEEP="${KEEP:-0}"

port_alive() {
  local p="${1:-$PORT}"
  ( exec 3<>"/dev/tcp/127.0.0.1/$p" ) >/dev/null 2>&1
}

kill_server() {
  if [ -f "$RUN_DIR/server.pid" ]; then
    local pid
    pid="$(cat "$RUN_DIR/server.pid" 2>/dev/null || true)"
    if [ -n "${pid:-}" ] && kill -0 "$pid" 2>/dev/null; then
      kill "$pid" 2>/dev/null || true
      for _ in $(seq 1 30); do
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.1
      done
      kill -9 "$pid" 2>/dev/null || true
    fi
    rm -f "$RUN_DIR/server.pid"
  fi
}

stop_server() {
  [ "$KEEP" = "1" ] || kill_server
}

stop_redis() {
  if [ -f "$RUN_DIR/redis.pid" ]; then
    redis-cli -p "$REDIS_PORT" shutdown nosave >/dev/null 2>&1 || true
    rm -f "$RUN_DIR/redis.pid"
  fi
}

trap 'stop_server; stop_redis' EXIT INT TERM

echo "${BOLD}================ FEAT-001 List 验收 ================${NC}"

if [ ! -x "$BIN" ]; then
  echo "${YELLOW}未找到 $BIN，先执行 make ...${NC}"
  ( cd "$ROOT" && make ) || { echo "${RED}编译失败${NC}"; exit 1; }
fi

mkdir -p "$RUN_DIR/log"

# 生成测试用配置（不入库，避免误改仓库根目录的 kvstore.conf）
if [ ! -f "$RUN_DIR/kvstore.conf" ]; then
  cat > "$RUN_DIR/kvstore.conf" <<'CONF'
# 测试用配置（FEAT-001 List 验收）
ENABLE_FULL_PERSIST no
ENABLE_INCREMENTAL_PERSIST no
LOG_PATH "./log/full.rdb"
LOG_PATH_ICR "./log/icr.aof"
BUFFER_LENGTH 10240
ENABLE_RBTREE yes
ENABLE_ARRAY yes
ENABLE_HASH yes
ENABLE_SKIPLIST yes
ENABLE_LIST yes
ENABLE_SLAVE no
SLAVE_OF_IP ""
SLAVE_OF_PORT 6379
SLAVE_RDMA_PORT 4000
PORT 6390
MAX_SLAVES 16
CONF
fi

case "$MODE" in
  --unit)
    echo "${BOLD}[1/1] list.c 单元测试${NC}"
    ( cd "$ROOT" && make list-unit ) || RC_TOTAL=1
    exit $RC_TOTAL
    ;;
esac

# ---------------------------------------------------------------- 单元测试
echo
echo "${BOLD}[1/4] list.c 单元测试（含 100 万次 push/pop）${NC}"
( cd "$ROOT" && make list-unit ) || RC_TOTAL=1

# ------------------------------------------------- 功能 / 并发 / 阻塞验收
echo
echo "${BOLD}[2/4] 功能 / 并发 / 阻塞验收（端口 $PORT）${NC}"
kill_server
if port_alive "$PORT"; then
  echo "${RED}端口 $PORT 已被占用，请先停掉占用进程${NC}"
  exit 1
fi

( cd "$RUN_DIR" || exit 1; exec "$BIN" > server.log 2>&1 ) &
echo $! > "$RUN_DIR/server.pid"

UP=0
for _ in $(seq 1 100); do
  if port_alive "$PORT"; then UP=1; break; fi
  sleep 0.05
done
if [ "$UP" != "1" ]; then
  echo "${RED}服务启动失败，日志：$RUN_DIR/server.log${NC}"
  tail -20 "$RUN_DIR/server.log" 2>/dev/null
  exit 1
fi

python3 "$ROOT/test/test_list_acceptance.py" "$PORT" || RC_TOTAL=1

# -------------------------------------------------- 与真实 Redis 差分对比
echo
if command -v redis-server >/dev/null 2>&1; then
  echo "${BOLD}[3/4] 与真实 Redis 差分对比（端口 $REDIS_PORT，可选）${NC}"
  if port_alive "$REDIS_PORT"; then
    echo "${YELLOW}  端口 $REDIS_PORT 已被占用，跳过差分测试${NC}"
  else
    redis-server --port "$REDIS_PORT" --save '' --appendonly no --daemonize yes \
      --pidfile "$RUN_DIR/redis.pid" --dir "$RUN_DIR/log" \
      --logfile "$RUN_DIR/redis.log" >/dev/null 2>&1
    sleep 0.3
    if port_alive "$REDIS_PORT"; then
      python3 "$ROOT/test/test_list_vs_redis.py" "$PORT" "$REDIS_PORT" || RC_TOTAL=1
    else
      echo "${YELLOW}  redis-server 启动失败，跳过差分测试${NC}"
    fi
    stop_redis
  fi
else
  echo "${YELLOW}[3/4] 未安装 redis-server，跳过与真实 Redis 的差分对比${NC}"
fi
stop_server

# ------------------------------------------------------------- 持久化验收
echo
echo "${BOLD}[4/4] 持久化验收（RDB / AOF / FLUSHALL）${NC}"
kill_server
python3 "$ROOT/test/test_list_persist.py" "$BIN" || RC_TOTAL=1

echo
if [ "$RC_TOTAL" -eq 0 ]; then
  echo "${GREEN}${BOLD}全部验收通过 ✅${NC}"
else
  echo "${RED}${BOLD}存在失败用例 ❌${NC}"
fi
exit $RC_TOTAL
