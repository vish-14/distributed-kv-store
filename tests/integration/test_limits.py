import time
import unittest

from kv import encode, server


class Limits(unittest.TestCase):
    def test_lru_eviction_keeps_hot_keys(self):
        s = server(self, "--maxmemory", "1mb", "--appendonly", "yes")
        c = s.client()
        c("SET", "hot", "h")
        for i in range(5000):
            c("SET", "k%d" % i, "x" * 500)
            if i % 100 == 0:
                self.assertEqual(c("GET", "hot"), b"h")
        info = c.info()
        self.assertLessEqual(int(info["used_memory"]), 1 << 20)
        self.assertGreater(int(info["evicted_keys"]), 1000)
        self.assertIsNone(c("GET", "k0"))
        self.assertEqual(c("GET", "k4999"), b"x" * 500)
        self.assertIn("OOM", str(c.raw("SET", "huge", "x" * (2 << 20))))
        keys = c("DBSIZE")
        c.close()
        # Evictions are in the log, so a restart gives the same keys.
        s.kill9()
        s.start()
        c = s.client()
        self.assertEqual(c("DBSIZE"), keys)
        self.assertEqual(c("GET", "hot"), b"h")
        c.close()

    def test_expired_keys_are_removed_without_being_read(self):
        s = server(self)
        c = s.client()
        for i in range(500):
            c("SET", "k%d" % i, "v", "PX", 100)
        time.sleep(1.5)
        self.assertEqual(c("DBSIZE"), 0)
        c.close()

    def test_slow_client_does_not_use_up_memory_or_block_others(self):
        s = server(self)
        fast, slow = s.client(), s.client()
        fast("SET", "big", "x" * (1 << 20))
        want = 1000  # 1000 replies of 1 MB, which the slow client does not read
        slow.sock.sendall(encode("GET", "big") * want)
        time.sleep(1)
        start = time.time()
        for _ in range(100):
            fast("PING")
        self.assertLess(time.time() - start, 2)
        with open("/proc/%d/status" % s.proc.pid) as f:
            rss_kb = int(next(l for l in f if l.startswith("VmRSS")).split()[1])
        self.assertLess(rss_kb, 300 * 1024)
        for _ in range(want):  # and once it reads, it gets every reply
            self.assertEqual(len(slow.read()), 1 << 20)
        slow.close()
        fast.close()


if __name__ == "__main__":
    unittest.main()
