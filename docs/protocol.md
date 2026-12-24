# RESP protocol and client library

MiniRedis speaks a subset of **RESP2**, the Redis serialization protocol, on its own TCP port (default **6381**). It is binary-safe, typed and supports pipelining. The older line protocol ([networking.md](networking.md#2-the-line-protocol)) is unchanged and still served on port 6380. Both serve the **same database**, and so does the HTTP API.

The command set is MiniRedis' own ([commands.md](commands.md)), not Redis'. A Redis client that only sends commands MiniRedis knows (for example `redis-cli -p 6381 SET k v`, `GET k`, `PING`) works, but most Redis commands answer `-ERR Unknown command`.

This document covers:
1. [Choosing a protocol](#1-choosing-a-protocol)
2. [Wire format](#2-wire-format)
3. [Replies of each command](#3-replies-of-each-command)
4. [Errors, limits and connection lifecycle](#4-errors-limits-and-connection-lifecycle)
5. [Configuration](#5-configuration)
6. [Client library](#6-client-library)
7. [MiniRedisClient](#7-miniredisclient)
8. [Compatibility](#8-compatibility)
9. [Code layout and tests](#9-code-layout-and-tests)
10. [Performance](#10-performance)

## 1. Choosing a protocol

The server selects the protocol **by port**, never by guessing from the first bytes:

| Port | Protocol | Use it for |
|---|---|---|
| 6380 (`MINIREDIS_TCP_PORT`) | Line protocol | Typing commands, existing scripts, `MiniRedisClient --line` |
| 6381 (`MINIREDIS_RESP_PORT`) | RESP | Programs: binary values, values with spaces or line breaks, typed replies, the client library |

Detection was rejected because a line-protocol command such as `*` or `$5` would be ambiguous, and a wrong guess would silently corrupt a session.

## 2. Wire format

Every frame starts with a type byte and every header line ends with CRLF (`\r\n`).

| Type | Bytes | Example |
|---|---|---|
| Simple string | `+<text>\r\n` | `+OK\r\n` |
| Error | `-ERR <message>\r\n` | `-ERR Unknown command 'FOO'. Type HELP for a list of commands.\r\n` |
| Integer | `:<signed 64-bit>\r\n` | `:42\r\n` |
| Bulk string | `$<length>\r\n<bytes>\r\n` | `$6\r\nCharan\r\n` |
| Null | `$-1\r\n` | a missing key |
| Array | `*<count>\r\n` then `count` frames | `*2\r\n$1\r\n1\r\n$-1\r\n` |

**Requests** must be an array of one or more bulk strings: the command name, then its arguments, each exactly as bytes. There is no quoting or splitting: an argument may contain spaces, CR, LF, NUL or any other byte, and it may be empty.

```
*3\r\n$3\r\nSET\r\n$4\r\nname\r\n$11\r\nhello world\r\n
```

- The command name is case-insensitive, as at the CLI. Keys and values are case-sensitive.
- `SET key value EX seconds` takes the option as two more arguments; `EX` is case-insensitive.
- Empty arrays (`*0`) and null arrays (`*-1`) are ignored, as Redis does.
- Inline commands (plain text such as `PING\r\n`) are **not** supported: they get a protocol error, and the connection is closed. Use the line protocol on port 6380 for plain text.

**Pipelining.** A client may send any number of requests without waiting. Replies come back in request order, one per request. The server runs each connection's requests in order, at most 64 per batch on a worker thread.

**Replies** use simple strings, errors, integers, bulk strings, null and arrays. The client library accepts nested arrays and null arrays as well, although no current command produces them.

## 3. Replies of each command

| Command | Reply |
|---|---|
| `SET`, `MSET`, `CLEAR`, `FLUSHDB` | `+OK` |
| `GET` | bulk string, or null if the key is missing or expired |
| `MGET` | array of bulk strings and nulls, one per key in request order |
| `DELETE`, `EXISTS` | integer 1 or 0 |
| `SIZE`, `DBSIZE` | integer |
| `INCR`, `DECR` | integer: the new value |
| `EXPIRE`, `PERSIST` | integer 1 (changed) or 0 (missing key, or no TTL to remove) |
| `TTL` | integer: seconds left, `-1` without TTL, `-2` missing key |
| `PING` | `+PONG` |
| `INFO`, `HELP`, `COMMANDS` | bulk string with the same multi-line text the CLI prints |
| `QUIT`, `EXIT` | `+OK`, then the server closes the connection |

The difference from the line protocol is visible on `GET`: a stored value `(nil)` is the bulk string `$5\r\n(nil)\r\n`, while a missing key is null (`$-1`). The line protocol and the CLI print both as `(nil)`.

The CLI, the line protocol and HTTP still return text. Internally the processor builds a typed reply, and `renderReply()` turns it into exactly the text the CLI printed before. Tests check that the two agree for every command.

## 4. Errors, limits and connection lifecycle

| Situation | What the client receives | Then |
|---|---|---|
| Unknown command, wrong number of arguments, not an integer, … | `-ERR <message>`: the same message as the CLI, without `Error: ` | The session continues |
| Malformed request (not an array, not a bulk string, bad length, missing CRLF, header line longer than 32 bytes) | `-ERR Protocol error: <reason>`, after the replies to earlier complete requests | The server closes the connection: the stream cannot be resynchronised |
| Request larger than `MINIREDIS_RESP_MAX_REQUEST` (8 MiB) | `-ERR Protocol error: request larger than N bytes`, as soon as the declared or received size passes the limit | Closed |
| More than 1,048,576 arguments | `-ERR Protocol error: too many arguments …` | Closed |
| Reply larger than `MINIREDIS_TCP_MAX_RESPONSE` (64 MiB) | `-ERR Response too large (X bytes; limit Y bytes)`, instead of the reply. The command itself **did run** | The session continues |
| `QUIT` / `EXIT` | `+OK` | Closed; requests after it in the same burst are not run |
| Connection limit reached | `-ERR Server busy: connection limit reached (N connections)` | Closed |
| Idle timeout | `-ERR Idle timeout; closing the connection` | Closed |
| Server shutdown | `-ERR Server shutting down` | Closed |
| A handler throws | `-ERR Internal error: <reason>` | The session continues |

### Error codes

Most errors start with `ERR`. Errors that have their own code in Redis are sent with that code and without `ERR`, so that clients can tell them apart: `NOAUTH`, `WRONGPASS`, `NOPERM` (security), and `CLUSTERDOWN`, `CROSSSLOT`, `TRYAGAIN`, `READONLY`, `NOREPLICAS`, `REPLICALAG`, `STALEMAP`, `MOVED` (cluster; see [cluster.md](cluster.md#cluster-commands) and [troubleshooting.md](troubleshooting.md#cluster)). For example `-CROSSSLOT Keys in request don't hash to the same shard …`.

RESP has no "goodbye" frame, so the three server-initiated closes are sent as error replies. A client must expect the connection to close after them. The client library turns the close into a `ConnectionError`.

The request limit counts actual bytes. The decoder never allocates a declared length in advance. A client that announces `$500000000` but sends 3 bytes holds 3 bytes of server memory, and a declared length over the limit is refused at once.

Requests that are decoded but not yet executed (a pipeline waiting for its turn) count toward the connection's input buffer with their bytes **plus a fixed cost per request (64 bytes) and per argument (32 bytes)**, for the memory the decoded containers take. A stream of tiny requests (`*1\r\n$0\r\n\r\n`, 10 bytes each) therefore pauses reading from that connection once its queue is large, like a stream of large ones, instead of growing without bound.

A client disconnecting mid-request is handled like the line protocol: complete requests run, an incomplete one is dropped, and other clients are unaffected.

## 5. Configuration

The RESP server shares the TCP settings (workers, connection limit, idle timeout, response limit) with the line server. Each of the two servers has its **own** worker pool and connection limit.

| Variable | Default | Meaning |
|---|---|---|
| `MINIREDIS_RESP_ENABLED` | `1` | `0`/`false`/`off`/`no` runs without the RESP server |
| `MINIREDIS_RESP_HOST` | `MINIREDIS_TCP_HOST` (`127.0.0.1`) | Listen address |
| `MINIREDIS_RESP_PORT` | `6381` | Listen port; `0` picks a free port |
| `MINIREDIS_RESP_MAX_REQUEST` | `8mb` | Largest request (all arguments and framing), 64 bytes to 512 MiB |
| `MINIREDIS_TCP_MAX_RESPONSE` | `64mb` | Largest reply, both protocols, 1 KiB to 1 GiB |

`MINIREDIS_TCP_ENABLED` affects only the line protocol. Both `MiniRedisTcpServer` and `MiniRedisServer` start the RESP server.

## 6. Client library

`include/client/Client.hpp`, CMake target `miniredis_client`. It is a synchronous, blocking client: one connection, one thread at a time.

```cpp
#include "client/Client.hpp"
using miniredis::client::Client;

Client client("127.0.0.1", 6381);              // throws ConnectionError on failure
client.set("user:1", "Charan");
client.set("session", token, std::chrono::seconds(600));  // SET … EX 600
std::optional<std::string> name = client.get("user:1");    // std::nullopt if missing
std::int64_t visits = client.increment("visits");
bool removed = client.deleteKey("user:1");

// Pipelined: all requests are written, then all replies read.
std::vector<Reply> replies = client.executeBatch({{"INCR", "a"}, {"GET", "a"}, {"TTL", "a"}});

// Any command, with the typed reply (error replies are returned, not thrown).
Reply info = client.execute({"INFO"});
```

| Member | Behaviour |
|---|---|
| `Client()` / `Client(host, port, options)` | Unconnected / connected |
| `connect(host, port)`, `disconnect()`, `isConnected()` | Explicit lifecycle; `disconnect` is idempotent and the destructor calls it |
| `execute(args)` | One request, the `Reply` as received; `Reply::Type::Error` for an error reply |
| `executeBatch(commands)` | Pipelined; replies in order. The client reads while it writes, so a batch larger than the socket buffers cannot deadlock |
| `ping`, `set`, `get`, `deleteKey`, `exists`, `increment`, `decrement`, `getMany`, `setMany`, `expire`, `ttl`, `persist`, `size`, `flush`, `info`, `quit` | Typed helpers. An error reply throws `CommandError` |

`ClientOptions`:

| Field | Default | Meaning |
|---|---|---|
| `connectTimeout` | 5 s | For the TCP connect |
| `operationTimeout` | 10 s | For one `execute` or `executeBatch`: sending everything and receiving every reply |
| `reconnect` | `false` | If the connection is closed, connect again **before** the next command |
| `replyLimits` | 512 MiB bulk, 16M elements, depth 64 | Protects the client from a hostile or broken server |

Exceptions, all derived from `ClientError` (a `std::runtime_error`):

| Exception | When | Connection afterwards |
|---|---|---|
| `ConnectionError` | Connect failed, the server closed the connection, send/receive failed, the reply was malformed | Closed |
| `TimeoutError` (a `ConnectionError`) | A timeout expired | Closed: a late reply would otherwise be read as the answer to the next command |
| `CommandError` | A typed helper got an error reply; `what()` is the message without `ERR ` | Still open |

**No automatic retry.** When a connection fails after a request was sent, the client cannot know whether the server ran it. Re-sending `INCR` or `DECR` could apply it twice, and re-sending `SET` could overwrite a newer value written by another client in between. So the client reports the failure and never re-sends. The `reconnect` option only opens a new connection before the **next** command; whether to repeat the failed one is the caller's decision. Idempotent reads (`GET`, `EXISTS`, `TTL`) are safe to retry. `SET` is safe only if nobody else writes that key.

A `Client` is movable, not copyable, and not thread-safe: use one per thread.

## 7. MiniRedisClient

```
MiniRedisClient [--line] [host] [port]
```

RESP is the default (port 6381). `--line` selects the line protocol (port 6380), with exactly the old behaviour.

In RESP mode the client parses each typed line with the same `Parser` as the CLI. Typing works exactly as before: `SET greeting hello world` stores `hello world`. A parse error (an unknown command, a wrong argument count) is shown locally and nothing is sent. Replies are printed with the CLI's text rendering, so the output looks the same as before:

```
Connected to MiniRedis at 127.0.0.1:6381 (RESP). Type HELP for commands, QUIT to leave.
127.0.0.1:6381> MSET a 1 b 2
OK
127.0.0.1:6381> MGET a b zz
1) 1
2) 2
3) (nil)
127.0.0.1:6381> QUIT
Session closed.
```

An interactive client cannot type binary values, but programs using the library can store them.

## 8. Compatibility

- The line protocol, its port, its replies and `MiniRedisClient --line` are unchanged. Every earlier test still passes.
- The CLI's output is unchanged.
- HTTP `/api/command` takes a line of text and returns text, unchanged.
- `MiniRedisClient` without `--line` now expects RESP on 6381. Scripts that relied on the default port 6380 need `--line`.
- Data written over any interface is visible over all the others; tests check line ↔ RESP and service ↔ RESP.
- RESP3, inline commands, `AUTH` and `SELECT` are not supported.

## 9. Code layout and tests

| File | Content |
|---|---|
| `include/processor/Reply.hpp`, `src/processor/Reply.cpp` | Typed `Reply`, `renderReply()` |
| `include/net/RespProtocol.hpp`, `src/net/RespProtocol.cpp` | Encoders, `RespRequestDecoder` (server), `RespReplyDecoder` (client); pure, no sockets |
| `include/net/WireProtocol.hpp`, `src/net/WireProtocol.cpp` | The protocol interface the TCP server uses; the line and RESP implementations; `respServiceHandler` |
| `include/client/Client.hpp`, `src/client/Client.cpp` | The client library |
| `src/client_main.cpp` | `MiniRedisClient` |
| `benchmarks/RespBenchmark.cpp` | `miniredis_resp_bench` |

`TcpServer` is protocol-agnostic. Framing, encoding of errors and of the closing message come from a `WireProtocol` object, and everything else is shared: connection limits, idle timeout, output limits, batching on the thread pool and shutdown.

Tests:
- `RespProtocol` (22): the codec, every reply type, binary and empty values, nested arrays, byte-by-byte and random fragmentation, many requests in one read, malformed input, the size and argument limits, rendering, configuration.
- `RespServer` (22): over real sockets with the client library. They cover every command's reply, binary values, pipelining of 500 requests, a pipeline larger than the socket buffers, protocol errors, oversized requests and replies, 16 concurrent clients, line and RESP on one database, disconnects mid-request and mid-reply, reconnect, timeouts, connect failure, QUIT, shutdown and the connection limit.
- `Parser` and `CommandProcessor` gained tests for `parseArguments` and the typed replies.

## 10. Performance

Release build, 16 hardware threads, Windows 11, loopback. Full tables are in [benchmark_results/resp_protocol.md](benchmark_results/resp_protocol.md).

- Codec, one thread: about 6.5M small requests decoded per second; 3–4 GiB/s for 1 KiB values.
- One client, request/response: RESP about 20k ops/s (P50 47 µs, P99 about 100–130 µs); the line protocol about 23k ops/s (P50 43 µs). The difference of about 4 µs is the client library's `poll`-based I/O, which provides the timeouts; the server costs are equal.
- With 16 clients: RESP about 42–46k ops/s, line about 54k ops/s. The single I/O thread is the limit for both.
- Pipelining: a batch of 128 `GET`s takes about 125 µs, about **1M commands/s** from one client.
