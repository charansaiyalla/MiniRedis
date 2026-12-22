# Deployment

The web GUI has two independently deployed parts:

| Part | What it is | Suggested host |
| --- | --- | --- |
| Frontend (`web/`) | Static files built by Vite | Vercel |
| Backend (`MiniRedisServer`) | A C++ HTTP server holding the database in memory | Render, as a Docker web service |

> **Status:** the Dockerfile and these steps follow the providers' documentation, but they have **not** been tried on Vercel or Render. Docker was not available on the development machine, so the image has not been built either. Treat the first deployment as a test, and check the build logs.

## Security of a public deployment

Read this before deploying:

- There is **no authentication**. Anyone who finds the API URL can read every key and value, change them, and run `CLEAR`.
- All visitors share **one** database. One user's data is visible to every other user.
- CORS only stops *browsers on other sites* from reading responses. It does not stop curl, scripts or bots.
- There is no rate limiting and no size quota beyond the 1 MiB request limit, so the database can be filled until the instance runs out of memory.
- `MiniRedisServer` also runs the TCP line protocol ([networking.md](networking.md)). It listens on the container's loopback interface only (`127.0.0.1:6380`) and is not exposed, so it is unreachable from outside. Render's web services route only the HTTP port anyway. Do not set `MINIREDIS_TCP_HOST=0.0.0.0` on a public host: the TCP port has no authentication and no TLS either.

Use a public deployment as a demo only, with throwaway data. Adding authentication and per-user databases is listed as future work in [limitations_and_future_scope.md](limitations_and_future_scope.md).

## 1. Backend on Render (Docker)

Render has no native C++ runtime, so the server runs from the repository's `Dockerfile`.

What the Dockerfile does:

1. Builds on `ubuntu:24.04` with GCC and CMake, using `MINIREDIS_BUILD_SERVER=ON`. This downloads the two pinned, hash-checked libraries.
2. Runs the unit, concurrency, thread pool, networking, stress, service and HTTP API tests. A failing test fails the deploy. This is also the first place where the networking code is compiled and tested on Linux: it has only been verified on Windows so far ([networking.md](networking.md#5-how-the-server-works)).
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

- **Every restart, redeploy or instance sleep empties the database.** Data is never written to disk.
- On free plans an idle service may be stopped and started again on the next request. The first request is slow, and the data is gone.
- Keep one instance. Each instance has its own separate database, so scaling out would split the data.

To run the same image locally, if you have Docker:

```bash
docker build -t miniredis-server .
docker run --rm -p 8080:8080 -e MINIREDIS_ALLOWED_ORIGINS=http://localhost:5173 miniredis-server
```

To also reach the TCP server from your own machine, publish it on the host's loopback interface only:

```bash
docker run --rm -p 8080:8080 -p 127.0.0.1:6380:6380 -e MINIREDIS_TCP_HOST=0.0.0.0 miniredis-server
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
