/* patchbay — graphe de routage usb/hid façon qpwgraph.
 * données : /api/graph (pkmodel côté daemon — source de vérité unique).
 * liaisons : /api/link {op: validate|add|del} — la matrice de capacités
 * est appliquée côté daemon ; ici on ne fait que refléter les refus. */

const PB = {
  data: null,            // dernier /api/graph
  pos: {},               // positions persistées {nodeId: [x,y]}
  zoom: 1, pan: [0, 0],
  pending: [],           // demi-liaisons {fn, transport}
  dragCable: null,       // {from:[x,y], src: portDesc}
  selLink: null,
  selNode: null,
};

const PB_COLORS = {
  'usb-pico': '#4ecb8d', 'udp-zero': '#6ea8fe', 'bt-zero': '#b48efe',
  'usbip-virt': '#e0a64e', 'usbip-real': '#e06c6c',
};
const PKFN_ORDER = ['keyboard','mouse','consumer','gamepad','joystick','wheel','tablet'];
const PKFN_LABEL = { keyboard:'clavier', mouse:'souris', consumer:'multimédia',
  gamepad:'manette', joystick:'joystick', wheel:'volant', tablet:'tablette' };
const TR_LABEL = { 'usb-pico':'USB HID — Pico', 'udp-zero':'UDP — Zero',
  'usbip-virt':'USB/IP virtuel', 'bt-zero':'Bluetooth — Zero', 'usbip-real':'USB/IP réel' };
const DEV_ICON = { hid:'⌨', composite:'⌨', hub:'⎇', storage:'▣', video:'◉',
  audio:'♪', printer:'⎙', serial:'⇋', net:'⇄', proprietary:'⚙', other:'?' };

function pbLoad() {
  try { PB.pos = JSON.parse(localStorage.getItem('pk-graph-pos') || '{}');
        PB.zoom = +(localStorage.getItem('pk-graph-zoom') || '1');
        PB.pan = JSON.parse(localStorage.getItem('pk-graph-pan') || '[0,0]'); }
  catch (e) { PB.pos = {}; }
}
function pbSave() {
  localStorage.setItem('pk-graph-pos', JSON.stringify(PB.pos));
  localStorage.setItem('pk-graph-zoom', String(PB.zoom));
  localStorage.setItem('pk-graph-pan', JSON.stringify(PB.pan));
}

/* ---------- coordonnées ---------- */
function pbVPT() {   // viewport transform sur le contenu
  const v = document.getElementById('pb-view');
  if (v) v.style.transform = `translate(${PB.pan[0]}px,${PB.pan[1]}px) scale(${PB.zoom})`;
}
function pbToGraph(ev) {
  const c = document.getElementById('pb-canvas').getBoundingClientRect();
  return [(ev.clientX - c.left - PB.pan[0]) / PB.zoom,
          (ev.clientY - c.top - PB.pan[1]) / PB.zoom];
}

/* ---------- compatibilité (matrice caps renvoyée par le daemon) ---------- */
function pbFnSupport(kind, tr) {
  const fi = PKFN_ORDER.indexOf(kind);
  const ti = ['usb-pico','udp-zero','usbip-virt','bt-zero','usbip-real'].indexOf(tr);
  if (!PB.data || !PB.data.caps || fi < 0 || ti < 0) return 0;
  return PB.data.caps.fn[fi][ti];
}
function pbDevSupport(cls, tr) {
  const ci = ['hid','composite','hub','storage','video','audio','printer','serial','net','proprietary','other'].indexOf(cls);
  const ti = ['usb-pico','udp-zero','usbip-virt','bt-zero','usbip-real'].indexOf(tr);
  if (!PB.data || !PB.data.caps || ci < 0 || ti < 0) return 0;
  return PB.data.caps.dev[ci][ti];
}
const PKS_NAME = ['non pris en charge','prévu','expérimental','implémenté','testé'];

/* ---------- rendu ---------- */
function pbNodePos(id, defX, defY) {
  if (!PB.pos[id]) PB.pos[id] = [defX, defY];
  return PB.pos[id];
}

function pbRender() {
  const d = PB.data;
  const view = document.getElementById('pb-view');
  const svg = document.getElementById('pb-svg');
  if (!view || !d) return;
  document.getElementById('pb-node-layer').innerHTML = '';
  svg.innerHTML = '';
  if (d._daemon === 'offline' || d.error) {
    document.getElementById('pb-inspector').innerHTML =
      `<h3>daemon hors ligne</h3><p class="hint">le graphe se remplira quand pkdaemon répondra.</p>`;
    return;
  }

  /* colonnes : périphériques | transports | pc */
  const layer = document.getElementById('pb-node-layer');
  const portPts = {};   // portKey -> [x,y] centre du port dans le graphe

  const mkNode = (id, x, y, w, cls, inner) => {
    const el = document.createElement('div');
    el.className = 'pb-node ' + cls;
    el.style.cssText = `left:${x}px;top:${y}px;width:${w}px`;
    el.dataset.nid = id;
    el.innerHTML = inner;
    layer.appendChild(el);
    el.querySelectorAll('.pb-port').forEach(p => {
      p.addEventListener('pointerdown', ev => pbPortDown(ev, p, el));
      p.addEventListener('pointerenter', () => p.classList.add('hot'));
      p.addEventListener('pointerleave', () => p.classList.remove('hot'));
    });
    el.addEventListener('pointerdown', ev => {
      if (ev.target.closest('.pb-port')) return;
      PB.selNode = id; pbShowInspector();
      pbNodeDrag(ev, el);
    });
    return el;
  };

  /* --- périphériques (gauche) : ports de sortie sur le bord droit --- */
  let y = 24;
  d.devices.forEach(dev => {
    const [x, ny] = pbNodePos('dev:' + dev.id, 24, y);
    const fnRows = dev.fns.map(f =>
      `<div class="pb-row"><span class="pb-fn">${PKFN_LABEL[f.kind] || f.kind}</span>` +
      `<span class="pb-port out" data-port="fn:${f.id}" data-kind="${f.kind}" title="${f.kind}"></span></div>`
    ).join('');
    const rawRow = dev.cls === 'hub' ? '' :
      `<div class="pb-row"><span class="pb-fn">usb brut</span>` +
      `<span class="pb-port out raw" data-port="dev:${dev.id}" data-cls="${dev.cls}" title="export usb/ip réel"></span></div>`;
    const badges =
      (dev.captured ? '<span class="pill pill-available">capturé</span>' : '') +
      (dev.mounted ? '<span class="pill pill-degraded">monté</span>' : '') +
      (!dev.connected ? '<span class="pill pill-dim">absent</span>' : '');
    mkNode('dev:' + dev.id, x, ny, 190, 'pb-dev',
      `<div class="pb-title">${DEV_ICON[dev.cls] || '?'} ${esc(dev.name)} ${badges}</div>` +
      `<div class="pb-sub">${dev.vid}:${dev.pid} · ${dev.busid} · ${dev.cls}</div>` +
      fnRows + rawRow);
    y = ny + 62 + 24 * (dev.fns.length + (dev.cls === 'hub' ? 0 : 1));
  });

  /* --- transports (centre) --- */
  y = 40;
  d.transports.forEach(tr => {
    const [x, ny] = pbNodePos('tr:' + tr.id, 430, y);
    mkNode('tr:' + tr.id, x, ny, 170, 'pb-tr',
      `<div class="pb-title" style="border-left:3px solid ${PB_COLORS[tr.id]};padding-left:8px">${TR_LABEL[tr.id] || tr.id}</div>` +
      `<div class="pb-sub">${tr.available ? 'disponible' : 'indisponible'}</div>` +
      `<div class="pb-row"><span class="pb-port in" data-port="tin:${tr.id}" title="entrée"></span>` +
      `<span class="pb-fn">entrée</span>` +
      `<span class="pb-port out" data-port="tout:${tr.id}" title="sortie"></span></div>`);
    y = ny + 110;
  });

  /* --- pc (droite) --- */
  y = 24;
  const rpcs = (d.router && d.router.pcs) || [];
  d.pcs.forEach(pc => {
    const [x, ny] = pbNodePos('pc:' + pc.id, 830, y);
    const rp = rpcs.find(r => r.id === pc.id) || {};
    const eps = (rp.eps || []).map(e =>
      `<div class="pb-sub">${['usb','udp','usbip','bt'][e.t] || e.t} → ${esc(e.target)} ` +
      `${e.en ? (rp.cur === e.idx ? '<b class="pb-live">● actif</b>' : 'activé') : '<i>désactivé</i>'}</div>`).join('');
    mkNode('pc:' + pc.id, x, ny, 200, 'pb-pc',
      `<div class="pb-title">▣ ${esc(pc.name)}</div>` +
      `<div class="pb-sub">${pc.id}${rp.usb_owner ? ' · usb ici' : ''}${rp.cur === -2 ? ' · usb actif' : ''}</div>` +
      eps +
      `<div class="pb-row"><span class="pb-port in" data-port="pcin:${pc.id}" title="entrée"></span>` +
      `<span class="pb-fn">entrée</span></div>`);
    y = ny + 96 + 18 * (rp.eps || []).length;
  });

  /* mesurer les positions réelles des ports après insertion */
  const cRect = document.getElementById('pb-canvas').getBoundingClientRect();
  document.querySelectorAll('.pb-port').forEach(p => {
    const r = p.getBoundingClientRect();
    portPts[p.dataset.port] = [
      (r.left + r.width / 2 - cRect.left - PB.pan[0]) / PB.zoom,
      (r.top + r.height / 2 - cRect.top - PB.pan[1]) / PB.zoom];
  });

  /* --- câbles : une liaison = chemin fn → tr-in → tr-out → pc --- */
  d.links.forEach(l => {
    const a = portPts['fn:' + l.src] || portPts['dev:' + l.src];
    const bi = portPts['tin:' + l.transport], bo = portPts['tout:' + l.transport];
    const c = portPts['pcin:' + l.pc];
    if (!a || !bi || !bo || !c) return;
    const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
    path.setAttribute('d',
      `M ${a[0]} ${a[1]} C ${a[0] + 60} ${a[1]}, ${bi[0] - 60} ${bi[1]}, ${bi[0]} ${bi[1]} ` +
      `L ${bo[0]} ${bo[1]} ` +
      `C ${bo[0] + 60} ${bo[1]}, ${c[0] - 60} ${c[1]}, ${c[0]} ${c[1]}`);
    path.setAttribute('class', 'pb-cable' + (l.active ? ' live' : '') + (l.backup ? ' backup' : ''));
    path.setAttribute('stroke', PB_COLORS[l.transport] || '#888');
    path.dataset.lid = l.id;
    path.addEventListener('pointerdown', ev => {
      ev.stopPropagation();
      PB.selLink = l; PB.selNode = null; pbShowInspector();
    });
    svg.appendChild(path);
  });

  /* demi-liaisons en attente (pointillés) */
  PB.pending.forEach(p => {
    const a = portPts['fn:' + p.fn] || portPts['dev:' + p.fn];
    const b = portPts['tin:' + p.transport];
    if (!a || !b) return;
    const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
    path.setAttribute('d', `M ${a[0]} ${a[1]} C ${a[0]+60} ${a[1]}, ${b[0]-60} ${b[1]}, ${b[0]} ${b[1]}`);
    path.setAttribute('class', 'pb-cable pending');
    path.setAttribute('stroke', PB_COLORS[p.transport] || '#888');
    svg.appendChild(path);
  });

  /* câble en cours de tracé */
  if (PB.dragCable) {
    const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
    const [ax, ay] = PB.dragCable.from, [bx, by] = PB.dragCable.to;
    path.setAttribute('d', `M ${ax} ${ay} C ${ax + 60} ${ay}, ${bx - 60} ${by}, ${bx} ${by}`);
    path.setAttribute('class', 'pb-cable dragging');
    path.setAttribute('stroke', '#d6dbe4');
    svg.appendChild(path);
  }
  pbVPT();
}

function esc(s) { const d = document.createElement('i'); d.textContent = s || ''; return d.innerHTML; }

/* ---------- interactions ---------- */
function pbNodeDrag(ev, el) {
  ev.preventDefault();
  const id = el.dataset.nid;
  const start = pbToGraph(ev), orig = PB.pos[id].slice();
  const move = e2 => {
    const g = pbToGraph(e2);
    PB.pos[id] = [orig[0] + g[0] - start[0], orig[1] + g[1] - start[1]];
    el.style.left = PB.pos[id][0] + 'px'; el.style.top = PB.pos[id][1] + 'px';
    pbRedrawCables();
  };
  const up = () => {
    window.removeEventListener('pointermove', move);
    window.removeEventListener('pointerup', up);
    pbSave(); pbRender();
  };
  window.addEventListener('pointermove', move);
  window.addEventListener('pointerup', up);
}

function pbRedrawCables() {
  /* re-mesure rapide : re-render complet (graphes petits) */
  pbRender();
}

function pbPortDesc(p) {
  const key = p.dataset.port;
  if (key.startsWith('fn:'))  return { kind: 'fn',  fn: key.slice(3), kindName: p.dataset.kind };
  if (key.startsWith('dev:')) return { kind: 'dev', dev: key.slice(4), cls: p.dataset.cls };
  if (key.startsWith('tin:')) return { kind: 'tin', tr: key.slice(4) };
  if (key.startsWith('tout:')) return { kind: 'tout', tr: key.slice(5) };
  if (key.startsWith('pcin:')) return { kind: 'pcin', pc: key.slice(5) };
  return null;
}

function pbPortDown(ev, p, el) {
  ev.stopPropagation(); ev.preventDefault();
  const src = pbPortDesc(p);
  const rect = document.getElementById('pb-canvas').getBoundingClientRect();
  const r = p.getBoundingClientRect();
  PB.dragCable = {
    from: [(r.left + r.width / 2 - rect.left - PB.pan[0]) / PB.zoom,
           (r.top + r.height / 2 - rect.top - PB.pan[1]) / PB.zoom],
    to: pbToGraph(ev), src,
  };
  const move = e2 => { PB.dragCable.to = pbToGraph(e2); pbRender(); };
  const up = e2 => {
    window.removeEventListener('pointermove', move);
    window.removeEventListener('pointerup', up);
    const t = document.elementFromPoint(e2.clientX, e2.clientY);
    const target = t && t.classList.contains('pb-port') ? pbPortDesc(t) : null;
    pbDrop(PB.dragCable.src, target);
    PB.dragCable = null;
    pbRender();
  };
  window.addEventListener('pointermove', move);
  window.addEventListener('pointerup', up);
}

async function pbDrop(src, dst) {
  if (!dst) return;
  const s = src.kind, t = dst.kind;
  /* fonction/device → entrée transport : demi-liaison */
  if ((s === 'fn' || s === 'dev') && t === 'tin') {
    /* usb/ip réel exporte le périphérique entier : port brut requis.
     * les transports logiques n'acceptent que des fonctions hid. */
    if (dst.tr === 'usbip-real' && s !== 'dev') {
      pbToast('usb/ip réel exporte le périphérique entier — utilisez le port « usb brut »');
      return;
    }
    if (dst.tr !== 'usbip-real' && s !== 'fn') {
      pbToast('un transport logique ne route que des fonctions hid');
      return;
    }
    const support = s === 'fn' ? pbFnSupport(src.kindName, dst.tr)
                               : pbDevSupport(src.cls, dst.tr);
    if (support < 3) {
      pbToast(`refusé : ${PKS_NAME[support]} — la matrice n'autorise pas ce transport`);
      return;
    }
    PB.pending = PB.pending.filter(p => !(p.fn === (src.fn || src.dev) && p.transport === dst.tr));
    PB.pending.push({ fn: src.fn || src.dev, transport: dst.tr, dev: src.dev });
    pbToast('demi-liaison posée — reliez la sortie du transport à un pc');
    return;
  }
  /* sortie transport → entrée pc : complète les demi-liaisons */
  if (s === 'tout' && t === 'pcin') {
    const halves = PB.pending.filter(p => p.transport === src.tr);
    if (!halves.length) {
      pbToast('aucune demi-liaison sur ce transport — tirez d\'abord un port fonction');
      return;
    }
    for (const h of halves) await pbLink('add', h.fn, h.transport, dst.pc);
    PB.pending = PB.pending.filter(p => p.transport !== src.tr);
    pbRefresh();
    return;
  }
  /* raccourci : fonction → pc direct = choisir le transport à l'inspecteur */
  if ((s === 'fn' || s === 'dev') && t === 'pcin') {
    PB.selNode = null; PB.selLink = null;
    pbShowInspector({ quick: { src, pc: dst.pc } });
    return;
  }
  pbToast('ports incompatibles');
}

/* cible proposée par défaut pour un transport vers un pc :
 * endpoint existant → config udp_target → "id:7210" pour udp,
 * vide pour bt (adresse à saisir), sans objet pour usbip. */
function pbDefaultTarget(transport, pc) {
  const d = PB.data;
  const rp = (d && d.router && d.router.pcs || []).find(x => x.id === pc);
  if (rp) {
    const want = transport === 'udp-zero' ? 1 : transport === 'bt-zero' ? 3 : -1;
    const ep = (rp.eps || []).find(e => e.t === want && e.target);
    if (ep) return ep.target;
  }
  if (transport === 'udp-zero')
    return (PB.cfg && PB.cfg.udp_target) || pc + ':7210';
  return '';
}

async function pbLink(op, src, transport, pc, target, backup) {
  const r = await api('/api/link', { json: { op, src, transport, pc,
    target: target || '', backup: backup ? '1' : '0' } });
  const reply = (r.reply || '').trim();
  if (op === 'add') {
    if (reply.startsWith('ERR')) {
      if (/target requis/.test(reply)) {
        pbShowTargetForm(src, transport, pc);
      } else {
        pbToast('refusé : ' + reply.slice(4));
      }
    } else pbToast('liaison créée');
  }
  return r;
}

/* formulaire inspecteur : cible nécessaire pour créer l'endpoint —
 * pré-rempli avec la meilleure valeur connue. */
function pbShowTargetForm(src, transport, pc) {
  const el = document.getElementById('pb-inspector');
  const def = pbDefaultTarget(transport, pc);
  const kind = transport === 'udp-zero' ? 'cible udp (ip:port)'
             : transport === 'bt-zero' ? 'adresse bluetooth du pc'
             : 'cible';
  el.innerHTML = `<h3>endpoint requis</h3>
    <p>liaison <b>${esc(src)}</b> → <b>${TR_LABEL[transport]}</b> → <b>${esc(pc)}</b></p>
    <p class="hint">ce pc n'a pas encore d'endpoint ${TR_LABEL[transport]} — indiquez la cible :</p>
    <input id="pb-target-in" size="26" value="${esc(def)}" placeholder="${kind}">
    <button id="pb-target-ok" class="action">créer la liaison</button>`;
  el.querySelector('#pb-target-ok').addEventListener('click', async () => {
    const v = el.querySelector('#pb-target-in').value.trim();
    if (!v) return;
    const r = await pbLink('add', src, transport, pc, v);
    const rep = (r && r.reply || '');
    if (rep.startsWith('ERR')) pbToast('refusé : ' + rep.slice(4));
    pbRefresh();
  });
}

/* ---------- inspecteur ---------- */
function pbShowInspector(extra) {
  const el = document.getElementById('pb-inspector');
  const d = PB.data;
  if (extra && extra.quick) {
    const { src, pc } = extra.quick;
    const trs = ['usb-pico','udp-zero','bt-zero','usbip-virt','usbip-real'];
    el.innerHTML = `<h3>nouvelle liaison</h3>
      <p>${esc(src.fn || src.dev)} → ${TR_LABEL ? '' : ''}${esc(pc)}</p>
      <p class="hint">choisir le transport :</p>` +
      trs.map(tr => {
        const sup = src.kind === 'fn' ? pbFnSupport(src.kindName, tr) : pbDevSupport(src.cls, tr);
        const ok = sup >= 3;
        return `<button class="pb-tr-pick" data-tr="${tr}" ${ok ? '' : 'disabled'}>
          <span class="dot" style="background:${PB_COLORS[tr]}"></span>${TR_LABEL[tr]}
          <small>${PKS_NAME[sup]}</small></button>`;
      }).join('');
    el.querySelectorAll('.pb-tr-pick:not([disabled])').forEach(b =>
      b.addEventListener('click', async () => {
        const v = await api('/api/link', { json: { op: 'validate',
          src: src.fn || src.dev, transport: b.dataset.tr, pc } });
        const rep = (v.reply || '');
        if (rep.includes('rc=0') || rep.includes('rc=1')) {
          await pbLink('add', src.fn || src.dev, b.dataset.tr, pc);
          pbRefresh();
        } else {
          const m = rep.match(/reason=(.*)/);
          pbToast('refusé : ' + (m ? m[1] : rep));
        }
      }));
    return;
  }
  if (PB.selLink) {
    const l = PB.selLink;
    el.innerHTML = `<h3>liaison</h3>
      <div class="kv"><span class="k">source</span><span class="v">${esc(l.src)}</span></div>
      <div class="kv"><span class="k">transport</span><span class="v">${TR_LABEL[l.transport] || l.transport}</span></div>
      <div class="kv"><span class="k">pc</span><span class="v">${esc(l.pc)}</span></div>
      <div class="kv"><span class="k">cible</span><span class="v">${esc(l.target || '—')}</span></div>
      <div class="kv"><span class="k">état</span><span class="v">${l.active ? 'transporte le flux' : (l.backup ? 'en réserve' : 'configurée')}</span></div>
      <button id="pb-link-del" class="action danger">supprimer la liaison</button>`;
    el.querySelector('#pb-link-del').addEventListener('click', async () => {
      await api('/api/link', { json: { op: 'del', src: l.src, transport: l.transport, pc: l.pc } });
      PB.selLink = null; pbRefresh();
    });
    return;
  }
  if (PB.selNode) {
    const [kind, id] = PB.selNode.split(':', 2);
    if (kind === 'dev') {
      const dv = d.devices.find(x => x.id === id);
      if (!dv) return;
      el.innerHTML = `<h3>périphérique</h3>
        <div class="kv"><span class="k">nom</span><span class="v">${esc(dv.name)}</span></div>
        <div class="kv"><span class="k">identité</span><span class="v">${esc(dv.id)}</span></div>
        <div class="kv"><span class="k">busid</span><span class="v">${esc(dv.busid)}</span></div>
        <div class="kv"><span class="k">classe</span><span class="v">${dv.cls}</span></div>
        <div class="kv"><span class="k">vid:pid</span><span class="v">${dv.vid}:${dv.pid}</span></div>
        <div class="kv"><span class="k">capture</span><span class="v">${dv.captured ? 'active' : 'non'}</span></div>
        <div class="kv"><span class="k">usb/ip</span><span class="v">${dv.usbip}</span></div>
        ${dv.mounted ? '<div class="kv"><span class="k">volumes</span><span class="v">montés — export interdit</span></div>' : ''}
        <p class="hint">ports : ${dv.fns.map(f => PKFN_LABEL[f.kind] || f.kind).join(', ') || 'aucune fonction hid'} + usb brut</p>`;
    } else if (kind === 'tr') {
      const tr = d.transports.find(x => x.id === id);
      el.innerHTML = `<h3>transport</h3>
        <div class="kv"><span class="k">nom</span><span class="v">${TR_LABEL[id] || id}</span></div>
        <div class="kv"><span class="k">état</span><span class="v">${tr && tr.available ? 'disponible' : 'indisponible'}</span></div>
        <div class="kv"><span class="k">liaisons</span><span class="v">${d.links.filter(l => l.transport === id).length}</span></div>
        <div class="kv"><span class="k">demi-liaisons</span><span class="v">${PB.pending.filter(p => p.transport === id).length}</span></div>`;
    } else if (kind === 'pc') {
      const pc = d.pcs.find(x => x.id === id);
      const rp = (d.router && d.router.pcs || []).find(x => x.id === id) || {};
      el.innerHTML = `<h3>pc</h3>
        <div class="kv"><span class="k">nom</span><span class="v">${esc(pc ? pc.name : id)}</span></div>
        <div class="kv"><span class="k">id</span><span class="v">${id}</span></div>
        <div class="kv"><span class="k">usb ici</span><span class="v">${rp.usb_owner ? 'oui' : 'non'}</span></div>
        <div class="kv"><span class="k">endpoints</span><span class="v">${(rp.eps || []).map(e => `${['usb','udp','usbip','bt'][e.t]}:${e.en ? 'on' : 'off'}`).join(', ') || 'aucun'}</span></div>`;
    }
    return;
  }
  el.innerHTML = `<h3>patchbay</h3>
    <p class="hint">tirez un port de sortie (fonction ou usb brut) vers l'entrée d'un transport, puis la sortie du transport vers un pc.</p>
    <p class="hint">cliquez une boîte ou un câble pour l'inspecter. molette = zoom, fond = déplacer.</p>`;
}

function pbToast(msg) {
  const t = document.getElementById('pb-toast');
  t.textContent = msg;
  t.classList.add('show');
  clearTimeout(pbToast._h);
  pbToast._h = setTimeout(() => t.classList.remove('show'), 4200);
}

/* ---------- refresh ---------- */
async function pbRefresh() {
  try { PB.data = await api('/api/graph'); } catch (e) { PB.data = { error: 'offline' }; }
  pbRender();
  if (!PB.selLink && !PB.selNode) pbShowInspector();
}

function pbInit() {
  pbLoad();
  api('/api/config').then(c => { PB.cfg = c; }).catch(() => {});
  const cv = document.getElementById('pb-canvas');
  cv.addEventListener('wheel', ev => {
    ev.preventDefault();
    const g = pbToGraph(ev);
    const nz = Math.min(2.5, Math.max(0.4, PB.zoom * (ev.deltaY < 0 ? 1.1 : 0.9)));
    /* zoom centré curseur : pan' = cursor - g*nz */
    PB.pan[0] = (ev.clientX - cv.getBoundingClientRect().left) - g[0] * nz;
    PB.pan[1] = (ev.clientY - cv.getBoundingClientRect().top) - g[1] * nz;
    PB.zoom = nz; pbSave(); pbVPT(); pbRender();
  }, { passive: false });
  cv.addEventListener('pointerdown', ev => {
    if (ev.target.closest('.pb-node') || ev.target.closest('.pb-cable')) return;
    PB.selNode = null; PB.selLink = null; pbShowInspector();
    const start = [ev.clientX, ev.clientY], orig = PB.pan.slice();
    const move = e2 => {
      PB.pan = [orig[0] + e2.clientX - start[0], orig[1] + e2.clientY - start[1]];
      pbVPT();
    };
    const up = () => {
      window.removeEventListener('pointermove', move);
      window.removeEventListener('pointerup', up);
      pbSave(); pbRender();
    };
    window.addEventListener('pointermove', move);
    window.addEventListener('pointerup', up);
  });
  document.getElementById('pb-fit').addEventListener('click', () => {
    PB.zoom = 1; PB.pan = [0, 0]; pbSave(); pbRender();
  });
  document.getElementById('pb-reset').addEventListener('click', () => {
    PB.pos = {}; PB.zoom = 1; PB.pan = [0, 0]; pbSave(); pbRender();
  });
  pbRefresh();
}
