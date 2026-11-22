// Shared helpers for all pages: DOM/API helpers, the navigation bar, and one reusable line chart.
const $ = (sel, root = document) => root.querySelector(sel);
function getCookie(name) {
  const m = document.cookie.match(new RegExp('(?:^|; )' + name + '=([^;]*)'));
  return m ? decodeURIComponent(m[1]) : '';
}
function setCookie(name, value) { document.cookie = name + '=' + encodeURIComponent(value) + '; Path=/; SameSite=Lax'; }
function clearCookie(name) { document.cookie = name + '=; Path=/; Max-Age=0'; }
async function api(path, opts) {
  const r = await fetch(path, opts);
  if (r.status === 401 && location.pathname !== '/') { location.href = '/?next=' + encodeURIComponent(location.pathname + location.search); throw new Error('signed out'); }
  if (!r.ok) throw new Error(path + ' -> HTTP ' + r.status);
  return r.json();
}
function planLabel(p) { return p === 'gold' ? 'Premium' : 'Basic'; }
function esc(s) { return String(s).replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c])); }

// One navigation bar for every page. Put <nav id="nav" data-page="overview|client|server|watch"></nav> in the page.
(function buildNav() {
  const nav = document.getElementById('nav');
  if (!nav) return;
  const cur = nav.dataset.page, item = (id, href, text) => `<a class="link${cur === id ? ' active' : ''}" id="nav-${id}" href="${href}">${text}</a>`;
  nav.classList.add('nav');
  const existingExtra = nav.innerHTML || '';
  nav.innerHTML = '<a class="logo" href="/">Stream<span>X</span></a>' + item('overview', '/', 'Overview') +
    item('client', '/client.html', 'Client Dashboard') + '<div class="spacer"></div>' + existingExtra;

  fetch('/api/me').then(r => r.json()).then(me => {
    if (me.role === 'admin' || (!me.auth && me.logged_in)) {
      const clientLink = document.getElementById('nav-client');
      if (clientLink && !document.getElementById('nav-server')) {
        const adminLink = document.createElement('a');
        adminLink.id = 'nav-server';
        adminLink.className = 'link' + (cur === 'server' ? ' active' : '');
        adminLink.href = '/admin.html';
        adminLink.textContent = 'Server Dashboard';
        clientLink.after(adminLink);
      }
    } else if (cur === 'server') {
      location.href = '/client.html';
      return;
    }

    if (!document.getElementById('signout') && me.auth && me.logged_in) {
      const a = document.createElement('a'); a.className = 'link'; a.href = '#'; a.id = 'signout'; a.textContent = 'Sign out';
      a.onclick = async e => { e.preventDefault(); try { await fetch('/api/logout', { method: 'POST', body: '{}' }); } catch (_) { /* leave anyway */ } location.href = '/'; };
      nav.appendChild(a);
    }
  }).catch(() => { /* the page itself reports an unreachable server */ });

  requestAnimationFrame(() => { const a = nav.querySelector('a.link.active'); if (!a) return; const need = a.offsetLeft + a.offsetWidth - nav.clientWidth + 12; if (need > 0) nav.scrollLeft = need; });
})();

// Metric card. `tip` explains the metric (shown on hover), `sub` is a small line under the value.
function kpi(label, value, unit = '', tip = '', sub = '', cls = '') {
  return `<div class="kpi"><div class="l"${tip ? ` title="${esc(tip)}"` : ''}>${esc(label)}</div>` +
    `<div class="v ${cls}">${value}${unit ? `<small>${esc(unit)}</small>` : ''}</div>${sub ? `<div class="sub">${sub}</div>` : ''}</div>`;
}
function setAlerts(el, items) {   // items: [{level:'warn'|'error'|'ok', text}]
  el.innerHTML = items.map(a => `<div class="alert ${a.level}">${esc(a.text)}</div>`).join('');
}

// Line chart with axes, axis titles, dashed reference lines, event marks and a hover tooltip.
//   new Chart(canvas, { series:[{name,color,step}], xLabel, yLabel, unit, yMax, xFmt, yFmt, hlines:[{y,label}], marksLabel, empty })
//   chart.setData([[ [x,y], ... ], ...], marks /* x positions of vertical lines */)
class Chart {
  constructor(canvas, o) {
    this.c = canvas;
    this.o = Object.assign({ series: [], xLabel: '', yLabel: '', unit: '', yMax: null, xFmt: null, yFmt: Chart.num, hlines: [], empty: 'No data yet' }, o);
    this.data = this.o.series.map(() => []); this.marks = [];
    this.tip = document.createElement('div'); this.tip.className = 'chart-tip hidden'; canvas.parentNode.appendChild(this.tip);
    canvas.addEventListener('mousemove', e => this.hover(e));
    canvas.addEventListener('mouseleave', () => this.tip.classList.add('hidden'));
    let rt; window.addEventListener('resize', () => { clearTimeout(rt); rt = setTimeout(() => this.draw(), 100); });
  }
  setData(data, marks = []) { this.data = data; this.marks = marks; this.draw(); }
  // Largest axis value such that the 4 tick steps are round numbers (1, 2, 2.5, 5, 10 x 10^n); `integer` keeps steps whole.
  static niceMax(v, integer) {
    let raw = (v > 0 ? v : 1) / 4; if (integer) raw = Math.max(raw, 1);
    const p = Math.pow(10, Math.floor(Math.log10(raw))), n = raw / p;
    let step = (n <= 1 ? 1 : n <= 2 ? 2 : n <= 2.5 ? 2.5 : n <= 5 ? 5 : 10) * p;
    if (integer) step = Math.ceil(step);
    return step * 4;
  }
  static num(v) { return String(Math.abs(v) >= 100 ? Math.round(v) : Math.round(v * 100) / 100); }
  draw() {
    const c = this.c, dpr = window.devicePixelRatio || 1, w = c.clientWidth, h = c.clientHeight;
    if (!w || !h) return;
    if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) { c.width = Math.round(w * dpr); c.height = Math.round(h * dpr); }
    const g = c.getContext('2d'); g.setTransform(dpr, 0, 0, dpr, 0, 0); g.clearRect(0, 0, w, h);
    const o = this.o, all = this.data.map(d => d.filter(p => p[1] != null)).flat();
    g.font = '11px ' + getComputedStyle(document.body).fontFamily; g.textBaseline = 'middle';
    if (!all.length) { g.fillStyle = '#64748b'; g.textAlign = 'center'; g.font = '13px ' + getComputedStyle(document.body).fontFamily; g.fillText(o.empty, w / 2, h / 2); this.geom = null; return; }
    let xmin = Math.min(...all.map(p => p[0])), xmax = Math.max(...all.map(p => p[0]), ...this.marks);
    if (o.xMin != null) xmin = o.xMin;
    if (o.xMax != null) xmax = o.xMax;
    if (xmax <= xmin) xmax = xmin + 1;
    const xf = o.xFmt || (v => v.toFixed((xmax - xmin) >= 10 ? 0 : (xmax - xmin) >= 1 ? 1 : 2));   // short sessions need decimals, else every tick reads 0
    const ymax = o.yMax || Chart.niceMax(Math.max(o.minMax || 0, ...all.map(p => p[1]), ...o.hlines.map(l => l.y)) * 1.05, o.integer);
    const tickW = Math.max(...[0, 1, 2, 3, 4].map(i => g.measureText(o.yFmt(ymax * i / 4)).width)), L = Math.max(62, Math.ceil(tickW) + 36), R = 14, T = 10, B = 42, X = x => L + (w - L - R) * (x - xmin) / (xmax - xmin), Y = y => T + (h - T - B) * (1 - y / ymax);
    this.geom = { L, R, T, B, xmin, xmax, ymax, X, Y, w, h, xf };
    g.lineWidth = 1; g.strokeStyle = '#e2e8f0'; g.fillStyle = '#64748b'; g.textAlign = 'right';
    for (let i = 0; i <= 4; i++) { const v = ymax * i / 4, y = Y(v); g.beginPath(); g.moveTo(L, y); g.lineTo(w - R, y); g.stroke(); g.fillText(o.yFmt(v), L - 8, y); }
    g.textAlign = 'center';
    for (let i = 0; i <= 5; i++) { const v = xmin + (xmax - xmin) * i / 5; g.fillText(xf(v), X(v), h - B + 14); }
    g.fillStyle = '#334155'; g.fillText(o.xLabel, L + (w - L - R) / 2, h - 8);
    g.save(); g.translate(13, T + (h - T - B) / 2); g.rotate(-Math.PI / 2); g.fillText(o.yLabel + (o.unit ? ' (' + o.unit + ')' : ''), 0, 0); g.restore();
    o.hlines.forEach(l => {
      g.strokeStyle = '#94a3b8'; g.setLineDash([5, 4]); g.beginPath(); g.moveTo(L, Y(l.y)); g.lineTo(w - R, Y(l.y)); g.stroke(); g.setLineDash([]);
      g.fillStyle = '#64748b'; g.textAlign = 'right'; g.fillText(l.label, w - R - 4, Y(l.y) - 7);
    });
    this.marks.forEach(x => { g.strokeStyle = '#b91c1c'; g.lineWidth = 2; g.beginPath(); g.moveTo(X(x), T); g.lineTo(X(x), h - B); g.stroke(); g.lineWidth = 1; });
    this.data.forEach((pts, k) => {
      const s = o.series[k]; if (!pts.length) return;
      g.strokeStyle = s.color; g.fillStyle = s.color; g.lineWidth = 2; g.beginPath();
      let pen = false;   // a null value breaks the line (no data is not the same as zero)
      pts.forEach((p, i) => {
        if (p[1] == null) { pen = false; return; }
        if (!pen) g.moveTo(X(p[0]), Y(p[1]));
        else { if (s.step) g.lineTo(X(p[0]), Y(pts[i - 1][1])); g.lineTo(X(p[0]), Y(p[1])); }
        pen = true;
      });
      g.stroke();
      const real = pts.filter(p => p[1] != null);
      if (real.length <= 60) real.forEach(p => { g.beginPath(); g.arc(X(p[0]), Y(p[1]), 2.5, 0, 7); g.fill(); });
    });
  }
  hover(e) {
    const G = this.geom; if (!G) return;
    const r = this.c.getBoundingClientRect(), mx = e.clientX - r.left;
    const xv = G.xmin + (mx - G.L) / (G.w - G.L - G.R) * (G.xmax - G.xmin);
    let best = null;
    this.data.forEach((pts, k) => pts.forEach(p => { const d = Math.abs(p[0] - xv); if (!best || d < best.d) best = { d, x: p[0], k }; }));
    if (!best || mx < G.L || mx > G.w - G.R) { this.tip.classList.add('hidden'); return; }
    const rows = this.data.map((pts, k) => { const p = pts.find(q => q[0] === best.x); return p ? `<div><span style="color:${this.o.series[k].color}">&#9632;</span> ${esc(this.o.series[k].name)}: <b>${p[1] == null ? 'no requests' : Chart.num(p[1]) + (this.o.unit ? ' ' + esc(this.o.unit) : '')}</b></div>` : ''; }).join('');
    this.tip.innerHTML = `<div>${esc(this.o.xLabel.split(' (')[0])}: ${G.xf(best.x)}</div>${rows}`;
    this.tip.classList.remove('hidden');
    const tw = this.tip.offsetWidth; let left = G.X(best.x) + 12; if (left + tw > G.w) left = G.X(best.x) - tw - 12;
    this.tip.style.left = Math.max(0, left) + 'px'; this.tip.style.top = (G.T + 6) + 'px';
  }
}
