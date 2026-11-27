// Broadcaster page (admin). Camera: getUserMedia -> MediaRecorder (250 ms chunks) -> WebSocket /ws/ingest/<channel>.
// The server re-encodes to H.264/AAC fragmented MP4 and fans it out to the viewers. Test pattern: the server makes the video itself.
(async function () {
  let me;
  try { me = await api('/api/me'); } catch (e) { return; }
  if (!me.logged_in) { location.href = '/?next=/golive.html'; return; }
  if (me.auth && me.role !== 'admin') { location.href = '/live.html'; return; }
  const $src = $('#source'), $start = $('#start'), $stop = $('#stop'), $status = $('#status'), $watch = $('#watch'), preview = $('#preview');
  const showError = m => { const e = $('#err'); e.textContent = m; e.classList.toggle('hidden', !m); };
  if (!window.isSecureContext || !navigator.mediaDevices) { $('#secure').classList.remove('hidden'); }
  $src.onchange = () => { const link = $src.value === 'link'; $('#urlRow').classList.toggle('hidden', !link); $('#rights').classList.toggle('hidden', !link); };

  let stream = null, rec = null, ws = null, chain = Promise.resolve(), sentBytes = 0, running = false, channel = '';

  function setRunning(on) {
    running = on;
    $start.classList.toggle('hidden', on); $stop.classList.toggle('hidden', !on); $watch.classList.toggle('hidden', !on);
    for (const el of [$src, $('#chan'), $('#title'), $('#url')]) el.disabled = on;
  }

  async function start() {
    showError('');
    channel = $('#chan').value.trim().toLowerCase();
    if (!/^[a-z0-9_-]{1,32}$/.test(channel)) { showError('Channel id: 1-32 characters, a-z 0-9 - _'); return; }
    const camera = $src.value === 'camera', link = $src.value === 'link';
    const url = $('#url').value.trim();
    if (link && !/^https?:\/\//i.test(url)) { showError('Paste an http(s) link to a live stream.'); return; }
    try {
      if (camera) {
        if (!navigator.mediaDevices) throw new Error('camera not available on an insecure page');
        stream = await navigator.mediaDevices.getUserMedia({ video: { width: { ideal: 1280 }, height: { ideal: 720 }, frameRate: { ideal: 30 } }, audio: true });
        preview.srcObject = stream;
      }
      const r = await fetch('/api/live/start', { method: 'POST', body: JSON.stringify({ id: channel, title: $('#title').value.trim() || channel, source: camera ? 'browser' : link ? 'url' : 'test', url }) });
      if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error || 'HTTP ' + r.status);
    } catch (e) { showError('Could not start: ' + e.message); release(); return; }
    $watch.href = '/live.html?c=' + encodeURIComponent(channel);
    setRunning(true);
    if (!camera) { $status.textContent = link ? 'Bridging the link. It appears on the Live page once the server has opened it (YouTube links can take 10-20 s).' : 'Test stream started on the server. It appears on the Live page in a few seconds.'; refresh(); return; }

    const mime = ['video/webm;codecs=vp8,opus', 'video/webm;codecs=h264,opus', 'video/webm', 'video/mp4'].find(t => window.MediaRecorder && MediaRecorder.isTypeSupported(t));
    if (!mime) { showError('This browser cannot record video (no MediaRecorder).'); await stop(); return; }
    ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws/ingest/' + encodeURIComponent(channel));
    ws.binaryType = 'arraybuffer';
    ws.onopen = () => {
      rec = new MediaRecorder(stream, { mimeType: mime, videoBitsPerSecond: 2500000, audioBitsPerSecond: 96000 });
      rec.ondataavailable = ev => {
        if (!ev.data.size) return;
        chain = chain.then(() => ev.data.arrayBuffer()).then(buf => { if (ws && ws.readyState === 1) { ws.send(buf); sentBytes += buf.byteLength; } });   // chained: chunks must go out in order
      };
      rec.start(250);
      $status.textContent = 'Broadcasting (' + mime + '). The server needs a few seconds before viewers can join.';
    };
    ws.onclose = ev => { if (running) { showError('The broadcast connection closed' + (ev.reason ? ': ' + ev.reason : '') + '.'); stop(true); } };
  }

  function release() {
    if (rec && rec.state !== 'inactive') { try { rec.stop(); } catch (_) { /* already stopped */ } }
    rec = null;
    if (stream) { stream.getTracks().forEach(t => t.stop()); stream = null; }
    preview.srcObject = null;
    if (ws) { ws.onclose = null; try { ws.close(1000); } catch (_) { /* ignore */ } ws = null; }
  }
  async function stop(fromClose) {
    release(); setRunning(false); sentBytes = 0;
    try { await fetch('/api/live/stop', { method: 'POST', body: JSON.stringify({ id: channel }) }); } catch (_) { /* server gone */ }
    if (!fromClose) $status.textContent = 'Broadcast stopped.';
    refresh();
  }
  $start.onclick = start; $stop.onclick = () => stop(false);
  window.addEventListener('beforeunload', () => { if (ws) { ws.onclose = null; ws.close(1000); } });

  async function refresh() {
    let d; try { d = await api('/api/live'); } catch (e) { return; }
    $('#rows').innerHTML = d.channels.map(c => `<tr><td>${esc(c.id)} <span class="muted">${esc(c.title)}</span></td><td>${esc(c.source)}</td>
      <td><span class="tag ${c.state === 'live' ? 'ok' : c.state === 'starting' ? 'run' : 'bad'}">${esc(c.state)}</span>${c.error ? ' <span class="muted" title="' + esc(c.error) + '">' + esc(c.error.slice(0, 40)) + '</span>' : ''}</td>
      <td>${c.viewers}</td><td>${(c.bytes / 1e6).toFixed(1)} MB</td>
      <td>${c.state !== 'ended' ? `<button class="btn small danger" data-stop="${esc(c.id)}">Stop</button>` : ''}</td></tr>`).join('') || '<tr><td colspan="6" class="muted" style="text-align:left">No channels yet.</td></tr>';
    document.querySelectorAll('[data-stop]').forEach(b => b.onclick = async () => { await fetch('/api/live/stop', { method: 'POST', body: JSON.stringify({ id: b.dataset.stop }) }); setTimeout(refresh, 500); });
    const mine = d.channels.find(c => c.id === channel && c.state === 'live');
    if (running && mine && ws) $status.textContent = `LIVE: ${mine.viewers} watching - ${(sentBytes / 1e6).toFixed(1)} MB uploaded`;
  }
  refresh(); setInterval(refresh, 2000);
})();
