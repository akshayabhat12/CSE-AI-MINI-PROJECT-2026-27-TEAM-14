#!/usr/bin/env python3
"""Generate bandwidth traces (CSV: time_s,kbps) for the server's --trace option.

  tools/trace_gen.py stepdown  > traces/stepdown.csv
  tools/trace_gen.py ramp      > traces/ramp.csv
  tools/trace_gen.py randomwalk --seed 7 --duration 120 > traces/randomwalk.csv
"""
import argparse, random

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("kind", choices=["stepdown", "ramp", "randomwalk", "constant"])
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--duration", type=int, default=60)
    ap.add_argument("--kbps", type=int, default=4000, help="constant / start speed")
    a = ap.parse_args()
    out = ["# time_s,kbps"]
    if a.kind == "constant":
        out.append(f"0,{a.kbps}")
    elif a.kind == "stepdown":      # good -> bad -> recovery
        out += ["0,6000", "20,6000", "21,1200", "45,1200", "46,4000"]
    elif a.kind == "ramp":          # slowly rising speed
        out += [f"{t},{600 + t * 100}" for t in range(0, a.duration, 3)]
    else:                           # bounded random walk, one step per second
        rnd = random.Random(a.seed); v = float(a.kbps)
        for t in range(a.duration):
            v = min(8000, max(400, v * rnd.uniform(0.7, 1.35)))
            out.append(f"{t},{int(v)}")
    print("\n".join(out))

if __name__ == "__main__":
    main()
