# Container image for MiniRedisServer, the HTTP API used by the web GUI, and
# MiniRedisTcpServer / MiniRedisClient for cluster nodes. Used for deployment
# on Render (Docker web service) and by deploy/docker-compose.cluster.yml (a
# three-node cluster: docs/deployment.md); works with any Docker host.
#
#   docker build -t miniredis-server .
#   docker run --rm -p 8080:8080 -e MINIREDIS_ALLOWED_ORIGINS=http://localhost:5173 miniredis-server
#
# The server also runs the TCP line protocol on port 6380 and RESP on port
# 6381, but only on the container's loopback interface, so they are not
# reachable from outside unless you opt in (no TLS):
#   docker run --rm -p 8080:8080 -p 127.0.0.1:6380:6380 -p 127.0.0.1:6381:6381 \
#     -e MINIREDIS_TCP_HOST=0.0.0.0 -e MINIREDIS_RESP_HOST=0.0.0.0 miniredis-server
#
# Data lives in the container's memory only: every restart or redeploy starts
# with an empty database.
#
# The server runs as PID 1 (exec-form CMD below), so `docker stop` delivers
# SIGTERM to it directly: it stops HTTP, tells TCP clients, finishes accepted
# commands and exits 0 well within Docker's 10 s grace period. Component
# health is at GET /api/health (HTTP 503 when a component is down).
#
# Authentication (docs/security.md) is off unless MINIREDIS_AUTH=on. The
# first start then needs MINIREDIS_ADMIN_PASSWORD; users are kept in
# /data/users.db, so mount a volume there to keep them:
#   docker run --rm -p 8080:8080 -v miniredis-data:/data -e MINIREDIS_AUTH=on \
#     -e MINIREDIS_ADMIN_PASSWORD=... -e MINIREDIS_ALLOWED_ORIGINS=https://gui.example \
#     -e MINIREDIS_SECURE_COOKIES=on miniredis-server
# The container speaks plain HTTP: put TLS in front of it (Render does).

# --- Build stage --------------------------------------------------------------
FROM ubuntu:24.04 AS build

RUN apt-get update \
    && apt-get install -y --no-install-recommends g++ cmake ninja-build ca-certificates libsodium-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY cmake ./cmake
COPY include ./include
COPY src ./src
COPY tests ./tests
COPY benchmarks ./benchmarks

# The server option downloads two pinned, hash-checked header-only libraries
# (see cmake/MiniRedisServerDependencies.cmake). Compiler jobs are bounded
# (compiling the HTTP server and its tests takes much memory per job; with
# one job per core, a build in a 7 GB Docker Desktop VM failed): raise BUILD_JOBS on a
# builder with more memory, e.g. docker build --build-arg BUILD_JOBS=8 .
ARG BUILD_JOBS=4
RUN cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DMINIREDIS_BUILD_SERVER=ON \
        -DMINIREDIS_BUILD_BENCHMARKS=OFF \
    && cmake --build build --parallel ${BUILD_JOBS} \
    && ctest --test-dir build --output-on-failure --exclude-regex "^(E2E\.|ClusterProcess$)"
# Unit, concurrency, thread pool, networking, stress, service, cluster unit
# and HTTP API tests run during the image build, so a broken build never
# deploys. The E2E transcript tests and the multi-process cluster tests run on
# the development machine instead: they have only been verified on Windows,
# and the cluster tests start many processes and need several hundred MB.

# --- Runtime stage ------------------------------------------------------------
FROM ubuntu:24.04

# libsodium: password hashing (Argon2id) and secure random numbers.
RUN apt-get update \
    && apt-get install -y --no-install-recommends libsodium23 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --no-create-home --shell /usr/sbin/nologin miniredis \
    && mkdir /data && chown miniredis /data
COPY --from=build /src/build/MiniRedisServer /src/build/MiniRedisTcpServer /src/build/MiniRedisClient \
     /usr/local/bin/

# Listen on all interfaces inside the container. Render sets PORT itself;
# 8080 is the default for other hosts. Set MINIREDIS_ALLOWED_ORIGINS to the
# URL of the deployed frontend.
#
# Persistence is off unless MINIREDIS_PERSISTENCE=on. Its files go to /data;
# mount a volume there, or they are lost with the container:
#   docker run -e MINIREDIS_PERSISTENCE=on -v miniredis-data:/data ...
# (docs/persistence.md). `docker stop` lets the server write a final
# snapshot; give it time (--stop-timeout / stop_grace_period) for large data.
ENV MINIREDIS_HOST=0.0.0.0 \
    PORT=8080 \
    MINIREDIS_ALLOWED_ORIGINS=http://localhost:5173 \
    MINIREDIS_DATA_DIR=/data

USER miniredis
EXPOSE 8080
# GET /api/health is public and answers 503 when a component is down; bash's
# /dev/tcp avoids adding curl to the image. (Cluster nodes running
# MiniRedisTcpServer override this in the Compose file.)
HEALTHCHECK --interval=10s --timeout=3s --start-period=20s --retries=3 \
    CMD ["bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/${PORT} && printf 'GET /api/health HTTP/1.0\\r\\n\\r\\n' >&3 && head -n1 <&3 | grep -q ' 200 '"]
CMD ["/usr/local/bin/MiniRedisServer"]
