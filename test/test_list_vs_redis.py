#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
FEAT-001 差分测试：kvstore 的 List 命令 vs 真实 Redis（>=6.0）

对同一串命令逐条比较响应（成功值完全一致；错误只要求双方都返回错误，
因为错误文案在 Redis 各版本间也会有差异）。已知差异（独立命名空间、
LPOP/RPOP count、BLPOP 单命令 key 上限）不会出现在用例中。

用法：
    test/test_list_vs_redis.py [kv_port] [redis_port]
默认 kvstore=6390，redis=6399；redis 未启动时自动跳过。
"""
import socket
import sys

KV_PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 6390
REDIS_PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 6399

PASS = 0
FAIL = 0
FAILED = []


def check(name, cond, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
    else:
        FAIL += 1
        FAILED.append(name)
        print("  [FAIL] %s  %s" % (name, detail))


class Err(Exception):
    pass


class Client(object):
    def __init__(self, port, timeout=15.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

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

    def _line(self):
        while b"\r\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise Err("connection closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line

    def _exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise Err("connection closed")
            self.buf += chunk
        d, self.buf = self.buf[:n], self.buf[n:]
        return d

    def read(self):
        line = self._line()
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
            return self._exact(n + 2)[:-2].decode("utf-8", "replace")
        if t == b"*":
            n = int(rest)
            if n == -1:
                return None
            return [self.read() for _ in range(n)]
        raise Err("bad reply %r" % line)

    def cmd(self, *args):
        self.sock.sendall(self.encode(args))
        return self.read()

    def outcome(self, *args):
        """返回 ('ok', value) 或 ('err', message)"""
        try:
            return ("ok", self.cmd(*args))
        except Err as e:
            return ("err", str(e))


# (命令, 说明) —— 顺序执行，双方各自 flushall 后开始
CASES = [
    # ---------- 基础 push/pop/range ----------
    (("flushall",), "flushall"),
    (("rpush", "q", "a", "b", "c"), "RPUSH 返回长度"),
    (("lrange", "q", "0", "-1"), "LRANGE 全量"),
    (("lpush", "q", "x"), "LPUSH 后长度"),
    (("lrange", "q", "0", "-1"), "LPUSH 头插顺序"),
    (("lpop", "q"), "LPOP 头部"),
    (("rpop", "q"), "RPOP 尾部"),
    (("llen", "q"), "LLEN"),
    (("lrange", "q", "-1", "-1"), "LRANGE 负索引单个"),
    (("lrange", "q", "0", "0"), "LRANGE 首元素"),
    (("lrange", "q", "5", "10"), "LRANGE 上界越界"),
    (("lrange", "q", "-100", "-100"), "LRANGE 负索引全越界"),
    (("lrange", "q", "1", "0"), "LRANGE 空区间"),
    (("llen", "missing"), "LLEN 不存在"),
    (("lpop", "missing"), "LPOP 不存在"),
    (("rpop", "missing"), "RPOP 不存在"),
    (("lrange", "missing", "0", "-1"), "LRANGE 不存在"),
    (("blpop", "q", "1"), "BLPOP 有数据"),
    (("brpop", "q", "1"), "BRPOP 有数据"),
    (("llen", "q"), "弹出后 LLEN=0"),
    (("lpop", "q"), "空列表 LPOP=nil"),

    # ---------- 多 key 优先级 ----------
    (("rpush", "b", "vb"), "RPUSH b"),
    (("blpop", "a", "b", "c", "1"), "BLPOP 多 key 选择"),
    (("rpush", "q", "1", "2", "3"), "RPUSH q 1 2 3"),
    (("blpop", "a", "b", "q", "1"), "BLPOP 跳过空 key"),
    (("brpop", "a", "b", "q", "1"), "BRPOP 跳过空 key"),
    (("lrange", "q", "0", "-1"), "剩余元素"),

    # ---------- 超时 / 参数错误 ----------
    (("blpop", "empty", "1"), "BLPOP 超时 nil"),
    (("brpop", "empty", "1"), "BRPOP 超时 nil"),
    (("lpush", "q"), "LPUSH 缺参数"),
    (("lpush",), "LPUSH 无参数"),
    (("rpush",), "RPUSH 无参数"),
    (("llen",), "LLEN 缺参数"),
    (("lrange", "q", "a", "b"), "LRANGE 非整数"),
    (("blpop", "q", "-1"), "BLPOP 负超时"),
    (("blpop", "q", "abc"), "BLPOP 非数字超时"),
    (("blpop", "q"), "BLPOP 缺超时"),

    # ---------- 边界值 / 特殊内容 ----------
    (("flushall",), "flushall"),
    (("rpush", "q", "") , "空字符串元素"),
    (("rpush", "q", "hello world"), "含空格元素"),
    (("rpush", "q", "a\\r\\nb"), "含换行元素（字面反斜杠）"),
    (("lrange", "q", "0", "-1"), "特殊元素 LRANGE"),
    (("lpop", "q"), "弹出空字符串"),
    (("rpop", "q"), "弹出含换行元素"),
    (("llen", "q"), "LLEN=1"),

    (("flushall",), "flushall"),
    (("rpush", "q", *[str(i) for i in range(18)]), "18 元素 RPUSH"),
    (("lrange", "q", "0", "-1"), "18 元素顺序"),
    (("lpush", "q", *[str(i) for i in range(18)]), "18 元素 LPUSH"),
    (("lrange", "q", "0", "17"), "LPUSH 后前 18 个"),
    (("llen", "q"), "LLEN=36"),
    (("rpop", "q"), "RPOP 回 0"),
]


def main():
    try:
        r = Client(REDIS_PORT, timeout=3)
        r.cmd("ping")
        r.close()
    except Exception as e:
        print("跳过：无法连接 Redis 端口 %d（%s）" % (REDIS_PORT, e))
        return 0

    kv = Client(KV_PORT)
    rd = Client(REDIS_PORT)
    print("差分测试：kvstore(:%d) vs Redis(:%d)" % (KV_PORT, REDIS_PORT))
    try:
        for args, desc in CASES:
            a = kv.outcome(*args)
            b = rd.outcome(*args)
            if a[0] != b[0]:
                check(desc, False, "kv=%r redis=%r" % (a, b))
            elif a[0] == "ok":
                check(desc, a[1] == b[1], "kv=%r redis=%r" % (a[1], b[1]))
            else:
                # 双方都是错误即可（不同版本错误文案不同）
                check(desc + "（双方均报错）", True)
    finally:
        kv.close()
        rd.close()

    print("PASS: %d  FAIL: %d" % (PASS, FAIL))
    if FAILED:
        print("失败用例：")
        for f in FAILED:
            print("  - %s" % f)
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
