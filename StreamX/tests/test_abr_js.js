// Checks that the JavaScript ABR (web/js/abr.js) gives the same answers as the C++ tests in test_abr.cpp.
// Run:  node tests/test_abr_js.js
const A = require('../web/js/abr.js');
const L = [380, 790, 1600, 3100];
let bad = 0;
const eq = (name, got, want) => { if (got !== want) { bad++; console.error(`FAIL ${name}: got ${got}, want ${want}`); } else console.log(`ok   ${name}`); };

// Ewma
const e = new A.Ewma(0.5); eq('ewma unknown = 0', e.value, 0); e.add(1000); eq('ewma first', e.value, 1000); e.add(2000); eq('ewma second', e.value, 1500);
// rate based
const rate = t => A.choose('rate', { bufferS: 0, tputKbps: t, lastLevel: 0 }, L);
eq('rate unknown', rate(0), 0); eq('rate 500', rate(500), 0); eq('rate 1000', rate(1000), 1); eq('rate 2000', rate(2000), 2); eq('rate 10000', rate(10000), 3);
// buffer based
const buf = b => (A.reset(), A.choose('buffer', { bufferS: b, tputKbps: 0, lastLevel: 0 }, L));
eq('buf 2', buf(2), 0); eq('buf 5', buf(5), 0); eq('buf 12', buf(12), 1); eq('buf 17', buf(17), 2); eq('buf 25', buf(25), 3);
// rate: lower of smoothed estimate and last sample
eq('rate drop noticed on first slow sample', A.choose('rate', { bufferS: 20, tputKbps: 6000, sampleKbps: 500, lastLevel: 3 }, L), 0);
eq('rate spike not trusted', A.choose('rate', { bufferS: 20, tputKbps: 1000, sampleKbps: 9000, lastLevel: 1 }, L), 1);
// min hold (buffer-based and BOLA): no change within 12 s unless buffer < 8 s and going down
A.reset();
const bh = (b, last) => A.choose('buffer', { bufferS: b, tputKbps: 0, lastLevel: last, segDurS: 4 }, L);
eq('hold first change allowed', bh(30, 0), 3);
eq('hold blocks change at once', bh(5, 3) , 0);   // emergency: buffer 5 < 8, down allowed
A.reset(); bh(30, 0);
eq('hold blocks up/down flap', bh(14, 3), 3);     // wants lower (level 1) but buffer 14 >= 8 and held < 12 s
eq('hold still blocked', bh(14, 3), 3);
eq('hold released after 12 s', bh(14, 3), 1);
// hysteresis
A.reset();
const h = (t, last, b) => A.choose('hysteresis', { bufferS: b, tputKbps: t, lastLevel: last }, L);
eq('hyst vote 1', h(10000, 0, 20), 0); eq('hyst vote 2', h(10000, 0, 20), 0); eq('hyst vote 3 -> up one', h(10000, 0, 20), 1);
eq('hyst restarted', h(10000, 1, 20), 1);
eq('hyst hold when buffer healthy', h(400, 3, 20), 3);
eq('hyst drop when buffer low', h(400, 3, 3), 0);
// MPC (same cases as the C++ tests)
A.reset();
const mp = (sample, buf, last) => A.choose('mpc', { bufferS: buf, tputKbps: sample, lastLevel: last, sampleKbps: sample, segDurS: 4 }, L);
eq('mpc no sample', A.choose('mpc', { bufferS: 12, tputKbps: 0, lastLevel: 0, sampleKbps: 0, segDurS: 4 }, L), 0);
eq('mpc fast', mp(10000, 12, 0), 3);
A.reset(); eq('mpc slow', mp(300, 2, 0), 0);
A.reset(); eq('mpc avoids stall', mp(3000, 1, 3) < 3, true);
A.reset(); [4000, 4000, 4000, 400].forEach(x => mp(x, 8, 2)); eq('mpc dip remembered', mp(4000, 8, 2) <= 2, true);
// BOLA
const bo = b => (A.reset(), A.choose('bola', { bufferS: b, tputKbps: 0, lastLevel: 0, segDurS: 4 }, L));
eq('bola empty buffer', bo(0), 0); eq('bola full buffer', bo(30), 3);
let pv = -1, mono = true; [0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 24, 40].forEach(b => { const l = bo(b); if (l < pv) mono = false; pv = l; });
eq('bola monotone in buffer', mono, true);
console.log(bad ? `${bad} FAILED` : 'all JS ABR checks passed');
process.exit(bad ? 1 : 0);
