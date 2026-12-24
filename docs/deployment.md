# Deployment

This page covers two deployments: a [Docker Compose cluster](#docker-compose-cluster) (three MiniRedis nodes on one Docker host), and the web GUI on Vercel and Render (from [Security of a public deployment](#security-of-a-public-deployment) on).

## Docker Compose cluster

`deploy/docker-compose.cluster.yml` starts a three-node cluster ([cluster.md](cluster.md)) from the repository's `Dockerfile`:

| Service | Program | Published on the host | Role |
|---|---|---|---|
| `node1` | `MiniRedisServer` (HTTP API + TCP + RESP) | `127.0.0.1:8080` (HTTP), `127.0.0.1:6381` (RESP) | primary |
| `node2` | `MiniRedisTcpServer` | `127.0.0.1:6382` (RESP) | primary |
| `node3` | `MiniRedisTcpServer` | `127.0.0.1:6383` (RESP) | primary |
| `replica1` (profile `replicas`) | `MiniRedisTcpServer` | `127.0.0.1:6391` (RESP) | replica of `node1` |

> **Status: run once on the development machine** (Docker Desktop, Linux engine): the image builds and passes its tests; all four containers became healthy; `CLUSTER SETUP`, routing through every node, a graceful restart, a SIGKILL with AOF recovery, a manual failover to `replica1` and the old primary's return as a replica all worked, and `docker compose stop` ended every node with exit code 0 ([testing.md](testing.md#linux-and-docker)). That first run found that a node refused to start because the shared peer list contained its own address; each node now lists only the others. It has not been run on a real container platform or for long.

**Design.**

- **Network separation.** Two networks. `cluster-bus` is `internal: true` (no route to the host or the internet), with fixed addresses (`172.28.0.11`–`13`, `.21`). Each node's bus listens **only** on its address there (`MINIREDIS_CLUSTER_HOST`), so cluster traffic cannot be reached from the client network or the host. `clients` carries client traffic, and its ports are published on the host's **loopback** interface only.
- **Secure defaults.** Authentication is on for every node. There are no default secrets: Compose refuses to start until `MINIREDIS_CLUSTER_SECRET` and `MINIREDIS_ADMIN_PASSWORD` are set in `deploy/.env`. Containers run as a non-root user. Nothing is published beyond loopback; for remote access put a TLS proxy in front ([security.md](security.md#9-tls)).
- **Persistent volumes.** Each node has a named volume at `/data` for its AOF, snapshots, users file and cluster directory (node id, epoch, known nodes, shard map, migration state). A recreated container keeps its identity and data.
- **Health checks.** `node1`: `GET /api/health` must answer 200 (503 when a component, including the cluster, is down). The TCP nodes: the RESP port must accept connections. Both use bash's `/dev/tcp`, so no extra tools are in the image.
- **Start-up order and recovery.** The other nodes wait for `node1` to be healthy (`depends_on: condition: service_healthy`). That is tidier, not required: nodes contact every address in `MINIREDIS_CLUSTER_PEERS` and reconnect with backoff. `restart: unless-stopped` restarts a crashed node. It comes back with its data and id, rejoins, and (as a primary that knows other nodes) stays fenced until a majority is reachable ([cluster.md](cluster.md#fencing)).
- **Graceful shutdown.** `docker stop` sends SIGTERM to the server (PID 1). The node announces it is leaving, finishes accepted commands, writes its final snapshot and exits 0. `stop_grace_period: 30s` leaves time for large data sets.

**Running it.**

```bash
cp deploy/.env.example deploy/.env          # then set both secrets: openssl rand -hex 24
docker compose -f deploy/docker-compose.cluster.yml --env-file deploy/.env up -d --build
docker compose -f deploy/docker-compose.cluster.yml --env-file deploy/.env ps      # wait for "healthy"
```

Assign the hash slots once, then check health. Run the client inside `node1`, where the RESP port is on its own loopback:

```bash
docker compose -f deploy/docker-compose.cluster.yml --env-file deploy/.env exec node1 \
  sh -c 'MINIREDIS_PASSWORD="$MINIREDIS_ADMIN_PASSWORD" MiniRedisClient --user admin 127.0.0.1 6381'
> CLUSTER INFO
> CLUSTER SETUP
> CLUSTER HEALTH
```

The Compose file configures no voters, so promoting `replica1` needs `CLUSTER PROMOTE UNCOORDINATED` (stop `node1` first). For coordinated promotion, give each node a fixed `MINIREDIS_NODE_ID` and all of them the same `MINIREDIS_CLUSTER_VOTERS` list ([replication.md](replication.md#coordinated-promotion)). To add the replica: `… --profile replicas up -d`. To stop everything (data stays in the volumes): `… down`. To delete the data too: `… down -v`.

The GUI (`web/`, `npm run dev`) talks to `node1` at `http://localhost:8080` and shows the whole cluster on its Cluster page.

## The web GUI on Vercel and Render

The web GUI has two independently deployed parts:

| Part | What it is | Suggested host |
| --- | --- | --- |
| Frontend (`web/`) | Static files built by Vite | Vercel |
| Backend (`MiniRedisServer`) | A C++ HTTP server holding the database in memory | Render, as a Docker web service |

> **Status:** the Dockerfile and these steps follow the providers' documentation, but they have **not** been tried on Vercel or Render. The image itself was built and run with Docker Desktop on the development machine ([testing.md](testing.md#linux-and-docker)). Treat the first deployment as a test, and check the build logs.

## Security of a public deployment

Read this before deploying:

- Authentication is **off by default**. Without it, anyone who finds the API URL can read every key and value, change them, and run `CLEAR`. For a public deployment, turn it on ([security.md](security.md)):
  - set `MINIREDIS_AUTH=on`;
  - set `MINIREDIS_ADMIN_PASSWORD` for the first start, then remove it;
  - set `MINIREDIS_SECURE_COOKIES=on` (Render serves HTTPS);
  - set `MINIREDIS_ALLOWED_ORIGINS` to the exact frontend URL;
  - attach a persistent disk at `/data`, so the users file (`/data/users.db`) survives redeploys.
- All logged-in users share **one** database. Roles limit what a user may do, not which keys they see.
- CORS only stops *browsers on other sites* from reading responses. It does not stop curl, scripts or bots; authentication does.
- Each client address is limited to 50 HTTP requests per second (`MINIREDIS_HTTP_RATE_LIMIT`). Behind Render's proxy all clients may share one address, so the limit applies to all of them together. There is no size quota beyond the 1 MiB request limit and `MINIREDIS_MAX_MEMORY`.
- `MiniRedisServer` also runs the TCP line protocol ([networking.md](networking.md)) and RESP ([protocol.md](protocol.md)). They listen on the container's loopback interface only (`127.0.0.1:6380` and `127.0.0.1:6381`) and are not exposed, so they are unreachable from outside. Render's web services route only the HTTP port anyway. Do not set `MINIREDIS_TCP_HOST` or `MINIREDIS_RESP_HOST` to `0.0.0.0` on a public host: the TCP ports have no TLS.

Without authentication, use a public deployment as a demo only, with throwaway data. Per-user databases are listed as future work in [limitations_and_future_scope.md](limitations_and_future_scope.md).

## 1. Backend on Render (Docker)

Render has no native C++ runtime, so the server runs from the repository's `Dockerfile`.

What the Dockerfile does:

1. Builds on `ubuntu:24.04` with GCC and CMake, using `MINIREDIS_BUILD_SERVER=ON`. This downloads the two pinned, hash-checked libraries.
2. Runs the unit, concurrency, thread pool, networking, stress, service and HTTP API tests. A failing test fails the deploy. The full test suite, including the multi-process cluster tests and the E2E scenarios, also passed in an Ubuntu container during development ([testing.md](testing.md#linux-and-docker)).
3. Copies only the `MiniRedisServer` binary into a fresh `ubuntu:24.04` image and runs it as an unprivileged user.
4. Sets `MINIREDIS_HOST=0.0.0.0`. Render provides `PORT` itself, and the server reads it.

Optionally set `MINIREDIS_MAX_MEMORY` (for example `64mb`) in Render's environment settings, so that a public demo cannot grow until the instance runs out of memory: over the limit, least recently used keys are evicted. The limit applies to the engine's estimated memory, so leave headroom for the rest of the process (about 8 MB at startup) below the instance's memory.

Steps:

1. In the Render dashboard, create a **Web Service** from this GitHub repository.
2. Set **Language** to *Docker*. The Dockerfile path is `./Dockerfile` at the repository root.
3. Add the environment variable `MINIREDIS_ALLOWED_ORIGINS` with your frontend's URL, for example `https://your-app.vercel.app`. Use no trailing slash, and separate several origins with commas.
4. Optionally set the health check path to `/api/health`.
5. Deploy. Check `https://<service>.onrender.com/api/health`, which should return `{"service":"MiniRedis","status":"ok"}`.

Behaviour to expect:

- **Every restart, redeploy or instance sleep empties the database**, unless persistence is on *and* `/data` is on a persistent disk. On Render, that means attaching a persistent disk (a paid feature) mounted at `/data` and setting `MINIREDIS_PERSISTENCE=on`. Without a disk, the files are lost with the container ([persistence.md](persistence.md#8-operation)).
- On free plans an idle service may be stopped and started again on the next request. The first request is slow, and the data is gone.
- Keep one instance. Each instance has its own separate database, so scaling out would split the data.

To run the same image locally, if you have Docker:

```bash
docker build -t miniredis-server .
docker run --rm -p 8080:8080 -e MINIREDIS_ALLOWED_ORIGINS=http://localhost:5173 miniredis-server
```

To keep the data across container restarts, turn persistence on and mount a volume at `/data` (the image sets `MINIREDIS_DATA_DIR=/data`):

```bash
docker run --rm -p 8080:8080 -e MINIREDIS_PERSISTENCE=on -v miniredis-data:/data miniredis-server
```

To also reach the TCP servers from your own machine, publish them on the host's loopback interface only:

```bash
docker run --rm -p 8080:8080 -p 127.0.0.1:6380:6380 -p 127.0.0.1:6381:6381 \
  -e MINIREDIS_TCP_HOST=0.0.0.0 -e MINIREDIS_RESP_HOST=0.0.0.0 miniredis-server
```

## 2. Frontend on Vercel

1. Create a Vercel project from this repository and set **Root Directory** to `web`.
2. Vercel detects Vite. The build command is `npm run build` and the output directory is `dist`.
3. Add the environment variable `VITE_API_BASE_URL` with the Render URL, for example `https://your-miniredis-api.onrender.com`, with no trailing slash.
4. Deploy. Then add the Vercel URL to the backend's `MINIREDIS_ALLOWED_ORIGINS` and redeploy the backend, if you haven't already.

`VITE_API_BASE_URL` is compiled into the JavaScript at build time. After changing it, redeploy the frontend. It is not a secret: anyone can read it in the browser.

The app is a single page and navigates with the URL hash, so no rewrite rules are needed.

## 3. Checklist

- [ ] `GET /api/health` on the backend returns `ok`.
- [ ] The frontend header shows **Connected** and the API URL you expect.
- [ ] `SET a 1` in the console updates the Dashboard and the Key Browser.
- [ ] The browser console shows no CORS errors. If it does, the frontend's exact origin (scheme, host, and port if any) is missing from `MINIREDIS_ALLOWED_ORIGINS`.
- [ ] You have read [Security of a public deployment](#security-of-a-public-deployment).
