# StreamX - adaptive video streaming server in C++ (Team 14, Theme 03)

A Netflix-style streaming website served by your own multi-threaded C++ server.
Many clients stream from one server; Premium (**Gold**) viewers are served before Basic (**Silver**)
viewers, popular chunks are cached on the server, the network speed follows a **bandwidth trace**,
and every player picks its video quality with your own **ABR** code. Results go into SQLite.

| Engine | Course | What it is in the code |
|---|---|---|
| **E1** | Operating Systems | `server/scheduler.hpp` (Gold/Silver queues, aging, worker pool, mutex + condition variable + counting semaphore), `server/lru_cache.hpp` (sharded LRU), playback buffer in `tools/loadgen` |
| **E2** | Computer Networks | `server/http.cpp` (HTTP parser + validation), `server/server.cpp` (TCP listener, one thread per connection, keep-alive, error codes), `server/token_bucket.hpp` + `server/trace.hpp` (bandwidth trace) |
| **E3** | Data Structures & Algorithms | `abr/abr.hpp` (EWMA, rate-based, buffer-based, hysteresis), `web/js/abr.js` (same logic for the browser), `tools/loadgen` |
| **E4** | DBMS | `server/db.cpp` (schema, single writer thread, batched transactions), `/api/metrics`, `/api/experiments`, QoE queries, `tools/report.py` |

## 1. Quick start (Ubuntu / WSL2)

```bash
sudo apt install -y build-essential cmake ffmpeg libsqlite3-dev python3   # one time
./run.sh                      # builds, creates 3 sample videos (first time), starts http://localhost:8080
```
Open **http://localhost:8080**, choose a name and a plan (Premium = Gold, Basic = Silver), click a title.
Press **S** (or the "Stats for nerds" button) on the watch page to see bitrate, buffer, speed and cache hits.
There are two separate dashboards:
- **Server Dashboard** (`/admin.html`): how the *server* is doing - queues, workers, cache, link speed, Gold/Silver waits, stored experiments.
- **Client Dashboard** (`/client.html`): what *one viewer* experienced - score (QoE), quality, buffer, freezes, speed of every chunk. It shows you by default; open `/client.html?client_id=1000` for a load-tester client.

Use a normal Chrome, Edge or Firefox. (Test videos are H.264/AAC in MPEG-TS, played through the bundled hls.js.)

Other helpers: `./run.sh test` (all tests), `./run.sh demo` (server + 8 simulated clients on a slow-network trace),
`./run.sh --port 9000 --workers 4 ...` (pass any server option).

## 2. Server options

```
build/streamx --root . --port 8080 --workers 8 --max-pending 64 --policy goldsilver \
              --aging-ms 2000 --gold-streak 3 --cache-mb 64 --trace traces/stepdown.csv --trace-loop --db streamx.db
```
| Option | Meaning |
|---|---|
| `--policy goldsilver\|fifo` | Gold first (with aging) or plain first-come-first-served. In `fifo` mode Gold also gets no bandwidth share - a fair baseline |
| `--aging-ms`, `--gold-streak` | After `gold-streak` Gold picks in a row one Silver is served (Silver's normal share, 1 in 4 by default). A Silver request that waited longer than `aging-ms` may also jump ahead, but at most once per `aging-ms` and never twice in a row, so under overload Gold keeps the larger share instead of being starved (fixed in this version: the old rule let Silver take every worker once its queue was older than `aging-ms`) |
| `--max-pending` | Queue limit. When it is full the server answers `503` + `Retry-After` |
| `--cache-mb` | Chunk cache size (0 = off) |
| `--cache-policy lru\|lfu\|arc` | Eviction policy. **ARC** (Adaptive Replacement Cache) keeps a recent list T1, a frequent list T2 and "ghost" lists B1/B2 of evicted names; ghost hits move the T1/T2 balance. Byte-weighted, sharded like the others |
| `--no-auth`, `--admin-password P`, `--load-key K` | Login is **on by default**. `--no-auth` = old open demo mode. The built-in account `admin` gets `--admin-password` (or a random one printed once). `--load-key` lets the load tester act without a login (header `X-Load-Key`) |
| `--rtt-ms N`, `--rtt-jitter-ms N` | Emulated network round-trip delay on every chunk request (done with a timer, no thread is blocked) |
| `--loss-pct P`, `--loss-rto-ms N` | Emulated packet loss: each lost packet costs one retransmission timeout plus resent bytes. `tools/netem.sh` does REAL loss/delay with `tc netem` (needs root + iproute2) |
| `--handlers N`, `--max-conns N` | Request-handling threads (default 8) and open-connection limit (default 4096) |
| `--trace FILE` | Bandwidth trace `time_s,kbps`. All clients share this speed. No trace = unlimited |

When the link is slow and many clients compete, Gold gets 3 token grants for every 1 Silver grant, so Silver is slower but never starved.

## 3. Run experiments

Demo videos: `demo1` ships with the project. Run `tools/make_demo_media.sh` once (needs ffmpeg) to create `demo2` and `demo3` and the thumbnails.

Realistic scripts: `tools/make_long_media.sh` (120 s videos), `tools/run_real_grid.sh` (all ABR algorithms on the real server with delay, optional loss and several clients), `tools/run_cache_grid.sh` (LRU vs LFU vs ARC with several titles and a small cache), then `python3 tools/compare.py runs/*.db`. Offline: `build/abr_sim`, `build/cache_sim`. ABR choices: `rate`, `buffer`, `hysteresis`, `bola`, `mpc` (plain), `rmpc` (extended).

ABR details: `rate` and `hysteresis` use the lower of the smoothed estimate and the last chunk's measured speed (a drop is noticed on the first slow chunk). `buffer` and `bola` keep a level for at least 12 s of media time before changing, except that a downswitch is always allowed when the buffer is below 8 s. Same logic in `abr/abr.hpp` and `web/js/abr.js` (verified identical: 108,000 random decisions, 0 mismatches).


```bash
tools/run_experiment.sh --abr hysteresis --policy goldsilver --clients 10 --gold 3 --trace traces/stepdown.csv --seed 1
tools/run_experiment.sh --abr hysteresis --policy fifo       --clients 10 --gold 3 --trace traces/stepdown.csv --seed 1
python3 tools/report.py            # table + report_qoe.png, report_rebuf.png, report_tiers.png (needs matplotlib)
tools/run_grid.sh                  # ABR x policy x clients x seeds (small by default; set ABRS= POLICIES= CLIENTS= SEEDS=)
```
Each run writes to `results.db` (tables `experiments`, `sessions`, `requests`, `playback_events`) and shows on the dashboard.
QoE = sum(bitrate in Mbps) - 4.3 x rebuffer seconds - 1.0 x sum(|bitrate change| in Mbps). Keep the formula fixed in your report.
New traces: `python3 tools/trace_gen.py stepdown|ramp|randomwalk|constant`.

`build/loadgen --help` shows all load-test options (clients, Gold count, ABR, seed, number of chunks, CSV output).

## 4. Tests

```bash
./run.sh test            # = ctest in build/ + node tests/test_abr_js.js
```
| Test | What it checks |
|---|---|
| `test_http` | parser: valid/incomplete/bad/oversized requests, path whitelist, traversal blocked |
| `test_scheduler` | Gold before Silver, aging, streak rule, FIFO mode, overflow, shutdown |
| `test_cache` | LRU order, size limit, counters, evicted data stays valid for readers, 8-thread hammer |
| `test_abr`, `test_abr_js.js` | ABR decisions (C++ and JavaScript give the same answers) |
| `test_token_bucket` | speed limit, Gold:Silver share, trace thread, trace file parsing |
| `test_db` | writer thread, aggregates, 8 threads x 1000 rows without loss, full-queue behaviour |
| `test_server` | real server on a free port: routes, cookies, cache HIT/MISS, 503 overload, trace speed, metrics validation, keep-alive |
| `stress_test` | 8 producers x 4 workers x shared cache: every accepted job served exactly once |

**Race detection (ThreadSanitizer)** - separate build folder, never mix sanitizers:
```bash
cmake -S . -B build-tsan -DSANITIZE=thread -DCMAKE_BUILD_TYPE=Debug && cmake --build build-tsan -j
cd build-tsan && ctest --output-on-failure          # must print no "WARNING: ThreadSanitizer"
cmake -S . -B build-asan -DSANITIZE=address && cmake --build build-asan -j && (cd build-asan && ctest)   # memory errors
```

**Step-by-step verification of every algorithm (buffer, synchronization, scheduling, cache, ABR) with expected results: [`docs/VERIFY.md`](docs/VERIFY.md)**
Tools for it: `build/sync_demo` (race condition demo), `tools/analyze.py` (buffer/bitrate timelines and charts), `traces/drop8.csv`.

## 5. Use your own videos

```bash
tools/encode.sh my_movie.mp4 mymovie 120      # first 120 s -> media/hls/mymovie (4 qualities, 4 s chunks) + poster
```
Then add an entry to `media/titles.json` (`id` = `mymovie`, poster `/posters/mymovie.jpg`). The sample videos
are synthetic (`tools/make_sample_media.sh`); video ids must be lower-case letters, digits, `_` or `-`.

## 6. HTTP API

| Request | Purpose |
|---|---|
| `GET /hls/<video>/master.m3u8`, `/hls/<video>/<NNNp>/index.m3u8` | playlists (served directly) |
| `GET /hls/<video>/<NNNp>/seg_NNN.ts` | chunk - goes through the scheduler and cache; replies carry `X-Cache: HIT/MISS` |
| `POST /api/register` `{"username","password"}` | new viewer account (Basic/Silver); password 8-128 chars, stored only as salted PBKDF2-SHA256 |
| `POST /api/login` `{"username","password"}` | signs in, sets an HttpOnly `token` cookie (12 h). 5 wrong passwords lock the username for 60 s. With `--no-auth` it takes `{"name","plan"}` as before |
| `POST /api/logout`, `GET /api/me` | end the session; who am I (`role`: viewer / admin) |
| `GET /api/users`, `POST /api/users/plan` `{"username","plan"}` | admin only: list accounts, upgrade/downgrade a plan (Premium = Gold) |
| `GET /api/me`, `/api/titles`, `/api/stats` | session info, catalogue, live server numbers (Server Dashboard) |
| `GET /api/sessions?client_id=N`, `GET /api/session?id=SESSION` | a viewer's recent sessions and the timeline of one session (Client Dashboard). A viewer sees only their own; admin sees all |
| `POST /api/metrics` | batch of playback events + session summary (validated, sizes and ranges checked) |
| `POST /api/experiments`, `/api/experiments/end`, `GET /api/experiments` | experiment bookkeeping and aggregated results |

**Access rules (login on):** the sign-in page, `/api/health`, `/api/login`, `/api/register` and `/api/me` are public. Video data, `/api/titles`, metrics and client data need a signed-in user; `/api/stats` and experiments need admin (or the load key); `/admin.html`, `/api/network`, `/api/users`, `/api/videos` and uploads need admin. Not signed in: pages redirect (302) to `/`, APIs answer 401; wrong role: 403.
The plan (Gold/Silver) comes from the account, never from a header or cookie the client sends. The load tester (with `--load-key`) states who it simulates in `X-Plan`, `X-Client-Id`, `X-Session`.
Status codes: 200, 302, 400, 401, 403, 404, 405, 408, 409, 413, 429 (login throttle), 503 busy.

## 7. Project layout

```
server/   http, scheduler, lru_cache, token_bucket, trace, db, server, main      (C++20)
abr/      abr.hpp (header-only ABR), abr_c.cpp (WebAssembly entry point)
tools/    loadgen/ (C++ load tester), demos/sync_demo.cpp, encode.sh, make_sample_media.sh, trace_gen.py,
          run_experiment.sh, run_grid.sh, report.py, analyze.py, build_wasm.sh
web/      index.html (login + home), watch.html, admin.html (Server Dashboard), client.html (Client Dashboard), css/, js/, vendor/hls.min.js
media/    titles.json, hls/ (generated), posters/ (generated)
traces/   stepdown, drop8, ramp, randomwalk, constant2500, constant4000
tests/    unit, end-to-end and stress tests (own mini framework, no downloads)
docs/     VERIFY.md (step-by-step verification), contracts.md, locking.md, img/ (example charts)
third_party/nlohmann/json.hpp   (MIT)       web/vendor/hls.min.js   (Apache-2.0, hls.js 1.5.17)
```

## 8. Known limits (be honest about these in your report)

- Everything was built and tested on Linux with GCC 13: unit tests, end-to-end tests with real sockets, ThreadSanitizer, load tests with simulated clients, and
  the website pages (login, home, watch, dashboard) with headless Chromium. Actual **video decoding in the browser** was not tested in the build environment
  (its Chromium has no H.264 codec), so check playback on your own machine in Chrome/Edge/Firefox. The ABR decisions themselves are covered by tests.
- The browser uses the JavaScript ABR port. The C++ ABR can also be compiled to WebAssembly with `tools/build_wasm.sh` (needs Emscripten; not built here).
- Connections are event-driven (one epoll thread + 8 handler threads; 3000 open connections use the same ~20 threads as an idle server). Chunk sending is still done by the 8 blocking workers, so the number of chunks sent at the same time stays bounded (backpressure = 503); that, not threads, is the limit now.
- The bandwidth trace limits the server's total sending speed (one shared link). Delay and packet loss are emulated in the server (`--rtt-ms`, `--loss-pct`: a model, not real TCP); real ones need `tools/netem.sh` (root + `tc`).
- Login uses salted PBKDF2 passwords and token cookies, but over plain HTTP the password is not encrypted: put the server behind HTTPS (reverse proxy) before exposing it. There is no password reset or e-mail check; the plan is changed by an admin.
- Older database files made before the session foreign keys existed keep their old schema: delete the `.db` file to get the new one.
- Sample videos are synthetic and encoded with constant bitrate so that chunk sizes clearly differ per quality level.


## Adding your own videos (Server Dashboard)

1. Install ffmpeg (`sudo apt install ffmpeg`) and start the server as usual. Without ffmpeg the server prints a warning and uploads are disabled.
2. Open **Server Dashboard -> Video library**, choose a video file, optionally set title, genre and description, and press **Upload and convert**.
3. The upload progress and then the conversion progress (4 qualities, 4-second chunks) are shown on the page. **ffmpeg's own output is also printed in the terminal where the server runs**, together with `[streamx]` progress lines.
4. When the job shows *Ready*, the video is on the Overview page (new genres get their own row) and can be played and used in experiments (`--video <id>`).

Rules and safety:
- Only the computer running the server may add or delete videos. To allow others, start the server with `--admin-token SECRET` and type the token on the page.
- Accepted types: mp4, mkv, mov, avi, webm, m4v, mpg, mpeg, flv, wmv, ts. Largest file: `--max-upload-mb` (default 4096).
- One conversion runs at a time; more uploads wait in a queue. A bad or unreadable file fails cleanly and leaves no files behind.
- The original upload is removed after a successful conversion. Deleting a video removes its files, its poster, its list entry and its cached chunks.
- API: `GET /api/videos`, `POST /api/videos/upload` (raw file body, metadata in `X-Filename`, `X-Title`, `X-Genre`, `X-Description` headers), `POST /api/videos/delete` with `{"id": "..."}`.
- Terminal use without the dashboard: `bash tools/encode.sh my_movie.mp4 mymovie` (set `FFMPEG_LOGLEVEL=error` for quiet output).

## Peer cache (several servers, one cache)

With more than one server (pod), each normally has its own cache, so the same chunk is read from disk and held in RAM once **per pod**. The peer cache makes the pods share:

1. Every chunk key (`/hls/<video>/<rendition>/seg_NNN.ts`) has one **owner** pod, chosen by a consistent-hash ring (`server/peer.hpp`, 160 virtual nodes per pod; adding a pod moves only about 1/N of the keys, plain `hash % N` would move almost all).
2. A pod that misses locally asks the owner over HTTP (`GET /internal/hls/...`, header `X-Peer-Key`) before it touches its disk. The owner answers from its cache or reads the file once.
3. Safety: the owner never asks anybody else (no loops); the whole peer call has a 250 ms deadline, then the pod reads its own disk (viewers never see the failure); after 3 failures in a row a pod is skipped for 5 s (circuit breaker); the internal endpoint refuses requests without the shared secret and the Ingress hides `/internal/` from the internet; with no `--peers` the feature is completely off.
4. Responses carry `X-Cache: HIT | MISS | PEER-HIT | PEER-MISS` (PEER-* = the chunk came from the owner pod). `/api/stats` has a `peer` block and `disk_reads`; the Server Dashboard shows a "Peer cache" card.

Run 3 servers by hand (three terminals, same media folder; the same list on all, only `--self` and `--port` differ):

```bash
export STREAMX_PEER_KEY=some-long-secret
P=127.0.0.1:8101,127.0.0.1:8102,127.0.0.1:8103
./build/streamx --port 8101 --db a.db --peers $P --self 127.0.0.1:8101
./build/streamx --port 8102 --db b.db --peers $P --self 127.0.0.1:8102
./build/streamx --port 8103 --db c.db --peers $P --self 127.0.0.1:8103
```

On Kubernetes the StatefulSet manifest already passes `--peer-service streamx --peer-replicas 3 --self-name $POD_NAME`, so pod `streamx-1` finds `streamx-0.streamx:8080` etc. by DNS. Pods added later by the autoscaler (index >= 3) are not in the ring and run with their own cache (they print a line saying so). Changing the replica count of the ring means changing `--peer-replicas`, and a restart; a production system would watch DNS/endpoints and rebuild the ring.

Measured (real processes on one machine, 24 simulated viewers over 3 titles, 40 MB cache per pod, `tools/run_peer_grid.sh`; 720 chunks served in every run):

| pods | peer cache | disk reads | served without disk |
|---|---|---|---|
| 1 | - | 121 | 83% |
| 2 | off | 203 | 72% |
| 2 | on | 92 | 87% |
| 4 | off | 366 | 49% |
| 4 | on | 93 | 87% |

Without sharing, more pods means MORE disk reads (each pod warms its own cache); with sharing the whole cluster behaves like one big cache and the count stays flat at about one read per distinct chunk. Honest limits: this is localhost, so the extra network hop costs almost nothing here and the OS page cache makes disk reads cheap. On a real cluster the gain is the disk/origin load avoided, paid for with one extra pod-to-pod hop (1 ms or less inside a datacentre) on non-owner misses. If a pod dies, the chunks it owned are simply read from disk by the others until it returns (the breaker makes that cheap). There is no replication of cached chunks: a dead owner loses its RAM contents, which only costs disk reads, never correctness. The peer connection is opened per fetch (`Connection: close`); a connection pool would shave a little more latency.

## Known limitations (final version)
- Network speed, delay and loss are emulated inside the server (token bucket, `--rtt-ms`, `--loss-pct`); not yet measured on a real 5G network.
- Chunk sends in the worker threads are blocking, so a few very slow clients can occupy all workers (epoll handles the connections, not the sends).
- Users, sessions and metrics are per server process (SQLite + in-memory sessions); the Kubernetes manifests in `deploy/k8s` give several independent copies, not shared state, and were not run on a real cluster.
- When the browser player switches up in quality it re-downloads the chunk it just loaded (a hls.js behaviour with the demo videos' audio alignment); this appears as one repeated chunk number in the client dashboard.
- On a very fast link (localhost) a whole session lasts a fraction of a second, so the client dashboard's time axis shows repeated 0 labels; use the speed profiles or a trace to see it spread out.
- ABR comparisons are single-seed runs on a few traces; the plain `mpc` algorithm is fragile on some traces and `rmpc` was tuned on the same traces it is tested on.
