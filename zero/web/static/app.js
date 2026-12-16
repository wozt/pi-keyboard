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
  for (let i = 1; i <= 4; i++) {
    const el = document.getElementById('sc-tr' + i);
    if (el) el.value = cfg['shortcut_tr' + i] || '';
  }
  const sctra = document.getElementById('sc-trauto');
  if (sctra) sctra.value = cfg.shortcut_trauto || '';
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
    shortcut_tr1: document.getElementById('sc-tr1').value,
    shortcut_tr2: document.getElementById('sc-tr2').value,
    shortcut_tr3: document.getElementById('sc-tr3').value,
    shortcut_tr4: document.getElementById('sc-tr4').value,
    shortcut_tr5: document.getElementById('sc-tr5').value,
    shortcut_tr6: document.getElementById('sc-tr6').value,
    shortcut_trauto: document.getElementById('sc-trauto').value,
    shortcut_cycle: document.getElementById('sc-cycle').value,
    shortcut_btpair: document.getElementById('sc-btpair').value,
    shortcuts_enabled: document.getElementById('sc-enabled').value,
  }});
  document.getElementById('sc-result').textContent = Object.values(r).every(v => v === 'OK') ? 'saved' : JSON.stringify(r);
});

document.getElementById('sc-defaults').addEventListener('click', async () => {
  const r = await api('/api/config', { json: {
    shortcut_pc1: 'pause+f1', shortcut_pc2: 'pause+f2',
    shortcut_pc3: 'pause+f3', shortcut_tr1: 'pause+1',
    shortcut_tr2: 'pause+2', shortcut_tr3: 'pause+3',
    shortcut_tr4: 'pause+4', shortcut_tr5: 'pause+5',
    shortcut_tr6: 'pause+6', shortcut_trauto: 'pause+a',
    shortcut_cycle: 'pause+0',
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
      !PB.dragCable && !PB.dragNode && !PB.rubber) pbRefresh();
}, 4000);
setInterval(() => {
  if (document.getElementById('screen-app').style.display !== 'none') refreshLogs();
}, 8000);

/* ---------- PCs & multi-transport routing ---------- */

/* commands that can move routing — each arms a short PCSTATE watch
 * window (just-in-time ping-pong in patchbay.js) */
const ROUTE_CMDS = /^(PCSELECT|PCTR|BTPAIR|PCEPADD|PCEPDEL|PCADD|PCDEL|DEVRESET|PCUSB)\b/;

async function pcCmd(cmd) {
  const r = await api('/api/pc-cmd', { json: { cmd } });
  const res = document.getElementById('pcs-result');
  if (res) res.textContent = (r.reply || '').split('\n')[0];
  if (ROUTE_CMDS.test(cmd) && typeof pbHot === 'function') pbHot(2500);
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

/* ---- Machines manager ---- */

const CAP_LABEL = {
  'usb-pico':'USB Pico', 'udp-zero':'UDP (pkrecv)',
  'usbip-virt':'USB/IP virtual', 'usbip-real':'USB/IP real',
  'bt-zero':'Bluetooth', 'bt-pico':'Bluetooth Pico',
  'companion':'Companion', 'ssh':'SSH',
};
const CAP_PILL = {
  unsupported:'pill-dim', 'not-installed':'pill-dim', unconfigured:'pill-warn',
  disconnected:'pill-warn', available:'pill-available', active:'pill-active',
  error:'pill-error', unknown:'pill-dim',
};
let MACH = { pcs: [], sel: null, add: { trusted: false } };

function capPill(c) {
  const s = c?.s || 'unknown';
  return `<span class="pill ${CAP_PILL[s]||'pill-dim'}">${s}</span>`;
}
function pcCaps(pc) {
  return pc.caps || {};
}
async function pcRemote(payload) {
  const r = await api('/api/pc-remote', { json: payload });
  return r;
}

async function refreshPcs() {
  /* pcs with caps/meta live in the graph — single source */
  const g = await api('/api/graph');
  const r = await api('/api/pcs');
  const d = r.raw ? parsePcs(r.raw) : { pcs: [] };
  MACH.pcs = (g.pcs || []).map(pc => {
    const raw = d.pcs.find(p => p.id === pc.id) || {};
    return { ...pc, eps: raw.eps || [], cur: raw.cur ?? -1 };
  });
  const list = document.getElementById('mach-list');
  if (!list) return;
  list.innerHTML = '';
  for (const pc of MACH.pcs) {
    const caps = pcCaps(pc);
    const nAvail = Object.values(caps).filter(c => c.s === 'available' || c.s === 'active').length;
    const el = document.createElement('div');
    el.className = 'mach-item' + (MACH.sel === pc.id ? ' sel' : '');
    el.innerHTML =
      `<div class="nm">${pc.name || pc.id} ${pc.companion_online ? '<span class="pill pill-active">companion</span>' : ''}` +
      `${pc.cur !== -1 ? ' <span class="pill pill-active">receiving</span>' : ''}</div>` +
      `<div class="meta">${pc.id} · ${pc.addr || 'no addr'} · ${pc.os || '?'}</div>` +
      `<div class="meta">${nAvail} transport${nAvail === 1 ? '' : 's'} usable${pc.ssh_ok === 1 ? ' · ssh ok' : ''}</div>`;
    el.addEventListener('click', () => { MACH.sel = pc.id; refreshPcs(); });
    list.appendChild(el);
  }
  renderMachDetail();

  /* bluetooth (zero side) state still derived from pclist endpoints */
  const btEps = [];
  for (const pc of d.pcs)
    for (const e of pc.eps || [])
      if (e.type === 'bt-zero') btEps.push({ pc: pc.id, ...e });
  const epEl = document.getElementById('bt-endpoint');
  const hostEl = document.getElementById('bt-host');
  const svcPill = document.getElementById('bt-service');
  if (epEl) {
    const live = btEps.find(e => e.state === 'active' || e.state === 'proven');
    if (!btEps.length) {
      epEl.textContent = 'none'; hostEl.textContent = 'no';
      if (svcPill) { svcPill.textContent = 'no endpoint'; svcPill.className = 'pill pill-dim'; }
    } else {
      epEl.textContent = btEps.map(e => `${e.target} [${e.state}]`).join(', ');
      hostEl.textContent = live ? `yes — ${live.target}` : 'no';
      if (svcPill) { svcPill.textContent = live ? 'connected' : 'listening';
        svcPill.className = 'pill ' + (live ? 'pill-active' : 'pill-available'); }
    }
  }
}

/* install-state tracking — one row per managed component.
 * sources: probe facts → PCCAP → caps rep flags, wg_*, companion. */
function instPill(st) {
  const map = {
    run:  ['installed · running', 'pill-active'],
    inst: ['installed', 'pill-available'],
    no:   ['not installed', 'pill-dim'],
    unk:  ['not probed', 'pill-dim'],
  };
  const [t, c] = map[st] || map.unk;
  return `<span class="pill ${c}">${t}</span>`;
}

function compState(pc, key) {
  const caps = pcCaps(pc);
  const probed = pc.ssh_ok === 1 ||
    Object.values(caps).some(c => c.s && c.s !== 'unknown');
  switch (key) {
    case 'pkrecv': {
      const c = caps['udp-zero'] || {};
      if (c.rep === 1) return { st: c.s === 'active' ? 'run' : 'inst', why: c.why };
      return { st: probed ? 'no' : 'unk', why: c.why || '' };
    }
    case 'usbip': {
      const c = caps['usbip-virt'] || {};
      if (c.rep === 1) return { st: 'inst', why: c.why };
      return { st: probed ? 'no' : 'unk', why: c.why || '' };
    }
    case 'companion':
      if (pc.companion) return { st: pc.companion_online ? 'run' : 'inst',
        why: pc.companion_online ? 'reporting' : 'installed — not reporting' };
      return { st: probed ? 'no' : 'unk', why: '' };
    case 'agent':
      if (pc.wg_installed) return { st: pc.wg_active ? 'run' : 'inst',
        why: pc.wg_ip ? `peer ${pc.wg_ip}${pc.wg_configured ? '' : ' — not configured'}` : '' };
      return { st: probed ? 'no' : 'unk', why: '' };
  }
  return { st: 'unk', why: '' };
}

function renderMachDetail() {
  const det = document.getElementById('mach-detail');
  const pc = MACH.pcs.find(p => p.id === MACH.sel);
  if (!det) return;
  if (!pc) { det.innerHTML = '<div class="hint">Select a PC on the left, or add one via SSH.</div>'; return; }
  const caps = pcCaps(pc);
  const wgState = !pc.wg_configured ? 'not configured' : (pc.wg_active ? 'active' : 'waiting for handshake');

  /* managed components — real install/uninstall paths */
  const COMP_DEFS = [
    { key: 'pkrecv',    name: 'pkrecv',    sub: 'UDP receiver',
      comp: 'pkrecv', unit: 'pkrecv' },
    { key: 'usbip',     name: 'usbip',     sub: 'USB/IP client',
      comp: 'usbip', unit: null },
    { key: 'companion', name: 'companion', sub: 'tray app',
      comp: 'companion', unit: null },
    { key: 'agent',     name: 'pk-agent',  sub: 'secure transport + WireGuard',
      comp: 'agent', unit: 'pk-agent', provision: true },
  ];
  const compRows = COMP_DEFS.map(d => {
    const ci = compState(pc, d.key);
    const inst = ci.st === 'inst' || ci.st === 'run';
    const btns = [];
    if (!inst) {
      if (d.provision)
        btns.push(`<button class="mini" data-provision="1">provision…</button>`);
      else
        btns.push(`<button class="mini" data-op="install" data-comp="${d.comp}">install</button>`);
    }
    else {
      btns.push(`<button class="mini danger" data-op="uninstall" data-comp="${d.comp}">uninstall</button>`);
      if (d.unit) for (const a of ['start','stop','restart'])
        btns.push(`<button class="mini" data-unit="${d.unit}" data-act="${a}">${a}</button>`);
    }
    return `<tr><td class="cn">${d.name}<small>${d.sub}</small></td>` +
      `<td>${instPill(ci.st)}</td><td class="why">${ci.why || ''}</td>` +
      `<td class="acts">${btns.join('')}</td></tr>`;
  }).join('');

  /* transports — routing view, read-only except usb claim */
  const TR_DEFS = ['usb-pico','udp-zero','usbip-virt','usbip-real','bt-zero','bt-pico'];
  const trRows = TR_DEFS.map(t => {
    const c = caps[t] || { s: 'unknown' };
    const claim = t === 'usb-pico'
      ? '<button class="mini" data-claim-usb="1">claim usb pico</button>' : '';
    return `<div class="svc-row"><span class="nm">${CAP_LABEL[t]||t}</span>${capPill(c)}` +
      `<span class="why">${c.why || ''}</span><span class="acts">${claim}</span></div>`;
  }).join('');

  const sshc = pc.ssh_ok === 1
    ? { s: 'available', why: 'key auth verified' }
    : { s: 'unknown', why: 'run a probe to verify key access' };
  det.innerHTML =
    `<div class="mach-sec"><h3>${pc.name || pc.id}</h3>` +
      `<div class="id-grid">` +
        `<label>Name<input id="det-name" value="${pc.name || ''}"></label>` +
        `<label>Address<input id="det-addr" value="${pc.addr || ''}"></label>` +
        `<label>SSH user<input id="det-user" value="${pc.ssh_user || ''}"></label>` +
        `<label>SSH port<input id="det-port" value="${pc.ssh_port || 22}"></label>` +
      `</div>` +
      `<div class="svc-row"><span class="why">${pc.id} · ${pc.os || pc.os_ver || 'os unknown'}${pc.arch ? ' · ' + pc.arch : ''}</span>` +
      `<span class="acts"><button id="det-save" class="mini">save info</button>` +
      `<button id="det-probe" class="mini">probe + discover</button></span>` +
      `<span id="det-probe-out" class="hint"></span></div>` +
      `<div class="svc-row"><span class="nm">SSH</span>${capPill(sshc)}<span class="why">${sshc.why}</span></div>` +
      `<pre class="probe-out" id="det-probe-log" style="display:none"></pre>` +
    `</div>` +
    `<div class="mach-sec"><h3>Components</h3>` +
      `<table class="comp-table"><tbody>${compRows}</tbody></table></div>` +
    `<div class="mach-sec"><h3>Secure transport</h3>` +
      `<div class="svc-row"><span class="nm">WireGuard</span><span class="pill ${pc.wg_active ? 'pill-active' : (pc.wg_configured ? 'pill-degraded' : 'pill-dim')}">${wgState}</span>` +
      `<span class="why">${pc.wg_ip || 'no peer address'}</span></div>` +
      `<div class="svc-row"><span class="nm">Peer address</span><input id="det-wg-ip" placeholder="10.77.0.2" value="${pc.wg_ip || ''}">` +
      `<span class="acts"><button id="det-secure" class="mini">Provision WireGuard + TLS</button></span></div>` +
      `<div class="hint">Local key generation; verified SSH carries public keys only. UDP and USB/IP become overlay-only.</div>` +
      `<div id="det-secure-out" class="hint"></div>` +
    `</div>` +
    `<div class="mach-sec"><h3>Transports</h3>${trRows}</div>` +
    `<div class="mach-sec"><h3>Actions</h3><div class="mach-actions">` +
      `<button class="mini danger" id="det-del">Remove from Zero</button>` +
      `<button class="mini danger" id="det-del-full">Remove + uninstall pkrecv</button>` +
    `</div><div id="det-act-out" class="hint" style="margin-top:6px"></div></div>`;

  const remote = (op, extra, outEl) => async () => {
    const user = document.getElementById('det-user').value.trim() || pc.ssh_user || '';
    const port = document.getElementById('det-port').value.trim() || '22';
    const el = document.getElementById(outEl || 'det-act-out');
    el.textContent = op + '…';
    const r = await pcRemote({ op, pc: pc.id, host: pc.addr, user, port, ...extra });
    el.textContent = r.out ? r.out.trim().slice(0, 400) : JSON.stringify(r);
    refreshPcs();
  };

  det.querySelector('#det-save').addEventListener('click', async () => {
    const name = document.getElementById('det-name').value.trim();
    const addr = document.getElementById('det-addr').value.trim();
    const user = document.getElementById('det-user').value.trim();
    const port = document.getElementById('det-port').value.trim() || '22';
    if (name && name !== pc.name) await pcCmd(`PCRENAME ${pc.id} ${name}`);
    await pcCmd(`PCMETA ${pc.id}|${addr}|${(pc.os||'-').replace(/\s/g,'_')}|${user}|${port}`);
    document.getElementById('det-save-out').textContent = 'saved';
    refreshPcs();
  });
  det.querySelector('#det-probe').addEventListener('click', async () => {
    const user = document.getElementById('det-user').value.trim() || pc.ssh_user;
    const port = document.getElementById('det-port').value.trim() || '22';
    const log = document.getElementById('det-probe-log');
    document.getElementById('det-probe-out').textContent = 'probing…';
    const r = await pcRemote({ op: 'probe', pc: pc.id, host: pc.addr, user, port });
    document.getElementById('det-probe-out').textContent = r.out ? 'done' : 'failed';
    if (r.out) { log.style.display = 'block'; log.textContent = r.out; }
    refreshPcs();
  });
  det.querySelector('#det-secure').addEventListener('click', async () => {
    const wg_ip = document.getElementById('det-wg-ip').value.trim();
    const user = document.getElementById('det-user').value.trim() || pc.ssh_user;
    const port = document.getElementById('det-port').value.trim() || '22';
    const out = document.getElementById('det-secure-out');
    const octets = wg_ip.split('.').map(Number);
    if (octets.length !== 4 || octets.some(n => !Number.isInteger(n) || n < 1 || n > 254)) { out.textContent='enter an overlay IPv4 address'; return; }
    out.textContent = 'provisioning secure transport…';
    const r = await pcRemote({op:'secure', pc:pc.id, host:pc.addr, user, port, wg_ip});
    out.textContent = r.out ? r.out.trim().slice(0,400) : 'failed';
    refreshPcs();
  });
  /* per-service buttons */
  det.querySelectorAll('[data-comp]').forEach(b => b.addEventListener('click', () => {
    const comp = b.dataset.comp, op = b.dataset.op;
    if (op === 'uninstall' && !confirm(`Uninstall ${comp} on ${pc.id}?`)) return;
    remote(op, { comp })();
  }));
  det.querySelectorAll('[data-act]').forEach(b => b.addEventListener('click',
    remote('svc', { unit: b.dataset.unit, act: b.dataset.act })));
  det.querySelectorAll('[data-claim-usb]').forEach(b => b.addEventListener('click', async () => {
    await pcCmd('PCUSB ' + pc.id); refreshPcs();
  }));
  det.querySelectorAll('[data-provision]').forEach(b => b.addEventListener('click',
    () => document.getElementById('det-wg-ip')?.focus()));
  det.querySelector('#det-del').addEventListener('click', async () => {
    if (!confirm(`Remove ${pc.id} from the Zero? Routes and cables are deleted. Software on the PC is left untouched.`)) return;
    await pcCmd('PCDEL ' + pc.id); MACH.sel = null; refreshPcs();
  });
  det.querySelector('#det-del-full').addEventListener('click', async () => {
    if (!confirm(`Remove ${pc.id} AND uninstall pkrecv on the remote PC?`)) return;
    const user = document.getElementById('det-user').value.trim() || pc.ssh_user;
    const port = document.getElementById('det-port').value.trim() || '22';
    await pcRemote({ op: 'uninstall', pc: pc.id, host: pc.addr, user, port, comp: 'pkrecv' });
    await pcCmd('PCDEL ' + pc.id); MACH.sel = null; refreshPcs();
  });
}

/* ---- add-via-SSH wizard ---- */

function addField(id) { return document.getElementById(id).value.trim(); }
function addHost() { return { host: addField('add-host'), port: addField('add-port') || '22' }; }

document.getElementById('mach-add-btn').addEventListener('click', () => {
  const b = document.getElementById('mach-add');
  b.style.display = b.style.display === 'none' ? 'block' : 'none';
});
document.getElementById('add-scan').addEventListener('click', async () => {
  const out = document.getElementById('add-scan-out');
  out.textContent = 'scanning…';
  const r = await pcRemote({ op: 'fingerprint', ...addHost() });
  const m = (r.out || '').match(/fingerprint=(\S+)\s+type=(\S+)/);
  if (!m) { out.textContent = 'unreachable — ' + (r.out || '').trim().slice(0, 120); return; }
  document.getElementById('add-fp').textContent = `${m[2]} ${m[1]} — ${addField('add-host')}`;
  document.getElementById('add-fp-box').style.display = 'block';
  out.textContent = 'verify this fingerprint, then trust it.';
});
document.getElementById('add-trust').addEventListener('click', async () => {
  const r = await pcRemote({ op: 'trust', ...addHost() });
  if ((r.out || '').includes('trusted=')) {
    MACH.add.trusted = true;
    document.getElementById('add-auth').style.display = 'block';
    document.getElementById('add-scan-out').textContent = 'host key trusted.';
  }
});
document.getElementById('add-pubkey').addEventListener('click', async () => {
  const r = await pcRemote({ op: 'pubkey' });
  const el = document.getElementById('add-pubkey-out');
  el.style.display = 'block';
  el.textContent = (r.out || '').trim() +
    '\n\nCopy this key into ~/.ssh/authorized_keys on the PC, or use password below.';
});
document.getElementById('add-keyinst').addEventListener('click', async () => {
  const pw = document.getElementById('add-pass').value;
  const out = document.getElementById('add-scan-out');
  if (!pw) { out.textContent = 'enter the remote password first.'; return; }
  out.textContent = 'installing key…';
  const r = await pcRemote({ op: 'key-install', ...addHost(), user: addField('add-user'), password: pw });
  document.getElementById('add-pass').value = '';
  out.textContent = (r.out || '').includes('key_installed')
    ? 'key installed — passwordless ssh now works.'
    : 'failed: ' + (r.out || 'auth refused').trim().slice(0, 120);
});
document.getElementById('add-probe').addEventListener('click', async () => {
  const out = document.getElementById('add-probe-out');
  document.getElementById('add-scan-out').textContent = 'probing…';
  const pw = document.getElementById('add-pass').value;
  const r = await pcRemote({ op: 'probe', ...addHost(), user: addField('add-user'),
    password: pw, pc: addField('add-id') });
  document.getElementById('add-pass').value = '';
  document.getElementById('add-scan-out').textContent =
    (r.out || '').includes('os_id=') ? 'probe ok — review below, then save.' : 'probe failed.';
  out.style.display = 'block';
  out.textContent = r.out || '';
});
document.getElementById('add-save').addEventListener('click', async () => {
  const id = addField('add-id'), name = addField('add-name') || id;
  if (!id) { document.getElementById('add-save-out').textContent = 'identifier required'; return; }
  await pcCmd('PCADD ' + id + '|' + name);
  await pcCmd(`PCMETA ${id}|${addField('add-host')}|-|${addField('add-user')}|${addField('add-port') || '22'}`);
  await pcCmd(`PCSSHOK ${id} 1`);
  document.getElementById('add-save-out').textContent = 'saved';
  document.getElementById('mach-add').style.display = 'none';
  MACH.sel = id; refreshPcs();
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
