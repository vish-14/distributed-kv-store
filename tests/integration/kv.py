"""Helpers for the integration tests: start servers, speak RESP, cut connections."""
import os
import random
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time

BIN = os.environ.get("KV_BIN", "build")


class ReplyError(Exception):
    pass


def encode(*args):
    out = b"*%d\r\n" % len(args)
    for a in args:
        a = a if isinstance(a, bytes) else str(a).encode()
        out += b"$%d\r\n%s\r\n" % (len(a), a)
    return out


class Client:
    def __init__(self, port, timeout=20):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.file = self.sock.makefile("rb")

    def read(self):
        line = self.file.readline()
        if not line.endswith(b"\r\n"):
            raise ConnectionError("connection closed")
        kind, rest = line[:1], line[1:-2]
        if kind == b"+":
            return rest.decode()
        if kind == b"-":
            return ReplyError(rest.decode())
        if kind == b":":
            return int(rest)
        if kind == b"$":
            n = int(rest)
            if n < 0:
                return None
            data = self.file.read(n + 2)
            if len(data) != n + 2:
                raise ConnectionError("connection closed")
            return data[:-2]
        return [self.read() for _ in range(int(rest))]

    def raw(self, *args):
        """Like calling the client, but returns errors instead of raising them."""
        self.sock.sendall(encode(*args))
        return self.read()

    def __call__(self, *args):
        reply = self.raw(*args)
        if isinstance(reply, ReplyError):
            raise reply
        return reply

    def info(self):
        lines = self("INFO").decode().splitlines()
        return dict(l.split(":", 1) for l in lines if ":" in l)

    def close(self):
        self.file.close()
        self.sock.close()


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_until(check, timeout=20, what="condition"):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if check():
                return
        except (OSError, ReplyError):
            pass
        time.sleep(0.02)
    raise AssertionError("timed out waiting for " + what)


class Proc:
    """A server process with its own directory, kept across restarts."""

    def __init__(self, binary, *flags, prefix=()):
        self.binary = binary
        self.flags = [str(f) for f in flags]
        self.prefix = list(prefix)
        self.port = free_port()
        self.dir = tempfile.mkdtemp(prefix="kv-")
        self.proc = None
        self.log = open(os.path.join(self.dir, "stderr.txt"), "ab")

    def command(self):
        cmd = self.prefix + [os.path.join(BIN, self.binary), "--port", str(self.port)]
        if self.binary == "kvserver":
            cmd += ["--dir", self.dir]
        return cmd + self.flags

    def start(self):
        self.proc = subprocess.Popen(self.command(), stderr=self.log, stdout=self.log)

        def up():
            if self.proc.poll() is not None:
                raise AssertionError("server exited:\n" + self.output())
            Client(self.port).close()
            return True

        wait_until(up, what="server start")
        return self

    def client(self, **kw):
        return Client(self.port, **kw)

    def kill9(self):
        self.proc.send_signal(signal.SIGKILL)
        self.proc.wait()

    def stop(self):
        self.proc.terminate()
        code = self.proc.wait(timeout=20)
        assert code == 0, "unclean exit %s:\n%s" % (code, self.output())

    def output(self):
        with open(os.path.join(self.dir, "stderr.txt"), errors="replace") as f:
            return f.read()

    def path(self, name="appendonly.log"):
        return os.path.join(self.dir, name)

    def cleanup(self):
        if self.proc and self.proc.poll() is None:
            self.stop()  # a sanitizer report makes the exit code non-zero
        self.log.close()
        shutil.rmtree(self.dir, ignore_errors=True)


def server(test, *flags, **kw):
    p = Proc("kvserver", *flags, **kw)
    test.addCleanup(p.cleanup)
    return p.start()


class Proxy:
    """TCP proxy in front of a port. cut() breaks every open connection."""

    def __init__(self, target):
        self.target = target
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.blocked = False
        self.socks = []
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                a, _ = self.listener.accept()
            except OSError:
                return
            if self.blocked:
                a.close()
                continue
            try:
                b = socket.create_connection(("127.0.0.1", self.target))
            except OSError:
                a.close()
                continue
            self.socks += [a, b]
            for x, y in ((a, b), (b, a)):
                threading.Thread(target=self._pump, args=(x, y), daemon=True).start()

    @staticmethod
    def _pump(src, dst):
        try:
            while data := src.recv(65536):
                dst.sendall(data)
        except OSError:
            pass
        for s in (src, dst):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def cut(self):
        for s in self.socks:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.socks = []

    def close(self):
        self.cut()
        self.listener.close()


def random_command(rng, keys):
    """A write or read whose result does not depend on the exact time."""
    k = "k%d" % rng.randrange(keys)
    return rng.choice([
        lambda: ("SET", k, rng.randrange(1000)),
        lambda: ("SET", k, "v" * rng.randrange(200)),
        lambda: ("SET", k, "x", rng.choice(["NX", "XX"])),
        lambda: ("SET", k, 5, "EX", rng.choice([100, 0, -1, "abc"])),
        lambda: ("GET", k),
        lambda: ("DEL", k, "k%d" % rng.randrange(keys)),
        lambda: ("EXISTS", k, k),
        lambda: ("INCR", k),
        lambda: ("EXPIRE", k, rng.choice([100, 1000, -1, "x"])),
        lambda: ("TTL", k),
    ])()


def dump(client, keys):
    return {k: client("GET", k) for k in keys}
