// Watch page: hls.js player + our own ABR (js/abr.js) + stats overlay + metrics reporting.
(async function () {
  const params = new URLSearchParams(location.search);
  const vid = (params.get('v') || 'demo1').replace(/[^a-z0-9_-]/gi, '');
  const video = $('#video');
  const showError = m => { const e = $('#err'); e.textContent = m; e.classList.remove('hidden'); };

  let me;
  try { me = await api('/api/me'); } catch (e) { showError('Server not reachable: ' + e.message); return; }
  if (!me.logged_in) { location.href = '/'; return; }
  try {
    const t = (await api('/api/titles')).find(x => x.id === vid);
    $('#title').textContent = t ? t.name : vid; $('#desc').textContent = t ? t.description : '';
  } catch (e) { /* ignore */ }

  const sid = 'w-' + me.cid + '-' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6);
  setCookie('sid', sid);

  // ---- session state ----
  const T0 = performance.now();
  let ladder = [], levelsInfo = [], mode = 'auto:' + (params.get('abr') || 'hysteresis');
  const est = new StreamAbr.Ewma(0.4);
  let rttMs = 0;
  let events = [], started = false, startupMs = 0, stallStart = null, stalls = 0, rebufMs = 0;
  let segCount = 0, switches = 0, sumMbps = 0, sumSwitch = 0, sumKbps = 0, prevLevel = -1, lastSet = -2;
  let last = { dl: 0, bytes: 0, cache: '-', kbps: 0 };
  const tNow = () => (performance.now() - T0) / 1000;

  function bufferSeconds() {
    const t = video.currentTime, b = video.buffered;
    for (let i = 0; i < b.length; i++) if (t >= b.start(i) - 0.1 && t <= b.end(i)) return Math.max(0, b.end(i) - t);
    return 0;
  }

  if (!window.Hls || !Hls.isSupported()) {
    if (video.canPlayType('application/vnd.apple.mpegurl')) {   // Safari: native HLS, no ABR control
      video.src = `/hls/${vid}/master.m3u8`; $('#status').textContent = 'Native HLS player (no custom ABR)';
    } else showError('This browser cannot play HLS (no Media Source Extensions).');
    return;
  }

  let wanted = 0;
  window.__hls = null;
  class OurAbr {
    constructor(h) { this.hls = h; this.bwEstimator = { getEstimate: () => est.value * 1000, sample() {}, destroy() {} }; }
    get nextAutoLevel() { return wanted; } set nextAutoLevel(v) { /* ignored: the choice is made by StreamAbr */ }
    get firstAutoLevel() { return 0; } get forcedAutoLevel() { return -1; }
    resetEstimator() {} clearTimer() {} destroy() {}
  }
  const hls = new Hls({
    abrController: OurAbr, startLevel: 0, capLevelToPlayerSize: false, maxBufferLength: 20, maxMaxBufferLength: 30,
    xhrSetup: xhr => xhr.setRequestHeader('X-Session', sid),
  });

  window.__hls = hls;   // handy for debugging in the browser console
  function fillModes(levels) {
    const sel = $('#mode');
    const opts = [['auto:hysteresis', 'Auto - Hysteresis (recommended)'], ['auto:buffer', 'Auto - Buffer-based'], ['auto:rate', 'Auto - Rate-based'], ['auto:bola', 'Auto - BOLA (buffer, log utility)'], ['auto:mpc', 'Auto - MPC (predictive)'], ['auto:rmpc', 'Auto - MPC extended (robust)']];
    levels.forEach((l, i) => opts.push(['level:' + i, `${l.height || '?'}p (${Math.round(l.bitrate / 1000)} kbps)`]));
    sel.innerHTML = opts.map(o => `<option value="${o[0]}">${o[1]}</option>`).join('');
    if (!opts.some(o => o[0] === mode)) mode = 'auto:hysteresis';
    sel.value = mode;
    sel.onchange = () => { mode = sel.value; StreamAbr.reset(); lastSet = -2; if (mode.startsWith('level:')) setLevel(+mode.split(':')[1]); };
  }
  // Our ABR is the ONLY thing choosing quality: hls.js is given a tiny "ABR controller" whose answer is the level we picked.
  // (hls.nextLoadLevel is only a suggestion that hls.js's built-in ABR overrides, so every choice was ignored; hls.loadLevel obeys
  // but re-downloads the chunk that is already loading on every switch.)
  function setLevel(n) { if (n !== lastSet) { lastSet = n; wanted = n; } }

  hls.on(Hls.Events.MANIFEST_PARSED, (_, d) => {
    levelsInfo = d.levels; ladder = d.levels.map(l => Math.round(l.bitrate / 1000));
    fillModes(d.levels);
    video.play().catch(() => { $('#status').textContent = 'Press play to start'; });
  });

  hls.on(Hls.Events.FRAG_LOADED, (_, d) => {
    if (d.frag.type !== 'main') return;
    const st = d.frag.stats || d.stats, dl = Math.max(1, (st.loading.end || performance.now()) - st.loading.start);   // hls.js 1.5 keeps the numbers on frag.stats
    const kbps = st.loaded * 8 / dl;                       // bytes*8 / ms = kbit/s
    est.add(kbps);
    const ttfb = Math.max(0, (st.loading.first || st.loading.start) - st.loading.start);   // time to first byte
    rttMs = rttMs > 0 ? 0.6 * rttMs + 0.4 * ttfb : ttfb;
    const xferKbps = st.loaded * 8 / Math.max(1, dl - ttfb);                               // speed without the initial wait
    let cache = '-';
    try { cache = d.networkDetails.getResponseHeader('X-Cache') || '-'; } catch (e) { /* not available */ }
    const level = d.frag.level;
    last = { dl, bytes: st.loaded, cache, kbps };
    if (prevLevel >= 0 && level !== prevLevel) { switches++; events.push({ t: tNow(), type: 'switch', from: prevLevel, to: level }); }
    const mbps = (ladder[level] || 0) / 1000;
    if (prevLevel >= 0) sumSwitch += Math.abs(mbps - (ladder[prevLevel] || 0) / 1000);
    sumMbps += mbps; sumKbps += ladder[level] || 0; prevLevel = level; segCount++;
    events.push({ t: tNow(), type: 'seg', seg: d.frag.sn, level, kbps, dl_ms: dl, bytes: st.loaded, buffer_s: bufferSeconds(), cache });
    if (mode.startsWith('auto:')) {                         // our ABR picks the level of the NEXT chunk
      setLevel(StreamAbr.choose(mode.split(':')[1], { bufferS: bufferSeconds(), tputKbps: est.value, lastLevel: level, sampleKbps: xferKbps, rttS: rttMs / 1000, segDurS: d.frag.duration || 4 }, ladder));
    }
  });

  hls.on(Hls.Events.ERROR, (_, d) => { if (d.fatal) showError('Playback error: ' + d.type + ' / ' + d.details); });

  // ---- stalls and startup ----
  video.addEventListener('waiting', () => { if (started && !video.seeking && !video.ended && !video.paused && stallStart === null) stallStart = performance.now(); });
  video.addEventListener('playing', () => {
    if (!started) { started = true; startupMs = performance.now() - T0; }
    if (stallStart !== null) {
      const dur = performance.now() - stallStart; stallStart = null; stalls++; rebufMs += dur;
      events.push({ t: tNow(), type: 'stall', dur_ms: dur });
    }
  });
  let lastSave = 0;
  video.addEventListener('timeupdate', () => {
    if (performance.now() - lastSave < 2000 || !video.duration) return;
    lastSave = performance.now(); localStorage.setItem('sx_prog_' + vid, String(video.currentTime / video.duration));
  });
  video.addEventListener('ended', () => localStorage.setItem('sx_prog_' + vid, '1'));

  // ---- metrics reporting (every 5 s and when leaving the page) ----
  function payload() {
    const played = video.currentTime || 0, rebufS = rebufMs / 1000;
    const body = {
      client_id: me.cid, session_id: sid, video: vid, plan: me.plan, events,
      summary: { qoe: sumMbps - 4.3 * rebufS - 1.0 * sumSwitch, avg_kbps: segCount ? sumKbps / segCount : 0, rebuf_s: rebufS,
                 rebuf_ratio: rebufS / Math.max(1, played + rebufS), startup_ms: startupMs, switches, segments: segCount },
    };
    events = []; return JSON.stringify(body);
  }
  setInterval(() => { if (segCount) fetch('/api/metrics', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: payload(), keepalive: true }).catch(() => {}); }, 5000);
  window.addEventListener('pagehide', () => { if (segCount) navigator.sendBeacon('/api/metrics', new Blob([payload()], { type: 'application/json' })); });

  // ---- stats overlay ----
  const box = $('#stats');
  const toggle = () => box.classList.toggle('hidden');
  $('#toggleStats').onclick = toggle;
  document.addEventListener('keydown', e => { if (e.key === 's' && !/INPUT|SELECT|TEXTAREA/.test(document.activeElement.tagName)) toggle(); });
  if (params.get('stats') === '1') toggle();
  setInterval(() => {
    if (box.classList.contains('hidden')) return;
    const lv = levelsInfo[prevLevel], q = video.getVideoPlaybackQuality ? video.getVideoPlaybackQuality() : { droppedVideoFrames: 0 };
    box.innerHTML =
      `Plan: <b>${planLabel(me.plan)}</b> &nbsp; Mode: <b>${mode}</b><br>` +
      `Level: <b>${prevLevel < 0 ? '-' : prevLevel}</b> ${lv ? (lv.height + 'p, ' + Math.round(lv.bitrate / 1000) + ' kbps') : ''}<br>` +
      `Throughput (EWMA): <b>${Math.round(est.value)}</b> kbps<br>` +
      `Buffer: <b>${bufferSeconds().toFixed(1)}</b> s<br>` +
      `Last chunk: <b>${Math.round(last.dl)}</b> ms, ${(last.bytes / 1024).toFixed(0)} KB, cache <span class="${last.cache === 'HIT' ? 'hit' : ''}">${last.cache}</span><br>` +
      `Chunks: ${segCount} &nbsp; Switches: ${switches} &nbsp; Stalls: ${stalls} (${(rebufMs / 1000).toFixed(1)} s)<br>` +
      `Dropped frames: ${q.droppedVideoFrames}`;
  }, 500);

  hls.loadSource(`/hls/${vid}/master.m3u8`);
  hls.attachMedia(video);
})();
