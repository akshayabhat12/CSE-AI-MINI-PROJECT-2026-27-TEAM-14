#!/usr/bin/env python3
"""Compare experiments from one or many result databases on ALL the metrics, not just QoE.
  python3 tools/compare.py results1.db results2.db ...        (default: results.db)
Groups by trace label (it carries cache policy and RTT) and ABR algorithm; averages over sessions.
"""
import sqlite3, sys, collections, statistics as st

def jain(xs):
    q = sum(x * x for x in xs)
    return (sum(xs) ** 2) / (len(xs) * q) if xs and q > 0 else float("nan")

rows = collections.defaultdict(lambda: collections.defaultdict(list))
fair = collections.defaultdict(list)
for db in (sys.argv[1:] or ["results.db"]):
    c = sqlite3.connect(db)
    for exp, abr, label, n in c.execute("SELECT experiment_id, abr, trace, n_clients FROM experiments"):
        ss = c.execute("SELECT qoe, avg_kbps, rebuf_s, rebuf_ratio, startup_ms, switches, tier FROM sessions WHERE experiment_id=?", (exp,)).fetchall()
        if not ss: continue
        g = rows[(label, abr)]
        for q, k, rb, rr, su, sw, tier in ss:
            g["qoe"].append(q); g["kbps"].append(k); g["rebuf_s"].append(rb); g["rebuf%"].append(rr * 100)
            g["startup_ms"].append(su); g["switches"].append(sw)
        w = c.execute("SELECT AVG(queued_ms), AVG(cache_hit)*100, AVG(end_ms-start_ms) FROM requests WHERE experiment_id=?", (exp,)).fetchone()
        g["queue_ms"].append(w[0] or 0); g["hit%"].append(w[1] or 0); g["send_ms"].append(w[2] or 0)
        fair[(label, abr)].append(jain([k for _, k, *_ in ss]))
cols = ["qoe", "kbps", "rebuf_s", "rebuf%", "startup_ms", "switches", "queue_ms", "send_ms", "hit%"]
print(f"{'setting':26}{'abr':11}{'n':>4}" + "".join(f"{x:>11}" for x in cols) + f"{'fairness':>10}")
for (label, abr), g in sorted(rows.items()):
    print(f"{label:26}{abr:11}{len(g['qoe']):>4}" + "".join(f"{st.mean(g[x]):>11.1f}" for x in cols) + f"{st.mean(fair[(label, abr)]):>10.3f}")
