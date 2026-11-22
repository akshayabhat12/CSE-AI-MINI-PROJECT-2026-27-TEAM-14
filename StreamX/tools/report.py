#!/usr/bin/env python3
"""Summarise stored experiments (results.db) and draw charts for the report.

  python3 tools/report.py [results.db]       -> prints a table, writes report_*.png (needs matplotlib)
"""
import sqlite3, sys, collections

db = sys.argv[1] if len(sys.argv) > 1 else "results.db"
c = sqlite3.connect(db)
rows = c.execute("""
SELECT e.abr, e.policy, e.n_clients, e.trace,
       COUNT(DISTINCT e.experiment_id) runs,
       AVG(s.qoe), AVG(s.avg_kbps), AVG(s.rebuf_ratio)*100, AVG(s.switches)
FROM experiments e JOIN sessions s USING(experiment_id)
GROUP BY e.abr, e.policy, e.n_clients, e.trace ORDER BY e.trace, e.n_clients, e.abr, e.policy""").fetchall()
if not rows:
    sys.exit("no finished experiments in " + db + " - run tools/run_experiment.sh first")
print(f"{'abr':11}{'policy':11}{'clients':>8}{'trace':>12}{'runs':>6}{'QoE':>9}{'kbps':>8}{'rebuf%':>8}{'switch':>8}")
for r in rows:
    print(f"{r[0]:11}{r[1]:11}{r[2]:>8}{r[3]:>12}{r[4]:>6}{r[5]:>9.2f}{r[6]:>8.0f}{r[7]:>8.2f}{r[8]:>8.1f}")

tier = c.execute("""
SELECT e.policy, r.tier, AVG(r.queued_ms), AVG(r.cache_hit)*100, COUNT(*)
FROM experiments e JOIN requests r USING(experiment_id) GROUP BY e.policy, r.tier""").fetchall()
print("\npolicy     tier    avg queue wait (ms)  cache hit %   requests")
for t in tier:
    print(f"{t[0]:10} {t[1]:7}{t[2]:>16.2f}{t[3]:>14.1f}{t[4]:>12}")
q = c.execute("""
SELECT e.policy, s.tier, AVG(s.qoe), AVG(s.rebuf_ratio)*100 FROM experiments e JOIN sessions s USING(experiment_id)
GROUP BY e.policy, s.tier""").fetchall()
print("\npolicy     tier    avg QoE   rebuf %")
for t in q:
    print(f"{t[0]:10} {t[1]:7}{t[2]:>8.2f}{t[3]:>10.2f}")

def jain(xs):
    return (sum(xs) ** 2) / (len(xs) * sum(x * x for x in xs)) if xs and sum(x * x for x in xs) > 0 else float("nan")
fair = collections.defaultdict(list)       # (policy, tier-or-all) -> Jain index of every experiment
for (exp, pol) in c.execute("SELECT experiment_id, policy FROM experiments").fetchall():
    k = [r[0] for r in c.execute("SELECT avg_kbps FROM sessions WHERE experiment_id=?", (exp,))]
    if len(k) > 1: fair[pol].append(jain(k))
if fair:
    print("\npolicy     Jain fairness of average quality (mean over experiments, 1 = equal)")
    for pol, v in fair.items(): print(f"{pol:10} {sum(v) / len(v):>8.3f}   ({len(v)} experiments)")

try:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
except ImportError:
    sys.exit("\n(install matplotlib to also get charts: pip install matplotlib)")

def by(key_idx_series, key_idx_x, key_idx_y):
    d = collections.defaultdict(lambda: collections.defaultdict(list))
    for r in rows:
        d[r[key_idx_series]][r[key_idx_x]].append(r[key_idx_y])
    return d

for name, yi, label in (("qoe", 5, "mean QoE"), ("rebuf", 7, "rebuffering ratio (%)")):
    plt.figure(figsize=(6, 4))
    for abr, xs in by(0, 2, yi).items():
        pts = sorted((x, sum(v) / len(v)) for x, v in xs.items())
        plt.plot([p[0] for p in pts], [p[1] for p in pts], marker="o", label=abr)
    plt.xlabel("number of clients"); plt.ylabel(label); plt.legend(); plt.grid(alpha=.3); plt.tight_layout()
    plt.savefig(f"report_{name}.png", dpi=130); plt.close()
plt.figure(figsize=(6, 4))
labels = [f"{t[0]}\n{t[1]}" for t in q]
plt.bar(labels, [t[2] for t in q]); plt.ylabel("mean QoE"); plt.tight_layout(); plt.savefig("report_tiers.png", dpi=130)
if fair:
    plt.figure(figsize=(5, 4))
    plt.bar(list(fair), [sum(v) / len(v) for v in fair.values()])
    plt.ylim(0, 1.05); plt.ylabel("Jain fairness index (1 = equal)"); plt.tight_layout(); plt.savefig("report_fairness.png", dpi=130); plt.close()
print("\nwrote report_qoe.png report_rebuf.png report_tiers.png" + (" report_fairness.png" if fair else ""))
