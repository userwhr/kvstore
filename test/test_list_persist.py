#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
FEAT-001 List 持久化验收（§9.3）

自管理 kvstore 进程与配置，覆盖：
  1. RDB 全量：RPUSH/LPUSH 多值 → SAVE → 重启 → 顺序完整恢复
  2. RDB 全量：弹出后变空的 key 不复活
  3. RocksDB：多值 PUSH / BLPOP → kill -9 → 重启 → 顺序恢复、已弹出元素不复活
  4. RocksDB：FLUSHALL 后重启仍为空
  5. FLUSHALL 清空列表，DBCOUNT 含 list 计数

用法：python3 test/test_list_persist.py [kvstore 可执行文件路径]
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(ROOT, "kvstore")
PORT = 6395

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
    def __init__(self, port=PORT, timeout=15.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.port = port

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()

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
            return self._read_exact(n + 2)[:-2].decode("utf-8", "replace")
        if t == b"*":
            n = int(rest)
            if n == -1:
                return None
            return [self.read_reply() for _ in range(n)]
        raise Err("bad reply %r" % line)

    def cmd(self, *args):
        self.sock.sendall(self.encode(args))
        return self.read_reply()


class Server(object):
    def __init__(self, workdir, port, full_persist, rocksdb=False,
                 rdb="./log/full.rdb", rocksdb_path="./log/rocksdb"):
        self.workdir = workdir
        self.port = port
        os.makedirs(os.path.join(workdir, "log"), exist_ok=True)
        conf = []
        conf.append("server:")
        conf.append("  port: %d" % port)
        conf.append("  io_threads: 1")
        conf.append("  max_bulk_len: 16mb")
        conf.append("persistence:")
        conf.append("  rdb: %s" % ("yes" if full_persist else "no"))
        conf.append('  rdb_path: "%s"' % rdb)
        conf.append("  rocksdb: %s" % ("yes" if rocksdb else "no"))
        conf.append('  rocksdb_path: "%s"' % rocksdb_path)
        conf.append("  rocksdb_sync: everysec")
        conf.append("structures:")
        conf.append("  rbtree: yes")
        conf.append("  hash: yes")
        conf.append("  skiplist: yes")
        conf.append("  list: yes")
        conf.append("replication:")
        conf.append("  enabled: no")
        conf.append('  master_ip: ""')
        conf.append("  master_port: 6379")
        conf.append("  rdma_port: 4000")
        conf.append("  max_slaves: 16")
        with open(os.path.join(workdir, "kvstore.yaml"), "w") as f:
            f.write("\n".join(conf) + "\n")
        self.logpath = os.path.join(workdir, "server.log")
        self.proc = None
        self.logf = None

    def start(self, timeout=10.0):
        self.logf = open(self.logpath, "ab")
        self.proc = subprocess.Popen([BIN], cwd=self.workdir,
                                     stdout=self.logf, stderr=self.logf)
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                c = socket.create_connection(("127.0.0.1", self.port), timeout=0.2)
                c.close()
                return True
            except OSError:
                if self.proc.poll() is not None:
                    raise RuntimeError("server exited early, see %s" % self.logpath)
                time.sleep(0.05)
        raise RuntimeError("server start timeout")

    def wait_log(self, pattern, timeout=5.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                with open(self.logpath, "rb") as f:
                    if pattern.encode() in f.read():
                        return True
            except FileNotFoundError:
                pass
            time.sleep(0.05)
        return False

    def wait_size_stable(self, relpath, timeout=5.0, quiet=0.2):
        """等待异步落盘：文件存在且大小在一段时间内不再变化"""
        path = os.path.join(self.workdir, relpath)
        deadline = time.time() + timeout
        last = None
        stable_since = None
        while time.time() < deadline:
            try:
                size = os.path.getsize(path)
            except OSError:
                size = None
            now = time.time()
            if size is not None and size > 0 and size == last:
                if stable_since is None:
                    stable_since = now
                elif now - stable_since >= quiet:
                    return True
            else:
                stable_since = None
            last = size
            time.sleep(0.02)
        return False

    def stop(self, hard=True):
        if self.proc is None:
            return
        try:
            self.proc.kill() if hard else self.proc.terminate()
            self.proc.wait(timeout=5)
        except Exception:
            pass
        self.proc = None
        if self.logf:
            self.logf.close()
            self.logf = None


def section(t):
    print("\n=== %s ===" % t)


def test_rdb():
    section("§9.3-1/2 RDB 全量持久化")
    workdir = tempfile.mkdtemp(prefix="kvstore-rdb-")
    try:
        srv = Server(workdir, PORT, full_persist=True, rocksdb=False)
        srv.start()
        try:
            with Client() as c:
                c.cmd("flushall")
                # RPUSH 多值 + LPUSH 多值
                c.cmd("rpush", "q", "a", "b", "c")
                c.cmd("lpush", "q", "x", "y")
                check("SAVE 前顺序 [y x a b c]",
                      c.cmd("lrange", "q", "0", "-1") == ["y", "x", "a", "b", "c"])
                c.cmd("rpush", "m", *[str(i) for i in range(1, 19)])
                c.cmd("save")
                check("SAVE 落盘完成", srv.wait_size_stable("./log/full.rdb"), "rdb not stable")

                # 弹出后变空的 key 不应复活
                c.cmd("rpush", "gone", "1")
                c.cmd("lpop", "gone")
                c.cmd("save")
                srv.wait_size_stable("./log/full.rdb", 3)
        finally:
            srv.stop(hard=True)

        srv = Server(workdir, PORT, full_persist=True, rocksdb=False)
        srv.start()
        try:
            with Client() as c:
                check("重启后 q = [y x a b c]",
                      c.cmd("lrange", "q", "0", "-1") == ["y", "x", "a", "b", "c"],
                      str(c.cmd("lrange", "q", "0", "-1")))
                check("重启后 LLEN q = 5", c.cmd("llen", "q") == 5)
                check("重启后 18 元素顺序完整",
                      c.cmd("lrange", "m", "0", "-1") == [str(i) for i in range(1, 19)])
                check("空列表 key 不复活", c.cmd("llen", "gone") == 0)
                check("DBCOUNT 含 list:2",
                      "list:2" in c.cmd("dbcount"), str(c.cmd("dbcount")))

                # FLUSHALL 清空 + 再落盘 + 重启
                c.cmd("flushall")
                check("FLUSHALL 后 LLEN=0", c.cmd("llen", "q") == 0)
                check("FLUSHALL 后 DBCOUNT list:0", "list:0" in c.cmd("dbcount"))
                c.cmd("save")
                srv.wait_size_stable("./log/full.rdb", 3)
        finally:
            srv.stop(hard=True)

        srv = Server(workdir, PORT, full_persist=True, rocksdb=False)
        srv.start()
        try:
            with Client() as c:
                check("FLUSHALL 持久化：重启后 LLEN=0", c.cmd("llen", "q") == 0)
                check("FLUSHALL 持久化：list:0", "list:0" in c.cmd("dbcount"))
        finally:
            srv.stop(hard=True)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def test_rocksdb():
    section("§9.3-3 RocksDB 状态持久化（多值 push / BLPOP / FLUSHALL）")
    workdir = tempfile.mkdtemp(prefix="kvstore-rocks-")
    try:
        srv = Server(workdir, PORT, full_persist=False, rocksdb=True)
        srv.start()
        try:
            with Client() as c:
                c.cmd("rpush", "q", "a", "b", "c")
                check("RocksDB：BLPOP 弹出 a", c.cmd("blpop", "q", "5") == ["q", "a"])
                c.cmd("rpush", "q", "d")
                c.cmd("rpush", "m", *[str(i) for i in range(1, 19)])
                check("RocksDB：写前 q = [b c d]",
                      c.cmd("lrange", "q", "0", "-1") == ["b", "c", "d"])
                # SAVE 会触发 RocksDB compaction，顺便验证不影响状态
                c.cmd("save")
        finally:
            srv.stop(hard=True)  # kill -9：验证 WAL 崩溃恢复

        srv = Server(workdir, PORT, full_persist=False, rocksdb=True)
        srv.start()
        try:
            with Client() as c:
                check("RocksDB 重启后 q = [b c d]",
                      c.cmd("lrange", "q", "0", "-1") == ["b", "c", "d"],
                      str(c.cmd("lrange", "q", "0", "-1")))
                check("RocksDB 重启后已弹出的 a 不复活",
                      "a" not in (c.cmd("lrange", "q", "0", "-1") or []))
                check("RocksDB 重启后 18 元素顺序完整",
                      c.cmd("lrange", "m", "0", "-1") == [str(i) for i in range(1, 19)])
                check("RocksDB 重启后 DBCOUNT list:2",
                      "list:2" in c.cmd("dbcount"), str(c.cmd("dbcount")))
                check("重启后连接可正常阻塞并超时", c.cmd("blpop", "nokey", "1") is None)
                c.cmd("flushall")
                check("RocksDB FLUSHALL 后 list:0", "list:0" in c.cmd("dbcount"))
        finally:
            srv.stop(hard=True)

        srv = Server(workdir, PORT, full_persist=False, rocksdb=True)
        srv.start()
        try:
            with Client() as c:
                check("RocksDB FLUSHALL 持久化：list:0",
                      "list:0" in c.cmd("dbcount"), str(c.cmd("dbcount")))
                check("RocksDB FLUSHALL 持久化：q 为空", c.cmd("llen", "q") == 0)
        finally:
            srv.stop(hard=True)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def main():
    if not os.path.exists(BIN):
        print("找不到可执行文件：%s（请先 make）" % BIN)
        return 2
    print("List 持久化验收 @ port %d（bin=%s）" % (PORT, BIN))
    test_rdb()
    test_rocksdb()
    print("\n============================================")
    print("PASS: %d   FAIL: %d" % (PASS, FAIL))
    if FAILED:
        print("失败用例：")
        for f in FAILED:
            print("  - %s" % f)
    print("============================================")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
