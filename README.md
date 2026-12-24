# MiniRedis

MiniRedis is a Redis-inspired key-value database I built in C++20. It keeps data in memory and supports basic commands like `SET`, `GET` and `DELETE`. As I worked on it, I added key expiry, a memory limit, saving to disk, networking, replication, sharding and a web interface.

![MiniRedis dashboard](docs/assets/screenshots/dashboard.png)

*The dashboard of the web GUI*

## About the Project

I built MiniRedis to practise systems programming in C++ and to understand how a database like Redis works on the inside.

It started as a small command-line program that could store and read strings. Then I kept adding to it. I put it behind a server, made it save its data to disk, and built a web GUI for it. After that I worked on running several servers together as a cluster.

You can use it in three ways:

- as a command-line program on its own
- as a server that clients connect to over TCP or HTTP
- as a cluster of several servers that share the data

It's a learning project, not a replacement for Redis. The cluster part is still experimental.

## Features

**Data**

- 22 commands, including `SET`, `GET`, `DELETE`, `MSET`, `MGET`, `INCR` and `EXPIRE`
- TTL: keys can expire automatically after a time you choose
- Optional memory limit that removes the least recently used keys first
- Safe to use from many threads at once

**Networking**

- TCP server with a simple text protocol
- Support for part of RESP2, the protocol Redis uses
- Pipelining, so a client can send many commands without waiting for each reply
- A small C++ client library
- A JSON HTTP API

**Saving data**

- Persistence: data can be saved to disk so it survives a restart
- Recovery after a crash, with checksums to detect damaged files

**Running it as a server**

- Optional login with hashed passwords and three roles (read-only, read-write, admin)
- CSRF protection and rate limiting for the web side
- Clean shutdown, health checks, logs and Prometheus metrics
- Settings from the command line, environment variables or a config file

**Cluster**

- Replication: one node keeps a copy of another node's data
- Sharding: keys are split across several nodes using 16384 hash slots
- Slots can be moved from one node to another while the cluster is running
- Failover: an admin can promote a replica when its primary needs to be replaced. The nodes can vote on it, so that two primaries don't accept writes at the same time

**Web GUI**

- Dashboard, command console, key browser, monitoring charts, cluster page, server info and settings

## Screenshots

I took these from a real three-node cluster running on my laptop with some test data.

| CLI Console | Key Browser |
|---|---|
| [![CLI Console](docs/assets/screenshots/cli-console.png)](docs/assets/screenshots/cli-console.png) | [![Key Browser](docs/assets/screenshots/key-browser.png)](docs/assets/screenshots/key-browser.png) |
| Run commands from the browser | Search keys and see their values and TTLs |

| Monitoring | Cluster |
|---|---|
| [![Monitoring](docs/assets/screenshots/monitoring.png)](docs/assets/screenshots/monitoring.png) | [![Cluster](docs/assets/screenshots/cluster.png)](docs/assets/screenshots/cluster.png) |
| Commands per second and latency | Nodes, replication and hash slots |

## How It Works

```mermaid
flowchart LR
    Client["Client<br/>or web GUI"] --> Server["Server<br/>TCP or HTTP"]
    Server --> Commands["Command<br/>processing"]
    Commands --> Storage["Storage<br/>engine"]
    Storage -.-> Disk[("Disk")]
    Server <-.-> Nodes["Other nodes"]
```

A client sends a command to the server. The server parses it, checks it and runs it on the storage engine, which holds all the keys in memory. Then the reply goes back to the client.

The dotted parts are optional. With persistence on, every change is also written to a file. With clustering on, the server passes a command to another node if that node owns the key.

The command-line program uses the same command processing and storage code, just without a server in front.

For more detail, see [architecture](docs/architecture.md) and [design decisions](docs/design_decisions.md).

## Technologies Used

- **Database and servers:** C++20, CMake, Ninja
- **Libraries:** libsodium for passwords and security, cpp-httplib for HTTP, nlohmann/json for JSON
- **Web GUI:** React, TypeScript, Vite, Node.js
- **Containers:** Docker, Docker Compose

## Getting Started

### What you need

A C++20 compiler, CMake 3.20 or newer, Ninja, Git and libsodium.

On Windows, I use [MSYS2](https://www.msys2.org/). Run this in its MinGW 64-bit shell, then add `C:\msys64\mingw64\bin` to your `PATH`:

```bash
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja mingw-w64-x86_64-libsodium
```

On Ubuntu or Debian:

```bash
sudo apt-get install -y g++ cmake ninja-build git libsodium-dev
```

### Build

```powershell
git clone https://github.com/charansaiyalla/MiniRedis.git
cd MiniRedis
cmake -S . -B build -G Ninja
cmake --build build
```

### Run

The commands below are for PowerShell. On Linux, use `./build/MiniRedis` and so on.

Start the command-line version:

```powershell
.\build\MiniRedis.exe
```

```text
miniredis> SET user:1 Alice Smith
OK
miniredis> GET user:1
Alice Smith
miniredis> EXPIRE user:1 60
1
```

Type `HELP` to see all the commands, or look at the [command reference](docs/commands.md).

To run it as a server, start this in one terminal:

```powershell
.\build\MiniRedisTcpServer.exe
```

Then connect from another:

```powershell
.\build\MiniRedisClient.exe
```

By default, data is only kept in memory. To save it to disk, turn persistence on before you start the server:

```powershell
$env:MINIREDIS_PERSISTENCE = "on"; .\build\MiniRedisTcpServer.exe
```

The other settings, like ports, the memory limit and logins, are in the [configuration guide](docs/configuration.md). If the build gives you trouble, check [build and installation](docs/build_and_installation.md).

## Running the GUI

The GUI needs Node.js 22.18 or newer, and the HTTP server, which is a separate build option. If the TCP server is still running, stop it first, because they use the same ports.

```powershell
cmake -S . -B build-server -G Ninja -DMINIREDIS_BUILD_SERVER=ON
cmake --build build-server
.\build-server\MiniRedisServer.exe
```

In a second terminal:

```powershell
cd web
npm ci
npm run dev
```

Then open <http://localhost:5173>.

Login is off by default, and the server only listens on your own machine. If you want to open it to others, read the [security guide](docs/security.md) first.

## Running a Cluster

The easiest way is Docker Compose, which starts three nodes. Copy `deploy/.env.example` to `deploy/.env`, set the two secrets in it, and run:

```powershell
docker compose -f deploy/docker-compose.cluster.yml --env-file deploy/.env up -d --build
```

Once the nodes are healthy, run `CLUSTER SETUP` once to divide the keys between them. The [deployment guide](docs/deployment.md#docker-compose-cluster) shows how to do that and how to add a replica.

You can also [run three nodes without Docker](docs/cluster.md#a-three-node-cluster).

## Running Tests

```powershell
ctest --test-dir build --output-on-failure
```

For the GUI:

```powershell
cd web
npm test
```

There are 522 C++ tests in the normal build, or 561 when the HTTP server is included. CTest groups them, so it shows 34 or 36 entries instead. The GUI has 58 tests of its own.

Some of the tests start real servers, kill or freeze them in the middle of their work, and check that the data is still correct. I tested on Windows and in an Ubuntu container, where I also ran the tests with sanitizers to look for memory errors and data races. More about this is in [testing](docs/testing.md).

## What I Learned

- **C++ and memory:** I used RAII and standard containers, so there is no manual `new` or `delete`. For the memory limit, I had to estimate how much memory each key really takes, not just the length of its text.
- **Threads and locks:** The storage engine uses a single lock. That made it easier to get right, but my benchmarks showed that adding more threads doesn't make it faster.
- **TCP and RESP:** TCP doesn't keep messages separate. One read can contain half a command or twenty of them, so the server has to put them back together.
- **Persistence and crash recovery:** Writing to a file doesn't mean the data is safely on disk yet. You have to choose between speed and how much you can lose in a crash.
- **Replication and sharding:** A node can't tell whether another node has crashed or is just slow. That is why failover is manual here, and why the nodes can vote on it.
- **Testing, benchmarking and Docker:** Running the tests on Linux in Docker found a thread pool bug that the Windows runs had missed. The benchmarks also showed that three shards on one laptop are slower than a single node.

## Limitations

MiniRedis is not production-ready. These are the main things to know:

- Failover is manual. There is no Raft or Paxos.
- Replication is asynchronous by default, so a failover can lose the newest writes. Reads from a replica, or from a primary that was just replaced, can be out of date.
- The protection against two active primaries only works when voting is set up. It also assumes that the nodes' clocks run at about the same speed and that the machines aren't paused.
- There is no built-in TLS. Traffic between cluster nodes is authenticated but not encrypted, so it needs a private network.
- Only part of RESP2 is supported, so most Redis tools won't work with it.
- Values are strings only. There are no lists, hashes, sets or transactions.
- Persistence and login are off by default. With the default save setting, a system crash can lose about the last second of writes.
- Commands run one at a time because of the single lock.
- I have only tested clusters on one machine, not over a real network.

The full list is in [limitations and future scope](docs/limitations_and_future_scope.md).

## Documentation

- **Using it:** [commands](docs/commands.md), [configuration](docs/configuration.md), [web GUI](docs/web_gui.md), [troubleshooting](docs/troubleshooting.md)
- **How it's built:** [overview](docs/project_overview.md), [architecture](docs/architecture.md), [modules](docs/modules.md), [design decisions](docs/design_decisions.md), [project structure](docs/project_structure.md)
- **Networking and APIs:** [TCP server](docs/networking.md), [RESP](docs/protocol.md), [HTTP API](docs/api.md), [metrics](docs/metrics.md)
- **Data and security:** [persistence](docs/persistence.md), [reliability](docs/reliability.md), [security](docs/security.md)
- **Cluster:** [cluster basics](docs/cluster.md), [replication](docs/replication.md), [sharding](docs/sharding.md), [deployment](docs/deployment.md)
- **Results:** [testing](docs/testing.md), [performance](docs/performance.md)
