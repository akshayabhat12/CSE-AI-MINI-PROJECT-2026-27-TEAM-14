// Live viewer: one WebSocket per channel; the server sends hello (codec + quality ladder), the init segment, then fMP4 fragments (1 s each,
// each preceded by a small "announce" text frame). They are appended to a MediaSource. wss:// is used automatically over https.
//
// Adaptive quality = the SAME StreamAbr code as the VOD player (js/abr.js), run with its LIVE profile (thresholds for a 1-3 s buffer):
//   throughput sample = fragment size / (end of the fragment - arrival of its announce frame): the same first-byte-to-last-byte
//   measurement the VOD player makes per chunk. (Delivery rate alone says nothing in live: the server only sends as fast as video is made.)
//   buffer = seconds buffered ahead of the playhead;  decision per 1 s fragment;  the choice is sent as {"type":"level","level":n}.
//   The server changes rung at the next keyframe (all rungs have aligned keyframes) and Silver viewers are capped by plan.
(async function () {
  const params = new URLSearchParams(location.search);
  const chan = (params.get('c') || '').replace(/[^a-z0-9_-]/g, '');
  const video = $('#video');
  let me;
  try { me = await api('/api/me'); } catch (e) { return; }
  if (!me.logged_in) { location.href = '/?next=' + encodeURIComponent(location.pathname + location.search); return; }
  if (me.role === 'admin' || !me.auth) $('#adminHint').classList.remove('hidden');

  // ------------------------------------------------------------ channel list
  async function showList() {
    let d; try { d = await api('/api/live'); } catch (e) { return; }
    $('#liveOff').classList.toggle('hidden', d.enabled);
    const live = d.channels.filter(c => c.state === 'live');
    $('#none').classList.toggle('hidden', live.length > 0 || !d.enabled);
    $('#channels').innerHTML = live.map(c => `<a class="panel" href="/live.html?c=${encodeURIComponent(c.id)}" style="display:block">
      <span class="tag bad">LIVE</span> <b>${esc(c.title)}</b>
      <div class="muted" style="margin-top:6px">${c.viewers} watching &middot; started ${new Date(c.started_ms).toLocaleTimeString()}</div></a>`).join('');
  }
  if (!chan) {
    showList(); setInterval(showList, 3000);
    return;
  }

  // ------------------------------------------------------------ player
  $('#listView').classList.add('hidden'); $('#playerView').classList.remove('hidden');
  const badge = $('#badge'), status = $('#status');
  const setBadge = (t, cls) => { badge.textContent = t; badge.className = 'tag ' + cls; };
  const showError = m => { const e = $('#err'); e.textContent = m; e.classList.remove('hidden'); };
  $('#back').onclick = () => { location.href = '/live.html'; };
  $('#unmute').onclick = () => { video.muted = !video.muted; $('#unmute').textContent = video.muted ? 'Unmute' : 'Mute'; };

  let ws = null, ms = null, sb = null, queue = [], url = null, retry = null;
  let rx = 0, rxMark = [performance.now(), 0], kbps = 0, hello = null;
  // ---- adaptive quality state
  const params2 = new URLSearchParams(location.search);
  const sel = $('#quality');
  let mode = params2.get('abr') ? 'auto:' + params2.get('abr') : sel.value;
  if (![...sel.options].some(o => o.value === mode)) { const o = document.createElement('option'); o.value = o.textContent = mode; sel.appendChild(o); }
  sel.value = mode;
  let ladder = [], heights = [], maxLevel = 0, curLevel = 0, requested = 0, est = new StreamAbr.Ewma(0.4), ann = null, rttMs = 0, lastSample = 0, watchdog = null;
  let switches = 0, stalls = 0, pingTimer = null;
  // ---- metrics (same /api/metrics format as the VOD player, so live sessions show up in the dashboards and the database)
  const T0 = performance.now(), tNow = () => (performance.now() - T0) / 1000;
  const sid = 'l-' + me.cid + '-' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6);
  let events = [], segCount = 0, fragNo = 0, sumMbps = 0, sumSwitch = 0, sumKbps = 0, prevLevel = -1;
  let started = false, startupMs = 0, stallStart = null, rebufMs = 0;
  const lagNow = () => { const b = video.buffered; return b.length ? Math.max(0, b.end(b.length - 1) - video.currentTime) : 0; };
  function recordFragment(a, dlMs, sampleKbps) {     // one video fragment arrived completely
    const level = a.l | 0, mbps = (ladder[level] || 0) / 1000;
    if (prevLevel >= 0) sumSwitch += Math.abs(mbps - (ladder[prevLevel] || 0) / 1000);
    sumMbps += mbps; sumKbps += ladder[level] || 0; prevLevel = level; segCount++;
    events.push({ t: tNow(), type: 'seg', seg: (fragNo++) % 100000, level, kbps: sampleKbps, dl_ms: dlMs, bytes: a.n, buffer_s: lagNow(), cache: '-' });
  }
  function payload() {
    const played = video.currentTime || 0, rebufS = rebufMs / 1000;
    const body = {
      client_id: me.cid, session_id: sid, video: 'live:' + chan, plan: me.plan, events,
      summary: { qoe: sumMbps - 4.3 * rebufS - 1.0 * sumSwitch, avg_kbps: segCount ? sumKbps / segCount : 0, rebuf_s: rebufS,
                 rebuf_ratio: rebufS / Math.max(1, played + rebufS), startup_ms: startupMs, switches, segments: segCount },
    };
    events = []; return JSON.stringify(body);
  }
  setInterval(() => { if (segCount) fetch('/api/metrics', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: payload(), keepalive: true }).catch(() => {}); }, 5000);
  window.addEventListener('pagehide', () => { if (segCount) navigator.sendBeacon('/api/metrics', new Blob([payload()], { type: 'application/json' })); });

  function fixedOptions() {                       // add fixed-quality entries once the ladder is known
    [...sel.options].filter(o => o.value.startsWith('level:')).forEach(o => o.remove());
    heights.forEach((h, i) => { if (i <= maxLevel) { const o = document.createElement('option'); o.value = 'level:' + i; o.textContent = h + 'p (fixed)'; sel.appendChild(o); } });
    sel.value = mode;
  }
  function request(level) {
    level = Math.max(0, Math.min(maxLevel, level));
    if (level === requested || !ws || ws.readyState !== 1) return;
    requested = level; ws.send(JSON.stringify({ type: 'level', level }));
  }
  sel.onchange = () => {
    mode = sel.value; StreamAbr.reset(); est = new StreamAbr.Ewma(0.4);
    if (mode.startsWith('level:')) request(+mode.split(':')[1]);
  };
  function decide(sample) {
    if (!mode.startsWith('auto:') || !ladder.length) return;
    const b = video.buffered, lag = b.length ? b.end(b.length - 1) - video.currentTime : 0;
    const L = ladder.slice(0, maxLevel + 1);          // never ask for a rung the plan does not allow
    request(StreamAbr.choose(mode.slice(5), { bufferS: lag, tputKbps: est.value, lastLevel: curLevel, sampleKbps: sample, rttS: rttMs / 1000, segDurS: hello.seg_s || 1 }, L, StreamAbr.LIVE));
  }

  function teardown() {
    if (ws) { ws.onclose = ws.onmessage = ws.onerror = null; try { ws.close(); } catch (_) { /* already closed */ } ws = null; }
    if (url) { URL.revokeObjectURL(url); url = null; }
    ms = sb = null; queue = []; ann = null; clearInterval(pingTimer); clearInterval(watchdog);
  }

  function connect() {
    teardown();
    clearTimeout(retry);
    setBadge('CONNECTING', 'run'); status.textContent = '';
    StreamAbr.reset(); est = new StreamAbr.Ewma(0.4); curLevel = requested = 0;
    const proto = location.protocol === 'https:' ? 'wss://' : 'ws://';
    ws = new WebSocket(proto + location.host + '/ws/live/' + encodeURIComponent(chan));
    ws.binaryType = 'arraybuffer';
    ws.onmessage = ev => {
      if (typeof ev.data === 'string') {
        const m = JSON.parse(ev.data);
        if (m.type === 'hello') begin(m);
        else if (m.t === 'frag') ann = { t0: performance.now(), n: m.n, l: m.l, k: !!m.k };                      // a fragment of m.n bytes follows
        else if (m.type === 'level') { if (m.level !== curLevel) { switches++; events.push({ t: tNow(), type: 'switch', from: curLevel, to: m.level }); } curLevel = m.level; }   // the server changed rung (init segment follows)
        else if (m.type === 'pong') { const r = performance.now() - m.t; rttMs = rttMs > 0 ? 0.6 * rttMs + 0.4 * r : r; }
        return;
      }
      rx += ev.data.byteLength; queue.push(ev.data); pump();
      if (ann && ev.data.byteLength === ann.n) {
        if (ann.k && ann.n >= 8000) {                                                              // video fragments only (they start at a keyframe; audio ones are tiny)
          const dl = Math.max(20, performance.now() - ann.t0);
          lastSample = Math.min(50000, ann.n * 8 / dl);
          est.add(lastSample); recordFragment(ann, dl, lastSample); decide(lastSample);
        }
        ann = null;
      }
    };
    // A fragment that is still arriving after 1.2 s proves the link is slower than size/elapsed. Without this, a sudden drop in
    // bandwidth is only noticed when the (now very slow) fragment finally ends, by which time the tiny live buffer has run dry.
    clearInterval(watchdog);
    watchdog = setInterval(() => {
      if (!ann || !ann.k || ann.n < 8000) return;
      const el = (performance.now() - ann.t0) / 1000;
      if (el < 1.2) return;
      const bound = Math.min(50000, ann.n * 8 / 1000 / el);
      if (bound < est.value) { est.add(bound); decide(bound); }
    }, 400);
    ws.onclose = ev => {
      teardown();
      setBadge('OFFLINE', 'bad');
      status.textContent = ev.code === 1001 ? 'The stream has ended. Waiting for it to come back...' : 'Disconnected. Trying again...';
      retry = setTimeout(waitAndConnect, 3000);
    };
  }
  // Reconnect only while the channel is live again (a plain retry would just hit 404/409 in a loop).
  async function waitAndConnect() {
    try { const d = await fetch('/api/live').then(r => r.json()); if (d.channels.some(c => c.id === chan && c.state === 'live')) { connect(); return; } } catch (_) { /* server restarting */ }
    retry = setTimeout(waitAndConnect, 3000);
  }

  function begin(h) {
    hello = h;
    ladder = h.ladder.map(g => g.kbps); heights = h.ladder.map(g => g.height); maxLevel = h.max_level; curLevel = requested = h.level;
    fixedOptions();
    clearInterval(pingTimer);
    pingTimer = setInterval(() => { if (ws && ws.readyState === 1) ws.send(JSON.stringify({ type: 'ping', t: performance.now() })); }, 4000);
    if (mode.startsWith('level:')) request(+mode.split(':')[1]);
    $('#title').textContent = h.title; document.title = 'StreamX - ' + h.title;
    if (!window.MediaSource || !MediaSource.isTypeSupported(h.mime)) { showError('This browser cannot play the live format (' + h.mime + ').'); setBadge('UNSUPPORTED', 'bad'); return; }
    ms = new MediaSource(); url = URL.createObjectURL(ms); video.src = url;
    ms.addEventListener('sourceopen', () => {
      sb = ms.addSourceBuffer(h.mime);
      sb.mode = 'sequence';                         // we may join in the middle of the stream: play fragments back to back, whatever their timestamps
      sb.addEventListener('updateend', () => { trim(); pump(); if (video.paused && video.readyState >= 2) video.play().catch(() => {}); });
      pump();
    }, { once: true });
  }

  function pump() {
    if (!sb || sb.updating || !queue.length) return;
    try { sb.appendBuffer(queue[0]); queue.shift(); }
    catch (e) {
      if (e.name === 'QuotaExceededError') { trim(true); return; }   // keep the data, free memory, retry on updateend
      queue.shift(); showError('Playback error: ' + e.name);
    }
  }
  function trim(force) {                             // keep about 10 s behind the playhead
    if (!sb || sb.updating || !video.buffered.length) return;
    const s = video.buffered.start(0), t = video.currentTime;
    if (t - s > (force ? 2 : 12)) { try { sb.remove(s, t - (force ? 1 : 8)); } catch (_) { /* ignore */ } }
  }

  // Stay close to live: if we are more than 4 s behind the newest data, jump; a little behind, play slightly faster.
  setInterval(() => {
    const b = video.buffered;
    if (!hello || !b.length) return;
    const end = b.end(b.length - 1), t = video.currentTime, lag = end - t;
    if (t < b.start(0)) video.currentTime = b.start(0);
    else if (lag > 4) video.currentTime = end - 1;
    video.playbackRate = lag > 2.5 ? 1.1 : 1;
    const now = performance.now(), dt = (now - rxMark[0]) / 1000;
    if (dt >= 2) { kbps = Math.round((rx - rxMark[1]) * 8 / 1000 / dt); rxMark = [now, rx]; }
    if (!video.paused && !video.ended) setBadge('LIVE', 'bad');
    status.textContent = `${heights[curLevel] || '?'}p  |  link est. ${(est.value / 1000).toFixed(1)} Mbps  |  behind live ${lag.toFixed(1)} s  |  ${kbps} kbps in  |  switches ${switches}  |  stalls ${stalls}`;
    $('#meta').textContent = `Channel ${chan} - ${me.plan === 'gold' ? 'Premium' : 'Basic'} viewer`;
  }, 500);
  video.addEventListener('waiting', () => { if (hello) { setBadge('BUFFERING', 'run'); if (started && stallStart === null) { stallStart = performance.now(); stalls++; } } });
  video.addEventListener('playing', () => {
    if (!started) { started = true; startupMs = performance.now() - T0; events.push({ t: tNow(), type: 'start' }); }
    if (stallStart !== null) { const dur = performance.now() - stallStart; stallStart = null; rebufMs += dur; events.push({ t: tNow(), type: 'stall', dur_ms: dur }); }
  });
  connect();
})();
