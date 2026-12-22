import random
import shutil
import subprocess
import tempfile
import unittest

from kv import Client, ReplyError, encode, free_port, random_command, server, wait_until


class Protocol(unittest.TestCase):
    @unittest.skipUnless(shutil.which("redis-cli"), "redis-cli not installed")
    def test_redis_cli(self):
        s = server(self)

        def cli(*args):
            cmd = ["redis-cli", "-p", str(s.port), *args]
            return subprocess.run(cmd, capture_output=True, text=True, timeout=10).stdout.strip()

        self.assertEqual(cli("PING"), "PONG")
        self.assertEqual(cli("SET", "name", "hello world"), "OK")
        self.assertEqual(cli("GET", "name"), "hello world")
        self.assertEqual(cli("INCR", "n"), "1")
        self.assertEqual(cli("DEL", "name", "n"), "2")

    def test_random_splits_over_a_socket(self):
        s = server(self)
        rng = random.Random(1)
        commands = [("SET", "k%d" % i, bytes(rng.randrange(256) for _ in range(rng.randrange(300))))
                    for i in range(500)]
        stream = b"".join(encode(*c) + encode("GET", c[1]) for c in commands)
        c = s.client()
        pos = 0
        while pos < len(stream):
            n = rng.choice([1, 2, 7, 100, 5000])
            c.sock.sendall(stream[pos:pos + n])
            pos += n
        for cmd in commands:
            self.assertEqual(c.read(), "OK")
            self.assertEqual(c.read(), cmd[2])
        c.close()

    def test_protocol_error_closes_only_that_client(self):
        s = server(self)
        good, bad = s.client(), s.client()
        bad.sock.sendall(encode("PING") + b"*1\r\n$zz\r\n")
        self.assertEqual(bad.read(), "PONG")
        self.assertIn("Protocol error", str(bad.read()))
        with self.assertRaises(ConnectionError):
            bad.read()
        self.assertEqual(good("PING"), "PONG")
        good.close()
        bad.close()

    @unittest.skipUnless(shutil.which("redis-server"), "redis-server not installed")
    def test_same_replies_as_real_redis(self):
        port = free_port()
        with tempfile.TemporaryDirectory() as d:
            redis = subprocess.Popen(
                ["redis-server", "--port", str(port), "--save", "", "--dir", d],
                stdout=subprocess.DEVNULL)
            try:
                wait_until(lambda: Client(port).close() is None, what="redis")
                ours, real = server(self).client(), Client(port)
                rng = random.Random(42)
                fixed = [
                    ("GET",), ("SET", "a"), ("NOPE", "x", "y"), ("SET", "a", "1", "EX"),
                    ("SET", "a", "1", "NX", "XX"), ("SET", "a", "1", "EX", "5", "PX", "5"),
                    ("SET", "a", "1", "EX", "9223372036854775807"), ("PING", "a", "b"),
                    ("EXPIRE", "a", "9223372036854775807"), ("SET", "a", " 1"), ("INCR", "a"),
                    ("SET", "a", "9223372036854775807"), ("INCR", "a"), ("ECHO", "")]
                for i, cmd in enumerate(fixed + [random_command(rng, 50) for _ in range(20000)]):
                    a, b = ours.raw(*cmd), real.raw(*cmd)
                    if isinstance(a, ReplyError) and isinstance(b, ReplyError):
                        a, b = str(a), str(b)
                    if cmd[0] == "TTL" and isinstance(a, int) and isinstance(b, int) and a > 0:
                        self.assertLessEqual(abs(a - b), 1, cmd)  # the clock may tick in between
                        continue
                    self.assertEqual(a, b, "command %d: %r" % (i, cmd))
                ours.close()
                real.close()
            finally:
                redis.terminate()
                redis.wait()


if __name__ == "__main__":
    unittest.main()
