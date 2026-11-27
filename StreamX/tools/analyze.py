#!/usr/bin/env python3
"""Analyse stored experiments: buffer, bitrate, stalls, throughput, queue wait, cache.

  python3 tools/analyze.py                         list experiments
  python3 tools/analyze.py --exp 3                 per-client table + Gold/Silver comparison + cache for experiment 3
  python3 tools/analyze.py --exp 3 --client 1000   timeline of one client (every chunk: level, speed, buffer)
  python3 tools/analyze.py --exp 3 --plot e3.png [--trace traces/drop8.csv]   charts: bitrate, buffer, throughput vs time

Data comes from results.db (written by the server). Buffer values are the playback-buffer seconds measured
right after each chunk arrived; stalls are the rebuffering events reported by the client.
"""
import argparse, sqlite3, statistics as st, sys

ap = argparse.ArgumentParser()
ap.add_argument("--db", default="results.db"); ap.add_argument("--exp", type=int)
ap.add_argument("--client", type=int); ap.add_argument("--plot"); ap.add_argument("--trace")
ap.add_argument("--ladder", default="380,790,1600,3100", help="kbps of levels 0..3 (default: sample media)")
ap.add_argument("--max-clients", type=int, default=4, help="clients drawn in the chart")
a = ap.parse_args()
ladder = [int(x) for x in a.ladder.split(",")]
db = sqlite3.connect(a.db)
q = lambda sql, *p: db.execute(sql, p).fetchall()

if a.exp is None:
    print(f"{'id':>3} {'abr':10} {'policy':10} {'clients':>7} {'trace':12} {'sessions':>8} {'meanQoE':>8}")
    for r in q("""SELECT e.experiment_id,e.abr,e.policy,e.n_clients,e.trace,COUNT(s.session_id),AVG(s.qoe)
                  FROM experiments e LEFT JOIN sessions s USING(experiment_id) GROUP BY e.experiment_id"""):
        print(f"{r[0]:>3} {r[1]:10} {r[2]:10} {r[3]:>7} {r[4]:12} {r[5]:>8} {(r[6] or 0):>8.2f}")
    sys.exit(0)

e = q("SELECT abr,policy,n_clients,trace FROM experiments WHERE experiment_id=?", a.exp)
if not e: sys.exit(f"no experiment {a.exp}")
print(f"experiment {a.exp}: abr={e[0][0]} policy={e[0][1]} clients={e[0][2]} trace={e[0][3]}\n")

def events(session):
    return q("SELECT t,type,level,kbps,buffer_s,value FROM playback_events WHERE session_id=? ORDER BY t", session)

def client_stats(session):
    ev = events(session)
    segs = [x for x in ev if x[1] == "seg"]
    bufs = [x[4] for x in segs]
    stalls = [x for x in ev if x[1] == "stall"]
    below5 = sum(1 for b in bufs if b < 5)
    return segs, bufs, stalls, below5

sess = q("SELECT session_id,client_id,tier,qoe,avg_kbps,rebuf_s,rebuf_ratio,startup_ms,switches,segments FROM sessions WHERE experiment_id=? ORDER BY tier DESC, client_id", a.exp)
print(f"{'client':>6} {'tier':6} {'QoE':>7} {'avg kbps':>9} {'rebuf s':>8} {'stalls':>6} {'switches':>8} {'startup ms':>10} {'buf min':>8} {'buf avg':>8} {'chunks<5s':>9}")
for s in sess:
    segs, bufs, stalls, below5 = client_stats(s[0])
    bmin = min(bufs) if bufs else 0; bavg = st.mean(bufs) if bufs else 0
    print(f"{s[1]:>6} {s[2]:6} {s[3]:>7.2f} {s[4]:>9.0f} {s[5]:>8.2f} {len(stalls):>6} {s[8]:>8} {s[7]:>10.0f} {bmin:>8.1f} {bavg:>8.1f} {below5:>9}")

def jain(xs):
    """Jain's fairness index: (sum x)^2 / (n * sum x^2). 1 = everyone equal, 1/n = one client gets everything."""
    xs = [x for x in xs if x is not None]
    return (sum(xs) ** 2) / (len(xs) * sum(x * x for x in xs)) if xs and sum(x * x for x in xs) > 0 else float("nan")
print(f"\nJain fairness (average quality of all clients): {jain([s[4] for s in sess]):.3f}   (1.000 = equal)")
for tier in ("gold", "silver"):
    v = [s[4] for s in sess if s[2] == tier]
    if len(v) > 1: print(f"  inside {tier}: {jain(v):.3f}")

print("\nper tier:")
for tier in ("gold", "silver"):
    r = q("SELECT COUNT(*),AVG(qoe),AVG(avg_kbps),AVG(rebuf_ratio)*100,AVG(switches) FROM sessions WHERE experiment_id=? AND tier=?", a.exp, tier)[0]
    w = q("SELECT AVG(queued_ms),MAX(queued_ms),COUNT(*),AVG(cache_hit)*100,AVG(end_ms-start_ms) FROM requests WHERE experiment_id=? AND tier=?", a.exp, tier)[0]
    if r[0]:
        print(f"  {tier:6} clients={r[0]} QoE={r[1]:.2f} avg_kbps={r[2]:.0f} rebuf={r[3]:.2f}% switches={r[4]:.1f} | requests={w[2]} queue wait avg={w[0]:.2f} ms max={w[1]:.1f} ms "
              f"| service time avg={w[4]:.0f} ms | cache hit={w[3]:.0f}%")
c = q("SELECT COUNT(*),SUM(cache_hit),AVG(cache_hit)*100 FROM requests WHERE experiment_id=?", a.exp)[0]
print(f"\ncache: {c[0]} chunk requests, {c[1] or 0} hits ({(c[2] or 0):.0f}%)")
lv = q("SELECT rendition,COUNT(*) FROM requests WHERE experiment_id=? GROUP BY rendition ORDER BY rendition", a.exp)
print("chunks served per quality: " + ", ".join(f"{r[0]}={r[1]}" for r in lv))

if a.client is not None:
    s = [x for x in sess if x[1] == a.client]
    if not s: sys.exit(f"client {a.client} not in experiment {a.exp}")
    print(f"\ntimeline of client {a.client} ({s[0][2]}):")
    print(f"{'t (s)':>7} {'event':8} {'level':>5} {'bitrate':>8} {'measured kbps':>14} {'chunk ms':>9} {'buffer s':>9}")
    for t, typ, level, kbps, buf, val in events(s[0][0]):
        if typ == "seg":
            print(f"{t:>7.1f} {'chunk':8} {level:>5} {ladder[min(level,len(ladder)-1)]:>8} {kbps:>14.0f} {val:>9.0f} {buf:>9.1f}")
        elif typ == "switch":
            print(f"{t:>7.1f} {'SWITCH':8} {int(val)}->{level}")
        elif typ == "stall":
            print(f"{t:>7.1f} {'STALL':8} {'':>5} {'':>8} {'':>14} {val:>9.0f}   <- playback froze {val/1000:.1f} s")

if a.plot:
    try:
        import matplotlib; matplotlib.use("Agg"); import matplotlib.pyplot as plt
    except ImportError:
        sys.exit("pip install matplotlib to draw charts")
    chosen = ([x for x in sess if x[1] == a.client] if a.client is not None else sess)[: a.max_clients]
    fig, ax = plt.subplots(3, 1, figsize=(9, 9), sharex=True)
    trace = []
    if a.trace:
        for line in open(a.trace):
            line = line.strip()
            if line and not line.startswith("#"):
                try: t, k = line.split(","); trace.append((float(t), float(k)))
                except ValueError: pass
    for s in chosen:
        segs = [x for x in events(s[0]) if x[1] == "seg"]
        stalls = [x for x in events(s[0]) if x[1] == "stall"]
        lab = f"client {s[1]} ({s[2]})"
        ax[0].step([x[0] for x in segs], [ladder[min(x[2], len(ladder) - 1)] for x in segs], where="post", label=lab)
        ax[1].plot([x[0] for x in segs], [x[4] for x in segs], marker="o", ms=3, label=lab)
        ax[2].plot([x[0] for x in segs], [x[3] for x in segs], marker="o", ms=3, label=lab)
        for x in stalls: ax[1].axvline(x[0], color="red", alpha=.3)
    if trace:
        tmax = max(x[0] for x in segs) + 4 if segs else 40
        xs, ys = [], []
        for i, (t, k) in enumerate(trace):
            nxt = trace[i + 1][0] if i + 1 < len(trace) else tmax
            xs += [t, nxt]; ys += [k, k]
        ax[2].plot(xs, ys, "k--", label="link speed (trace)")
    ax[1].axhline(5, color="gray", ls=":", label="reservoir 5 s"); ax[1].axhline(8, color="gray", ls="--", label="low 8 s")
    ax[0].set_ylabel("chosen bitrate (kbps)"); ax[1].set_ylabel("buffer (s)"); ax[2].set_ylabel("measured chunk speed (kbps)"); ax[2].set_xlabel("time since client start (s)")
    for x in ax: x.grid(alpha=.3); x.legend(fontsize=8)
    ax[0].set_title(f"experiment {a.exp}: abr={e[0][0]}, policy={e[0][1]}, trace={e[0][3]}   (red lines = stalls)")
    fig.tight_layout(); fig.savefig(a.plot, dpi=120); print("\nwrote", a.plot)
