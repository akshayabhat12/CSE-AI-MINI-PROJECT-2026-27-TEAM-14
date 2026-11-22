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
