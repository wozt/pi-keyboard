/* test_patchbay_js — non-régression des transformations de coordonnées
 * et de la sélection du patchbay. Le script navigateur est chargé dans
 * un contexte vm avec un DOM minimal simulé.
 * run: node tests/unit/test_patchbay_js.mjs */
import { readFileSync } from 'node:fs';
import vm from 'node:vm';

let checks = 0, fails = 0;
const CK = (cond, msg) => { checks++; if (!cond) { fails++; console.log('FAIL ' + checks + ': ' + msg); } };

/* ---------- DOM minimal ---------- */
function fakeEl(tag = 'div') {
  return {
    tagName: tag, children: [], dataset: {}, style: { setProperty() {}, cssText: '' },
    _cls: new Set(),
    classList: {
      add(c) { this._e._cls.add(c); }, remove(c) { this._e._cls.delete(c); },
      toggle(c, on) { on ? this._e._cls.add(c) : this._e._cls.delete(c); },
      contains(c) { return this._e._cls.has(c); }, _e: null,
    },
    get className() { return [...this._cls].join(' '); },
    set className(v) { this._cls = new Set(String(v).split(/\s+/).filter(Boolean)); },
    setAttribute(k, v) { this.dataset[k] = v; this['attr_' + k] = v; },
    addEventListener() {}, appendChild(c) { this.children.push(c); },
    querySelectorAll() { return []; }, querySelector() { return null; },
    closest() { return null; },
    getBoundingClientRect() { return { left: 100, top: 50, width: 800, height: 600 }; },
    set innerHTML(v) { this._html = v; }, get innerHTML() { return this._html || ''; },
    set textContent(v) { this._txt = v; }, get textContent() { return this._txt || ''; },
  };
}
const canvasEl = fakeEl();
canvasEl.getBoundingClientRect = () => ({ left: 100, top: 50, width: 800, height: 600 });
const viewEl = fakeEl(), svgEl = fakeEl(), inspEl = fakeEl(), toastEl = fakeEl();
const byId = { 'pb-canvas': canvasEl, 'pb-view': viewEl, 'pb-svg': svgEl,
               'pb-inspector': inspEl, 'pb-toast': toastEl, 'pb-node-layer': fakeEl() };

const svgPaths = [];   /* chemins créés via createElementNS */
const listeners = {};

const sandbox = {
  document: {
    getElementById: id => byId[id] || null,
    createElement: () => fakeEl(),
    createElementNS: (ns, tag) => { const e = fakeEl(tag); e.isSvg = true; svgPaths.push(e); return e; },
    querySelectorAll: () => [],
    body: {},
  },
  localStorage: { getItem: () => null, setItem() {} },
  addEventListener: (t, fn) => { (listeners[t] ||= []).push(fn); },
  removeEventListener() {},
  requestAnimationFrame: fn => { sandbox.__raf = fn; return 1; },
  api: async () => ({ reply: 'OK' }),
  console, setTimeout, clearTimeout,
};
vm.createContext(sandbox);
const src = readFileSync(new URL('../../zero/web/static/patchbay.js', import.meta.url), 'utf8');
const { PB, pbToGraph, pbPortPos, pbPathD, pbCableDown, pbCableById,
        pbScheduleCables, pbUpdateCables } = vm.runInContext(
  src + '\n;({PB,pbToGraph,pbPortPos,pbPathD,pbCableDown,pbCableById,pbScheduleCables,pbUpdateCables})',
  sandbox);

/* ---------- transformations de coordonnées ---------- */
PB.pan = [10, 20]; PB.zoom = 1;
let g = pbToGraph({ clientX: 110, clientY: 70 });
CK(g[0] === 0 && g[1] === 0, 'canvas corner = origine graphe');
PB.pan = [10, 20]; PB.zoom = 2;
g = pbToGraph({ clientX: 110, clientY: 70 });
CK(g[0] === 0 && g[1] === 0, 'corner stable sous zoom');
g = pbToGraph({ clientX: 310, clientY: 270 });
CK(Math.abs(g[0] - 100) < 1e-9 && Math.abs(g[1] - 100) < 1e-9, 'zoom divisé dans la conversion');

/* ---------- ports : position = noeud + offset ---------- */
PB.pos = { 'agg:a': [300, 200] };
PB.portNode = { 'agin:a': 'agg:a' };
PB.portOff = { 'agin:a': [-9, 40] };
const pp = pbPortPos('agin:a');
CK(pp[0] === 291 && pp[1] === 240, 'port = pos noeud + offset local');
CK(pbPortPos('inconnu') === null, 'port inconnu → null');

/* ---------- chemin bézier ---------- */
const d = pbPathD([0, 0], [200, 100]);
CK(/^M 0 0 C 65 0, 135 100, 200 100$/.test(d), 'bezier horizontal attendu');

/* ---------- câbles : suivi en temps réel ---------- */
PB.cables = [{
  id: 'a.udp>pc1', kind: 'output',
  segs: [
    { el: fakeEl(), from: 'aggout:a', to: 'tin:udp' },
    { el: fakeEl(), from: 'tout:udp', to: 'pcin:p1' },
  ],
}];
PB.portNode['aggout:a'] = 'agg:a'; PB.portOff['aggout:a'] = [200, 40];
PB.portNode['tin:udp'] = 'tr:udp'; PB.portOff['tin:udp'] = [0, 30];
PB.portNode['tout:udp'] = 'tr:udp'; PB.portOff['tout:udp'] = [170, 30];
PB.portNode['pcin:p1'] = 'pc:p1'; PB.portOff['pcin:p1'] = [0, 30];
PB.pos['tr:udp'] = [600, 100]; PB.pos['pc:p1'] = [900, 100];
pbUpdateCables();
CK(PB.cables[0].segs[0].el.attr_d === 'M 500 240 C 565 240, 535 130, 600 130',
   'segment 1 suit les ports');
CK(PB.cables[0].segs[1].el.attr_d === 'M 770 130 C 835 130, 835 130, 900 130',
   'segment 2 suit les ports');
/* déplacement du noeud → mise à jour via rAF sans reconstruire le DOM */
PB.pos['pc:p1'] = [950, 300];
pbScheduleCables();
CK(typeof sandbox.__raf === 'function', 'mise à jour planifiée via rAF');
sandbox.__raf();
CK(PB.cables[0].segs[1].el.attr_d === 'M 770 130 C 835 130, 885 330, 950 330',
   'câble suit le déplacement du noeud');
/* le deuxième segment seul bouge : les autres noeuds ne sont pas touchés */
CK(PB.cables[0].segs[0].el.attr_d === 'M 500 240 C 565 240, 535 130, 600 130',
   'déplacement local, autre segment inchangé');

/* ---------- sélection : clic / ctrl+clic ---------- */
const evClick = (ctrl = false) => ({ stopPropagation() {}, button: 0, ctrlKey: ctrl, metaKey: false });
PB.selCables.clear();
pbCableDown(evClick(), 'c1');
CK(PB.selCables.has('c1') && PB.selCables.size === 1, 'clic sélectionne');
pbCableDown(evClick(), 'c2');
CK(!PB.selCables.has('c1') && PB.selCables.has('c2'), 'clic simple remplace la sélection');
pbCableDown(evClick(true), 'c1');
CK(PB.selCables.has('c1') && PB.selCables.has('c2'), 'ctrl+clic ajoute');
pbCableDown(evClick(true), 'c1');
CK(!PB.selCables.has('c1') && PB.selCables.has('c2'), 'ctrl+clic retire');

console.log(`${checks} verifications, ${fails} echecs`);
process.exit(fails ? 1 : 0);
