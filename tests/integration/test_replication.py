import random
import threading
import time
import unittest

from kv import Proxy, dump, encode, random_command, server, wait_until

KEYS = ["k%d" % i for i in range(200)]


def follower_of(test, port, *flags):
    f = server(test, "--replicaof", "127.0.0.1:%d" % port, *flags)
    c = f.client()
    wait_until(lambda: c.info()["master_link_status"] == "up", what="first sync")
    c.close()
    return f


def wait_caught_up(leader, follower):
    wait_until(lambda: leader.info()["master_repl_offset"] == follower.info()["slave_repl_offset"],
               what="follower to catch up")


class Replication(unittest.TestCase):
    def test_full_copy_while_writes_continue(self):
        leader = server(self)
        lc = leader.client()
        rng = random.Random(3)
        for i in range(20000):
            lc.sock.sendall(encode("SET", "fill%d" % i, "x" * 100))
        for i in range(20000):
            lc.read()
        stop = threading.Event()

        def write():
            c = leader.client()
            while not stop.is_set():
                c.raw(*random_command(rng, len(KEYS)))
            c.close()

        t = threading.Thread(target=write)
        t.start()
        followers = [follower_of(self, leader.port) for _ in range(2)]
        time.sleep(0.5)
        stop.set()
        t.join()
        for f in followers:
            fc = f.client()
            wait_caught_up(lc, fc)
            self.assertEqual(dump(fc, KEYS), dump(lc, KEYS))
            self.assertEqual(fc("DBSIZE"), lc("DBSIZE"))
            self.assertIn("READONLY", str(fc.raw("SET", "a", "b")))
            fc.close()
        lc.close()

    def test_partial_resync_after_a_short_break(self):
        leader = server(self)
        lc = leader.client()
        proxy = Proxy(leader.port)
        self.addCleanup(proxy.close)
        fc = follower_of(self, proxy.port).client()
        rng = random.Random(4)
        for _ in range(5):
            for _ in range(200):
                lc.raw(*random_command(rng, len(KEYS)))
            proxy.blocked = True
            proxy.cut()
            for _ in range(200):
                lc.raw(*random_command(rng, len(KEYS)))
            proxy.blocked = False
            wait_caught_up(lc, fc)
            self.assertEqual(dump(fc, KEYS), dump(lc, KEYS))
        info = lc.info()
        self.assertEqual(info["sync_full"], "1")
        self.assertGreaterEqual(int(info["sync_partial_ok"]), 5)
        lc.close()
        fc.close()

    def test_full_resync_when_the_backlog_is_too_short(self):
        leader = server(self, "--repl-backlog-size", "1kb")
        lc = leader.client()
        proxy = Proxy(leader.port)
        self.addCleanup(proxy.close)
        fc = follower_of(self, proxy.port).client()
        proxy.blocked = True
        proxy.cut()
        for i in range(200):
            lc("SET", KEYS[i], "y" * 50)
        proxy.blocked = False
        wait_until(lambda: lc.info()["sync_full"] == "2", what="second full sync")
        wait_until(lambda: fc.info()["master_link_status"] == "up")
        wait_caught_up(lc, fc)
        self.assertEqual(dump(fc, KEYS), dump(lc, KEYS))
        lc.close()
        fc.close()

    def test_expiry_and_eviction_reach_the_follower(self):
        leader = server(self, "--maxmemory", "200kb")
        lc = leader.client()
        fc = follower_of(self, leader.port).client()
        for i in range(1000):
            lc("SET", "k%d" % i, "x" * 300, *(["PX", 200] if i % 3 == 0 else []))
        time.sleep(1)
        wait_caught_up(lc, fc)
        self.assertEqual(fc("DBSIZE"), lc("DBSIZE"))
        self.assertLess(fc("DBSIZE"), 1000)
        lc.close()
        fc.close()

    def test_leader_killed_then_follower_promoted(self):
        leader = server(self)
        lc = leader.client()
        follower = follower_of(self, leader.port, "--appendonly", "yes")
        second = follower_of(self, leader.port)
        fc, sc = follower.client(), second.client()
        for i in range(500):
            lc("SET", "k%d" % i, i)
        wait_caught_up(lc, fc)
        leader.kill9()
        lc.close()
        wait_until(lambda: fc.info()["master_link_status"] == "down")
        self.assertEqual(fc("GET", "k499"), b"499")  # reads still work
        self.assertIn("READONLY", str(fc.raw("SET", "a", "b")))
        # Promotion is manual. The other follower is pointed at the new leader.
        fc("REPLICAOF", "NO", "ONE")
        fc("SET", "new", "1")
        sc("REPLICAOF", "127.0.0.1", follower.port)
        wait_until(lambda: sc.raw("GET", "new") == b"1", what="second follower")
        self.assertEqual(sc("DBSIZE"), 501)
        fc.close()
        sc.close()
        # The follower's own log is complete too.
        follower.flags = ["--appendonly", "yes"]
        follower.kill9()
        follower.start()
        fc = follower.client()
        self.assertEqual(fc("DBSIZE"), 501)
        fc.close()

    def test_leader_restart_forces_a_full_copy(self):
        leader = server(self, "--appendonly", "yes")
        lc = leader.client()
        lc("SET", "a", "1")
        fc = follower_of(self, leader.port).client()
        lc.close()
        leader.kill9()
        leader.start()
        lc = leader.client()
        lc("SET", "b", "2")
        wait_until(lambda: fc.raw("GET", "b") == b"2")
        self.assertEqual(fc("GET", "a"), b"1")
        self.assertEqual(lc.info()["sync_full"], "1")  # counted since the restart
        lc.close()
        fc.close()

    def test_follower_that_does_not_read_is_dropped(self):
        leader = server(self, "--replica-output-limit", "1mb")
        lc = leader.client()
        stuck = leader.client()
        stuck.sock.sendall(encode("PSYNC", "?", "-1"))
        wait_until(lambda: lc.info()["connected_slaves"] == "1")
        for _ in range(200):
            lc("SET", "k", "x" * 100000)
        self.assertEqual(lc.info()["connected_slaves"], "0")
        lc.close()
        stuck.close()


if __name__ == "__main__":
    unittest.main()
