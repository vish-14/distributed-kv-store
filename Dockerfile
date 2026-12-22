FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake ninja-build libgtest-dev \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY src src
COPY tests tests
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build --target kvserver kvrouter

FROM ubuntu:24.04
# redis-tools gives redis-cli, for the health checks and the demo.
RUN apt-get update && apt-get install -y --no-install-recommends redis-tools \
 && rm -rf /var/lib/apt/lists/* && useradd -r kv && mkdir /data && chown kv /data
COPY --from=build /src/build/kvserver /src/build/kvrouter /usr/local/bin/
COPY docker/demo.sh /usr/local/bin/demo.sh
USER kv
WORKDIR /data
