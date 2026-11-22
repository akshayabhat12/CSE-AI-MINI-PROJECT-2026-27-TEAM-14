// Server Dashboard: polls /api/stats every second, keeps 3 minutes of history for the charts,
// lets the user pick a network profile (POST /api/network) and lists stored experiments.
(async function checkAdminAuth() {
  try {
    const me = await api('/api/me');
    if (me.auth && (!me.logged_in || me.role !== 'admin')) {
      location.href = me.logged_in ? '/client.html' : '/';
    }
  } catch (e) {
    location.href = '/';
  }
})();

const HISTORY = 180, GOLD = '#c98a0b', SILVER = '#64748b';
const two = (a, b) => [{ name: 'Gold', color: GOLD }, { name: 'Silver', color: SILVER }];
const xFmt = v => v >= -0.5 ? 'now' : Math.round(v) + ' s';
const base = { xLabel: 'Time (s ago)', xFmt, xMin: -HISTORY + 1, xMax: 0 };
const charts = {
  queue: new Chart($('#cQueue'), { ...base, series: two(), yLabel: 'Requests', unit: 'requests', integer: true, minMax: 4 }),
  wait: new Chart($('#cWait'), { ...base, series: two(), yLabel: 'Waiting time', unit: 'ms', minMax: 10 }),
  bw: new Chart($('#cBw'), { ...base, series: [{ name: 'Bandwidth limit', color: '#2f6fde', step: true }], yLabel: 'Bandwidth', unit: 'kbps' }),
  cache: new Chart($('#cCache'), { ...base, series: [{ name: 'Hit rate', color: '#15803d' }], yLabel: 'Hit rate (last 10 s)', unit: '%', yMax: 100, empty: 'No chunk requests in this window' }),
  req: new Chart($('#cReq'), { ...base, series: two(), yLabel: 'Chunks per second', unit: 'chunks/s', minMax: 2 }),
};
const hist = { t: [], queue: [[], []], wait: [[], []], bw: [[]], cache: [[]], req: [[], []] };
const waitLog = [], cacheLog = [], servedLog = [];   // [time, goldSum, goldN, silverSum, silverN] per poll: lets us average only the RECENT waits
const RECENT = 10;     // seconds
let failures = 0, lastT = -1, idle = true;
const PROFILES = [['unlimited', 0, 'Unlimited'], ['4g', 8000, '4G LTE - 8 Mbps'], ['3g', 2000, 'Fast 3G - 2 Mbps'], ['poor3g', 700, 'Poor 3G - 700 kbps'], ['edge', 250, 'Edge / Congestion - 250 kbps']];

function push(arr, v) { arr.push(v); if (arr.length > HISTORY) arr.shift(); }
function redraw() {
  const now = hist.t[hist.t.length - 1], pts = a => a.map((v, i) => [hist.t[i] - now, v]);
  charts.queue.setData(hist.queue.map(pts)); charts.wait.setData(hist.wait.map(pts)); charts.bw.setData(hist.bw.map(pts));
  charts.cache.setData(hist.cache.map(pts)); charts.req.setData(hist.req.map(pts));
}
function showProfile(kbps) {
  const cur = PROFILES.find(p => p[1] === kbps);
  document.querySelectorAll('#profiles button').forEach(b => b.classList.toggle('sel', !!cur && +b.dataset.kbps === kbps));
  $('#netStatus').textContent = cur ? 'Current profile: ' + cur[2] : 'Current speed: ' + Math.round(kbps) + ' kbps (set by a bandwidth trace file)';
}
document.querySelectorAll('#profiles button').forEach(b => b.onclick = async () => {
  $('#netStatus').innerHTML = '<span class="spinner"></span>Applying...';
  try {
    await api('/api/network', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ profile: b.dataset.p }) });
    showProfile(+b.dataset.kbps); tick();
  } catch (e) { setAlerts($('#alerts'), [{ level: 'error', text: 'Could not change the network profile: ' + e.message }]); }
});

// Turns one /api/stats snapshot (live or from /api/history) into chart points. Everything is computed over a recent window,
// not since server start, so the charts show what is happening NOW.
function resetHistory() {   // the server restarted (its uptime counter started again from 0): forget the old run
  hist.t.length = 0;
  for (const k of ['queue', 'wait', 'bw', 'cache', 'req']) hist[k].forEach(a => { a.length = 0; });
  waitLog.length = 0; cacheLog.length = 0; servedLog.length = 0; lastT = -1;
}
function ingest(s) {
  const t = s.uptime_s;
  if (t < lastT) resetHistory();                   // without this the charts froze until the new uptime passed the old one
  if (t <= lastT) return null;                     // already have this second
  lastT = t;
  waitLog.push([t, s.wait_sum_ms.gold, s.wait_n.gold, s.wait_sum_ms.silver, s.wait_n.silver]);
  while (waitLog.length > 2 && t - waitLog[1][0] > RECENT) waitLog.shift();
  const w0 = waitLog[0], w1 = waitLog[waitLog.length - 1];
  const recent = (iSum, iN, age, queued) => { const n = w1[iN] - w0[iN]; const avg = n > 0 ? (w1[iSum] - w0[iSum]) / n : 0; return queued ? Math.max(avg, age) : avg; };
  const wg = recent(1, 2, s.queue_age_ms.gold, s.queue.gold > 0), ws = recent(3, 4, s.queue_age_ms.silver, s.queue.silver > 0);
  // cache hit rate over the last RECENT seconds (a gap, not a fake 0, when nothing was requested)
  cacheLog.push([t, s.cache.hits, s.cache.misses]);
  while (cacheLog.length > 2 && t - cacheLog[1][0] > RECENT) cacheLog.shift();
  const c0 = cacheLog[0], c1 = cacheLog[cacheLog.length - 1], dh = c1[1] - c0[1], dm = c1[2] - c0[2];
  const hit = dh + dm > 0 ? 100 * dh / (dh + dm) : null;
  // chunks per second averaged over the last 5 s (a 1 s bar is too spiky to read)
  servedLog.push([t, s.served.gold, s.served.silver]);
  while (servedLog.length > 2 && t - servedLog[1][0] > 5) servedLog.shift();
  const r0 = servedLog[0], r1 = servedLog[servedLog.length - 1], rdt = Math.max(1, r1[0] - r0[0]);
  push(hist.t, t);
  push(hist.queue[0], s.queue.gold); push(hist.queue[1], s.queue.silver);
  push(hist.wait[0], wg); push(hist.wait[1], ws);
  push(hist.bw[0], s.trace_kbps); push(hist.cache[0], hit);
  push(hist.req[0], (r1[1] - r0[1]) / rdt); push(hist.req[1], (r1[2] - r0[2]) / rdt);
  idle = (r1[1] + r1[2]) - (r0[1] + r0[2]) === 0 && s.queue.gold + s.queue.silver === 0 && s.active_conns === 0;
  return { wg, ws };
}
async function loadHistory() {   // the server keeps the last 5 minutes, so the charts are full the moment the page opens
  try { const h = await api('/api/history'); h.forEach(ingest); redraw(); } catch (e) { /* the live polling still works */ }
}
async function tick() {
  try {
    const s = await api('/api/stats');
    failures = 0;
    $('#policy').textContent = 'Queue policy: ' + (s.policy === 'goldsilver' ? 'Gold first' : 'First come, first served') + (s.experiment ? '  |  Experiment #' + s.experiment : '') + (idle ? '  |  idle: no video traffic right now' : '');
    const served = s.served.gold + s.served.silver, bw = s.trace_kbps;
    const got = ingest(s) || { wg: hist.wait[0][hist.wait[0].length - 1] || 0, ws: hist.wait[1][hist.wait[1].length - 1] || 0 };
    const wg = got.wg, ws = got.ws;
    $('#kpis').innerHTML =
      kpi('Queue length (Gold / Silver)', s.queue.gold + ' / ' + s.queue.silver, '', 'Requests waiting for a worker, per priority class.', 'Maximum ' + s.queue.max + ' waiting') +
      kpi('Active workers', s.busy_workers + ' / ' + s.workers, '', 'Worker threads currently sending a chunk, out of all workers.') +
      kpi('Active connections', s.active_conns, '', 'Open client connections.') +
      kpi('Chunks served', served, '', 'Video chunks sent since the server started.', 'Gold ' + s.served.gold + ' | Silver ' + s.served.silver) +
      kpi('Rejected requests', s.rejected, '', 'Requests answered with 503 "server busy" because the queue was full.', '', s.rejected ? 'bad' : '') +
      kpi('Cache hit rate', (s.cache.hit_ratio * 100).toFixed(0), '%', 'Share of chunk requests answered from memory.', s.cache.hits + ' hits | ' + s.cache.misses + ' misses') +
      kpi('Cache memory usage', (s.cache.bytes / 1048576).toFixed(1), 'MB', 'Memory used by cached chunks.', 'of ' + (s.cache.capacity / 1048576).toFixed(0) + ' MB | ' + String(s.cache.policy).toUpperCase() + ' | ' + s.cache.items + ' chunks') +
      (s.peer && s.peer.enabled ? kpi('Peer cache', s.peer.hits + s.peer.disk, '', 'Chunks this pod got from the pod that owns them instead of reading its own disk. The first number is how many the owner already had in memory.', s.peer.hits + ' from owner RAM | ' + s.peer.disk + ' owner read disk | ' + s.peer.served + ' given to others | ' + s.peer.errors + ' errors', s.peer.errors ? 'bad' : '') : '') +
      kpi('Current network bandwidth', bw ? Math.round(bw) : 'Unlimited', bw ? 'kbps' : '', 'The shared link speed. Unlimited means no limit.') +
      kpi('Gold queue waiting time', wg.toFixed(0), 'ms', 'Average wait of Gold requests over the last ' + RECENT + ' s (or the wait of the oldest queued one if that is longer).', 'since start: ' + s.wait_ms.gold.toFixed(0) + ' ms | oldest now: ' + s.queue_age_ms.gold.toFixed(0) + ' ms', 'gold') +
      kpi('Silver queue waiting time', ws.toFixed(0), 'ms', 'Average wait of Silver requests over the last ' + RECENT + ' s (or the wait of the oldest queued one if that is longer).', 'since start: ' + s.wait_ms.silver.toFixed(0) + ' ms | oldest now: ' + s.queue_age_ms.silver.toFixed(0) + ' ms') +
      kpi('Database records written', s.db.written, '', 'Rows saved in the metrics database.') +
      kpi('Database records dropped', s.db.dropped, '', 'Rows thrown away because the database queue was full.', 'Refused by database: ' + (s.db.failed || 0), s.db.dropped ? 'bad' : '');
    showProfile(bw);
    const warn = [];
    if (s.rejected) warn.push({ level: 'warn', text: s.rejected + ' request(s) were rejected because the server queue was full.' });
    if (s.db.dropped) warn.push({ level: 'warn', text: s.db.dropped + ' database record(s) were dropped because the writer could not keep up.' });
    if (s.db.failed) warn.push({ level: 'warn', text: s.db.failed + ' database record(s) were refused (for example an unknown experiment number).' });
    if (s.policy === 'goldsilver' && s.queue.gold > 0 && s.queue_age_ms.gold > 2000 && s.queue_age_ms.gold > s.queue_age_ms.silver)
      warn.push({ level: 'warn', text: 'Gold requests are waiting longer than Silver (' + (s.queue_age_ms.gold / 1000).toFixed(1) + ' s). The server is overloaded: add workers (--workers) or reduce clients.' });
    setAlerts($('#alerts'), warn);
    redraw();
  } catch (e) {
    if (++failures >= 2) setAlerts($('#alerts'), [{ level: 'error', text: 'The server is not reachable. Charts will resume when it is back.' }]);
  }
}
const f = (v, d = 2) => v == null ? '-' : Number(v).toFixed(d);
async function loadExps() {
  try {
    const rows = await api('/api/experiments');
    $('#exps tbody').innerHTML = rows.map(r => {
      // goldsilver runs: mark the pair red when Gold waited clearly longer than Silver (more than 10 %), so a scheduler problem is visible at a glance
      const bad = r.policy === 'goldsilver' && r.gold_wait_ms != null && r.silver_wait_ms != null && r.gold_wait_ms > r.silver_wait_ms * 1.1 + 50;
      const wc = bad ? ' style="color:var(--bad,#b91c1c);font-weight:600" title="Gold waited longer than Silver in this run"' : '';
      return `<tr><td>${r.id}</td><td>${esc(r.policy)}</td><td${wc}>${f(r.gold_wait_ms, 0)}</td><td${wc}>${f(r.silver_wait_ms, 0)}</td>` +
        `<td>${f(r.avg_qoe)}</td><td>${r.rebuf_ratio == null ? '-' : f(r.rebuf_ratio * 100)}</td><td>${f(r.avg_kbps, 0)}</td><td>${esc(r.abr)}</td><td>${esc(r.trace)}</td><td>${r.n_clients}</td>` +
        `<td>${r.sessions}</td><td>${f(r.switches, 1)}</td><td>${r.cache_hit_ratio == null ? '-' : f(r.cache_hit_ratio * 100, 0)}</td><td>${f(r.jain_fairness, 3)}</td><td>${r.seed}</td></tr>`;
    }).join('') ||
      '<tr><td colspan="15" class="empty">No experiments yet. Run tools/run_experiment.sh to create one.</td></tr>';
  } catch (e) { /* keep the previous table */ }
}
loadHistory().then(tick); loadExps(); setInterval(tick, 1000); setInterval(loadExps, 5000);


// ---------------- Video library: upload, conversion progress, delete ----------------
const VIDEO_TYPES = ['mp4', 'mkv', 'mov', 'avi', 'webm', 'm4v', 'mpg', 'mpeg', 'flv', 'wmv', 'ts'];
let lib = { ffmpeg: true, needs_token: false, can_manage: true, max_upload_mb: 4096 }, uploading = false;
const tokenHeader = () => ($('#vtoken').value ? { 'X-Admin-Token': $('#vtoken').value } : {});
function libAlert(level, text) { setAlerts($('#libAlerts'), text ? [{ level, text }] : []); }
function fmtMB(b) { return (b / 1048576).toFixed(b > 104857600 ? 0 : 1) + ' MB'; }

async function loadLibrary() {
  let d;
  try { d = await api('/api/videos', { headers: tokenHeader() }); } catch (e) { return 3000; }
  lib = d;
  $('#tokenBox').classList.toggle('hidden', !d.needs_token);
  $('#vgo').disabled = uploading || !d.ffmpeg;
  if (!d.ffmpeg) libAlert('error', 'ffmpeg is not installed on the server, so videos cannot be added. Install ffmpeg and restart the server.');
  else if (!uploading && !$('#libAlerts').textContent.includes('Upload')) libAlert('', '');
  const active = d.jobs.some(j => j.state === 'uploading' || j.state === 'queued' || j.state === 'encoding');
  $('#jobs').innerHTML = d.jobs.length ? d.jobs.map(j => {
    const cls = j.state === 'done' ? 'ok' : j.state === 'failed' ? 'bad' : 'run', label = { uploading: 'Uploading', queued: 'Queued', encoding: 'Converting', done: 'Ready', failed: 'Failed' }[j.state] || j.state;
    return `<div class="job"><div><div class="name">${esc(j.title)}</div><div class="st">ID: ${esc(j.id)} &middot; ${esc(j.state === 'failed' ? j.message : j.stage)}</div></div>` +
      `<div><div class="progress ${j.state === 'done' ? 'done' : j.state === 'failed' ? 'failed' : ''}"><i style="width:${j.state === 'failed' ? 100 : Math.round(j.percent)}%"></i></div></div>` +
      `<div><span class="tag ${cls}">${label}${j.state === 'encoding' ? ' ' + Math.round(j.percent) + '%' : ''}</span>${j.state === 'done' ? ` <a class="btn small secondary" href="/watch.html?v=${encodeURIComponent(j.id)}">Watch</a>` : ''}</div></div>`;
  }).join('') : '<div class="empty" style="padding:14px">No uploads yet.</div>';
  $('#vids tbody').innerHTML = d.videos.map(v => `<tr><td>${v.poster ? `<img class="thumb" loading="lazy" src="${esc(v.poster)}" alt="">` : ''}</td>` +
    `<td style="text-align:left">${esc(v.name)}</td><td style="text-align:left">${esc(v.id)}</td><td style="text-align:left">${esc(v.genre || '')}</td><td>${esc(v.duration || '')}</td>` +
    `<td><a class="btn small secondary" href="/watch.html?v=${encodeURIComponent(v.id)}">Watch</a> <button class="btn small secondary danger" data-del="${esc(v.id)}" data-name="${esc(v.name)}">Delete</button></td></tr>`).join('') ||
    '<tr><td colspan="6" class="empty">No videos yet. Upload one above.</td></tr>';
  return active ? 1000 : 4000;
}
(async function libLoop() { const next = await loadLibrary(); setTimeout(libLoop, next); })();

$('#vids').addEventListener('click', async e => {
  const b = e.target.closest('button[data-del]'); if (!b) return;
  if (!confirm('Delete "' + b.dataset.name + '" and all its converted files? This cannot be undone.')) return;
  try {
    await api('/api/videos/delete', { method: 'POST', headers: { 'Content-Type': 'application/json', ...tokenHeader() }, body: JSON.stringify({ id: b.dataset.del }) });
    libAlert('ok', 'Video deleted.'); loadLibrary();
  } catch (err) { libAlert('error', 'Could not delete the video: ' + err.message.replace(/^.*HTTP /, 'HTTP ')); }
});

$('#vgo').onclick = () => {
  const f = $('#vfile').files[0];
  if (!f) { libAlert('warn', 'Choose a video file first.'); return; }
  const ext = f.name.split('.').pop().toLowerCase();
  if (!VIDEO_TYPES.includes(ext)) { libAlert('error', 'Unsupported file type ".' + ext + '". Use: ' + VIDEO_TYPES.join(', ') + '.'); return; }
  if (f.size > lib.max_upload_mb * 1048576) { libAlert('error', 'The file is ' + fmtMB(f.size) + '; the server accepts at most ' + lib.max_upload_mb + ' MB.'); return; }
  const xhr = new XMLHttpRequest();
  xhr.open('POST', '/api/videos/upload');
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.setRequestHeader('X-Filename', encodeURIComponent(f.name));
  xhr.setRequestHeader('X-Title', encodeURIComponent($('#vtitle').value));
  xhr.setRequestHeader('X-Genre', encodeURIComponent($('#vgenre').value));
  xhr.setRequestHeader('X-Description', encodeURIComponent($('#vdesc').value));
  if ($('#vtoken').value) xhr.setRequestHeader('X-Admin-Token', $('#vtoken').value);
  uploading = true; $('#vgo').disabled = true; libAlert('', '');
  const bar = $('#vbar'); bar.style.display = ''; bar.firstElementChild.style.width = '0%';
  const end = () => { uploading = false; $('#vgo').disabled = !lib.ffmpeg; setTimeout(() => { bar.style.display = 'none'; }, 1500); };
  xhr.upload.onprogress = ev => { if (ev.lengthComputable) { bar.firstElementChild.style.width = (ev.loaded / ev.total * 100) + '%'; $('#vstatus').textContent = 'Uploading ' + fmtMB(ev.loaded) + ' of ' + fmtMB(ev.total); } };
  xhr.onload = () => {
    end();
    let j = {}; try { j = JSON.parse(xhr.responseText); } catch (e) { /* not JSON */ }
    if (xhr.status === 202) { $('#vstatus').textContent = 'Upload complete. Conversion started: watch the progress below.'; $('#vfile').value = ''; $('#vtitle').value = ''; $('#vdesc').value = ''; loadLibrary(); }
    else { $('#vstatus').textContent = ''; libAlert('error', 'Upload failed: ' + (j.error || 'HTTP ' + xhr.status)); }
  };
  xhr.onerror = () => { end(); $('#vstatus').textContent = ''; libAlert('error', 'Upload failed: the connection to the server was lost.'); };
  xhr.send(f);
};

// ---- Users: an administrator decides who is Gold (Premium) and who is Silver (Basic) ----
async function loadUsers() {
  try {
    const us = await api('/api/users');
    $('#usersTable').className = '';
    $('#usersTable').innerHTML = '<div class="table-wrap" style="box-shadow:none"><table class="grid"><thead><tr><th>Username</th><th>Role</th><th>Plan</th><th>Created</th></tr></thead><tbody>' +
      us.map(u => `<tr><td>${esc(u.username)}</td><td>${esc(u.role)}</td><td><select data-user="${esc(u.username)}" aria-label="Plan of ${esc(u.username)}">` +
        `<option value="silver"${u.plan === 'silver' ? ' selected' : ''}>Basic (Silver)</option><option value="gold"${u.plan === 'gold' ? ' selected' : ''}>Premium (Gold)</option></select></td><td>${esc(u.created_at || '')}</td></tr>`).join('') +
      '</tbody></table></div>';
    document.querySelectorAll('#usersTable select').forEach(sel => sel.onchange = async () => {
      try {
        await api('/api/users/plan', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ username: sel.dataset.user, plan: sel.value }) });
        setAlerts($('#usersAlerts'), [{ level: 'ok', text: sel.dataset.user + ' is now ' + (sel.value === 'gold' ? 'Premium (Gold)' : 'Basic (Silver)') + '. It applies to their open sessions at once.' }]);
      } catch (e) { setAlerts($('#usersAlerts'), [{ level: 'error', text: 'Could not change the plan: ' + e.message }]); loadUsers(); }
    });
  } catch (e) { $('#usersTable').textContent = 'Could not load users: ' + e.message; }
}
loadUsers();
setInterval(() => { if (!document.activeElement || document.activeElement.tagName !== 'SELECT') loadUsers(); }, 10000);
