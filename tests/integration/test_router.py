import random
import unittest

from kv import Proc, encode, server, wait_until


class Router(unittest.TestCase):
    def setUp(self):
        self.nodes = [server(self) for _ in range(3)]
        names = ",".join("127.0.0.1:%d" % n.port for n in self.nodes)
        self.router = Proc("kvrouter", "--nodes", names)
        self.addCleanup(self.router.cleanup)
        self.router.start()
        self.c = self.router.client()
        self.addCleanup(self.c.close)

    def test_keys_are_spread_and_found_again(self):
        for i in range(3000):
            self.c("SET", "k%d" % i, i)
        for i in range(3000):
            self.assertEqual(self.c("GET", "k%d" % i), str(i).encode())
        sizes = []
        for n in self.nodes:
            nc = n.client()
            sizes.append(nc("DBSIZE"))
            nc.close()
        self.assertEqual(sum(sizes), 3000)
        self.assertGreater(min(sizes), 600)

    def test_pipelined_replies_keep_their_order(self):
        rng = random.Random(1)
        clients = [self.router.client() for _ in range(10)]
        expected = []
        for n, c in enumerate(clients):
            stream, want = b"", []
            for i in range(2000):
                if rng.random() < 0.1:
                    stream += encode("ECHO", i)  # answered by the router itself
                    want.append(str(i).encode())
                else:
                    k = "c%d-%d" % (n, i)
                    stream += encode("SET", k, i) + encode("GET", k)
                    want += ["OK", str(i).encode()]
            c.sock.sendall(stream)
            expected.append(want)
        for c, want in zip(clients, expected):
            self.assertEqual([c.read() for _ in want], want)
            c.close()

    def test_multi_key_commands_add_up_across_nodes(self):
        keys = ["m%d" % i for i in range(100)]
        for k in keys:
            self.c("SET", k, "1")
        self.assertEqual(self.c("EXISTS", *keys, "missing"), 100)
        self.assertEqual(self.c("DEL", *keys, "missing"), 100)
        self.assertEqual(self.c("EXISTS", *keys), 0)

    def test_one_node_down(self):
        for i in range(300):
            self.c("SET", "k%d" % i, i)
        dead = self.nodes[0]
        dead.kill9()
        failed = 0
        for i in range(300):
            reply = self.c.raw("GET", "k%d" % i)
            owner = self.c("WHICHNODE", "k%d" % i).decode()
            if owner.endswith(":%d" % dead.port):
                self.assertRegex(str(reply), "unreachable|lost node")
                failed += 1
            else:
                self.assertEqual(reply, str(i).encode())
        self.assertGreater(failed, 0)
        dead.start()
        wait_until(lambda: all(self.c("SET", "k%d" % i, i) == "OK" for i in range(300)),
                   what="router to reconnect")


if __name__ == "__main__":
    unittest.main()
