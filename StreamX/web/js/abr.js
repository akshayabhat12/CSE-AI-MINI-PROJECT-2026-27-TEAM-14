// ABR algorithms - JavaScript port of abr/abr.hpp (keep both in sync).
// Input: {bufferS, tputKbps, lastLevel, sampleKbps (transfer speed of last chunk, MPC), rttS (request latency, s), segDurS}  ladder: array of kbps per level (ascending)
const StreamAbr = (() => {
  class Ewma {
    constructor(alpha = 0.4) { this.a = alpha; this.est = 0; this.init = false; }
    add(s) { this.est = this.init ? this.a * s + (1 - this.a) * this.est : s; this.init = true; }
    get value() { return this.init ? this.est : 0; }
  }
  const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
  function rate(inp, ladder) {
    if (!ladder.length || inp.tputKbps <= 0) return 0;
    // lower of the smoothed estimate and the last measured chunk speed (notices a drop on the first slow chunk)
    const est = inp.sampleKbps > 0 ? Math.min(inp.tputKbps, inp.sampleKbps) : inp.tputKbps;
    let best = 0;
    ladder.forEach((k, i) => { if (k <= 0.85 * est) best = i; });
    return best;
  }
  function buffer(inp, ladder) {
    const n = ladder.length, r = 5, c = 15;
    if (n <= 1 || inp.bufferS <= r) return 0;
    if (inp.bufferS >= r + c) return n - 1;
    return clamp(Math.floor((inp.bufferS - r) / c * (n - 1)), 0, n - 1);
  }
  const state = { up: 0 };
  function hysteresis(inp, ladder) {
    const cand = rate(inp, ladder);
    const last = clamp(inp.lastLevel, 0, Math.max(0, ladder.length - 1));
    if (cand > last) { if (++state.up >= 3) { state.up = 0; return last + 1; } return last; }
    state.up = 0;
    if (cand < last) return inp.bufferS < 8 ? cand : last;
    return last;
  }
  // Minimum dwell between quality changes (port of abr::MinHold): media time, 12 s; downswitch always allowed if buffer < 8 s.
  const holdState = { buffer: { held: 12 }, bola: { held: 12 } };
  function minHold(key, cand, inp) {
    const st = holdState[key], last = Math.max(0, inp.lastLevel), seg = inp.segDurS > 0 ? inp.segDurS : 4;
    let out = cand;
    if (cand !== last && st.held < 12 && !(cand < last && inp.bufferS < 8)) out = last;
    if (out !== last) st.held = 0;
    st.held += seg;
    return out;
  }
  // BOLA-BASIC (port of abr::Bola): maximise (V*(v_m + gp) - Q) / S_m, v_m = ln(S_m / S_0), Q = buffer in chunks.
  function bola(inp, ladder) {
    const n = ladder.length, seg = inp.segDurS || 4, gp = 5, targetS = 18;
    if (n <= 1) return 0;
    const q = inp.bufferS / seg, qmax = Math.max(2, targetS / seg);
    const V = (qmax - 1) / (Math.log(ladder[n - 1] / ladder[0]) + gp);
    let best = 0, bestScore = -Infinity;
    for (let m = 0; m < n; m++) {
      const score = (V * (Math.log(ladder[m] / ladder[0]) + gp) - q) / ladder[m];
      if (score > bestScore) { bestScore = score; best = m; }
    }
    return best;
  }
  // RobustMPC (port of abr::Mpc): harmonic-mean prediction / (1 + max recent error), exhaustive search over a
  // 5-chunk horizon (+ terminal penalty for ending below 12 s of buffer, error capped at 0.3), QoE = sum Mbps - 4.3 * rebuffer_s - sum |switch in Mbps|.
  const mpcState = { win: [], errs: [], predRaw: 0, lastSample: 0 };
  function mpc(inp, ladder, robust) {
    // robust=false: plain MPC (harmonic mean, buffer equation, exhaustive search). robust=true: + error discount, terminal buffer penalty, latency term.
    const n = ladder.length, H = 5, MU = 4.3, SW = 1.0, TGT = robust ? 12 : 0, BW = robust ? 1.0 : 0, ECAP = robust ? 0.3 : 0, seg = inp.segDurS || 4;
    if (n <= 1) return 0;
    const st = mpcState, s = inp.sampleKbps || 0;
    if (s > 0 && s !== st.lastSample) {
      st.lastSample = s;
      if (st.predRaw > 0) { st.errs.push(Math.abs(st.predRaw - s) / s); if (st.errs.length > 5) st.errs.shift(); }
      st.win.push(s); if (st.win.length > 5) st.win.shift();
    }
    if (!st.win.length) return 0;
    st.predRaw = st.win.length / st.win.reduce((a, x) => a + 1 / x, 0);
    const pred = st.predRaw / (1 + Math.min(ECAP, Math.max(0, ...st.errs)));
    let bestQ = -Infinity, bestFirst = 0;
    const prev0 = clamp(inp.lastLevel, 0, n - 1);
    (function search(depth, buf, prev, q, first) {
      if (depth === H) { q -= BW * Math.max(0, TGT - buf); if (q > bestQ) { bestQ = q; bestFirst = first; } return; }
      for (let l = 0; l < n; l++) {
        const dl = (robust ? (inp.rttS || 0) : 0) + ladder[l] * seg / pred, rebuf = Math.max(0, dl - buf), nb = Math.max(0, buf - dl) + seg;
        search(depth + 1, nb, l, q + ladder[l] / 1000 - MU * rebuf - SW * Math.abs(ladder[l] - ladder[prev]) / 1000, depth === 0 ? l : first);
      }
    })(0, inp.bufferS, prev0, 0, 0);
    return bestFirst;
  }
  function choose(name, inp, ladder) {
    if (name === 'rate') return rate(inp, ladder);
    if (name === 'buffer') return minHold('buffer', buffer(inp, ladder), inp);
    if (name === 'bola') return minHold('bola', bola(inp, ladder), inp);
    if (name === 'mpc') return mpc(inp, ladder, false);
    if (name === 'rmpc') return mpc(inp, ladder, true);
    return hysteresis(inp, ladder);
  }
  function reset() { state.up = 0; holdState.buffer.held = 12; holdState.bola.held = 12; mpcState.win = []; mpcState.errs = []; mpcState.predRaw = 0; mpcState.lastSample = 0; }
  return { Ewma, choose, reset };
})();
if (typeof module !== 'undefined') module.exports = StreamAbr;  // for node tests
