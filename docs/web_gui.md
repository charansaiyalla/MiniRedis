# Web GUI

The web GUI is a browser front end for the existing MiniRedis engine. It does not replace the engine and has no database of its own. Every value it shows comes from the C++ `StorageEngine` running inside `MiniRedisServer`, fetched through the [HTTP API](api.md).

```mermaid
flowchart LR
    Browser["Browser<br/>React + TypeScript (web/)"]
    Client["API client<br/>web/src/api/client.ts"]
    Http["HttpServer<br/>cpp-httplib + JSON"]
    Service["MiniRedisService<br/>(shared with the TCP server)"]
    Parser["Parser"]
    Processor["CommandProcessor"]
    Storage["StorageEngine"]

    Browser --> Client
    Client -- "HTTP / JSON" --> Http
    Http --> Service
    Service --> Parser
    Service --> Processor
    Processor --> Storage
```

The native CLI (`MiniRedis`) still exists and is unchanged. It is a separate program with its own in-memory database, so data typed there does not appear in the GUI, and the reverse. `MiniRedisServer` also serves its database over TCP ([networking.md](networking.md)), so data written with `MiniRedisClient` to that server does appear in the GUI.

## Logging in

With authentication on (`MINIREDIS_AUTH=on`, [security.md](security.md)) the GUI first asks `GET /api/session` who is logged in, and shows a login form if nobody is.

- The password is sent once to `POST /api/login` and is never stored. The server answers with an `HttpOnly; SameSite=Strict` cookie that page scripts cannot read.
- Every request is sent with `credentials: 'include'`. The CSRF token from the login answer is kept in memory only, not in `localStorage` or `sessionStorage`, and is sent as `X-CSRF-Token` on `POST`, `PUT` and `DELETE`. After a reload, `GET /api/session` returns it again.
- When any request answers `401` (the session expired, was ended by a logout elsewhere, by a password change, or the user was deleted), the GUI returns to the login form with "Your session ended".
- When a write is refused only because the CSRF token no longer matches (the user logged in again in another tab), the GUI fetches the current session once, updates every page, and retries the request once. Other `403` answers are shown as they are.
- Every request has a time limit (covering the response body, not just the headers): 10 s, or 120 s for `CLUSTER PROMOTE`, `MIGRATE`, `REBALANCE` and `SETUP`, which may wait for a lease or move data. A request that runs out is reported as "The MiniRedis server did not answer within … s." The server may still have executed it: check the Cluster page before repeating a command.
- While the server is unreachable, the GUI checks again every 3 s and recovers by itself.
- The header shows the user name, a role badge and **Log out**. Logging in as someone else clears the console output and history.
- With authentication off, there is no login and everything is allowed. The Settings page says so.

### What each role sees

The server enforces the roles. The GUI only hides controls that would be refused anyway, and explains why.

| | Read-only | Read-write | Admin |
| --- | --- | --- | --- |
| Dashboard, Monitoring, Key Browser (view) | yes | yes | yes |
| Console reads (`GET`, `TTL`, `INFO`, …) | yes | yes | yes |
| Console writes, Key Browser **Delete** | refused; a notice and hints say so, and write examples are hidden | yes | yes |
| `CLEAR` / `FLUSHDB` | refused | refused | yes |
| Server Info configuration table | hidden | hidden | yes |
| Cluster page (view) | yes | yes | yes |
| Cluster administration (SETUP, MIGRATE, REBALANCE, PROMOTE, UNFENCE, FORGET) | hidden | hidden | yes |
| Change own password (Settings) | yes | yes | yes |
| User management (Settings) | no | no | yes |

## Pages

The sidebar has seven pages. The selected page is kept in the URL hash (`#dashboard`, `#console`, `#keys`, `#monitoring`, `#cluster`, `#info`, `#settings`).

### Live updates

The Dashboard, Key Browser, Monitoring, Cluster and Server Info pages refresh themselves:

- **One request at a time.** A page asks again only after the previous answer has arrived, at the chosen interval: 2, 5 (default), 10 or 30 s, set in Settings. A slow server therefore never receives a growing queue of requests, and an old answer can never overwrite a newer one.
- **Pause.** **Pause updates** in the header, or the Settings checkbox, stops polling on every page. Pages keep their last figures, and **Refresh** still updates a single page. Polling also stops while the browser tab is hidden, and resumes with an immediate request.
- **Freshness indicator.** Each page shows **Live · updated hh:mm:ss**, **Paused**, or **Stale** in red. Stale means the last request failed or no answer came for more than twice the interval. Stale figures are dimmed, not removed, and an error notice says whether the figures shown are from an earlier answer.
- The interval is the only thing stored in the browser (`localStorage`, key `miniredis.pollIntervalMs`).

### Dashboard

Live figures from `GET /api/stats` and `GET /api/metrics`.

| Card | Source | Honesty label |
| --- | --- | --- |
| Total Keys | `keys`, the same number as `SIZE` | Exact |
| Memory Used | `estimatedMemoryBytes`, a model of the engine's heap use | **Estimated** badge |
| Memory Limit | `maxMemoryBytes`; with a limit, the share in use | Exact limit; the share is of the estimate |
| Keys with TTL | `expiringKeys`, plus `expiredKeys` and `evictedKeys` since start | Exact |
| Stored Data | `dataBytes` | Exact |
| Server Process | `processMemoryBytes` from the OS | **OS reported** badge |
| Commands Executed | `miniredis_commands_total`, all protocols | Exact |
| Command Latency P99 | the command histogram since start; "—" before the first command | **Estimated** badge (bucket estimate) |
| Open Connections | TCP clients of the line and RESP servers | Exact |
| Persistence | healthy or FAILED, fsync policy, snapshots (only when persistence is on) | Exact |

The metrics cards are left out when the server runs with `MINIREDIS_METRICS=off`.

### CLI Console

A terminal with a `miniredis>` prompt and the native CLI's banner. **Enter** sends the line to `POST /api/command`, and the engine's reply is printed exactly as the CLI prints it.

- **Autocomplete.** While the first word is typed, matching commands are listed with their syntax. **Tab** (or a click) accepts one, and **↑/↓** move through the list. Commands the user's role may not run are marked "not allowed".
- **Usage hint.** Once the command name is typed, its syntax and summary are shown under the input.
- **History.** **↑/↓** recall earlier commands, up to 200, without repeats. **Esc** clears the input. History is kept in memory only: commands can contain values that should not be written to disk.
- **Copy.** Each result has a **Copy** button (shown on hover or focus). **Copy all** copies the whole transcript. **Clear output** empties the screen and does not touch the data.
- Commands run strictly in the order typed. A blank line does nothing. `EXIT`/`QUIT` print their message, and the console stays usable.
- After a successful write, the Dashboard and Key Browser reload.

### Key Browser

Server-side pages from `GET /api/keys?after=…&match=…&limit=…&valueLimit=200` ([api.md](api.md#get-apikeys)). Only one page is ever in the browser, so the size of the store does not matter.

- **Filter.** Plain text finds keys that contain it (`user` becomes the pattern `*user*`). Text with `*` or `?` is used as a glob as typed (`user:*`, `session:??`).
- **Paging.** 25, 50, 100 or 250 per page. **Next** uses the server's `nextCursor`. **Previous** steps back through the cursors already seen, so the server keeps no state. "51–100 of 124" counts the keys that match.
- **Columns.** Key, a value preview of at most 200 bytes, the full size, and the remaining TTL. **Show all** fetches the full value with `GET key`.
- **Delete** (read-write and admin) asks for confirmation, then runs `DELETE key`. Keys containing spaces cannot be sent on the command line, so they get no actions.
- The page follows changes made elsewhere at the polling interval.

### Monitoring

Polls `GET /api/metrics` ([metrics.md](metrics.md)) and works out what happened between two readings:

- **Rates**: commands and failing commands per second, TCP bytes in and out, HTTP requests.
- **Latency of the interval**: average, P50, P95 and P99 of the commands executed since the previous reading. They are computed from the differences between the two readings' histogram buckets, the same way as the server and Prometheus, and are capped at the observed maximum. Since-start values (min, max, P99) are shown beside them.
- **Gauges**: open connections, queued thread-pool tasks, keys, estimated memory.
- **Charts** of the last 90 readings: commands per second, P99 latency, memory and connections. Each has one series in the accent colour, a hover crosshair with a tooltip, and **Show data** for the same numbers as a table. An interval with no commands leaves a gap in the latency chart instead of a false zero.
- Per-command calls and errors since start; HTTP responses by class; rate-limited requests; logins (when authentication is on); persistence health and unsynced records.

The history is kept in the page and is lost on reload. For long-term history, scrape `/metrics` with Prometheus.

### Cluster

`GET /api/cluster` ([api.md](api.md#get-apicluster)) at the polling interval. Everything shown is the connected node's own view: node states are its suspicions, not facts, and the page says so.

- **Overview**: cluster state (`ok`, `degraded`, `fail`), healthy nodes out of the known ones, this node's role and epoch (with a **Fenced** badge), and how many hash slots are assigned in which map version. Problems are listed in a red notice.
- **Nodes**: id, state, role (a replica shows its primary and whether it is in sync), cluster bus and RESP addresses, epoch, replication offset, and when it was last heard from, with failed heartbeats. The row's tooltip has the full id and the last error.
- **Replication**: on a primary, its history id and offset, backlog, the acknowledgement policy, its write lease when voters are configured (held, with how many voters confirmed it, or lost and why writes are refused), and one row per replica (acknowledged offset, lag in records, last request). On a replica, its primary, link state, position and lag, full-sync progress, and how many full and partial synchronisations it has done.
- **Hash slots**: map version and hash, and per owner its slot ranges, slot count and share (a thin bar in the accent colour plus the percentage; the owner is named in the same row, so colour never carries identity).
- **Slot migrations**: running and recent migrations, newest first, with phase (green when done, red when failed), keys and bytes copied, and the error if any.
- **Routing and traffic**: forwarded commands and failures, routing refusals (CROSSSLOT, stale map, other), heartbeats, and bus authentication and protocol errors.
- **Administration** (admins only): buttons and forms for `CLUSTER SETUP`, `REBALANCE`, `UNFENCE`, `PROMOTE [FORCE] [ACCEPT-DATA-LOSS]` (two checkboxes, and a third, `UNCOORDINATED`, shown only when the cluster has no voters), **Reclaim write lease** (`CLUSTER PROMOTE` on a primary whose lease ended), `MIGRATE` (slot ranges and a target chosen from the healthy primaries) and `FORGET`. Each asks for confirmation, explaining the consequence, then sends the real command through `POST /api/command` and shows the server's answer verbatim. Nothing is simulated: a refused command shows its error. The promotion confirmation lists the exact command and, for each override chosen, its risk: `ACCEPT-DATA-LOSS` (writes the replica never received are lost), `FORCE` (promotes while the primary may still be alive; voters make it wait for the old lease), `UNCOORDINATED` (nothing stops two primaries: stop the old one first). The override checkboxes are cleared after every attempt and when the node's role changes, so a risky option is never carried over by accident. **Reclaim write lease** checks the node's current state first. While the page's data is stale, every administrative button is disabled, so nothing is decided on old figures. Targets of `MIGRATE` and `FORGET` are cleared when that node leaves the list.

Without clustering the page says so and explains how to turn it on. Loading, error and disconnected states are the same as on the other pages.

### Server Info

`GET /api/info`, refreshed every 15 s: version, uptime, platform, compiler and build type, the HTTP address and rate limit, the TCP listeners, which features are on, and the health of every component. Administrators also see the effective configuration: every setting, its value (secrets shown as `***`), where it came from, and whether it reloads without a restart.

### Settings

- **Live updates**: the refresh interval and the pause switch.
- **Your password** (authentication on): sets a new password with `PUT /api/users/<you>`.
- **Users** (admins): list users; add one with a role; change a role; delete one after confirmation. The server refuses to remove or demote the last administrator.

### Header

The API base URL, **Pause updates**, the connection indicator (**Connecting…**, **Connected** or **Disconnected**, from `GET /api/health` every 5 s), and the user. On reconnecting, the session and all data are reloaded from the server.

## Where state lives

| State | Where | Lifetime |
| --- | --- | --- |
| Keys and values | `StorageEngine` in `MiniRedisServer` (and on disk with persistence) | Until the server stops, or across restarts with persistence |
| Session | `mr_session` cookie, `HttpOnly`; unreadable by the page | Until logout, expiry (`MINIREDIS_SESSION_TIMEOUT`) or restart |
| CSRF token | A variable inside the API client | Until reload or logout |
| Displayed figures, key page, monitoring history | React state | Until the next fetch or reload |
| Console output and history | React state | Until reload or a different login |
| Refresh interval | `localStorage` | Until cleared |
| Selected page | URL hash | In the URL |

No passwords, tokens, keys or values are ever written to browser storage.

## Code layout (`web/`)

```text
web/src/
├── main.tsx, App.tsx          # entry; session gate, pages, shared console state
├── styles.css                 # theme (CSS variables)
├── api/
│   ├── client.ts              # the ONLY module that calls the API: cookies, CSRF, response validation
│   ├── client.test.ts
│   ├── cluster.ts             # GET /api/cluster types and validation
│   ├── cluster.test.ts
│   └── config.ts              # VITE_API_BASE_URL
├── hooks/
│   ├── useConnection.ts       # health polling
│   ├── useSession.ts          # login state, follows 401s
│   └── usePolling.ts          # one request at a time, pause, hidden tab, stale flag
├── lib/                       # pure functions, unit-tested with node --test
│   ├── commands.ts            # command list, roles, autocomplete
│   ├── history.ts             # console history
│   ├── keys.ts                # filter text -> glob
│   ├── metrics.ts             # series, rates, window percentiles
│   ├── chart.ts               # axis rounding
│   ├── preferences.ts         # refresh interval in localStorage
│   ├── consoleEntries.ts, format.ts
│   └── *.test.ts
└── components/
    ├── Header, Sidebar, ConnectionStatus, Notice, Freshness, StatCard, LineChart
    ├── LoginPage
    ├── Dashboard, CLIConsole + TerminalOutput, KeyBrowser + KeyValueRow
    └── Monitoring, Cluster, ServerInfo, Settings
```

TypeScript runs in its strictest practical mode (`strict`, `noUncheckedIndexedAccess`, `exactOptionalPropertyTypes`, no unused locals or parameters). No dependencies were added: charts are plain SVG.

## Theme

Near-black background (`#0b0b0c`), dark-gray cards (`#161618`), gray secondary surfaces (`#222226`), orange accent (`#f97316`), green for connected/success (`#22c55e`), white and light-gray text, and a soft red (`#f87171`) for errors. Flat colours only, with no gradients or animations. The colours are CSS variables at the top of `web/src/styles.css`. Below 760 px wide, the sidebar becomes a top tab bar.

## Running it locally

Two terminals. First the backend (see [build_and_installation.md](build_and_installation.md#web-gui-and-http-server)):

```powershell
cmake -S . -B build-server -G Ninja -DMINIREDIS_BUILD_SERVER=ON
cmake --build build-server
.\build-server\MiniRedisServer.exe
```

Then the frontend:

```powershell
cd web
npm ci
npm run dev
```

Open <http://localhost:5173>. Without a `web/.env.local`, the GUI uses `http://localhost:8080`. To point it somewhere else, copy `.env.example` to `.env.local` and set `VITE_API_BASE_URL`. If you change the frontend's address, add it to the server's `MINIREDIS_ALLOWED_ORIGINS`.

| Script | What it does |
| --- | --- |
| `npm run dev` | Vite dev server on port 5173 |
| `npm run typecheck` | `tsc --noEmit` (strict) |
| `npm run build` | Type-check, then a production build into `web/dist/` |
| `npm run preview` | Serve `web/dist/` on port 4173 (add `http://localhost:4173` to the allowed origins) |
| `npm test` | Unit tests with Node's built-in test runner (Node ≥ 22.18, which runs TypeScript directly) |

## Verification performed

Checked in a browser against the real `MiniRedisServer` (Debug, MinGW GCC 16.2, Windows 11), started with `MINIREDIS_AUTH=on` and `MINIREDIS_PERSISTENCE=on`:

1. The login form appeared. A wrong password showed "Invalid username or password." and the right one opened the Dashboard, with the user and an Admin badge in the header.
2. Console: `ex` listed `EXISTS`, `EXPIRE` and `EXIT` with their syntax. `se` + Tab gave `SET `. `SET user:1 Alice EX 600`, `SET user:2 Bob` and `INCR visits` succeeded, which shows that the CSRF header reached the server. `GET user:1` printed `Alice`, and ↑ recalled it.
3. Key Browser with 124 keys: page 1 showed 50 keys; **Next** showed `item:050` onwards; the filter `user` found `user:1` (TTL `9m 1s`) and `user:2` (TTL none). A 600-byte value showed a 200-byte preview, **Show all (600 B)** and its size.
4. Monitoring under about 8 commands per second: rates, interval P50/P95/P99 and the four charts updated every 5 s; the hover tooltip and **Show data** worked.
5. Server Info listed the version, build, listeners, the seven healthy components and the configuration, with the admin password shown as `***`.
6. Settings: the read-only user `viewer` was added. Logged in as `viewer`: the Key Browser had no Delete buttons, Server Info said only administrators see the configuration, the console showed the read-only notice, and `SET x 1` printed `Error: Your role (readonly) does not allow this.`
7. In the narrow pane the sidebar became a top tab bar and the header wrapped.
8. Cluster (final round, production build of the GUI against a live three-node cluster with voters, run once per node's HTTP port): Dashboard, Cluster, Console, Key Browser and Server Info worked with no browser console errors. `CLUSTER SETUP` from the Cluster page assigned the slots. The promotion dialog listed the `FORCE` and `ACCEPT-DATA-LOSS` warnings and the exact command it would send; **Cancel** cleared its checkboxes; `UNCOORDINATED` was not offered, since the cluster has voters. A real `CLUSTER PROMOTE FORCE` from a replica's page was elected by 3 of 3 voters after about 4.4 s with 0 records lost; the old primary stepped down, and writes sent to it and to a replica were forwarded; every node then held the same 48 keys. Server Info showed Windows paths as written (it showed `\x5c` for each backslash before this round's fix).

Earlier checks that still apply:

- restarting the server shows Disconnected, then reconnects by itself;
- engine error messages are shown exactly;
- 13 commands typed in quick succession all ran, in order.

Automated: `npm run typecheck` (strict), `npm test` (58 tests), `npm run build`.
