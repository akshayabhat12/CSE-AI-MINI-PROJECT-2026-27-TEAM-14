# Step-by-step verification guide

Run the steps in order. Every step says **what to run**, **what you should see**, and **what it proves**.
The numbers below come from one real run on a 1-core test machine. Yours will differ a little (timing, CPU),
so check the **pattern** (who wins, what is zero, what is larger), not the exact digits.

Start from the project folder. Use a free port (Oracle XE on Windows already uses 8080, so the examples use 809x).

---------------------------------------------------------------------------------------------------

## Step 0 - Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```
You should see `[100%] Built target ...` for: `streamx`, `loadgen`, `sync_demo` and 8 test programs, and no `warning` or `error` lines.

---------------------------------------------------------------------------------------------------

## Step 1 - Unit tests, one engine at a time

```bash
cd build
./test_scheduler      # E1  queue order, aging, overflow, shutdown
./test_cache          # E1  LRU, size limit, 8-thread hammer
./test_http           # E2  parser, whitelist, bad input
./test_token_bucket   # E2  speed limit, Gold:Silver share, trace thread
./test_abr            # E3  ABR decisions
node ../tests/test_abr_js.js   # E3  JavaScript ABR gives the same answers
./test_db             # E4  writer thread, 8 threads x 1000 rows, aggregates
./test_server         # all end-to-end over real sockets
./stress_test         # E1  8 producers x 4 workers x shared cache
```
Each prints `[ ok ] name` lines and `N/N passed`. Expected: 9, 7, 6, 5 (+JS), 4, 5, 7, 1 tests, all passed.
Or run everything: `ctest --output-on-failure` (`100% tests passed, 0 tests failed out of 8`).

| Test | Proves |
|---|---|
| `gold_before_silver`, `silver_served_after_gold_streak`, `old_silver_is_aged_to_the_front` | priority + starvation protection work as designed |
| `rejects_when_full_and_recovers` | the semaphore limits the queue; a full queue refuses work instead of blocking |
| `evicts_least_recently_used`, `evicted_data_stays_valid_for_readers` | LRU order is right and readers are safe while the cache evicts |
| `limits_throughput_to_the_set_rate`, `gold_gets_more_than_silver_when_both_wait` | the shared link really follows the rate; Gold gets more but Silver is never starved |
| `rejects_bad_input`, `segment_path_whitelist`, `static_path_safety` | malformed requests and `../` tricks cannot reach the file system |
| `many_threads_push_without_loss` | 8 threads x 1000 rows reach the database with nothing lost |
| `overload_returns_503_and_server_survives` | overload gives 503, the server keeps running |

---------------------------------------------------------------------------------------------------

## Step 2 - Synchronization, seen with your own eyes

```bash
./build/sync_demo
```
Expected (numbers vary, the pattern does not):
```
PART 1: 8 threads x 200000 increments, expected total = 1600000
  no lock : total = 200512    lost = 1399488   <-- wrong: lost updates (race condition)
  mutex   : total = 1600000   lost = 0         <-- correct
  atomic  : total = 1600000   lost = 0         <-- correct
PART 2: bounded buffer (capacity 16): 4 producers x 50000 items, 3 consumers
  items produced = 200000, consumed = 200000  OK (none lost or duplicated)
  checksum in = 20000100000, out = 20000100000  OK
  max items ever in the buffer = 16 (capacity 16)  OK (never overflowed)
```
**Reading it:** without a lock most increments are lost because two threads read the same old value and both write back
the same new value (a *race condition*). A **mutex** (or an **atomic**) fixes it. Part 2 uses the same primitives as the
server's scheduler: a **counting semaphore** stops producers when the buffer is full, a **condition variable** makes
consumers sleep when it is empty. The checksum proves no item was lost or duplicated and the maximum fill proves it never overflowed.
(The demo widens the race window on purpose so the bug shows on any machine, even with one CPU core.)

**Now let the race detector find the bug:**
```bash
cmake -S . -B build-tsan -DSANITIZE=thread -DCMAKE_BUILD_TYPE=Debug && cmake --build build-tsan -j --target sync_demo
./build-tsan/sync_demo 2>&1 | grep -E "WARNING|SUMMARY"
```
Expected: `WARNING: ThreadSanitizer: data race` reported **only** for the "no lock" line (`sync_demo.cpp:34`), nothing for mutex, atomic or the bounded buffer.

---------------------------------------------------------------------------------------------------

## Step 3 - Synchronization of the real server (ThreadSanitizer)

```bash
cmake --build build-tsan -j
cd build-tsan && ctest --output-on-failure
```
Expected: all 8 tests pass and the output contains **no** `WARNING: ThreadSanitizer`. These tests run the real scheduler,
cache, token bucket, database writer and a live server with many threads. (While building this project TSan found one real bug -
a connection thread touching the server after `stop()` - fixed and documented in `docs/locking.md`.)
For memory errors use `-DSANITIZE=address` in another folder (`build-asan`).

---------------------------------------------------------------------------------------------------

## Step 4 - ABR decisions by hand (E3)

The ladder is `380, 790, 1600, 3100` kbps (levels 0..3). Check these against `./build/test_abr`:

| Algorithm | Input | Answer | Why |
|---|---|---|---|
| rate | speed 1000 kbps | level 1 (790) | 0.85 x 1000 = 850 >= 790 but < 1600 |
| rate | speed 10000 | level 3 | everything fits |
| rate | unknown speed | level 0 | no estimate yet: be careful |
| buffer | buffer 2 s / 12 s / 17 s / 25 s | level 0 / 1 / 2 / 3 | below 5 s: lowest; 5 s to 20 s: linear; above 20 s: highest |
| hysteresis | speed 10000, three decisions in a row, last level 0 | 0, 0, **1** | switch up only after 3 "go up" votes, and one level at a time |
| hysteresis | speed drops to 400, last level 3 | stays 3 if buffer >= 8 s, **0** if buffer < 8 s | drop at once only when the buffer is low |

---------------------------------------------------------------------------------------------------

## Step 5 - ABR + buffer under a network drop (the main experiment)

`traces/drop8.csv`: 5000 kbps for 8 s, **800 kbps from 8 s to 20 s**, then 5000 kbps again. One client, same seed, three algorithms:

```bash
rm -f results.db
for abr in rate buffer hysteresis; do
  tools/run_experiment.sh --abr $abr --clients 1 --gold 0 --trace traces/drop8.csv --port 8091 | grep -E "^silver|^server"
done
python3 tools/analyze.py                      # list the three experiments
python3 tools/analyze.py --exp 1 --client 1000 --plot rate.png --trace traces/drop8.csv
python3 tools/analyze.py --exp 2 --client 1000 --plot buffer.png --trace traces/drop8.csv
python3 tools/analyze.py --exp 3 --client 1000 --plot hysteresis.png --trace traces/drop8.csv
```

**Results from my run:**

| Algorithm | QoE | Avg bitrate | Stalls (frozen time) | Switches | Buffer avg | Chunks served |
|---|---|---|---|---|---|---|
| rate | **-2.81** | 2385 kbps | **2 (3.8 s)** | 3 | 6.0 s | 240p=1, 480p=2, **720p=5** |
| buffer | **6.30** | 940 kbps | 0 | 2 | 13.9 s | 240p=3, 360p=2, 480p=3 |
| hysteresis | **5.49** | 839 kbps | 0 | 2 | 14.0 s | 240p=3, 360p=3, 480p=2 |

**Timeline of the rate-based client** (`--client 1000` prints one row per chunk):
```
  t (s) event    level  bitrate  measured kbps  chunk ms  buffer s
    0.3 chunk        0      380           5888       288       4.0
    0.3 SWITCH   0->3                                  <- one fast sample (5888 kbps) and it jumps to 3100 kbps
    3.3 chunk        3     3100           4316      2977       5.0
    5.8 chunk        3     3100           4976      2548       6.5
   15.9 chunk        3     3100           1277     10111       4.0   <- the drop began at 8 s, this chunk took 10 s
   15.9 STALL                                       3664      <- playback froze 3.7 s
```
**Reading it (this is the analysis to write in your report):**
- **Rate-based reacts late.** It only learns the speed dropped *after* a slow chunk finishes. It had asked for a 1.6 MB chunk at 3100 kbps just before the
  drop, and that chunk took 10 s. Meanwhile the **buffer drained to 4 s and playback froze twice**. Its speed estimate also jumps up after one good sample.
- **Buffer-based is safe here.** It ramps up only as the buffer grows (0->1->2) and the buffer reaches the **20 s cap**. When the drop hits, the 8 s
  chunk is absorbed by those 20 s, so there is **no stall**. Cost: lower average bitrate (940 vs 2385 kbps).
- **Hysteresis** also avoids stalls: it moves up one level at a time after 3 votes, so it never jumps into a risky high quality.
- The chart (`docs/img/abr_*_drop8.png`) shows three panels: chosen bitrate, buffer seconds (dotted line = 5 s reservoir, dashed = 8 s "low" line,
  red lines = stalls) and measured chunk speed against the trace (dashed). The measured speed follows the trace, which also proves the throttle works.
- **QoE** = sum(bitrate in Mbps) - 4.3 x rebuffer seconds - 1.0 x sum(|bitrate change| in Mbps). Stalls are punished hard, which is why the aggressive
  rate-based client scores worst even though it showed the highest bitrate.
- *Limit of this test:* the sample video has only 8 chunks (32 s), so one drop dominates. Use a longer video (`tools/encode.sh`) and several seeds
  (`tools/run_grid.sh`) before claiming a general winner.

---------------------------------------------------------------------------------------------------

## Step 6 - Analyse the buffer yourself (SQL)

Every chunk event stores the buffer level at that moment. Open `results.db` with `python3` or `sqlite3 results.db` (`sudo apt install sqlite3`):
```sql
-- buffer statistics per client (experiment 3)
SELECT session_id, ROUND(MIN(buffer_s),1) AS min_buf, ROUND(AVG(buffer_s),1) AS avg_buf, COUNT(*) AS chunks
FROM playback_events WHERE experiment_id=3 AND type='seg' GROUP BY session_id;

-- stalls (rebuffering) per client: count and total frozen seconds
SELECT session_id, COUNT(*) AS stalls, ROUND(SUM(value)/1000,1) AS frozen_s
FROM playback_events WHERE experiment_id=3 AND type='stall' GROUP BY session_id;

-- bitrate switches per client
SELECT session_id, COUNT(*) FROM playback_events WHERE experiment_id=3 AND type='switch' GROUP BY session_id;
```
What the buffer numbers mean in this project: playback **starts at 4 s** of buffered video; the player never downloads more than **20 s** ahead;
below **5 s** the buffer-based algorithm picks the lowest quality; below **8 s** hysteresis drops quality at once; **0 s = a stall**.
The loadgen playback thread is a real *producer-consumer*: the download loop adds 4 s per chunk (waits when the buffer is full), the playback thread
removes 1 s of video per real second (marks a stall when empty) - the same pattern as Step 2 Part 2.

---------------------------------------------------------------------------------------------------

## Step 7 - Scheduler priority: Gold vs Silver (E1)

Make the queue build up: only **2 workers**, 8 clients (3 Gold), a shared 4000 kbps link.
```bash
rm -f results.db
tools/run_experiment.sh --policy fifo       --clients 8 --gold 3 --workers 2 --trace traces/constant4000.csv --port 8092 | grep -E "^gold|^silver|^server"
tools/run_experiment.sh --policy goldsilver --clients 8 --gold 3 --workers 2 --trace traces/constant4000.csv --port 8092 | grep -E "^gold|^silver|^server"
tools/run_experiment.sh --policy goldsilver --clients 8 --gold 3 --workers 2 --trace traces/constant4000.csv --port 8092 --server-args "--aging-ms 10000"
tools/run_experiment.sh --policy goldsilver --clients 8 --gold 3 --workers 2 --trace traces/constant4000.csv --port 8092 --server-args "--aging-ms 10000 --gold-streak 20"
python3 tools/analyze.py --exp 3           # per-tier table incl. queue wait
```

| Run | Avg queue wait Gold | Avg queue wait Silver | Gold QoE / stalls | Silver QoE / stalls |
|---|---|---|---|---|
| fifo | 2351 ms | 2492 ms | 3.18 / 0 | 3.04 / 0 |
| goldsilver, default aging 2 s | 2397 ms | 2422 ms | 3.03 / 1 | 3.04 / 0 |
| goldsilver, aging 10 s | **1277 ms** | **2882 ms** | 4.68 / 0 | **-35.97 / 8** (22% rebuffering) |
| goldsilver, aging 10 s, streak 20 | **953 ms** | **3022 ms** | 4.68 / 0 | -17.18 / 6 (12% rebuffering) |

**Important finding:** with the default aging limit (2 s) priority had **no effect**, because under this load *every* request waits more than 2 s,
so every Silver request counts as "aged" and jumps the queue. The aging limit must be **larger than the normal queue wait** (or tune it to the
longest Silver delay you accept). With aging at 10 s Gold waits about half as long, and Silver is slower (but still served - nothing starves).
`--gold-streak` sets how strong the priority is (after N Gold requests in a row one Silver is served). Silver numbers vary a lot between runs
(-36 vs -17), so repeat with several `--seed` values and report averages.

---------------------------------------------------------------------------------------------------

## Step 8 - Cache (E1)

```bash
rm -f results.db
tools/run_experiment.sh --abr rate --clients 6 --gold 2 --trace none --cache-mb 64 --port 8093 | grep "^server"
tools/run_experiment.sh --abr rate --clients 6 --gold 2 --trace none --cache-mb 0  --port 8093 | grep "^server"
python3 tools/analyze.py --exp 1            # "cache: ... hits"  and  "chunks served per quality"
```
Expected (my run): `cache hit=44% (21 hits, 27 misses)` with the cache on, `0% (0 hits, 48 misses)` with it off. The first client to ask for a chunk gets
`MISS` (read from disk, then stored); later clients asking for the same chunk at the same quality get `HIT`. The hit ratio depends on how often the
clients choose the same quality: more clients on the same title = higher ratio. You can also see it per chunk:
`curl -sI` is not enough (HEAD is not supported) - use `curl -s -D - -o /dev/null localhost:8091/hls/demo1/240p/seg_000.ts | grep X-Cache` twice: `MISS`, then `HIT`.

---------------------------------------------------------------------------------------------------

## Step 9 - Overload protection (semaphore + 503)

One worker, a queue limit of only 2, 8 clients:
```bash
tools/run_experiment.sh --clients 8 --gold 3 --workers 1 --trace traces/constant4000.csv --port 8094 --server-args "--max-pending 2"
```
Expected (my run): `rejected(503)=100`, the server keeps running, and Gold is served more than Silver (`served gold/silver=16/8`).
Clients wait 0.5 s and retry a refused chunk up to 20 times, then give up - so some clients show `finished=1` of 5 and the run prints
`(loadgen exit code 3 ...)`. That is the correct behaviour: the server **refuses work instead of crashing or blocking**.

---------------------------------------------------------------------------------------------------

## Step 10 - Bandwidth trace accuracy (E2)

```bash
build/streamx --root . --port 8096 --trace traces/constant4000.csv --cache-mb 0 &
curl -s -o /dev/null -w "%{size_download} bytes in %{time_total}s = %{speed_download} B/s\n" localhost:8096/hls/demo1/720p/seg_001.ts
kill %1
```
Expected: `1606272 bytes in 3.15s` = about 510 kB/s = **4081 kbps** for a 4000 kbps limit (+2%, from the 32 KB burst). Also visible in the bottom
panel of the Step 5 charts: measured speed follows the dashed trace line.

---------------------------------------------------------------------------------------------------

## Step 11 - The website (needs a normal Chrome / Edge / Firefox)

```bash
./run.sh --port 8090 --trace traces/drop8.csv --trace-loop
```
1. Open `http://localhost:8090`, sign in as **Premium**, open a title, press **S**: you see level, throughput, buffer, last chunk time and `cache HIT/MISS`.
2. Change **Quality** between *Auto - Rate-based / Buffer-based / Hysteresis* and fixed levels. With the drop trace running, watch the level and the buffer move like in Step 5.
3. F12 -> Network: segment requests carry the `X-Session` header and the `plan`/`cid` cookies; replies carry `X-Cache`.
4. Open `http://localhost:8090/client.html` (**Client Dashboard**): your session's score, quality, buffer and freezes appear within about 5 s (the player reports every 5 s). Then open `http://localhost:8090/admin.html` (**Server Dashboard**) in another tab while you play: queue lengths, busy workers, cache ratio, link speed and wait times update every second.
5. Run a second player as **Basic** in another browser profile, or run `build/loadgen --port 8090 --clients 8 --gold 3` in a terminal, and watch the dashboard.
*(I could not test video decoding in my build environment - its Chromium has no H.264. If playback fails, send me the Console error from F12.)*

---------------------------------------------------------------------------------------------------

## Step 12 - Look inside the database

```bash
python3 - <<'PY'
import sqlite3; c = sqlite3.connect("results.db")
for t in ("experiments","sessions","requests","playback_events"):
    print(t, c.execute(f"select count(*) from {t}").fetchone()[0], "rows")
print(c.execute("select * from requests limit 2").fetchall())
PY
```
Every chunk the server sends becomes one `requests` row (tier, queue wait, service time, cache hit, bytes, status); every player event becomes a `playback_events` row.

---------------------------------------------------------------------------------------------------

## Checklist

| What | How verified | Pass when |
|---|---|---|
| Parser, scheduler, cache, token bucket, DB | Step 1 | all tests pass |
| Race conditions | Steps 2 and 3 | demo shows lost updates without a lock; TSan: warning only in the demo's "no lock" line, none in the server tests |
| Producer-consumer buffer | Step 2 part 2 + Step 6 | nothing lost, never above capacity; buffer between 0 and 20 s |
| ABR algorithms | Steps 4 and 5 | decisions match the table; under the drop, rate-based stalls, buffer-based/hysteresis do not |
| Gold/Silver priority | Step 7 | Gold queue wait clearly lower than Silver **with aging set above the normal wait** |
| Cache | Step 8 | hits > 0 with cache on, 0 with cache off |
| Overload | Step 9 | `rejected(503)` > 0 and server still answers |
| Bandwidth trace | Step 10 | measured speed within a few % of the trace |
| Website | Step 11 | login, playback, overlay, dashboard work in a real browser |
