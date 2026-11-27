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
| `GET /api/live`, `POST /api/live/start` `{"id","title","source":"test\|browser\|url","url"}`, `POST /api/live/stop` `{"id"}` | live channels: list (any signed-in user), start / stop (admin). See "Live streaming" below |
| `GET /ws/live/<channel>` (WebSocket) | viewer: text `hello` (codec), binary init segment, then binary fMP4 fragments |
| `GET /ws/ingest/<channel>` (WebSocket, admin) | broadcaster: binary WebM/MP4 chunks from the browser's MediaRecorder |
| `POST /api/metrics` | batch of playback events + session summary (validated, sizes and ranges checked) |
| `POST /api/experiments`, `/api/experiments/end`, `GET /api/experiments` | experiment bookkeeping and aggregated results |

**Access rules (login on):** the sign-in page, `/api/health`, `/api/login`, `/api/register` and `/api/me` are public. Video data, `/api/titles`, metrics and client data need a signed-in user; `/api/stats` and experiments need admin (or the load key); `/admin.html`, `/api/network`, `/api/users`, `/api/videos` and uploads need admin. Not signed in: pages redirect (302) to `/`, APIs answer 401; wrong role: 403.
The plan (Gold/Silver) comes from the account, never from a header or cookie the client sends. The load tester (with `--load-key`) states who it simulates in `X-Plan`, `X-Client-Id`, `X-Session`.
Status codes: 200, 302, 400, 401, 403, 404, 405, 408, 409, 413, 429 (login throttle), 503 busy.

## Live streaming (WebSocket, wss://)

```
Broadcaster (browser camera / server test pattern)
  -> wss /ws/ingest/<ch> -> ffmpeg (H.264+AAC, keyframe every 1 s, fragmented MP4)
  -> Mp4Splitter (init segment + moof/mdat fragments) -> Channel (keeps init + current GOP)
  -> one WebSocket frame per fragment, shared by every viewer -> wss /ws/live/<ch> -> MediaSource in the browser
```
Try it: `./run.sh`, sign in as `admin`, open **Live -> Go live**, pick *Test pattern* (or *Camera*), Start; then watch on the **Live** page (a second tab or another account).

| Part | File |
|---|---|
| RFC 6455 handshake, frame encoder, incremental parser (masking, fragmentation, size limit, same-origin check) | `server/ws.hpp` |
| ffmpeg child process, fMP4 box splitter, channels, fan-out hub | `server/live.hpp`, `server/live.cpp` |
| Upgrade on the epoll loop, per-viewer bounded send queue, `/api/live*` | `server/live_server.cpp` |
| Viewer (MediaSource) and broadcaster (MediaRecorder) pages | `web/live.html`, `web/js/live.js`, `web/golive.html`, `web/js/golive.js` |

**Bridging a live link (YouTube / HLS).** On **Go live** choose *Link* and paste either a public `https://.../index.m3u8` address or a YouTube live page address (`POST /api/live/start {"id","title","source":"url","url"}`). The server pulls the stream with ffmpeg, re-encodes it like every other source and fans it out to the viewers over the same WebSocket. YouTube page addresses are turned into the real stream address by `yt-dlp`, which must be installed on the server (the Docker image downloads it; YouTube changes often, so run `yt-dlp -U` now and then; `--yt-dlp PATH` selects the program). Only bridge streams you own or may re-broadcast: YouTube's terms forbid re-streaming other people's content, and a bridged stream is re-encoded (extra CPU, a few seconds of delay on top of YouTube's own).
Safety of this feature (a server that fetches an address chosen by a user is a classic SSRF risk): admin only; only `http`/`https` links (ffmpeg is started with `-protocol_whitelist http,https,tcp,tls,crypto`, so `file:`/`concat:` cannot be used); no spaces or credentials in the link; the host name is resolved and **refused if it is loopback, private (10/8, 172.16/12, 192.168/16), link-local (169.254/16, incl. cloud metadata), CGNAT or IPv6 local**. Limits you should know: the check covers the address you give (and the one yt-dlp returns), but a public server that redirects to a private address, or a playlist that lists private segment addresses, is not re-checked; run the container without access to your internal network if that matters. `--live-allow-private-urls` switches the check off for tests only.

**HTTPS / wss.** The C++ server speaks plain HTTP and WebSocket; a reverse proxy terminates TLS. `docker compose --profile https up` starts Caddy (`deploy/Caddyfile`) on **https://localhost:8443** (local certificate; for a real domain set `STREAMX_HOST` and `STREAMX_TLS=<your e-mail>` and Caddy gets a Let's Encrypt certificate). The pages choose `wss://` by themselves when loaded over https, the login cookie gets `Secure` when the proxy sends `X-Forwarded-Proto: https`, and in Kubernetes the nginx Ingress already forwards WebSockets (timeouts raised in `deploy/k8s/streamx.yaml`). The camera needs https or `localhost` (browser rule).

**HTTPS with mkcert (works from a phone on the same network).** mkcert makes a private certificate authority on your PC and a certificate signed by it. Run it on **Windows** (where your browser is), not inside WSL.
1. Find your PC's LAN address (`ipconfig`, e.g. `192.168.1.20`). Use the Windows address, the WSL one changes after restarts.
2. `mkcert -install`, then, inside the project folder: `mkdir certs` and `mkcert -cert-file certs/cert.pem -key-file certs/key.pem localhost 127.0.0.1 ::1 192.168.1.20`
3. `STREAMX_CADDYFILE=./deploy/Caddyfile.mkcert docker compose --profile https up` (PowerShell: `$env:STREAMX_CADDYFILE="./deploy/Caddyfile.mkcert"` first). Open `https://localhost:8443`, or `https://192.168.1.20:8443` from the phone.
4. Phone: run `mkcert -CAROOT`, copy only **rootCA.pem** to the phone and install it (Android: Settings > Security > Install a certificate > CA certificate; iPhone: install the profile, then Settings > General > About > Certificate Trust Settings > switch it on). Never copy `rootCA-key.pem` or `certs/key.pem`.
5. Allow port 8443 in the Windows firewall, and forward it into WSL if Docker runs there. If your LAN address changes, run step 2 again with the new address and restart the proxy.
The certificate must contain exactly the name or address you type in the browser; `certs/` is excluded from the Docker image and must not be shared. mkcert issues ECDSA or RSA keys depending on its version (RSA 2048 by default); this is only for development, use a public certificate for a real site.

**Adaptive quality on live.** One ffmpeg makes three rungs from the same source (240p 400 kbps, 480p 1.2 Mbps, 720p 2.5 Mbps, same codec profile, keyframes aligned), so a viewer can change rung at any keyframe without a gap or a repeat. The player uses the **same ABR code as the VOD player** (`abr/abr.hpp` <-> `web/js/abr.js`: throughput, buffer, hysteresis, BOLA, MPC...) with a *live profile* (smaller buffer targets, quicker emergency drop; VOD defaults are unchanged). The *Quality* menu on the live page offers every algorithm or a fixed rung. Silver is capped at 480p (`--live-silver-max-level`, default 1), Gold gets all rungs. Cost: about 2-3x the CPU of a single-rung channel; an overloaded machine will stall regardless of bandwidth. The player reports to `/api/metrics` exactly like the VOD player (one `seg` event per video fragment with the measured throughput, `switch`, `stall`, `start`, and the session QoE summary) under the name `live:<channel>`, so live sessions appear in the database, the Client Dashboard and the experiment reports. BOLA is cautious on live (its buffer target is hard to reach with a 1-3 s buffer): it climbs slowly; hysteresis and rmpc follow the link quickly. Browser-checked with a throttling proxy: fast link -> 720p, 700 kbps -> 240p, release -> 720p again (hysteresis and rmpc).

**Live goes through the same scheduler and link model as VOD.** Every viewer socket has an outgoing queue; when it holds bytes, a *send slice* (up to 64 KB) is submitted to the **Gold/Silver scheduler** and run by a **worker thread**, which takes tokens from the shared **token bucket** (so the bandwidth trace / network profile / loss model apply to live exactly as to VOD chunks), writes with non-blocking sends, and queues the next slice. Re-queuing after every slice lets Gold slices overtake Silver ones under load; a full socket ends the slice and a 10 ms timer retries, so a stalled viewer never holds a worker. `/api/stats` -> `live.slices`, `live.avg_wait_ms` (per tier) and `live.deferred` show it. Test: `live_gold_beats_silver_on_a_shared_link_and_obeys_the_trace` (2 Mbps link: Gold viewer gets about 5x the bytes of a Silver one, and the total stays under the link rate).

**Behaviour worth knowing**
- Latency is about 1-3 s (1 s keyframe interval + encode). A late viewer is sent the init segment and the current GOP, so it starts at a keyframe.
- Each viewer has a bounded queue (Silver 2 MB, Gold 4 MB; `--live-queue-kb S G`). A viewer that cannot keep up is not allowed to slow anyone else: its waiting fragments are dropped and it resumes at the next keyframe (counted in `/api/stats` `live.dropped`).
- Only an admin can start/stop a channel or broadcast. Browsers' WebSocket handshakes must be same-origin (cookie login would otherwise allow cross-site hijacking). Pings every 20 s, a silent socket is closed after 60 s.
- Options: `--no-live`, `--live-max-channels N` (one ffmpeg each, default 4), `--live-max-viewers N` (default 500 per channel).
- Limits: a channel lives on ONE server process (with several pods, viewers must reach the pod that holds the channel - run live on a single replica or route `/ws/` and `/api/live` to it); live is not recorded and there is no chat.
- Tests: `tests/test_ws.cpp` (protocol, splitter on real ffmpeg output, hub), `tests/test_live.cpp` (real server + ffmpeg + raw WebSocket clients: viewer, ping, protocol errors, slow viewer, browser-style ingest, link bridge with a local HLS stream and fake yt-dlp, SSRF refusals, auth, `--no-live`). Both are clean under ThreadSanitizer.

## 7. Project layout

```
server/   http, ws, live, live_server, scheduler, lru_cache, token_bucket, trace, db, server, main      (C++20)
abr/      abr.hpp (header-only ABR), abr_c.cpp (WebAssembly entry point)
tools/    loadgen/ (C++ load tester), demos/sync_demo.cpp, encode.sh, make_sample_media.sh, trace_gen.py,
          run_experiment.sh, run_grid.sh, report.py, analyze.py, build_wasm.sh
web/      index.html (login + home), watch.html, live.html + golive.html (live viewer / broadcaster), admin.html (Server Dashboard), client.html (Client Dashboard), css/, js/, vendor/hls.min.js
media/    titles.json, hls/ (generated), posters/ (generated)
traces/   stepdown, drop8, ramp, randomwalk, constant2500, constant4000
tests/    unit, end-to-end and stress tests (own mini framework, no downloads)
docs/     VERIFY.md (step-by-step verification), contracts.md, locking.md, img/ (example charts)
third_party/nlohmann/json.hpp   (MIT)       web/vendor/hls.min.js   (Apache-2.0, hls.js 1.5.17)
```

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


- Network speed, delay and loss are emulated inside the server (token bucket, `--rtt-ms`, `--loss-pct`); not yet measured on a real 5G network.
- Chunk sends in the worker threads are blocking, so a few very slow clients can occupy all workers (epoll handles the connections, not the sends).
- Users, sessions and metrics are per server process (SQLite + in-memory sessions); the Kubernetes manifests in `deploy/k8s` give several independent copies, not shared state, and were not run on a real cluster.
- When the browser player switches up in quality it re-downloads the chunk it just loaded (a hls.js behaviour with the demo videos' audio alignment); this appears as one repeated chunk number in the client dashboard.
- On a very fast link (localhost) a whole session lasts a fraction of a second, so the client dashboard's time axis shows repeated 0 labels; use the speed profiles or a trace to see it spread out.
- ABR comparisons are single-seed runs on a few traces; the plain `mpc` algorithm is fragile on some traces and `rmpc` was tuned on the same traces it is tested on.
