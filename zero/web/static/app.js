let token = localStorage.getItem('pkweb-token') || '';

function authHeaders() {
  return token ? { 'Authorization': 'Bearer ' + token } : {};
}

async function api(path, opts = {}) {
  opts.headers = Object.assign({}, opts.headers || {}, authHeaders());
  if (opts.json) {
    opts.method = 'POST';
    opts.headers['Content-Type'] = 'application/json';
    opts.body = JSON.stringify(opts.json);
    delete opts.json;
  }
  const r = await fetch(path, opts);
  return r.json();
}

// tabs
document.querySelectorAll('.tab').forEach(btn => {
  btn.addEventListener('click', () => {
    document.querySelectorAll('.tab').forEach(b => b.classList.remove('active'));
    document.querySelectorAll('.pane').forEach(p => p.classList.remove('active'));
    btn.classList.add('active');
    document.getElementById('tab-' + btn.dataset.tab).classList.add('active');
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
document.getElementById('adm-save-token').addEventListener('click', () => {
  token = document.getElementById('adm-token').value;
  localStorage.setItem('pkweb-token', token);
  alert('token mémorisé');
});
document.getElementById('adm-chpass').addEventListener('click', async () => {
  const np = document.getElementById('adm-newpass').value;
  const r = await api('/api/password', { json: { new: np } });
  const el = document.getElementById('adm-chpass-result');
  if (r.error) { el.textContent = 'erreur: ' + r.error; return; }
  token = np;
  localStorage.setItem('pkweb-token', token);
  document.getElementById('adm-token').value = np;
  document.getElementById('adm-newpass').value = '';
  el.textContent = 'mot de passe changé et mémorisé';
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

refresh(); refreshConfig(); refreshLogs();
setInterval(refresh, 2500);
setInterval(refreshLogs, 8000);
