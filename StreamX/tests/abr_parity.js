// Same scripted run as tests/abr_parity.cpp, using web/js/abr.js. Output must be identical, line for line.
const A = require('../web/js/abr.js');
for (let prof = 0; prof < 2; prof++) {
  const P = prof ? A.LIVE : A.VOD;
  const ladder = prof ? [400, 1200, 2500] : [380, 790, 1600, 3100];
  for (const name of ['rate', 'buffer', 'hysteresis', 'bola', 'mpc', 'rmpc']) {
    A.reset();
    let r = (12345 + prof * 7) >>> 0, level = 0;
    const est = new A.Ewma(0.4);
    for (let step = 0; step < 300; step++) {
      const rnd = () => { r = (Math.imul(r, 1664525) + 1013904223) >>> 0; return r >>> 8; };
      const bufferS = (rnd() % (prof ? 400 : 3000)) / 100;
      const sample = 200 + (rnd() % 6000);
      est.add(sample);
      const rttS = (rnd() % 300) / 1000;
      level = A.choose(name, { bufferS, tputKbps: est.value, lastLevel: level, sampleKbps: sample, rttS, segDurS: prof ? 1 : 4 }, ladder, P);
      console.log(`${prof ? 'live' : 'vod'} ${name} ${step} ${level}`);
    }
  }
}
