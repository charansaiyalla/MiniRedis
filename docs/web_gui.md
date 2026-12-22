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

## Sections

### Dashboard

Live figures from `GET /api/stats`, refreshed every 5 seconds, after every successful write from the console, and on **Refresh**.

| Card | Source | Honesty label |
| --- | --- | --- |
| Total Keys | `keys`, the same number as `SIZE` | Exact |
| Memory Used | `estimatedMemoryBytes`, a model of the engine's heap use (entries, long strings, TTL and LRU bookkeeping, buckets) | **Estimated** badge |
| Memory Limit | `maxMemoryBytes`; "None" without a limit. With a limit, the note shows the share in use (`estimatedMemoryBytes` ÷ limit, truncated to one decimal like INFO's `memory_usage_percent`) | Exact limit; the share is of the estimate |
| Keys with TTL | `expiringKeys`; the note shows `expiredKeys` and `evictedKeys` since the server started | Exact |
| Stored Data | `dataBytes`, the summed length of keys and values | Exact |
| Server Process | `processMemoryBytes`, working set or RSS from the OS | **OS reported** badge; "Unavailable" if the OS gives none |

[api.md](api.md#get-apistats) explains what the estimate includes and leaves out.

### CLI Console

A terminal-style console with a `miniredis>` prompt and the native CLI's banner.

- **Enter** sends the line to `POST /api/command`. The engine's reply is printed exactly as the CLI prints it, including the `Error: ` prefix for errors.
- A blank line does nothing, as in the CLI.
- Commands run strictly in the order typed, even when typed faster than the server answers.
- **Up/Down** recall earlier commands of this page session.
- **Clear history** empties the console. It does not touch the stored data. To delete data, run `CLEAR`.
- `EXIT` and `QUIT` print their message (`Exiting MiniRedis.` or `Session closed.`) and a note that the shared server keeps running. The console stays usable.
- After a successful write (`SET`, `MSET`, `INCR`, `DECR`, `DELETE`, `CLEAR`, `FLUSHDB`, `EXPIRE`, `PERSIST`) the dashboard and key browser reload from the server. Keys that expire on their own disappear on the next poll or refresh.
- If the server cannot be reached, the console prints `Error: Could not reach the MiniRedis server at …`. It never invents a result.
- The example chips (`SET username Charan`, …) only fill in the input. You still press Enter.

Session history is held in React state only. It disappears on reload and is never written to `localStorage` or `sessionStorage`.

### Key Browser

The stored entries from `GET /api/keys`, sorted by key.

- **Refresh** reloads the listing. It also reloads after successful writes from this page's console and after the connection comes back.
- An empty value is shown as *(empty string)*.
- Values longer than 160 characters are shortened, with a **Show all (N characters)** toggle.
- With no keys stored, an empty state suggests a first command.
- With more than 1000 keys, a notice says only the first 1000, in key order, are listed.
- When the server is unreachable, a message says so and shows no stale data.

### Header

Shows the API base URL in use and a connection indicator: **Connecting…**, **Connected** (green) or **Disconnected**. It polls `GET /api/health` every 5 seconds. A failed data request triggers an immediate re-check. On reconnecting, all data is reloaded from the server, which matters after a restart because the database is then empty.

## Where state lives

| State | Where | Lifetime |
| --- | --- | --- |
| Keys and values | `StorageEngine` inside `MiniRedisServer` | Until the server process stops |
| Dashboard figures, key listing | React state, a display snapshot of the last response | Until the next fetch or a reload |
| Console history, command recall | React state | Until the page reloads |
| Selected section | URL hash (`#dashboard`, `#console`, `#keys`) | In the URL |

Consequences:

- Reloading the page keeps the data, because the server still has it.
- Restarting the server empties the database for every client.
- All tabs, browsers and users connected to one server share one database. A `SET` in one tab appears on the other tabs' dashboards within 5 seconds, and in their key browsers on Refresh.

## Code layout (`web/`)

```text
web/
├── index.html
├── package.json            # exact dependency versions; scripts dev/build/test/typecheck
├── tsconfig.json           # strict TypeScript
├── vite.config.ts          # dev server fixed to port 5173 (matches the CORS default)
├── .env.example            # VITE_API_BASE_URL
├── public/favicon.svg
└── src/
    ├── main.tsx            # React entry point
    ├── App.tsx             # layout, section switching, shared console history
    ├── styles.css          # theme (CSS variables)
    ├── api/
    │   ├── client.ts       # the ONLY module that calls the API; validates responses
    │   ├── client.test.ts
    │   └── config.ts       # reads VITE_API_BASE_URL, creates the client
    ├── hooks/
    │   ├── useConnection.ts      # health polling
    │   └── useServerResource.ts  # fetch, reload, polling, stale-response guard
    ├── lib/
    │   ├── consoleEntries.ts     # API result -> console line, as the CLI prints it
    │   ├── format.ts             # bytes/count formatting
    │   └── format.test.ts
    └── components/
        ├── Header.tsx, ConnectionStatus.tsx, Sidebar.tsx, Notice.tsx
        ├── Dashboard.tsx, StatCard.tsx
        ├── CLIConsole.tsx, TerminalOutput.tsx
        └── KeyBrowser.tsx, KeyValueRow.tsx
```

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

The GUI was checked end to end in a browser against the real `MiniRedisServer`, built in Debug with MinGW GCC 16.2 on Windows 11:

1. `SET username Charan` updated Total Keys and the Key Browser.
2. `GET` returned the stored value. A value with leading spaces kept them, and an empty value printed an empty line.
3. `DELETE` returned `1`, then `0`. `EXISTS` and `SIZE` matched.
4. After a page reload the data was still there.
5. After a server restart the GUI showed Disconnected, then reconnected by itself to an empty database.
6. Invalid commands (`FOO bar`, `GET`, `SET onlykey`) showed the engine's exact error messages. With the server down, the console showed a connection error.
7. A `SET` from a second tab appeared on the first tab's dashboard on the next poll.
8. **Steps 3–5** (server started with `MINIREDIS_MAX_MEMORY=4kb`): the dashboard showed the 4.00 KiB limit, "98.6% of the limit in use" and "1 expired, 3 evicted", the same figures as `INFO` (`memory_usage_percent:98.6`, `expired_keys:1`, `evicted_keys:3`). In the console, `SET temp hello EX 3` then `TTL temp` printed `3`, and `GET temp` printed `(nil)` after it expired.

Also checked:

- a 3000-character value (shortened, then expanded);
- a Unicode value;
- 1007 keys (the truncation notice);
- 13 commands typed in quick succession (all ran, in order);
- the narrow layout;
- no console errors in a fresh tab;
- empty `localStorage` and `sessionStorage`.
