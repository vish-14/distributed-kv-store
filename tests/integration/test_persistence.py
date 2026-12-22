import os
import random
import re
import shutil
import subprocess
import threading
import time
import unittest

from kv import Proc, encode, server, wait_until


class Persistence(unittest.TestCase):
    def crash_during_writes(self, *flags, rounds=5, rewrite=False):
        """kill -9 at a random moment: every write that got a reply must survive."""
        s = server(self, "--appendonly", "yes", *flags)
        rng = random.Random(0)
        acked = {}
        for _ in range(rounds):
            stop = threading.Event()

            def writer(wid):
                c = s.client()
                n = acked.get(wid, 0)
                try:
                    while not stop.is_set():
                        n += 1
                        c("SET", "w%d" % wid, n)
                        acked[wid] = n
                except OSError:
                    pass
                finally:
                    c.close()

            threads = [threading.Thread(target=writer, args=(i,)) for i in range(8)]
            for t in threads:
                t.start()
            if rewrite:
                time.sleep(0.05)
                s.client().raw("BGREWRITEAOF")
            time.sleep(rng.uniform(0.05, 0.4))
            s.kill9()
            stop.set()
            for t in threads:
                t.join()
            s.start()
            c = s.client()
            for wid, n in acked.items():
                # One more than acked is fine: it was logged, but the reply was lost.
                self.assertIn(int(c("GET", "w%d" % wid)), (n, n + 1))
            c.close()
        self.assertGreater(sum(acked.values()), 100)

    def test_kill9_always(self):
        self.crash_during_writes("--appendfsync", "always")

    def test_kill9_everysec(self):
        self.crash_during_writes("--appendfsync", "everysec")

    def test_kill9_no(self):
        self.crash_during_writes("--appendfsync", "no")

    def test_kill9_during_compaction(self):
        self.crash_during_writes("--aof-rewrite-min-size", "2kb", rounds=8, rewrite=True)

    def test_restart_keeps_expiry_as_absolute_time(self):
        s = server(self, "--appendonly", "yes")
        c = s.client()
        c("SET", "short", "x", "PX", 300)
        c("SET", "long", "x", "EX", 100)
        c.close()
        s.kill9()
        time.sleep(0.4)  # the key expires while the server is down
        s.start()
        c = s.client()
        self.assertIsNone(c("GET", "short"))
        self.assertIn(c("TTL", "long"), (99, 100))
        c.close()

    def test_cut_off_last_record(self):
        s = server(self, "--appendonly", "yes")
        c = s.client()
        for i in range(10):
            c("SET", "k%d" % i, i)
        c.close()
        s.stop()
        os.truncate(s.path(), os.path.getsize(s.path()) - 3)
        s.start()
        c = s.client()
        self.assertEqual(c("DBSIZE"), 9)
        c("SET", "after", "1")  # the log must still be usable
        c.close()
        s.kill9()
        s.start()
        c = s.client()
        self.assertEqual(c("DBSIZE"), 10)
        c.close()

    def test_damaged_log_refuses_to_start(self):
        s = server(self, "--appendonly", "yes")
        c = s.client()
        for i in range(10):
            c("SET", "k%d" % i, "v" * 50)
        c.close()
        s.stop()
        with open(s.path(), "r+b") as f:
            f.seek(200)
            byte = f.read(1)[0]
            f.seek(200)
            f.write(bytes([byte ^ 1]))
        code = subprocess.run(s.command(), stderr=s.log, timeout=20).returncode
        self.assertEqual(code, 1)
        self.assertRegex(s.output(), r"damaged record.* at byte \d+")

    def test_compaction_under_load(self):
        s = server(self, "--appendonly", "yes", "--aof-rewrite-min-size", "64kb")
        c = s.client()
        for _ in range(300):
            c.sock.sendall(encode("INCR", "n") * 100)
            for _ in range(100):
                c.read()
        wait_until(lambda: "compacted" in s.output(), what="automatic compaction")
        c.close()
        s.stop()
        self.assertLess(os.path.getsize(s.path()), 30000 * 40)
        s.start()
        c = s.client()
        self.assertEqual(c("GET", "n"), b"30000")
        c.close()

    @unittest.skipUnless(shutil.which("strace"), "strace not installed")
    def test_always_replies_only_after_fsync(self):
        """Checks the real order of system calls, which kill -9 cannot test."""
        s = Proc("kvserver", "--appendonly", "yes", "--appendfsync", "always",
                 prefix=["strace", "-D", "-f", "-o", "/dev/stderr", "-e", "trace=write,fdatasync,sendto"])
        self.addCleanup(s.cleanup)
        env_backup = os.environ.get("ASAN_OPTIONS")
        os.environ["ASAN_OPTIONS"] = "detect_leaks=0"  # LeakSanitizer cannot run under ptrace
        try:
            s.start()
        finally:
            if env_backup is None:
                del os.environ["ASAN_OPTIONS"]
            else:
                os.environ["ASAN_OPTIONS"] = env_backup
        c = s.client()
        for i in range(20):
            c("SET", "k", i)
        c.close()
        time.sleep(0.2)
        # W = record written to the log, F = fsync finished, R = "+OK" sent
        order = ""
        for line in s.output().splitlines():
            if re.search(r"fdatasync\(\d+\) += 0", line):
                order += "F"
            elif "sendto(" in line and "+OK" in line:
                order += "R"
            elif "write(" in line and "SET" in line:
                order += "W"
        self.assertEqual(order, "WFR" * 20)


if __name__ == "__main__":
    unittest.main()
