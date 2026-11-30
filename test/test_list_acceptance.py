#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
FEAT-001 List 命令验收测试（不依赖第三方库，直接说 RESP 协议）

覆盖需求文档 §9.1 功能用例 T01~T13、§9.2 并发用例，以及阻塞相关的
FIFO 公平性 / 唤醒延迟 / 断开清理 / pipeline 顺序等边界。

用法：
    python3 test/test_list_acceptance.py [port]
默认端口 6390。
"""
import os
import socket
import sys
import threading
import time

HOST = "127.0.0.1"
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 6390

PASS = 0
FAIL = 0
FAILED = []


def check(name, cond, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
        print("  [PASS] %s" % name)
    else:
        FAIL += 1
        FAILED.append(name)
        print("  [FAIL] %s  %s" % (name, detail))


class Err(Exception):
    pass


class Client(object):
    """极简 RESP 客户端（同步，一问一答）"""

    def __init__(self, timeout=15.0):
        self.sock = socket.create_connection((HOST, PORT), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()

    # ---------- 写 ----------
    @staticmethod
    def encode(args):
        out = [b"*%d\r\n" % len(args)]
        for a in args:
            if isinstance(a, str):
                a = a.encode()
            elif isinstance(a, int):
                a = str(a).encode()
            out.append(b"$%d\r\n" % len(a))
            out.append(a)
            out.append(b"\r\n")
        return b"".join(out)

    def send(self, *args):
        self.sock.sendall(self.encode(args))

    # ---------- 读 ----------
    def _read_line(self):
        while b"\r\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise Err("connection closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise Err("connection closed")
            self.buf += chunk
        data, self.buf = self.buf[:n], self.buf[n:]
        return data

    def read_reply(self):
        line = self._read_line()
        t, rest = line[:1], line[1:]
        if t == b"+":
            return rest.decode()
        if t == b"-":
            raise Err(rest.decode())
        if t == b":":
            return int(rest)
        if t == b"$":
            n = int(rest)
            if n == -1:
                return None
            data = self._read_exact(n + 2)[:-2]
            return data.decode("utf-8", "replace")
        if t == b"*":
            n = int(rest)
            if n == -1:
                return None
            return [self.read_reply() for _ in range(n)]
        raise Err("bad reply: %r" % line)

    def cmd(self, *args):
        self.send(*args)
        return self.read_reply()

    def try_cmd(self, *args):
        """返回 (ok, value)；错误响应返回 (False, message)"""
        try:
            return True, self.cmd(*args)
        except Err as e:
            return False, str(e)


def section(title):
    print("\n=== %s ===" % title)


# ==========================================================================
# §9.1 功能用例
# ==========================================================================
def test_basic():
    section("§9.1 功能用例 T01~T07")
    with Client() as c:
        c.cmd("flushall")

        # T01 RPUSH -> LRANGE = a b c
        check("T01 RPUSH 返回长度 3", c.cmd("rpush", "q", "a", "b", "c") == 3)
        check("T01 LRANGE q 0 -1 = a b c", c.cmd("lrange", "q", "0", "-1") == ["a", "b", "c"])

        # T02 LPUSH -> LRANGE = c b a
        c.cmd("flushall")
        check("T02 LPUSH 返回长度 3", c.cmd("lpush", "q", "a", "b", "c") == 3)
        check("T02 LRANGE q 0 -1 = c b a", c.cmd("lrange", "q", "0", "-1") == ["c", "b", "a"])

        # T03 追加到已有列表
        check("T03 LPUSH 已有列表", c.cmd("lpush", "q", "x") == 4)
        check("T03 [x c b a]", c.cmd("lrange", "q", "0", "-1") == ["x", "c", "b", "a"])

        # T04 LPOP / RPOP
        check("T04 LPOP 头部", c.cmd("lpop", "q") == "x")
        check("T04 RPOP 尾部", c.cmd("rpop", "q") == "a")
        check("T04 剩余 [c b]", c.cmd("lrange", "q", "0", "-1") == ["c", "b"])

        # T05 空 key
        check("T05 LPOP 不存在 = nil", c.cmd("lpop", "nope") is None)
        check("T05 LLEN 不存在 = 0", c.cmd("llen", "nope") == 0)

        # T06 LLEN
        c.cmd("flushall")
        c.cmd("rpush", "q", "1", "2", "3", "4", "5")
        check("T06 LLEN = 5", c.cmd("llen", "q") == 5)

        # T07 负索引
        check("T07 LRANGE -2 -1", c.cmd("lrange", "q", "-2", "-1") == ["4", "5"])
        check("T07 LRANGE 越界裁剪", c.cmd("lrange", "q", "3", "100") == ["4", "5"])
        check("T07 LRANGE 空区间", c.cmd("lrange", "q", "3", "1") == [])
        check("T07 LRANGE 全越界负索引", c.cmd("lrange", "q", "-100", "-50") == [])

        # 空列表自动删除 key
        c.cmd("flushall")
        c.cmd("rpush", "q", "only")
        check("空列表前 LLEN=1", c.cmd("llen", "q") == 1)
        check("弹出唯一元素", c.cmd("rpop", "q") == "only")
        check("key 自动删除（LLEN=0）", c.cmd("llen", "q") == 0)
        ok, info = c.try_cmd("dbcount")
        check("DBCOUNT 含 list 且为 0", ok and "list:0" in info, str(info))

        # 多元素 push（上限 18）
        c.cmd("flushall")
        vals = [str(i) for i in range(1, 19)]
        check("18 元素 RPUSH", c.cmd("rpush", "big", *vals) == 18)
        check("18 元素顺序正确", c.cmd("lrange", "big", "0", "-1") == vals)
        c.cmd("flushall")
        check("18 元素 LPUSH 逆序", c.cmd("lpush", "big", *vals) == 18)
        check("18 元素 LPUSH 结果逆序", c.cmd("lrange", "big", "0", "-1") == list(reversed(vals)))

        # 独立命名空间（§4.4）
        c.cmd("flushall")
        c.cmd("set", "k", "hello")
        check("独立命名空间：LPUSH 同 key", c.cmd("lpush", "k", "a", "b") == 2)
        check("独立命名空间：GET 不受影响", c.cmd("get", "k") == "hello")
        check("独立命名空间：LRANGE 正常", c.cmd("lrange", "k", "0", "-1") == ["b", "a"])


def test_errors():
    section("§9.1 功能用例 T12~T13 / 参数与协议错误")
    with Client() as c:
        c.cmd("flushall")

        ok, msg = c.try_cmd("lpush", "q")
        check("T12 LPUSH 缺参数 -> wrong number of arguments",
              (not ok) and "wrong number of arguments" in msg, msg)

        ok, msg = c.try_cmd("rpush")
        check("T12 RPUSH 缺参数", (not ok) and "wrong number of arguments" in msg, msg)

        ok, msg = c.try_cmd("lpop", "q", "extra")
        check("T12 LPOP 多参数", (not ok) and "wrong number of arguments" in msg, msg)

        ok, msg = c.try_cmd("llen")
        check("T12 LLEN 缺参数", (not ok) and "wrong number of arguments" in msg, msg)

        ok, msg = c.try_cmd("lrange", "q", "0")
        check("T12 LRANGE 缺参数", (not ok) and "wrong number of arguments" in msg, msg)

        ok, msg = c.try_cmd("lrange", "q", "x", "y")
        check("LRANGE 非整数", (not ok) and "not an integer" in msg, msg)

        ok, msg = c.try_cmd("blpop", "q", "-1")
        check("T13 BLPOP 负超时 -> 错误", (not ok) and "not an integer" in msg, msg)

        ok, msg = c.try_cmd("brpop", "q", "abc")
        check("T13 BRPOP 非法超时 -> 错误", (not ok) and "not an integer" in msg, msg)

        ok, msg = c.try_cmd("blpop", "q")
        check("T13 BLPOP 缺 timeout -> 参数错误",
              (not ok) and "wrong number of arguments" in msg, msg)

        # 超过 tokens[20] 上限：必须立即回错误，不能挂起客户端
        t0 = time.time()
        ok, msg = c.try_cmd("rpush", "q", *[str(i) for i in range(19)])
        check("19 元素 PUSH -> 立即报错",
              (not ok) and ("too many arguments" in msg or "too many elements" in msg), msg)
        check("19 元素 PUSH 不阻塞（<1s）", time.time() - t0 < 1.0)

        ok, msg = c.try_cmd("blpop", *(["k%d" % i for i in range(19)] + ["1"]))
        check("19 个 key 的 BLPOP -> 立即报错",
              (not ok) and "too many arguments" in msg, msg)

        check("错误响应后连接仍可用", c.cmd("ping") == "PONG")

        # 未知命令
        ok, msg = c.try_cmd("nosuchcmd", "x")
        check("未知命令 -> -ERR unknown command", (not ok) and "unknown command" in msg, msg)


def test_blocking_immediate():
    section("§9.1 T08/T11 有数据时立即返回")
    with Client() as c:
        c.cmd("flushall")
        c.cmd("rpush", "q", "v1")
        t0 = time.time()
        r = c.cmd("blpop", "q", "5")
        dt = time.time() - t0
        check("T08 BLPOP 有数据 -> [q, v1]", r == ["q", "v1"], str(r))
        check("T08 立即返回（<100ms）", dt < 0.1, "%.3fs" % dt)
        check("T08 元素已弹出", c.cmd("llen", "q") == 0)

        c.cmd("rpush", "q", "v1", "v2")
        check("BLPOP 从头部弹出", c.cmd("blpop", "q", "5") == ["q", "v1"])
        check("BRPOP 从尾部弹出", c.cmd("brpop", "q", "5") == ["q", "v2"])

        # T11 多 key：按参数顺序选择
        c.cmd("flushall")
        c.cmd("rpush", "b", "vb")
        check("T11 多 key 选中有数据的 b", c.cmd("blpop", "a", "b", "c", "1") == ["b", "vb"])

        c.cmd("rpush", "a", "va")
        c.cmd("rpush", "b", "vb2")
        check("T11 多 key 按参数顺序优先 a", c.cmd("blpop", "a", "b", "1") == ["a", "va"])
        check("T11 剩下 b 的数据未动", c.cmd("lrange", "b", "0", "-1") == ["vb2"])


def test_blocking_timeout():
    section("§9.1 T09 超时返回 nil")
    with Client() as c:
        c.cmd("flushall")
        t0 = time.time()
        r = c.cmd("blpop", "q", "1")
        dt = time.time() - t0
        check("T09 BLPOP 无数据超时 -> nil", r is None, str(r))
        check("T09 超时精度 ±100ms+调度", 0.85 <= dt <= 1.5, "%.3fs" % dt)

        t0 = time.time()
        r = c.cmd("brpop", "no1", "no2", "1")
        dt = time.time() - t0
        check("BRPOP 多 key 超时 -> nil", r is None, str(r))
        check("BRPOP 超时时间正确", 0.85 <= dt <= 1.5, "%.3fs" % dt)

        # 超时后连接仍然可用
        check("超时后连接可用", c.cmd("ping") == "PONG")


def test_blocking_wake():
    section("§9.1 T10 阻塞唤醒 + §7 唤醒延迟")
    consumer = Client(timeout=15)
    producer = Client()
    try:
        consumer.cmd("flushall")
        consumer.send("blpop", "q", "0")  # 永久阻塞
        time.sleep(0.15)  # 确保已进入阻塞态

        t0 = time.time()
        producer.cmd("rpush", "q", "job-1")
        r = consumer.read_reply()
        dt = time.time() - t0
        check("T10 BLPOP 0 被 RPUSH 唤醒", r == ["q", "job-1"], str(r))
        check("T10 唤醒延迟 < 10ms", dt < 0.010, "%.2fms" % (dt * 1000))

        # 多次测量 p99
        lat = []
        for i in range(50):
            consumer.send("blpop", "q", "0")
            time.sleep(0.002)
            t0 = time.perf_counter()
            producer.cmd("rpush", "q", "job-%d" % i)
            r = consumer.read_reply()
            lat.append((time.perf_counter() - t0) * 1000)
            if r != ["q", "job-%d" % i]:
                check("第 %d 次唤醒内容正确" % i, False, str(r))
                break
        lat.sort()
        p99 = lat[int(len(lat) * 0.99) - 1]
        print("  唤醒延迟 p50=%.2fms p99=%.2fms max=%.2fms"
              % (lat[len(lat) // 2], p99, lat[-1]))
        check("唤醒延迟 p99 < 10ms", p99 < 10.0, "p50=%.2fms p99=%.2fms max=%.2fms"
              % (lat[len(lat) // 2], p99, lat[-1]))

        # 多元素一次 push 唤醒多个消费者（FIFO）
        c2 = Client(timeout=15)
        try:
            consumer.cmd("flushall")
            consumer.send("blpop", "f", "0")
            time.sleep(0.05)
            c2.send("blpop", "f", "0")
            time.sleep(0.05)
            producer.cmd("rpush", "f", "m1", "m2")
            r1 = consumer.read_reply()
            r2 = c2.read_reply()
            check("FIFO：先阻塞者先拿到 m1", r1 == ["f", "m1"], str(r1))
            check("FIFO：后阻塞者拿到 m2", r2 == ["f", "m2"], str(r2))
        finally:
            c2.close()
    finally:
        consumer.close()
        producer.close()


def test_pipeline_order():
    section("阻塞期间 pipeline 顺序与断开清理")
    c = Client(timeout=15)
    p = Client()
    try:
        c.cmd("flushall")
        # pipeline：BLPOP 后面跟 PING，回复顺序必须是 [q,v] 然后 PONG
        c.sock.sendall(Client.encode(("blpop", "q", "0")) + Client.encode(("ping",)))
        time.sleep(0.1)
        p.cmd("rpush", "q", "v")
        first = c.read_reply()
        second = c.read_reply()
        check("pipeline：BLPOP 先回复", first == ["q", "v"], str(first))
        check("pipeline：随后的 PING 顺序正确", second == "PONG", str(second))

        # 断开一个阻塞连接：不得崩溃，数据也不能丢
        c.cmd("flushall")
        victim = Client(timeout=5)
        victim.send("blpop", "q", "0")
        time.sleep(0.1)
        victim.close()
        time.sleep(0.1)
        check("阻塞连接断开后服务可用", p.cmd("ping") == "PONG")
        p.cmd("rpush", "q", "keep")
        time.sleep(0.1)
        check("断开者的数据不丢：LLEN=1", p.cmd("llen", "q") == 1)
        check("数据仍可被后续客户端拿到", p.cmd("blpop", "q", "1") == ["q", "keep"])
    finally:
        c.close()
        p.close()


def test_idle_cpu():
    section("§7 阻塞等待时进程 CPU < 1%")
    pidfile = os.path.join(os.path.dirname(os.path.abspath(__file__)), "run", "server.pid")
    if not os.path.exists(pidfile):
        print("  [SKIP] 未找到 server.pid，跳过 CPU 检查")
        return
    pid = int(open(pidfile).read().strip())

    def cpu_jiffies():
        with open("/proc/%d/stat" % pid) as f:
            parts = f.read().split()
        return int(parts[13]) + int(parts[14])

    waiter = Client(timeout=10)
    try:
        waiter.cmd("flushall")
        waiter.send("blpop", "never", "0")
        time.sleep(0.3)
        j0 = cpu_jiffies()
        t0 = time.time()
        time.sleep(2.0)
        j1 = cpu_jiffies()
        dt = time.time() - t0
        hz = os.sysconf("SC_CLK_TCK")
        cpu = ((j1 - j0) / hz) / dt * 100.0
        print("  空闲阻塞 2s 的 CPU 占用 %.3f%%" % cpu)
        check("空闲阻塞 2s 的 CPU 占用 < 1%", cpu < 1.0, "%.2f%%" % cpu)
    finally:
        waiter.close()


def test_concurrency_exactly_once():
    section("§9.2 并发 exactly-once（10 消费者 × BRPOP，1 生产者 × 10000）")
    N_CONSUMERS = 10
    N_JOBS = 10000
    results = []
    lock = threading.Lock()
    stop = threading.Event()
    errors = []

    consumers = [Client(timeout=15) for _ in range(N_CONSUMERS)]
    producer = Client(timeout=30)
    try:
        consumers[0].cmd("flushall")

        def consume(idx):
            c = consumers[idx]
            while not stop.is_set():
                try:
                    r = c.cmd("brpop", "q", "1")
                except Err as e:
                    errors.append("consumer %d: %s" % (idx, e))
                    return
                if r is None:
                    if stop.is_set():
                        return
                    continue
                value = r[1]
                with lock:
                    results.append(value)
                    if len(results) >= N_JOBS:
                        stop.set()
                        return

        threads = [threading.Thread(target=consume, args=(i,), daemon=True)
                   for i in range(N_CONSUMERS)]
        for t in threads:
            t.start()
        time.sleep(0.3)  # 让消费者都进入 BRPOP

        t0 = time.time()
        total_pushed = 0
        batch = 18
        while total_pushed < N_JOBS:
            n = min(batch, N_JOBS - total_pushed)
            items = ["task-%05d" % (total_pushed + i) for i in range(n)]
            producer.cmd("rpush", "q", *items)
            total_pushed += n
        push_time = time.time() - t0

        deadline = time.time() + 30
        while len(results) < N_JOBS and time.time() < deadline:
            time.sleep(0.02)

        with lock:
            got = list(results)
        stop.set()
        time.sleep(0.2)

        check("总弹出数 = 10000", len(got) == N_JOBS, "got=%d" % len(got))
        check("无重复（exactly-once）", len(set(got)) == len(got),
              "dups=%d" % (len(got) - len(set(got))))
        check("无丢失", set(got) == set("task-%05d" % i for i in range(N_JOBS)),
              "missing=%d" % len(set("task-%05d" % i for i in range(N_JOBS)) - set(got)))
        check("无消费者异常", not errors, str(errors[:3]))
        check("10000 任务消化完成（<30s）", len(got) == N_JOBS, "%.2fs" % (time.time() - t0))
        print("  推送耗时 %.2fs，最终 LLEN=%s" % (push_time, producer.cmd("llen", "q")))
    finally:
        for c in consumers:
            c.close()
        producer.close()


def main():
    print("FEAT-001 List 验收测试 @ %s:%d" % (HOST, PORT))
    t0 = time.time()
    test_basic()
    test_errors()
    test_blocking_immediate()
    test_blocking_timeout()
    test_blocking_wake()
    test_pipeline_order()
    test_idle_cpu()
    test_concurrency_exactly_once()
    dt = time.time() - t0
    print("\n============================================")
    print("PASS: %d   FAIL: %d   耗时: %.2fs" % (PASS, FAIL, dt))
    if FAILED:
        print("失败用例：")
        for f in FAILED:
            print("  - %s" % f)
    print("============================================")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
