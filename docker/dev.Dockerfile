# Toolchain for building, testing and benchmarking on any machine with Docker.
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ cmake ninja-build libgtest-dev python3 redis-server redis-tools \
    git ca-certificates clang-format strace \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
