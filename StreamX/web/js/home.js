// Home page: sign in, hero banner, rows of titles.
let chosenPlan = 'silver';
let titles = [];
let authOn = false;
function afterLogin(me) {   // go back to the page that sent us here (only same-site paths)
  const next = new URLSearchParams(location.search).get('next');
  if (next && next.startsWith('/') && !next.startsWith('//')) {
    if (next.startsWith('/admin.html') && (!me || me.role !== 'admin')) {
      return showApp();
    }
    location.href = next; return Promise.resolve();
  }
  return showApp();
}
async function credentials(kind) {
  const username = $('#user').value.trim(), password = $('#pass').value;
  const body = { username, password };
  if (kind === 'register' && !$('#planPick').classList.contains('hidden')) body.plan = chosenPlan;   // only when the server allows choosing (--plan-choice)
  try {
    const r = await fetch('/api/' + kind, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
    const j = await r.json().catch(() => ({}));
    if (!r.ok) { $('#loginErr').textContent = j.error || ('Failed (HTTP ' + r.status + ')'); return; }
    $('#pass').value = ''; $('#loginErr').textContent = '';
    const me = await api('/api/me');
    await afterLogin(me);
  } catch (e) { $('#loginErr').textContent = 'Could not reach the server: ' + e.message; }
}


function showLogin() { $('#login').classList.remove('hidden'); $('#app').classList.add('hidden'); $('#who').classList.add('hidden'); $('#signout').classList.add('hidden'); }

async function showApp() {
  const me = await api('/api/me');
  $('#login').classList.add('hidden'); $('#app').classList.remove('hidden');
  $('#who').classList.remove('hidden'); $('#signout').classList.remove('hidden');
  $('#who').textContent = me.username ? me.username + ' (' + planLabel(me.plan) + (me.role === 'admin' ? ', admin' : '') + ')' : (localStorage.getItem('sx_name') || 'viewer #' + me.cid);
  titles = await api('/api/titles');
  render();
}

function card(t) {
  const prog = parseFloat(localStorage.getItem('sx_prog_' + t.id) || '0');
  const el = document.createElement('a');
  el.className = 'card'; el.href = '/watch.html?v=' + encodeURIComponent(t.id);
  el.innerHTML = `<img src="${esc(t.poster)}" alt="" loading="lazy">` +
    (prog > 0 && prog < 0.98 ? `<div class="bar"><i style="width:${Math.round(prog * 100)}%"></i></div>` : '') +
    `<div class="meta"><div class="t">${esc(t.name)}</div><div class="s">${esc(t.genre)} &middot; ${esc(t.year)} &middot; ${esc(t.duration)}</div></div>`;
  return el;
}

function row(title, items) {
  const sec = document.createElement('section');
  sec.innerHTML = `<h2 class="section-title">${esc(title)}</h2><div class="strip"></div>`;
  items.forEach(t => $('.strip', sec).appendChild(card(t)));
  return sec;
}

function render() {
  if (!titles.length) { $('#rows').innerHTML = '<div class="panel empty">No videos yet. Run tools/make_sample_media.sh to create sample videos.</div>'; $('#featured').classList.add('hidden'); return; }
  const feat = titles[0];
  $('#heroImg').src = feat.poster;
  $('#heroTitle').textContent = feat.name; $('#heroDesc').textContent = feat.description;
  const go = () => location.href = '/watch.html?v=' + encodeURIComponent(feat.id);
  $('#heroPlay').onclick = go;
  const rows = $('#rows'); rows.innerHTML = '';
  const cont = titles.filter(t => { const p = parseFloat(localStorage.getItem('sx_prog_' + t.id) || '0'); return p > 0 && p < 0.98; });
  if (cont.length) rows.appendChild(row('Continue Watching', cont));
  rows.appendChild(row('All videos', titles));
  [...new Set(titles.map(t => t.genre))].forEach(g => rows.appendChild(row(g, titles.filter(t => t.genre === g))));
}

document.querySelectorAll('.plan').forEach(b => b.onclick = () => {
  chosenPlan = b.dataset.plan;
  document.querySelectorAll('.plan').forEach(x => x.classList.toggle('sel', x === b));
});
$('#go').onclick = async () => {
  const name = $('#name').value.trim() || 'Guest';
  try {
    await api('/api/login', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ name, plan: chosenPlan }) });
    localStorage.setItem('sx_name', name);
    await showApp();
  } catch (e) { $('#loginErr').textContent = 'Could not sign in: ' + e.message; }
};
$('#signout').onclick = async e => { e.preventDefault(); if (authOn) await fetch('/api/logout', { method: 'POST', body: '{}' }); else { clearCookie('plan'); clearCookie('cid'); } showLogin(); };
$('#doLogin').onclick = () => credentials('login');
document.querySelectorAll('[data-demo]').forEach(b => b.onclick = () => { $('#user').value = b.dataset.demo; $('#pass').value = 'demo1234'; credentials('login'); });
$('#doRegister').onclick = () => credentials('register');
$('#pass').addEventListener('keydown', e => { if (e.key === 'Enter') credentials('login'); });

(async () => {
  try {
    const me = await api('/api/me'); authOn = !!me.auth;
    $('#planPick').classList.toggle('hidden', !me.plan_choice); $('#demoQuick').classList.toggle('hidden', !me.demo_users);
    $('#credBox').classList.toggle('hidden', !authOn); $('#demoBox').classList.toggle('hidden', authOn);
    me.logged_in ? await afterLogin(me) : showLogin();
  }
  catch (e) { showLogin(); $('#loginErr').textContent = 'Server not reachable: ' + e.message; }
})();
