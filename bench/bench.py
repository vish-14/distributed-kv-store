#!/usr/bin/env python3
"""Runs redis-benchmark against kvserver and real Redis and prints a Markdown table.

The machine is a hybrid laptop CPU inside a VM. Throughput jumps by a factor of
two with the clock speed and with the kind of core a process lands on. So the two
servers alternate about a second apart (a slow phase hits both), and every run
starts a new process (one unlucky placement cannot affect all runs). The table
has the median and the min-max range. Every single result goes to a JSON file.
"""
import argparse
import csv
import io
import json
import os
import platform
import shutil
import socket
import statistics
import subprocess
import tempfile
import time

COMMON = ["-c", "50", "-r", "100000", "-d", "64"]
SCENARIOS = [
    # name, server flags, redis-benchmark flags, tests
    ("in memory", [], ["-n", "50000", "-P", "1"], ["ping_mbulk", "set", "get", "incr"]),
    ("in memory, pipeline of 16", [], ["-n", "500000", "-P", "16"], ["set", "get"]),
    ("log, fsync everysec", ["--appendonly", "yes", "--appendfsync", "everysec"],
     ["-n", "50000", "-P", "1"], ["set"]),
    ("log, fsync always", ["--appendonly", "yes", "--appendfsync", "always"],
     ["-n", "10000", "-P", "1"], ["set"]),
]
PORTS = {"kvserver": 7001, "redis": 7002}


def start(which, bin_dir, flags):
    workdir = tempfile.mkdtemp(prefix="bench-")
    cmd = {"kvserver": [os.path.join(bin_dir, "kvserver")], "redis": ["redis-server", "--save", ""]}[which]
    port = PORTS[which]
    proc = subprocess.Popen(cmd + ["--port", str(port), "--dir", workdir, *flags],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port)).close()
            return proc, workdir
        except OSError:
            time.sleep(0.02)
    raise SystemExit(which + " did not start")


def tests_to_run(test):
    return "set,get" if test == "get" else test  # GET needs data in the empty server


def measure(which, bench_flags, test):
    cmd = ["redis-benchmark", "-p", str(PORTS[which]), "--csv", *COMMON, *bench_flags, "-t", tests_to_run(test)]
    out = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout
    rows = list(csv.DictReader(io.StringIO(out[out.index('"test"'):])))
    row = rows[-1]
    return {k: float(row[k]) for k in ("rps", "p50_latency_ms", "p99_latency_ms")}


def cell(runs):
    med = {k: statistics.median(r[k] for r in runs) for k in runs[0]}
    rps = sorted(r["rps"] / 1000 for r in runs)
    return "%.1fk (%.1f-%.1f) | %.2f / %.2f" % (
        med["rps"] / 1000, rps[0], rps[-1], med["p50_latency_ms"], med["p99_latency_ms"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="build", help="directory with kvserver")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--out", default="bench/results.json")
    a = ap.parse_args()

    cpu = next((l.split(":")[1].strip() for l in open("/proc/cpuinfo") if "model name" in l), "?")
    version = subprocess.run(["redis-server", "--version"], capture_output=True, text=True).stdout
    machine = {"cpu": cpu, "cpus": os.cpu_count(), "kernel": platform.release(),
               "redis": version.split()[2].removeprefix("v="),
               "date": time.strftime("%Y-%m-%d"), "runs": a.runs}
    print(json.dumps(machine), "\n", flush=True)
    print("| Scenario | Command | kvserver req/s (range) | p50 / p99 ms | Redis req/s (range) | p50 / p99 ms |")
    print("|---|---|--:|--:|--:|--:|")

    raw = []
    for name, flags, bench_flags, tests in SCENARIOS:
        for test in tests:
            runs = {"kvserver": [], "redis": []}
            for i in range(a.runs):
                for which in list(PORTS) if i % 2 == 0 else reversed(PORTS):
                    proc, workdir = start(which, a.bin, flags)
                    try:
                        runs[which].append(measure(which, bench_flags, test))
                    finally:
                        proc.terminate()
                        proc.wait()
                        shutil.rmtree(workdir, ignore_errors=True)
            raw.append({"scenario": name, "test": test, "server_flags": flags, "runs": runs,
                        "benchmark": ["redis-benchmark", *COMMON, *bench_flags, "-t", tests_to_run(test)]})
            label = test.removesuffix("_mbulk").upper()
            print("| %s | %s | %s | %s |" % (name, label, cell(runs["kvserver"]), cell(runs["redis"])),
                  flush=True)
    with open(a.out, "w") as f:
        json.dump({"machine": machine, "results": raw}, f, indent=1)


if __name__ == "__main__":
    main()
