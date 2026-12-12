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
    err.textContent = 'serveur injoignable';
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
    if (nw !== conf) { err.textContent = 'la confirmation ne correspond pas'; return; }
  }
  if (nw.length < 4) { err.textContent = 'mot de passe trop court (min 4)'; return; }
  const r = await api('/api/password', { json: { current: cur, new: nw } });
  if (r.error) { err.textContent = r.error; return; }
  // password changed: the bearer credential is now invalid, force re-login
  logout();
  document.getElementById('login-error').textContent = 'mot de passe changé — reconnectez-vous';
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
    const s = document.getElementById('tab-' + btn.dataset.tab);
    if (s) s.scrollIntoView({ behavior: 'smooth', block: 'start' });
  });
});

function transportState(st) {
  const t = [];
  t.push(['USB (filaire)', 'opérationnel']);
  t.push(['UDP via Zero', st.udp_enabled === '1' ? 'opérationnel' : 'désactivé']);
  t.push(['Wi-Fi Pico', 'indisponible']);
  t.push(['Bluetooth', 'indisponible']);
  return t;
}

async function refresh() {
  let st;
  try {
    st = await api('/api/status');
  } catch (e) {
    document.getElementById('conn').textContent = 'hors ligne';
    document.getElementById('conn').className = 'pill pill-bad';
    return;
  }
  const conn = document.getElementById('conn');
  const ok = st._daemon === 'ok';
  conn.textContent = ok ? 'daemon connecté' : 'daemon hors ligne';
  conn.className = 'pill ' + (ok ? 'pill-ok' : 'pill-bad');

  const cards = [
    ['Mode actif', st.mode || '?'],
    ['Événements', st.events ?? '?'],
    ['Rapports émis', st.reports ?? '?'],
    ['Entrées grabées', st.inputs ?? '?'],
    ['Octets UART', st.uart_bytes ?? '?'],
    ['Erreurs écriture UART', st.uart_write_errors ?? '0'],
    ['Switchs de mode', st.mode_switches ?? '0'],
    ['Raccourcis déclenchés', st.shortcuts ?? '0'],
    ['Uptime daemon (s)', st.uptime_s ?? '?'],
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
  document.querySelector('#dash-inputs tbody').innerHTML = devRows.length
    ? devRows.map(x => `<tr><td colspan="2">${x}</td></tr>`).join('')
    : '<tr><td colspan="2">aucun détail</td></tr>';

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
      return `<tr><td>${k}</td><td>${parts[1]}</td><td>${parts[2] === '1' ? 'souris' : 'clavier'}</td><td>${parts[3]}</td><td>${parts[4]}</td></tr>`;
    }).join('');

  // modes tab
  document.getElementById('cur-mode').textContent = st.mode || '?';
  document.querySelectorAll('.mode-btn').forEach(b =>
    b.classList.toggle('active', b.dataset.mode === st.mode));

  // network stats
  const nstats = [];
  Object.keys(st).filter(k => k.startsWith('udp_target')).forEach(k => nstats.push([k, st[k]]));
  nstats.push(['udp_enabled', st.udp_enabled ?? '?']);
  document.querySelector('#net-stats tbody').innerHTML = nstats.map(([k, v]) =>
    `<tr><td>${k}</td><td>${v}</td></tr>`).join('');
}

async function refreshConfig() {
  const cfg = await api('/api/config');
  document.getElementById('sc-wired').value = cfg.shortcut_wired || '';
  document.getElementById('sc-wireless').value = cfg.shortcut_wireless || '';
  document.getElementById('sc-both').value = cfg.shortcut_both || '';
  document.getElementById('sc-cycle').value = cfg.shortcut_cycle || '';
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

// modes
document.querySelectorAll('.mode-btn').forEach(btn => {
  btn.addEventListener('click', async () => {
    const r = await api('/api/mode', { json: { mode: btn.dataset.mode } });
    if (r.error) alert('Erreur: ' + r.error);
    refresh();
  });
});

// shortcuts save
document.getElementById('sc-save').addEventListener('click', async () => {
  const r = await api('/api/config', { json: {
    shortcut_wired: document.getElementById('sc-wired').value,
    shortcut_wireless: document.getElementById('sc-wireless').value,
    shortcut_both: document.getElementById('sc-both').value,
    shortcut_cycle: document.getElementById('sc-cycle').value,
    shortcuts_enabled: document.getElementById('sc-enabled').value,
  }});
  document.getElementById('sc-result').textContent = Object.values(r).every(v => v === 'OK') ? 'enregistré' : JSON.stringify(r);
});

document.getElementById('sc-defaults').addEventListener('click', async () => {
  const r = await api('/api/config', { json: {
    shortcut_wired: 'pause+1', shortcut_wireless: 'pause+2',
    shortcut_both: 'pause+3', shortcut_cycle: 'pause+0',
  }});
  document.getElementById('sc-result').textContent = 'valeurs par défaut restaurées';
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
  if (nw !== conf) { el.textContent = 'la confirmation ne correspond pas'; return; }
  if (nw.length < 4) { el.textContent = 'mot de passe trop court (min 4)'; return; }
  const r = await api('/api/password', { json: { current: cur, new: nw } });
  if (r.error) { el.textContent = r.error; return; }
  logout();
  document.getElementById('login-error').textContent = 'mot de passe changé — reconnectez-vous';
});
document.getElementById('adm-restart').addEventListener('click', async () => {
  const r = await api('/api/daemon/restart', { json: {} });
  document.getElementById('adm-restart-result').textContent = r.result || r.error || '';
});
document.getElementById('fw-upload').addEventListener('click', async () => {
  const f = document.getElementById('fw-file').files[0];
  if (!f) return alert('choisir un fichier .bin');
  const buf = await f.arrayBuffer();
  const r = await fetch('/api/pico/update', { method: 'POST', headers: authHeaders(), body: buf });
  const j = await r.json();
  if (j.error) return alert(j.error);
  const el = document.getElementById('fw-progress');
  const iv = setInterval(async () => {
    const st = await api('/api/update-status');
    el.textContent = 'progression: ' + st.progress + '%\n' + (st.log || '').slice(-1500) + '\nrésultat: ' + (st.result || 'en cours');
    if (!st.running) clearInterval(iv);
  }, 800);
});

boot();
setInterval(() => {
  if (document.getElementById('screen-app').style.display !== 'none') refresh();
}, 2500);
setInterval(() => {
  if (document.getElementById('screen-app').style.display !== 'none') refreshLogs();
}, 8000);

/* ---------- PC & routage multi-transports ---------- */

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

/* libellés et couleurs d'état unifiés — même langage partout */
function statePill(state) {
  const map = {
    active:    ['actif', 'pill-active'],
    proven:    ['prouvé', 'pill-proven'],
    available: ['disponible', 'pill-available'],
    degraded:  ['dégradé', 'pill-degraded'],
    error:     ['erreur', 'pill-error'],
    disabled:  ['désactivé', 'pill-dim'],
  };
  const [label, cls] = map[state] || ['inconnu', 'pill-dim'];
  return `<span class="pill ${cls}">${label}</span>`;
}

async function refreshPcs() {
  const r = await api('/api/pcs');
  const list = document.getElementById('pcs-list');
  if (!list) return;
  list.innerHTML = '';
  if (!r.raw) {
    document.getElementById('pcs-routemode').textContent = 'daemon hors ligne';
    return;
  }
  const d = parsePcs(r.raw);
  document.getElementById('pcs-routemode').textContent = d.routemode === 'broadcast' ? 'diffusion multi-pc' : 'pc actif unique';
  document.getElementById('pcs-active').textContent = d.activepc || '(aucun)';

  for (const pc of d.pcs) {
    const card = document.createElement('div');
    card.className = 'pc-card' + (pc.cur !== -1 ? ' current' : '');

    const badges =
      (pc.usb ? '<span class="pill pill-available">usb ici</span>' : '') +
      (pc.cur !== -1 ? '<span class="pill pill-active">en cours d\'utilisation</span>' : '') +
      (pc.broadcast ? '<span class="pill pill-proven">diffusion</span>' : '');

    const epsHtml = pc.eps.length ? pc.eps.map(e => {
      const state = !e.enabled ? 'disabled' : e.state;
      const isCur = pc.cur === e.idx;
      return `<div class="tp-row">` +
        `<span class="tp-type">${e.type}</span>` +
        `<span class="tp-target">${e.target}</span>` +
        (isCur ? '<span class="pill pill-active">← transport actif</span>' : statePill(state)) +
        `<span class="tp-ctrl">` +
        `<button class="mini" title="monter la préférence" data-unprio="${pc.id}|${e.idx}|${Math.max(0, e.subprio - 8)}">+prio</button>` +
        `<button class="mini" title="baisser la préférence" data-prio="${pc.id}|${e.idx}|${e.subprio + 8}">−prio</button>` +
        `<button class="mini" data-eptoggle="${pc.id}|${e.idx}|${e.enabled ? 0 : 1}">${e.enabled ? 'désactiver' : 'activer'}</button>` +
        `</span></div>`;
    }).join('') : '<div class="hint">aucun transport configuré — ajoutez un endpoint udp ci-dessous</div>';

    card.innerHTML =
      `<div class="pc-head"><b>${pc.name}</b><small>${pc.id}</small>${badges}` +
      `<span class="pc-actions">` +
      `<button class="mini" data-activate="${pc.id}">pc actif</button>` +
      `<button class="mini" data-usb="${pc.id}">usb ici</button>` +
      `<button class="mini danger" data-del="${pc.id}">supprimer</button>` +
      `</span></div>` +
      epsHtml +
      `<div class="pc-foot">` +
      `<input placeholder="ip:port" data-udpinput="${pc.id}">` +
      `<button class="mini" data-udpadd="${pc.id}">+ endpoint udp</button>` +
      `<label><input type="checkbox" data-bcast="${pc.id}" ${pc.broadcast ? 'checked' : ''}> inclure en diffusion</label>` +
      `</div>`;
    list.appendChild(card);
  }

  /* actions */
  list.querySelectorAll('[data-activate]').forEach(b => b.addEventListener('click', async () => {
    await pcCmd('PCACTIVE ' + b.dataset.activate); refreshPcs();
  }));
  list.querySelectorAll('[data-del]').forEach(b => b.addEventListener('click', async () => {
    if (!confirm('supprimer le pc ' + b.dataset.del + ' ?')) return;
    await pcCmd('PCDEL ' + b.dataset.del); refreshPcs();
  }));
  list.querySelectorAll('[data-usb]').forEach(b => b.addEventListener('click', async () => {
    await pcCmd('PCUSB ' + b.dataset.usb); refreshPcs();
  }));
  list.querySelectorAll('[data-udpadd]').forEach(b => b.addEventListener('click', async () => {
    const inp = list.querySelector(`[data-udpinput="${b.dataset.udpadd}"]`);
    if (!inp.value) return;
    await pcCmd('PCUDPADD ' + b.dataset.udpadd + '|' + inp.value); refreshPcs();
  }));
  list.querySelectorAll('[data-prio]').forEach(b => b.addEventListener('click', async () => {
    await pcCmd('PCSUBPRIO ' + b.dataset.prio); refreshPcs();
  }));
  list.querySelectorAll('[data-unprio]').forEach(b => b.addEventListener('click', async () => {
    await pcCmd('PCSUBPRIO ' + b.dataset.unprio); refreshPcs();
  }));
  list.querySelectorAll('[data-eptoggle]').forEach(b => b.addEventListener('click', async () => {
    await pcCmd('PCENABLE ' + b.dataset.eptoggle); refreshPcs();
  }));
  list.querySelectorAll('[data-bcast]').forEach(b => b.addEventListener('change', async () => {
    await pcCmd('PCBROADCAST ' + b.dataset.bcast + ' ' + (b.checked ? '1' : '0')); refreshPcs();
  }));

  /* état bluetooth dérivé des endpoints bt-zero du pclist */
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
      epEl.textContent = 'aucun';
      hostEl.textContent = 'non';
      if (svcPill) { svcPill.textContent = 'aucun endpoint'; svcPill.className = 'pill pill-dim'; }
    } else {
      epEl.textContent = btEps.map(e => `${e.target} [${e.state}]`).join(', ');
      hostEl.textContent = live ? `oui — ${live.target}` : 'non';
      if (svcPill) { svcPill.textContent = live ? 'connecté' : 'en écoute'; svcPill.className = 'pill ' + (live ? 'pill-active' : 'pill-available'); }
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
document.getElementById('rm-single').addEventListener('click', async () => {
  await pcCmd('ROUTEMODE single'); refreshPcs();
});
document.getElementById('rm-broadcast').addEventListener('click', async () => {
  await pcCmd('ROUTEMODE broadcast'); refreshPcs();
});
document.querySelector('[data-tab="pcs"]').addEventListener('click', refreshPcs);

/* ---------- bluetooth ---------- */
let btWindowTimer = null;
const btPairBtn = document.getElementById('bt-pair');
if (btPairBtn) btPairBtn.addEventListener('click', async () => {
  const r = await api('/api/pc-cmd', { json: { cmd: 'BTPAIR' } });
  const w = document.getElementById('bt-window');
  const reply = (r.reply || '').split('\n')[0];
  if (reply.startsWith('ERR')) { w.textContent = 'erreur : ' + reply; return; }
  let left = 60;
  w.textContent = `fenêtre ouverte — ${left}s restantes`;
  if (btWindowTimer) clearInterval(btWindowTimer);
  btWindowTimer = setInterval(() => {
    left--;
    if (left <= 0) { clearInterval(btWindowTimer); w.textContent = 'fenêtre refermée'; return; }
    w.textContent = `fenêtre ouverte — ${left}s restantes`;
  }, 1000);
});


/* ---------- transports réels dans la section modes ----------
 * usb filaire / udp zero / bluetooth zero avec leurs états effectifs,
 * udp pico / usbip / bt pico honnêtement marqués non implémentés */
function renderTransportCards(d) {
  const box = document.getElementById('tp-cards');
  if (!box) return;
  const cards = [];
  const usbOk = d.usbHealthy === '1';
  const usbActive = d.pcs.some(pc => pc.cur === -2);
  cards.push({
    name: 'USB filaire (Pico)', state: usbActive ? 'active' : usbOk ? 'available' : 'error',
    detail: usbOk ? 'liaison uart opérationnelle' : 'liaison uart en défaut', cur: usbActive,
  });
  const udp = [], bt = [], udpPico = [];
  for (const pc of d.pcs) for (const e of pc.eps) {
    const isCur = pc.cur === e.idx;
    if (e.type === 'udp-zero') udp.push({ ...e, isCur, pc: pc.id });
    if (e.type === 'bt-zero') bt.push({ ...e, isCur, pc: pc.id });
    if (e.type === 'udp-pico') udpPico.push({ ...e, isCur, pc: pc.id });
  }
  const bestUdp = udp.find(e => e.isCur) || udp[0];
  cards.push(bestUdp ? {
    name: 'UDP Zero', state: bestUdp.isCur ? 'active' : !bestUdp.enabled ? 'disabled' : bestUdp.state,
    detail: bestUdp.target + (udp.length > 1 ? ` (+${udp.length - 1})` : ''), cur: bestUdp.isCur,
  } : { name: 'UDP Zero', state: 'disabled', detail: 'aucun endpoint configuré' });
  const bestBt = bt.find(e => e.isCur) || bt[0];
  cards.push(bestBt ? {
    name: 'Bluetooth Zero', state: bestBt.isCur ? 'active' : !bestBt.enabled ? 'disabled' : bestBt.state,
    detail: bestBt.target, cur: bestBt.isCur,
  } : { name: 'Bluetooth Zero', state: 'disabled', detail: 'aucun endpoint — voir section bluetooth' });
  const wst = window._picoWifi || {};
  const bestUp = udpPico.find(e => e.isCur) || udpPico[0];
  cards.push(bestUp ? {
    name: 'UDP Pico', state: bestUp.isCur ? 'active' : !bestUp.enabled ? 'disabled' : bestUp.state,
    detail: bestUp.target + (wst.state === 'up' ? ` — wifi ${wst.ip || ''}` : ' — wifi ' + (wst.state || 'inconnu')),
    cur: bestUp.isCur,
  } : {
    name: 'UDP Pico',
    state: wst.state === 'up' ? 'available' : 'disabled',
    detail: udpPico.length === 0 && wst.state === 'up' ? 'wifi connecté — aucun endpoint configuré'
      : 'aucun endpoint — voir section wi-fi pico',
    ni: wst.state !== 'up',
  });
  for (const ni of ['USB/IP', 'Bluetooth Pico'])
    cards.push({ name: ni, state: 'disabled', detail: 'non implémenté', ni: true });
  const lbl = { active: 'actif', proven: 'prouvé', available: 'disponible', degraded: 'dégradé', error: 'erreur', disabled: 'non implémenté' };
  box.innerHTML = cards.map(c =>
    `<div class="tp-card${c.cur ? ' active-tp' : ''}"><h3>${c.name}` +
    `<span class="pill pill-${c.state === 'active' ? 'active' : c.state === 'proven' ? 'proven' : c.state === 'available' ? 'available' : c.state === 'degraded' ? 'degraded' : c.state === 'error' ? 'error' : 'dim'}">${c.ni ? 'non implémenté' : (lbl[c.state] || c.state)}</span></h3>` +
    `<div class="detail">${c.detail}</div></div>`).join('');
}

async function refreshTransports() {
  const [r, w] = await Promise.all([api('/api/pcs'), api('/api/picowifi')]);
  if (w && w.state) window._picoWifi = w;
  if (!r.raw) { renderPicoWifi(); return; }
  renderTransportCards(parsePcs(r.raw));
  renderPicoWifi();
}

/* section wi-fi pico — état réel + contrôles */
function renderPicoWifi() {
  const box = document.getElementById('picowifi-body');
  if (!box) return;
  const w = window._picoWifi || {};
  const stLbl = { up: ['connecté', 'proven'], connecting: ['connexion…', 'available'],
    down: ['déconnecté', 'degraded'], error: ['erreur', 'error'], off: ['désactivé', 'dim'] };
  const [txt, cls] = stLbl[w.state] || ['inconnu', 'dim'];
  const rows = [
    ['état du lien', `<span class="pill pill-${cls}">${txt}</span>`],
  ];
  if (w.state === 'up') {
    rows.push(['adresse ip', w.ip || '—']);
    rows.push(['signal', (w.rssi || '?') + ' dBm']);
    rows.push(['paquets émis', String(w.tx || 0)]);
    rows.push(['pertes', `anneau ${w.drop_ring || 0} · lien ${w.drop_link || 0} · erreurs ${w.errors || 0}`]);
    rows.push(['reconnexions', String(w.reconnects || 0)]);
  }
  box.innerHTML = rows.map(([k, v]) =>
    `<div class="kv"><span class="k">${k}</span><span class="v">${v}</span></div>`).join('');
}

window.picoWifiCtrl = async (on) => {
  await api('/api/pc-cmd', { method: 'POST', body: JSON.stringify({ cmd: 'PICOWIFICTRL ' + (on ? '1' : '0') }) });
  setTimeout(refreshTransports, 800);
};
window.picoWifiProvision = async () => {
  const ssid = document.getElementById('pw-ssid').value.trim();
  const pass = document.getElementById('pw-pass').value;
  const msg = document.getElementById('pw-msg');
  if (!ssid) { msg.textContent = 'ssid requis'; return; }
  const r = await api('/api/picowifi', { method: 'POST', body: JSON.stringify({ ssid, pass }) });
  msg.textContent = r && r.ok ? 'configuration poussée — connexion en cours…' : 'échec de la configuration';
  if (r && r.ok) { document.getElementById('pw-pass').value = ''; setTimeout(refreshTransports, 1500); }
};
setInterval(refreshTransports, 5000);
document.querySelector('[data-tab="modes"]').addEventListener('click', refreshTransports);
refreshTransports();
