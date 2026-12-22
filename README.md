# distributed-kv-store

A small distributed key-value store that speaks the Redis protocol. It is written from
scratch in C++17 for Linux, in about 3,000 lines. The event loop, the parser, the hash
table, the log, the replication and the router are all here in `src/`, with no networking
or storage library underneath. Start a server, point `redis-cli` at it, and it works.

The code is meant to be read. It shows what happens between typing `SET` and seeing `OK`:
when the data is really on disk, what a follower does after it loses its connection, and
which keys move when a node joins. `server.cpp` is the place to start.

## quick start

With Docker, this starts three nodes, a follower and a router, and runs a short demo:

```sh
docker compose run --build --rm demo
docker compose down
```

Or build it on Linux:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/kvserver --appendonly yes
```

```
$ redis-cli -p 6380
127.0.0.1:6380> SET city Hyderabad EX 100
OK
127.0.0.1:6380> TTL city
(integer) 100
127.0.0.1:6380> INCR visits
(integer) 1
```

## how it fits together

```
                 redis-cli
                     |
                 kvrouter              picks a node for each key
              /      |      \
       kvserver  kvserver  kvserver    one thread each, with a log on disk
           |
       kvserver                        follower, a live read-only copy
```

Each server runs one loop: read commands, run them, write the log, send the replies. The
reply always comes last. With `--appendfsync always`, an `OK` means the write was synced
to disk first.

## components

| Component | Files | What it does |
|---|---|---|
| Server | `server.cpp`, `net.cpp` | epoll event loop, client connections, replication |
| Parser | `resp.cpp` | reads RESP2 from input that can be cut at any byte |
| Commands | `commands.cpp` | `GET`, `SET`, `DEL`, `INCR`, `EXPIRE` and the others |
| Hash table | `dict.cpp` | chaining, resized a few buckets at a time |
| Store | `store.cpp`, `lru.h` | key expiry, memory limit, exact O(1) LRU eviction |
| Log | `aof.cpp` | append-only file with checksums, crash recovery, compaction |
| Replication | `server.cpp`, `backlog.h` | full snapshot, live stream, resync from an offset |
| Router | `router.cpp`, `hash_ring.cpp` | consistent hashing with virtual nodes |

## tech stack

- C++17, Linux system calls (`epoll`, `fork`, `fdatasync`)
- CMake, GoogleTest
- Python 3 for the integration tests and the benchmark script
- AddressSanitizer and UBSan
- Docker Compose, GitHub Actions

## usage

A follower of a running server:

```sh
mkdir -p f1
./build/kvserver --port 6381 --dir f1 --replicaof 127.0.0.1:6380
```

A router in front of three servers:

```sh
./build/kvrouter --port 6390 --nodes 127.0.0.1:7001,127.0.0.1:7002,127.0.0.1:7003
```

| Flag | Default | |
|---|---|---|
| `--port`, `--bind` | `6380`, `127.0.0.1` | address to listen on |
| `--dir` | `.` | where the log is kept, one directory per server |
| `--appendonly` | `no` | write every change to a log |
| `--appendfsync` | `everysec` | when to sync the log: `always`, `everysec`, `no` |
| `--maxmemory` | no limit | for example `100mb`; old keys are evicted above it |
| `--replicaof` | | `host:port` of the leader to follow |

Commands: `PING` `ECHO` `GET` `SET` `DEL` `EXISTS` `INCR` `EXPIRE` `PEXPIRE` `PEXPIREAT`
`TTL` `PTTL` `DBSIZE` `INFO` `BGREWRITEAOF` `REPLICAOF`. `SET` takes `NX`, `XX`, `EX`, `PX`,
`EXAT` and `PXAT`.

## tests

```sh
ctest --test-dir build -j4 --output-on-failure
```

There are 49 unit tests and 27 integration tests. The integration tests start real
servers and then make trouble: `kill -9` in the middle of writes, a log cut short or with
a flipped bit, a dropped replication link, a dead leader, a client that never reads its
replies. One test sends 20,000 random commands to this server and to real Redis, and
compares every reply.

## benchmarks

`redis-benchmark` with 50 clients and 64-byte values, next to Redis 7.0.15. Median of 5
runs, with the slowest and fastest run in brackets. Intel i5-1240P laptop, Ubuntu 24.04 in
Docker on WSL2, client and server on the same machine.

| Scenario | Command | kvserver req/s (range) | p50 / p99 ms | Redis req/s (range) | p50 / p99 ms |
|---|---|--:|--:|--:|--:|
| in memory | PING | 118.8k (117.9-120.2) | 0.21 / 0.43 | 117.6k (117.1-119.9) | 0.21 / 0.50 |
| in memory | SET | 122.5k (66.7-126.3) | 0.21 / 0.51 | 100.0k (69.4-133.0) | 0.24 / 0.77 |
| in memory | GET | 107.3k (68.5-121.1) | 0.22 / 0.72 | 100.6k (71.0-122.9) | 0.23 / 0.69 |
| in memory | INCR | 69.3k (43.9-122.9) | 0.37 / 0.91 | 65.6k (54.6-125.3) | 0.38 / 1.27 |
| in memory, pipeline of 16 | SET | 382.0k (331.8-395.6) | 1.69 / 4.71 | 365.5k (339.4-446.0) | 1.75 / 4.54 |
| in memory, pipeline of 16 | GET | 522.5k (331.8-1094.1) | 1.18 / 2.99 | 457.0k (380.5-561.8) | 1.44 / 3.35 |
| log, fsync everysec | SET | 40.4k (26.8-54.8) | 0.56 / 4.82 | 33.3k (23.3-41.4) | 0.67 / 6.79 |
| log, fsync always | SET | 5.8k (4.9-6.8) | 8.41 / 16.18 | 6.8k (4.7-9.7) | 7.29 / 10.68 |

The ranges overlap in every row, so on this laptop the two are too close to call. Every
single run is in `bench/results.json`. To repeat it:

```sh
python3 bench/bench.py --bin build
```

When a fourth node joins three others, 24.48% of 1,000,000 keys move to it. The ideal is
25%. With plain `hash % N`, 75.02% would move. `./build/ring_stats` prints the numbers.
