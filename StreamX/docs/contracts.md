# Interface contracts (frozen - change only with team agreement)

## HTTP endpoints
See README section 6.

## Identity of a client
| Browser | Load tester | Meaning |
|---|---|---|
| cookie `plan` | header `X-Plan` | `gold` or `silver` (anything else = silver) |
| cookie `cid` | header `X-Client-Id` | numeric client id |
| header `X-Session` (set by watch.js; cookie `sid` as fallback) | header `X-Session` | session id, `[A-Za-z0-9_-]{1,64}` |

## Metrics message (`POST /api/metrics`)
```json
{"client_id":7, "session_id":"w-7-abc", "video":"demo1", "plan":"gold", "experiment_id":0,
 "events":[
  {"t":12.4,"type":"seg","seg":3,"level":2,"kbps":1500,"dl_ms":820,"bytes":612345,"buffer_s":14.2,"cache":"HIT"},
  {"t":31.0,"type":"stall","dur_ms":1800},
  {"t":45.2,"type":"switch","from":2,"to":1}],
 "summary":{"qoe":4.1,"avg_kbps":1200,"rebuf_s":1.8,"rebuf_ratio":0.03,"startup_ms":900,"switches":2,"segments":8}}
```
Limits: at most 2000 events; `level` 0..9; `kbps` 0..1e7; `buffer_s` 0..600; event type one of `seg|stall|switch|start`.
`experiment_id` 0 means "the experiment currently running on the server" (if any).

## Bandwidth trace (`--trace`)
CSV lines `time_s,kbps`; `#` comments and a header line are ignored; the last value stays until the end (or the trace repeats with `--trace-loop`).

## ABR interface
`abr/abr.hpp`: `choose(Input{buffer_s, last_tput_kbps, last_level, seg_dur_s}, ladder_kbps) -> level index (0 = lowest)`.
`web/js/abr.js` is the same logic (`StreamAbr.choose(name, {bufferS,tputKbps,lastLevel}, ladder)`). Change one, change the other, run both ABR tests.

## Live streaming (WebSocket)
`GET /ws/live/<channel>` -> `101`. Server messages, in order: one **text** `{"type":"hello","channel","title","mime"}` (`mime` is a MediaSource type such as `video/mp4; codecs="avc1.42C00D,mp4a.40.2"`), one **binary** init segment (`ftyp`+`moov`), then **binary** fragments (`moof`+`mdat`, about 1 s each, the first one starts at a video keyframe). Append them to a `SourceBuffer` in `sequence` mode.
**Adaptive bitrate on live.** The hello also carries `ladder` (`[{height,kbps}]`, ascending, index = level), `level` (the rung the viewer starts on, always 0), `max_level` (highest rung the plan allows: Gold all, Silver `--live-silver-max-level`, default 1) and `seg_s`. Before every media fragment the server sends, in the same write, a **text** announce `{"t":"frag","n":<bytes>,"l":<level>,"k":<1 if keyframe>}`; the client times announce-arrival to fragment-complete (the same first-byte-to-last-byte sample as VOD) and also treats a fragment still in flight after 1.2 s as an upper bound. Client -> server **text**: `{"type":"level","level":n}` (switch request, clamped to `max_level`) and `{"type":"ping","t":x}` (answered by `{"type":"pong","t":x}`; max 100 messages per 10 s, else close `1008`). The switch happens at the next keyframe of the new rung (all rungs share keyframe times): the server sends `{"type":"level","level":n}`, then that rung's init segment, then its fragments; the player keeps appending in `sequence` mode, nothing is repeated or skipped. Live sessions post to `POST /api/metrics` like VOD ones (`video` = `live:<channel>`; `seg` events carry `level` = the fragment's rung, `kbps` = measured throughput, `dl_ms`, `buffer_s`; plus `switch`, `stall`, `start` and the QoE `summary`). Server-side, every viewer send slice is a scheduler job (Gold before Silver) that takes tokens from the shared token bucket. The player runs `StreamAbr.choose(algo, ..., StreamAbr.LIVE)`; `LIVE`/`abr::Profile::live()` are the same numbers in JS and C++ (`tests/abr_parity.*`). Close code `1001` = stream ended, `1013` = channel full / not available, `1002` = protocol error.
`GET /ws/ingest/<channel>` (admin; channel started with `source:"browser"`): client sends **binary** WebM or fragmented-MP4 chunks in order; closing the socket ends the stream. Client frames must be masked (browsers do this).
HTTP errors before the upgrade: 401 login, 403 not admin / cross-origin, 404 no such channel, 409 not live yet / broadcaster already connected, 426 not a WebSocket request.
