let token = localStorage.getItem('pkweb-token') || '';

function authHeaders() {
  return token ? { 'Authorization': 'Bearer ' + token } : {};
}

function showScreen(id) {
  document.getElementById('screen-login').style.display = id === 'screen-login' ? 'flex' : 'none';
  document.getElementById('screen-chpass').style.display = id === 'screen-chpass' ? 'flex' : 'none';
  document.getElementById('screen-app').style.display = id === 'screen-app' ? 'block' : 'none';
}

function enterApp() {
  showScreen('screen-app');
  refresh(); refreshConfig(); refreshLogs(); refreshPcs();
  if (typeof pbRefresh === 'function') pbRefresh();
}

async function boot() {
  if (!token) return showScreen('screen-login');
  try {
    const r = await api('/api/auth-check');
    if (r.error) {
      localStorage.removeItem('pkweb-token');
      token = '';
      return showScreen('screen-login');
    }
    if (r.default) return showScreen('screen-chpass');
    enterApp();
  } catch (e) {
    showScreen('screen-login');
  }
}

async function doLogin() {
  const pw = document.getElementById('login-pass').value;
  const err = document.getElementById('login-error');
  err.textContent = '';
  try {
    const r = await fetch('/api/login', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ password: pw })
    });
    const j = await r.json();
    if (j.error) { err.textContent = j.error; return; }
    token = pw;
    localStorage.setItem('pkweb-token', token);
    document.getElementById('login-pass').value = '';
    if (j.default) {
      document.getElementById('chp-current').value = pw;
      showScreen('screen-chpass');
    } else {
      enterApp();
    }
  } catch (e) {
    err.textContent = 'server unreachable';
  }
}

document.getElementById('login-btn').addEventListener('click', doLogin);
document.getElementById('login-pass').addEventListener('keydown', e => {
  if (e.key === 'Enter') doLogin();
});

function logout() {
  token = '';
  localStorage.removeItem('pkweb-token');
  showScreen('screen-login');
}

async function doChangePassword(currentField, newField, confirmField, errEl) {
  const cur = document.getElementById(currentField).value;
  const nw = document.getElementById(newField).value;
  const err = document.getElementById(errEl);
  err.textContent = '';
  if (confirmField) {
    const conf = document.getElementById(confirmField).value;
    if (nw !== conf) { err.textContent = 'passwords do not match'; return; }
  }
  if (nw.length < 4) { err.textContent = 'password too short (min 4)'; return; }
  const r = await api('/api/password', { json: { current: cur, new: nw } });
  if (r.error) { err.textContent = r.error; return; }
  // password changed: the bearer credential is now invalid, force re-login
  logout();
  document.getElementById('login-error').textContent = 'password changed — please sign in again';
}

document.getElementById('chp-btn').addEventListener('click', () =>
  doChangePassword('chp-current', 'chp-new', 'chp-confirm', 'chp-error'));
document.getElementById('chp-confirm').addEventListener('keydown', e => {
  if (e.key === 'Enter') document.getElementById('chp-btn').click();
});
document.getElementById('adm-logout').addEventListener('click', logout);

async function api(path, opts = {}) {
  opts.headers = Object.assign({}, opts.headers || {}, authHeaders());
  if (opts.json) {
    opts.method = 'POST';
    opts.headers['Content-Type'] = 'application/json';
    opts.body = JSON.stringify(opts.json);
    delete opts.json;
  }
  const r = await fetch(path, opts);
  if (r.status === 401 && document.getElementById('screen-app').style.display !== 'none') {
    logout();
  }
  return r.json();
}

// tabs
document.querySelectorAll('.tab').forEach(btn => {
  btn.addEventListener('click', () => {
    const id = 'tab-' + btn.dataset.tab;
    document.querySelectorAll('.tab').forEach(x => x.classList.toggle('active', x === btn));
    document.querySelectorAll('.tab-pane').forEach(x => x.classList.toggle('active', x.id === id));
    window.scrollTo({ top: 0, behavior: 'smooth' });
  });
});

async function refresh() {
  let st;
  try {
    st = await api('/api/status');
  } catch (e) {
    document.getElementById('conn').textContent = 'offline';
    document.getElementById('conn').className = 'pill pill-bad';
    return;
  }
  const conn = document.getElementById('conn');
  const ok = st._daemon === 'ok';
  conn.textContent = ok ? 'daemon connected' : 'daemon offline';
  conn.className = 'pill ' + (ok ? 'pill-ok' : 'pill-bad');

  const cards = [
    ['Engine', st.mode === 'graph' ? 'graph' : (st.mode || '?')],
    ['Events', st.events ?? '?'],
    ['Reports sent', st.reports ?? '?'],
    ['Grabbed inputs', st.inputs ?? '?'],
    ['UART bytes', st.uart_bytes ?? '?'],
    ['UART write errors', st.uart_write_errors ?? '0'],
    ['Mode switches', st.mode_switches ?? '0'],
    ['Shortcuts fired', st.shortcuts ?? '0'],
    ['Daemon uptime (s)', st.uptime_s ?? '?'],
  ];
  document.getElementById('dash-cards').innerHTML = cards.map(([k, v]) =>
    `<div class="card"><div class="k">${k}</div><div class="v">${v}</div></div>`).join('');

  // inputs table
  const rows = [];
  for (let i = 0; i < 8; i++) {
    const key = 'input' + i;
    if (!(key in st)) continue;
    rows.push([i, st[key], '', '', '']);
  }
  // parse structured input lines
  const devRows = [];
  Object.keys(st).filter(k => k.startsWith('input')).forEach(k => {
    const m = st[k];
    devRows.push(m);
  });
  const dashInputs = document.querySelector('#dash-inputs tbody');
  if (dashInputs) dashInputs.innerHTML = devRows.length
    ? devRows.map(x => `<tr><td colspan="2">${x}</td></tr>`).join('')
    : '<tr><td colspan="2">no details</td></tr>';

  // latency table
  const latKeys = ['kernel_evdev_min_us', 'kernel_evdev_p50_us', 'kernel_evdev_p95_us', 'kernel_evdev_p99_us', 'kernel_evdev_max_us'];
  document.querySelector('#dash-lat tbody').innerHTML = latKeys.map(k =>
    `<tr><td>${k.replace('kernel_evdev_', '').replace('_us', '')}</td><td>${st[k] ?? '-'} µs</td></tr>`).join('');

  // devices tab
  document.querySelector('#dev-table tbody').innerHTML = Object.keys(st)
    .filter(k => /^input\d+$/.test(k))
    .map(k => {
      const parts = st[k].match(/^(.*) mouse=(\d) ev=(\d+) rel=(\d+)/);
      if (!parts) return '';
      return `<tr><td>${k}</td><td>${parts[1]}</td><td>${parts[2] === '1' ? 'mouse' : 'keyboard'}</td><td>${parts[3]}</td><td>${parts[4]}</td></tr>`;
    }).join('');


  // network stats
  const nstats = [];
  Object.keys(st).filter(k => k.startsWith('udp_target')).forEach(k => nstats.push([k, st[k]]));
  nstats.push(['udp_enabled', st.udp_enabled ?? '?']);
  document.querySelector('#net-stats tbody').innerHTML = nstats.map(([k, v]) =>
    `<tr><td>${k}</td><td>${v}</td></tr>`).join('');

  // pico card — wired usb hid bridge
  const pbox = document.getElementById('pico-body');
  if (pbox) {
    const age = parseInt(st.pico_status_age_ms || '999999', 10);
    const alive = age < 15000;
    const rows = [
      ['uart link', alive ? `<span class="pill pill-proven">connected</span>`
                             : `<span class="pill pill-error">no response</span>`],
      ['firmware', st.pico_fw || '?'],
      ['pico uptime', st.pico_uptime_ms ? Math.round(st.pico_uptime_ms / 1000) + ' s' : '?'],
      ['uart baud', st.pico_baud ? st.pico_baud + ' baud' : '?'],
      ['usb hid', st.pico_usb === '1' ? 'mounted on pc' : 'not mounted'],
      ['led', st.pico_led === '1' ? 'operational' : 'unavailable'],
    ];
    pbox.innerHTML = rows.map(([k, v]) =>
      `<div class="kv"><span class="k">${k}</span><span class="v">${v}</span></div>`).join('');
  }
}

async function refreshConfig() {
  const cfg = await api('/api/config');
  for (let i = 1; i <= 3; i++) {
    const el = document.getElementById('sc-pc' + i);
    if (el) el.value = cfg['shortcut_pc' + i] || '';
  }
  document.getElementById('sc-cycle').value = cfg.shortcut_cycle || '';
  const scbt = document.getElementById('sc-btpair');
  if (scbt) scbt.value = cfg.shortcut_btpair || '';
  document.getElementById('sc-enabled').value = cfg.shortcuts_enabled || '1';
  document.getElementById('net-udp').value = cfg.udp_enabled || '0';
  document.getElementById('dev-match').value = cfg.match || '';
}

async function refreshLogs() {
  try {
    const r = await api('/api/logs');
    document.getElementById('adm-logs').textContent = r.log || '';
  } catch (e) {}
}

// shortcuts save
document.getElementById('sc-save').addEventListener('click', async () => {
  const r = await api('/api/config', { json: {
    shortcut_pc1: document.getElementById('sc-pc1').value,
    shortcut_pc2: document.getElementById('sc-pc2').value,
    shortcut_pc3: document.getElementById('sc-pc3').value,
    shortcut_cycle: document.getElementById('sc-cycle').value,
    shortcut_btpair: document.getElementById('sc-btpair').value,
    shortcuts_enabled: document.getElementById('sc-enabled').value,
  }});
  document.getElementById('sc-result').textContent = Object.values(r).every(v => v === 'OK') ? 'saved' : JSON.stringify(r);
});

document.getElementById('sc-defaults').addEventListener('click', async () => {
  const r = await api('/api/config', { json: {
    shortcut_pc1: 'pause+1', shortcut_pc2: 'pause+2',
    shortcut_pc3: 'pause+3', shortcut_cycle: 'pause+0',
  }});
  document.getElementById('sc-result').textContent = 'defaults restored';
  refreshConfig();
});

// devices
document.getElementById('dev-save').addEventListener('click', async () => {
  const r = await api('/api/config', { json: { match: document.getElementById('dev-match').value } });
  document.getElementById('dev-result').textContent = JSON.stringify(r);
});

// network
document.getElementById('net-save').addEventListener('click', async () => {
  const r = await api('/api/config', { json: {
    udp_enabled: document.getElementById('net-udp').value,
    udp_target: document.getElementById('net-target').value,
  }});
  document.getElementById('net-result').textContent = JSON.stringify(r);
});

// admin
document.getElementById('adm-chpass').addEventListener('click', async () => {
  const cur = document.getElementById('adm-curpass').value;
  const nw = document.getElementById('adm-newpass').value;
  const conf = document.getElementById('adm-confpass').value;
  const el = document.getElementById('adm-chpass-result');
  el.textContent = '';
  if (nw !== conf) { el.textContent = 'passwords do not match'; return; }
  if (nw.length < 4) { el.textContent = 'password too short (min 4)'; return; }
  const r = await api('/api/password', { json: { current: cur, new: nw } });
  if (r.error) { el.textContent = r.error; return; }
  logout();
  document.getElementById('login-error').textContent = 'password changed — please sign in again';
});
document.getElementById('adm-restart').addEventListener('click', async () => {
  const r = await api('/api/daemon/restart', { json: {} });
  document.getElementById('adm-restart-result').textContent = r.result || r.error || '';
});
document.getElementById('adm-release-all').addEventListener('click', async () => {
  const r = await api('/api/pc-cmd', { json: { cmd: 'RELEASEALL' } });
  document.getElementById('adm-release-result').textContent = r.reply || r.error || '';
});
document.getElementById('adm-resync').addEventListener('click', async () => {
  const r = await api('/api/pc-cmd', { json: { cmd: 'RESYNC' } });
  document.getElementById('adm-release-result').textContent = r.reply || r.error || '';
});
document.getElementById('fw-upload').addEventListener('click', async () => {
  const f = document.getElementById('fw-file').files[0];
  if (!f) return alert('choose a .bin file');
  const buf = await f.arrayBuffer();
  const r = await fetch('/api/pico/update', { method: 'POST', headers: authHeaders(), body: buf });
  const j = await r.json();
  if (j.error) return alert(j.error);
  const el = document.getElementById('fw-progress');
  const iv = setInterval(async () => {
    const st = await api('/api/update-status');
    el.textContent = 'progress: ' + st.progress + '%\n' + (st.log || '').slice(-1500) + '\nresult: ' + (st.result || 'running');
    if (!st.running) clearInterval(iv);
  }, 800);
});

boot();
setInterval(() => {
  if (document.getElementById('screen-app').style.display !== 'none') refresh();
}, 2500);
setInterval(() => {
  if (document.getElementById('screen-app').style.display !== 'none' &&
      typeof pbRefresh === 'function' &&
      !PB.dragCable && !PB.rubber) pbRefresh();
}, 4000);
setInterval(() => {
  if (document.getElementById('screen-app').style.display !== 'none') refreshLogs();
}, 8000);

/* ---------- PCs & multi-transport routing ---------- */

async function pcCmd(cmd) {
  const r = await api('/api/pc-cmd', { json: { cmd } });
  const res = document.getElementById('pcs-result');
  if (res) res.textContent = (r.reply || '').split('\n')[0];
  return r;
}

function parsePcs(raw) {
  const out = { pcs: [], routemode: '', activepc: '', usbHealthy: '' };
  const lines = raw.split('\n');
  let cur = null;
  for (const ln of lines) {
    if (ln.startsWith('routemode=')) out.routemode = ln.slice(10);
    else if (ln.startsWith('activepc=')) out.activepc = ln.slice(9);
    else if (ln.startsWith('usb_healthy=')) out.usbHealthy = ln.slice(12);
    else if (ln.startsWith('pc=')) {
      const kv = {};
      ln.slice(3).split('|').forEach(p => {
        const i = p.indexOf('=');
        if (i > 0) kv[p.slice(0, i)] = p.slice(i + 1);
      });
      const bare = ln.slice(3).split('|')[0];
      cur = { id: kv.pc || bare, name: kv.name, usb: kv.usb === '1', broadcast: kv.broadcast === '1', cur: parseInt(kv.cur || '-1'), eps: [] };
      out.pcs.push(cur);
    } else if (cur && ln.trim().startsWith('ep')) {
      const m = ln.trim().match(/^ep(\d+)=([\w-]+):([^|]*)\|enabled=(\d)\|subprio=(\d+)\|state=(\w+)/);
      if (m) cur.eps.push({ idx: +m[1], type: m[2], target: m[3], enabled: m[4] === '1', subprio: +m[5], state: m[6] });
    }
  }
  return out;
}

/* unified state labels and colors — same language everywhere */
function statePill(state) {
  const map = {
    active:    ['active', 'pill-active'],
    proven:    ['proven', 'pill-proven'],
    available: ['available', 'pill-available'],
    degraded:  ['degraded', 'pill-degraded'],
    error:     ['error', 'pill-error'],
    disabled:  ['disabled', 'pill-dim'],
  };
  const [label, cls] = map[state] || ['unknown', 'pill-dim'];
  return `<span class="pill ${cls}">${label}</span>`;
}

async function refreshPcs() {
  const r = await api('/api/pcs');
  const list = document.getElementById('pcs-list');
  if (!list) return;
  list.innerHTML = '';
  if (!r.raw) {
    return;
  }
  const d = parsePcs(r.raw);

  for (const pc of d.pcs) {
    const card = document.createElement('div');
    card.className = 'pc-card' + (pc.cur !== -1 ? ' current' : '');

    const badges =
      (pc.usb ? '<span class="pill pill-available">usb here</span>' : '') +
      (pc.cur !== -1 ? '<span class="pill pill-active">receiving stream</span>' : '');

    /* endpoints: read-only — their activation follows the patchbay
     * links, there is no parallel priority engine anymore */
    const epsHtml = pc.eps.length ? pc.eps.map(e => {
      const state = !e.enabled ? 'disabled' : e.state;
      const isCur = pc.cur === e.idx;
      return `<div class="tp-row">` +
        `<span class="tp-type">${e.type}</span>` +
        `<span class="tp-target">${e.target}</span>` +
        (isCur ? '<span class="pill pill-active">← transport in use</span>' : statePill(state)) +
        `</div>`;
    }).join('') : '<div class="hint">no transport — wire links in the Routing tab</div>';

    card.innerHTML =
      `<div class="pc-head"><b>${pc.name}</b><small>${pc.id}</small>${badges}` +
      `<span class="pc-actions">` +
      `<button class="mini" data-usb="${pc.id}">usb here</button>` +
      `<button class="mini danger" data-del="${pc.id}">delete</button>` +
      `</span></div>` +
      epsHtml;
    list.appendChild(card);
  }

  /* actions */
  list.querySelectorAll('[data-del]').forEach(b => b.addEventListener('click', async () => {
    if (!confirm('delete pc ' + b.dataset.del + ' and its links?')) return;
    await pcCmd('PCDEL ' + b.dataset.del); refreshPcs();
  }));
  list.querySelectorAll('[data-usb]').forEach(b => b.addEventListener('click', async () => {
    await pcCmd('PCUSB ' + b.dataset.usb); refreshPcs();
  }));

  /* bluetooth state derived from the bt-zero endpoints of pclist */
  const btEps = [];
  for (const pc of d.pcs)
    for (const e of pc.eps)
      if (e.type === 'bt-zero') btEps.push({ pc: pc.id, ...e });
  const epEl = document.getElementById('bt-endpoint');
  const hostEl = document.getElementById('bt-host');
  const svcPill = document.getElementById('bt-service');
  if (epEl) {
    const live = btEps.find(e => e.state === 'active' || e.state === 'proven');
    if (!btEps.length) {
      epEl.textContent = 'none';
      hostEl.textContent = 'no';
      if (svcPill) { svcPill.textContent = 'no endpoint'; svcPill.className = 'pill pill-dim'; }
    } else {
      epEl.textContent = btEps.map(e => `${e.target} [${e.state}]`).join(', ');
      hostEl.textContent = live ? `yes — ${live.target}` : 'no';
      if (svcPill) { svcPill.textContent = live ? 'connected' : 'listening'; svcPill.className = 'pill ' + (live ? 'pill-active' : 'pill-available'); }
    }
  }
}


document.getElementById('pcs-add').addEventListener('click', async () => {
  const id = document.getElementById('pcs-new-id').value.trim();
  const name = document.getElementById('pcs-new-name').value.trim();
  if (!id) return;
  await pcCmd('PCADD ' + id + '|' + (name || id));
  document.getElementById('pcs-new-id').value = '';
  document.getElementById('pcs-new-name').value = '';
  refreshPcs();
});
const machinesTab = document.querySelector('[data-tab="machines"]');
if (machinesTab) machinesTab.addEventListener('click', refreshPcs);

/* ---------- bluetooth ---------- */
let btWindowTimer = null;
const btPairBtn = document.getElementById('bt-pair');
if (btPairBtn) btPairBtn.addEventListener('click', async () => {
  const r = await api('/api/pc-cmd', { json: { cmd: 'BTPAIR' } });
  const w = document.getElementById('bt-window');
  const reply = (r.reply || '').split('\n')[0];
  if (reply.startsWith('ERR')) { w.textContent = 'error: ' + reply; return; }
  let left = 60;
  w.textContent = `pairing window open — ${left}s left`;
  if (btWindowTimer) clearInterval(btWindowTimer);
  btWindowTimer = setInterval(() => {
    left--;
    if (left <= 0) { clearInterval(btWindowTimer); w.textContent = 'pairing window closed'; return; }
    w.textContent = `pairing window open — ${left}s left`;
  }, 1000);
});


/* ---------- real transports ----------
 * wired usb (pico) / udp zero / bluetooth zero with their effective
 * states, usbip zero marked as to-be-developed */
function renderTransportCards(d) {
  const box = document.getElementById('tp-cards');
  if (!box) return;
  const cards = [];
  const usbOk = d.usbHealthy === '1';
  const usbActive = d.pcs.some(pc => pc.cur === -2);
  cards.push({
    name: 'USB wired (Pico)', state: usbActive ? 'active' : usbOk ? 'available' : 'error',
    detail: usbOk ? 'uart link operational' : 'uart link faulty', cur: usbActive,
  });
  const udp = [], bt = [];
  for (const pc of d.pcs) for (const e of pc.eps) {
    const isCur = pc.cur === e.idx;
    if (e.type === 'udp-zero') udp.push({ ...e, isCur, pc: pc.id });
    if (e.type === 'bt-zero') bt.push({ ...e, isCur, pc: pc.id });
  }
  const bestUdp = udp.find(e => e.isCur) || udp[0];
  cards.push(bestUdp ? {
    name: 'UDP Zero', state: bestUdp.isCur ? 'active' : !bestUdp.enabled ? 'disabled' : bestUdp.state,
    detail: bestUdp.target + (udp.length > 1 ? ` (+${udp.length - 1})` : ''), cur: bestUdp.isCur,
  } : { name: 'UDP Zero', state: 'disabled', detail: 'no endpoint configured' });
  const bestBt = bt.find(e => e.isCur) || bt[0];
  cards.push(bestBt ? {
    name: 'Bluetooth Zero', state: bestBt.isCur ? 'active' : !bestBt.enabled ? 'disabled' : bestBt.state,
    detail: bestBt.target, cur: bestBt.isCur,
  } : { name: 'Bluetooth Zero', state: 'disabled', detail: 'no endpoint — see bluetooth section' });
  cards.push({ name: 'USB/IP Zero', state: 'disabled', detail: 'to be developed (0004-F)', ni: true });
  const lbl = { active: 'active', proven: 'proven', available: 'available', degraded: 'degraded', error: 'error', disabled: 'not implemented' };
  box.innerHTML = cards.map(c =>
    `<div class="tp-card${c.cur ? ' active-tp' : ''}"><h3>${c.name}` +
    `<span class="pill pill-${c.state === 'active' ? 'active' : c.state === 'proven' ? 'proven' : c.state === 'available' ? 'available' : c.state === 'degraded' ? 'degraded' : c.state === 'error' ? 'error' : 'dim'}">${c.ni ? 'not implemented' : (lbl[c.state] || c.state)}</span></h3>` +
    `<div class="detail">${c.detail}</div></div>`).join('');
}

async function refreshTransports() {
  const r = await api('/api/pcs');
  if (!r.raw) return;
  renderTransportCards(parsePcs(r.raw));
}

setInterval(refreshTransports, 5000);
refreshTransports();
