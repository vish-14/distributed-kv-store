#!/bin/bash
# Runs inside the compose network. Prints each command before its result.
set -e
run() { echo "\$ redis-cli -h $*"; redis-cli -h "$@"; echo; }

echo "== Write 3000 keys through the router; it picks the node =="
for i in $(seq 3000); do echo "SET user:$i name-$i"; done | redis-cli -h router -p 6390 | sort | uniq -c
run router -p 6390 GET user:42
run router -p 6390 WHICHNODE user:42

echo "== How the keys are spread =="
for n in node1 node2 node3; do echo "$n: $(redis-cli -h $n -p 6380 DBSIZE) keys"; done
echo

echo "== One DEL over keys on different nodes =="
run router -p 6390 DEL user:1 user:2 user:3 user:4

echo "== Expiry =="
run router -p 6390 SET session abc EX 100
run router -p 6390 TTL session

echo "== node1 has a follower: same keys, read only =="
sleep 1
run node1-follower -p 6380 DBSIZE
run node1-follower -p 6380 SET x 1
redis-cli -h node1 -p 6380 INFO | grep -E 'repl_offset|connected_slaves|lag'
