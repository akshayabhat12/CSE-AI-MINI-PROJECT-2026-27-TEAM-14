// Client Dashboard: one viewer's quality, buffer, freezes and score. Data comes from /api/sessions and /api/session.
const LADDER = [380, 790, 1600, 3100], LABEL = ['240p', '360p', '480p', '720p'];
let clientId = 0, sessions = [], selected = null, manual = false, timer = null, firstLoad = true;

const cBitrate = new Chart($('#cBitrate'), { series: [{ name: 'Selected bitrate', color: '#2f6fde', step: true }], xLabel: 'Time since session start (s)', yLabel: 'Bitrate', unit: 'kbps', yMax: 4000, empty: 'No chunks yet' });
const cBuffer = new Chart($('#cBuffer'), { series: [{ name: 'Buffer level', color: '#15803d' }], xLabel: 'Time since session start (s)', yLabel: 'Buffer', unit: 's', minMax: 24,
  hlines: [{ y: 5, label: '5 s' }, { y: 8, label: '8 s' }], empty: 'No chunks yet' });
const cSpeed = new Chart($('#cSpeed'), { series: [{ name: 'Throughput', color: '#c98a0b' }], xLabel: 'Time since session start (s)', yLabel: 'Throughput', unit: 'kbps', empty: 'No chunks yet' });
const level = e => LADDER[Math.min(e.level, LADDER.length - 1)];

let lastSig = '';
function setHTML(el, html) { if (el.innerHTML !== html) el.innerHTML = html; }   // untouched DOM = no reflow, no flicker
function render(r) {
  const sig = JSON.stringify(r);
  if (sig === lastSig) return;   // identical data (typical while auto-refreshing): do nothing
  lastSig = sig;
  const s = r.session, ev = r.events || [];
  const segs = ev.filter(e => e.type === 'seg'), stalls = ev.filter(e => e.type === 'stall');
  if (!s && !ev.length) {
    $('#kpis').innerHTML = '<div class="panel empty" style="grid-column:1/-1">No data for this client yet. Watch a video (data arrives every 5 seconds) or run the load tester.</div>';
    $('#meta').textContent = '';
    cBitrate.setData([[]]); cBuffer.setData([[]]); cSpeed.setData([[]]);
    $('#chunks tbody').innerHTML = '<tr><td colspan="7" class="empty">No chunks recorded.</td></tr>';
    return;
  }
  const bufs = segs.slice(1).map(e => e.buffer_s),   // the first chunk is measured before playback starts (buffer is always 0), so it would pin 'minimum' to 0
         frozen = stalls.reduce((a, e) => a + e.value, 0) / 1000;
  if (s) {
    $('#kpis').innerHTML =
      kpi('QoE score', s.qoe.toFixed(2), '', 'Quality of experience: one score for the session. Higher is better.') +
      kpi('Average bitrate', Math.round(s.avg_kbps), 'kbps', 'Average video quality of the chunks played.') +
      kpi('Rebuffering events', stalls.length, '', 'How many times the video froze because the buffer ran empty.', frozen.toFixed(1) + ' s frozen in total', stalls.length ? 'bad' : '') +
      kpi('Bitrate switches', s.switches, '', 'How many times the player changed the video quality.') +
      kpi('Start-up time', s.startup_ms > 0 ? (s.startup_ms / 1000).toFixed(1) : '-', s.startup_ms > 0 ? 's' : '', 'Time from pressing play until the first picture.') +
      kpi('Chunks played', s.segments, '', 'Number of video chunks downloaded in this session.') +
      kpi('Minimum buffer level', (bufs.length ? Math.min(...bufs) : 0).toFixed(1), 's', 'The lowest amount of buffered video seen. Close to 0 means the viewer almost froze.') +
      kpi('Average buffer level', (bufs.length ? bufs.reduce((a, b) => a + b, 0) / bufs.length : 0).toFixed(1), 's', 'Typical amount of video ready to play.');
    $('#meta').textContent = 'Plan: ' + planLabel(s.tier) + '  |  Video: ' + (s.video || '-') + '  |  Session: ' + s.session_id;
  }
  cBitrate.setData([segs.map(e => [e.t, level(e)])]);
  cBuffer.setData([segs.map(e => [e.t, e.buffer_s])], stalls.map(e => e.t));
  cSpeed.setData([segs.map(e => [e.t, e.kbps])]);
  $('#chunks tbody').innerHTML = segs.slice(-40).map((e, i, a) =>
    `<tr><td>${e.seg >= 0 ? e.seg : segs.length - a.length + i + 1}</td><td>${e.t.toFixed(1)}</td><td>${LABEL[Math.min(e.level, 3)]} (${level(e)} kbps)</td>` +
    `<td>${Math.round(e.kbps)}</td><td>${Math.round(e.value)}</td><td>${e.buffer_s.toFixed(1)}</td><td><span class="tag${e.cache_hit ? ' hit' : ''}">${e.cache_hit ? 'Hit' : 'Miss'}</span></td></tr>`).join('') ||
    '<tr><td colspan="7" class="empty">No chunks recorded.</td></tr>';
}

async function loadSessions() {
  const r = await api('/api/sessions?client_id=' + clientId);
  sessions = r.sessions;
  const sel = $('#sess');
  const opts = sessions.map(s => `<option value="${esc(s.session_id)}">${esc(s.session_id)} - ${esc(s.video || '?')} (${s.segments} chunks)</option>`).join('') || '<option value="">No sessions yet</option>';
  if (sel.dataset.sig !== opts) { sel.innerHTML = opts; sel.dataset.sig = opts; }
  if (!selected || !manual || !sessions.some(s => s.session_id === selected)) selected = sessions.length ? sessions[0].session_id : null;   // follow the newest unless one was picked by hand
  if (selected) sel.value = selected;
}
let busy = false;
async function tick() {
  if (busy) return;
  busy = true;
  try {
    await loadSessions();
    render(selected ? await api('/api/session?id=' + encodeURIComponent(selected)) : { session: null, events: [] });
    if ($('#alerts').innerHTML) $('#alerts').innerHTML = '';
    $('#status').textContent = 'Client ' + clientId + ' - last updated ' + new Date().toLocaleTimeString();
  } catch (e) {
    const denied = /HTTP 403/.test(e.message);   // the server answered: it just refuses other people's sessions
    setAlerts($('#alerts'), [{ level: 'error', text: denied ? 'You can only view your own sessions. Enter your own client ID (an administrator can look up any ID).' : 'The server is not reachable. Showing the last data received.' }]);
    if (denied) { cBitrate.setData([[]]); cBuffer.setData([[]]); cSpeed.setData([[]]); setHTML($('#kpis'), ''); lastSig = ''; }
    $('#status').textContent = (denied ? 'Not allowed at ' : 'Update failed at ') + new Date().toLocaleTimeString();
  } finally { busy = false; }
}
function schedule() { clearInterval(timer); if ($('#auto').checked) timer = setInterval(tick, 3000); }

(async () => {
  const p = new URLSearchParams(location.search);
  try { const me = await api('/api/me'); clientId = parseInt(p.get('client_id')) || me.cid || 1000; } catch (e) { clientId = parseInt(p.get('client_id')) || 1000; }
  $('#cid').value = clientId;
  $('#show').onclick = () => { clientId = parseInt($('#cid').value) || 0; selected = null; manual = false; lastSig = ''; $('#status').innerHTML = '<span class="spinner"></span>Loading...'; tick(); };
  $('#sess').onchange = () => { selected = $('#sess').value; manual = true; tick(); };
  $('#auto').onchange = schedule;
  await tick(); schedule();
})();
