/* Patchbay: hardware → aggregator → transport → PC.
 * The graph is the source of truth: every displayed cable maps to a
 * persisted link, and deleting it changes the real routing. */
const PB = {
  data: null, pos: {}, zoom: 1, pan: [0, 0],
  pending: null,            /* 2-gesture creation: {agg, transport} */
  dragCable: null,          /* new cable being dragged */
  selNode: null,            /* inspected node */
  selCables: new Set(),     /* selected cable ids */
  portNode: {}, portOff: {},/* port -> node + local offset (graph coords) */
  cables: [],               /* svg paths {id,segs:[{el,from,to}]} */
  raf: 0, space: false,
};
const PB_COLORS = {'usb-pico':'#4ecb8d','udp-zero':'#6ea8fe','bt-zero':'#b48efe','usbip-virt':'#e0a64e','usbip-real':'#e06c6c'};
const PKFN_LABEL = {keyboard:'keyboard',mouse:'mouse',consumer:'multimedia',gamepad:'gamepad',joystick:'joystick',wheel:'wheel',tablet:'tablet'};
const TR_LABEL = {'usb-pico':'USB HID — Pico','udp-zero':'UDP — Zero','usbip-virt':'USB/IP virtual','bt-zero':'Bluetooth — Zero','usbip-real':'USB/IP real'};
const DEV_ICON = {hid:'⌨',composite:'⌨',hub:'⎇',storage:'▣',video:'◉',audio:'♪',printer:'⎙',serial:'⇋',net:'⇄',proprietary:'⚙',other:'?'};
const LSTATUS = {active:['active','active'],fallback:['active','fallback'],standby:['idle','standby'],unavailable:['down','unavailable']};

function esc(s){const e=document.createElement('i');e.textContent=s||'';return e.innerHTML}
function pbLoad(){try{PB.pos=JSON.parse(localStorage.getItem('pk-graph-pos')||'{}');PB.zoom=+localStorage.getItem('pk-graph-zoom')||1;PB.pan=JSON.parse(localStorage.getItem('pk-graph-pan')||'[0,0]')}catch(_){ }}
function pbSave(){localStorage.setItem('pk-graph-pos',JSON.stringify(PB.pos));localStorage.setItem('pk-graph-zoom',PB.zoom);localStorage.setItem('pk-graph-pan',JSON.stringify(PB.pan))}
function pbVPT(){const e=document.getElementById('pb-view');if(e)e.style.transform=`translate(${PB.pan[0]}px,${PB.pan[1]}px) scale(${PB.zoom})`}
function pbToGraph(e){const r=document.getElementById('pb-canvas').getBoundingClientRect();return[(e.clientX-r.left-PB.pan[0])/PB.zoom,(e.clientY-r.top-PB.pan[1])/PB.zoom]}
function pbNodePos(id,x,y){if(!PB.pos[id])PB.pos[id]=[x,y];return PB.pos[id]}
function pbFunction(id){for(const d of(PB.data?.devices||[])){const f=(d.fns||[]).find(x=>x.id===id);if(f)return{...f,device:d}}return null}

/* ---------- geometry: ports + cables in graph coordinates ---------- */

function pbPathD(a,b){return`M ${a[0]} ${a[1]} C ${a[0]+65} ${a[1]}, ${b[0]-65} ${b[1]}, ${b[0]} ${b[1]}`}
function pbPortPos(key){const n=PB.portNode[key],o=PB.portOff[key];if(!n||!o)return null;const p=PB.pos[n];return p?[p[0]+o[0],p[1]+o[1]]:null}
function pbMeasurePorts(){
  PB.portNode={};PB.portOff={};
  /* measure the real rendered center (includes translateY, borders,
   * paddings) — converted to graph coords then to a node-relative
   * offset so cables follow the node during a drag without re-measuring */
  pbVPT();/* the view must carry the current transform before measuring */
  const vr=document.getElementById('pb-view').getBoundingClientRect();
  document.querySelectorAll('#pb-node-layer .pb-port').forEach(p=>{
    const node=p.closest('.pb-node');if(!node)return;
    const nid=node.dataset.nid,np=PB.pos[nid];if(!np)return;
    const r=p.getBoundingClientRect();
    PB.portNode[p.dataset.port]=nid;
    PB.portOff[p.dataset.port]=[
      (r.left+r.width/2-vr.left)/PB.zoom-np[0],
      (r.top+r.height/2-vr.top)/PB.zoom-np[1]];
  });
}
function pbScheduleCables(){if(!PB.raf)PB.raf=requestAnimationFrame(()=>{PB.raf=0;pbUpdateCables()})}
function pbUpdateCables(){
  for(const c of PB.cables)
    for(const s of c.segs){
      const a=pbPortPos(s.from),b=pbPortPos(s.to);
      s.el.setAttribute('d',(a&&b)?pbPathD(a,b):'');
    }
  for(const t of PB.tempCables||[]){
    const a=typeof t.from==='string'?pbPortPos(t.from):t.from;
    const b=typeof t.to==='string'?pbPortPos(t.to):t.to;
    if(a&&b)t.el.setAttribute('d',pbPathD(a,b));else t.el.setAttribute('d','');
  }
  const r=PB.rubber;
  if(r)r.el.setAttribute('d',`M ${r.x0} ${r.y0} h ${r.x1-r.x0} v ${r.y1-r.y0} h ${r.x0-r.x1} Z`);
}

/* ---------- rendering ---------- */

function pbCableStatus(link){
  const st=LSTATUS[link.status||'standby']||LSTATUS.standby;
  return{cls:st[0]+(link.backup?' backup':''),label:st[1]+(link.backup?' (backup)':'')};
}

function pbRender(){
  const d=PB.data,layer=document.getElementById('pb-node-layer'),svg=document.getElementById('pb-svg');
  if(!d||!layer)return;
  layer.innerHTML='';svg.innerHTML='';PB.cables=[];PB.tempCables=[];
  if(d._daemon==='offline'||d.error){
    document.getElementById('pb-inspector').innerHTML='<h3>daemon offline</h3><p class="hint">The graph will be available once pkdaemon responds.</p>';return;
  }
  const mk=(id,x,y,w,cls,html)=>{
    const e=document.createElement('div');
    e.className='pb-node '+cls;
    e.style.cssText=`left:${x}px;top:${y}px;width:${w}px`;
    e.dataset.nid=id;e.innerHTML=html;layer.appendChild(e);
    e.querySelectorAll('.pb-port').forEach(p=>p.addEventListener('pointerdown',ev=>pbPortDown(ev,p)));
    e.addEventListener('pointerdown',ev=>{if(ev.target.closest('.pb-port'))return;pbNodeDown(ev,e)});
  };
  /* explicitly wired functions stay visible even when non-primary
   * (the wildcard does not reveal an auxiliary function) */
  PB.linkedFns=new Set();
  (d.aggregators||[]).forEach(a=>(a.inputs||[]).forEach(i=>{if(i!=='*')PB.linkedFns.add(i)}));
  const fnVisible=f=>f.primary!==0||PB.linkedFns.has(f.id);

  /* ---------- runtime highlighting ----------
   * green : full path physical device → fn → agg → transport →
   *         selected pc (active_pc from the daemon — real state)
   * yellow: the transport actually emitting right now (link status
   *         active/fallback on the selected path) — wins over green
   * grey  : configured but unusable (link unavailable) */
  const selPc=(d.router&&d.router.active_pc)||'';
  PB.selPc=selPc;
  const selLinks=(d.links||[]).filter(l=>l.pc===selPc);
  const selAggs=new Set(selLinks.map(l=>l.src));
  const liveTr=new Set(selLinks.filter(l=>l.status==='active'||l.status==='fallback')
                               .map(l=>l.transport));
  const selTr=new Set(selLinks.filter(l=>l.status!=='unavailable').map(l=>l.transport));
  const aggHasTr=(aid,trs)=>trs.has(aid);
  const devInPath=dev=>(dev.fns||[]).some(f=>{
    for(const a of(d.aggregators||[])){
      if(!selAggs.has(a.id))continue;
      if((a.inputs||[]).includes('*')||(a.inputs||[]).includes(f.id))return true;
    }return false;});
  const fnInPath=(dev,f)=>devInPath(dev)&&((d.aggregators||[]).some(a=>
    selAggs.has(a.id)&&((a.inputs||[]).includes('*')||(a.inputs||[]).includes(f.id))));
  let y=24;
  (d.devices||[]).forEach(dev=>{
    if(dev.cls==='hub')return;  /* hubs never shown — not routable */
    const[x,ny]=pbNodePos('dev:'+dev.id,24,y);
    const shown=(dev.fns||[]).filter(fnVisible),hidden=(dev.fns||[]).length-shown.length;
    const fns=shown.map(f=>`<div class="pb-row"><span class="pb-fn">${PKFN_LABEL[f.kind]||f.kind}</span><span class="pb-port out" data-port="fn:${f.id}"></span></div>`).join('');
    const aux=hidden?`<div class="pb-sub">+${hidden} hidden non-primary function${hidden>1?'s':''}</div>`:'';
    const raw=`<div class="pb-row"><span class="pb-fn">raw usb</span><span class="pb-port out raw" data-port="dev:${dev.id}"></span></div>`;
    /* unreadable serial ids: display vid:pid instead */
    const idLabel=dev.id.startsWith('s:')&&dev.vid?`${dev.vid}:${dev.pid}`:dev.id;
    mk('dev:'+dev.id,x,ny,205,'pb-dev'+(devInPath(dev)?' hl-sel':''),
      `<div class="pb-title">${DEV_ICON[dev.cls]||'?'} ${esc(dev.name)}</div><div class="pb-sub">${esc(idLabel)} · ${dev.cls}</div>${fns}${aux}${raw}`);
    y=ny+70+24*(shown.length+1+(hidden?1:0));
  });
  y=24;
  (d.aggregators||[]).forEach(a=>{
    const[x,ny]=pbNodePos('agg:'+a.id,330,y);
    /* one input port per declared input — every cable lands on ITS
     * point; the "+ input" row accepts new inputs.
     * rows sorted by kind (keyboard first) so cables don't cross;
     * the anchor remains the input's real index */
    const rank=inp=>inp==='*'?9:{keyboard:0,mouse:1,consumer:2}[((pbFunction(inp)||{}).kind)]??3;
    const ordered=(a.inputs||[]).map((inp,k)=>({inp,k})).sort((x,y)=>rank(x.inp)-rank(y.inp)||x.k-y.k);
    const rows=ordered.map(({inp,k})=>{
      const lbl=inp==='*'?'all (wildcard)':((pbFunction(inp)||{}).kind?PKFN_LABEL[pbFunction(inp).kind]:inp);
      const key=inp==='*'?'*':'i'+k;
      return`<div class="pb-row"><span class="pb-port in" data-port="agin:${a.id}@${key}"></span><span class="pb-fn">${esc(lbl)}</span></div>`;
    }).join('')||'<div class="pb-row"><span class="pb-fn pb-dim">no input</span></div>';
    const addRow=`<div class="pb-row"><span class="pb-port in add" data-port="agin:${a.id}@+"></span><span class="pb-fn pb-dim">+ input</span></div>`;
    mk('agg:'+a.id,x,ny,215,'pb-agg'+(selAggs.has(a.id)?' hl-sel':''),
      `<div class="pb-title">▦ ${esc(a.name)}</div><div class="pb-sub">${a.profile}</div>`+
      rows+addRow+
      `<div class="pb-row right"><span class="pb-fn">logical HID output</span><span class="pb-port out" data-port="aggout:${a.id}"></span></div>`+
      `<div class="pb-live">engine</div>`);
    y=ny+84+24*((a.inputs||[]).length+2);
  });
  y=40;
  (d.transports||[]).forEach(t=>{
    const[x,ny]=pbNodePos('tr:'+t.id,640,y);
    const trCls=liveTr.has(t.id)?' hl-live':selTr.has(t.id)?' hl-sel':(t.available?'':' hl-off');
    mk('tr:'+t.id,x,ny,175,'pb-tr'+trCls,
      `<div class="pb-title" style="border-left:3px solid ${PB_COLORS[t.id]};padding-left:7px">${TR_LABEL[t.id]||t.id}</div>`+
      `<div class="pb-sub">${t.available?'available':'unavailable'}</div>`+
      `<div class="pb-row"><span class="pb-port in" data-port="tin:${t.id}"></span><span class="pb-fn">input</span><span class="pb-port out" data-port="tout:${t.id}"></span></div>`);
    y=ny+110;
  });
  y=24;
  (d.pcs||[]).forEach(pc=>{
    const[x,ny]=pbNodePos('pc:'+pc.id,930,y);
    /* one input port per transport actually usable on this pc.
     * temporarily-unavailable transports stay visible, greyed — their
     * cables survive. not-installed/unsupported transports appear
     * only while a configured link still references them (suspended
     * cable), never as a suggestion. */
    const linkedTr=new Set((d.links||[]).filter(l=>l.pc===pc.id).map(l=>l.transport));
    const caps=pc.caps||{};
    const rows=[];
    for(const tr of['usb-pico','udp-zero','usbip-virt','bt-zero','usbip-real']){
      const c=caps[tr]||{s:'unknown',why:''};
      const usable=['unconfigured','disconnected','available','active'].includes(c.s);
      const show=usable||c.s==='error'||linkedTr.has(tr);
      if(!show)continue;
      const cls=usable?'':' cap-off';
      const why=c.why?` title="${esc(c.why)}"`:'';
      const pill=c.s==='active'?'<span class="pill pill-active">active</span>'
        :c.s==='available'?'<span class="pill pill-available">available</span>'
        :`<span class="pill pill-dim"${why}>${c.s}</span>`;
      rows.push(`<div class="pb-row"${why}><span class="pb-port in${cls}" data-port="pcin:${pc.id}@${tr}"></span><span class="pb-fn">${TR_LABEL[tr]||tr}</span>${pill}</div>`);
    }
    const meta=(pc.addr?' · '+esc(pc.addr):'')+(pc.os?' · '+esc(pc.os):'')+(pc.companion_online?' · ⬤':''  );
    mk('pc:'+pc.id,x,ny,205,'pb-pc'+(pc.id===selPc?' hl-sel':''),
      `<div class="pb-title">▣ ${esc(pc.name)}</div><div class="pb-sub">${esc(pc.id)}${meta}</div>`+
      (rows.join('')||'<div class="pb-row"><span class="pb-fn pb-dim">no transport — probe from Machines</span></div>'));
    y=ny+80+24*rows.length;
  });
  pbMeasurePorts();

  const mkPath=(color,cls,cid)=>{
    const p=document.createElementNS('http://www.w3.org/2000/svg','path');
    p.setAttribute('class','pb-cable '+cls);
    p.setAttribute('stroke',color);
    if(cid){p.dataset.cable=cid;p.addEventListener('pointerdown',ev=>pbCableDown(ev,cid));}
    svg.appendChild(p);return p;
  };
  (d.aggregators||[]).forEach(a=>{
    const ins=a.inputs||[];
    ins.forEach((inp,k)=>{
      if(inp==='*'){
        /* wildcard: one cable per visible function (primary or wired);
         * targeted deletion materializes the rest daemon-side */
        for(const dev of(d.devices||[]))for(const f of(dev.fns||[])){
          if(!fnVisible(f))continue;
          const cid=`in:${a.id}:*:${f.id}`;
          const el=mkPath('#7f95b8','input wild'+(selAggs.has(a.id)?' hl-sel':'')+(PB.selCables.has(cid)?' sel':''),cid);
          PB.cables.push({id:cid,kind:'input',agg:a.id,fnKey:f.id,wild:true,
                          segs:[{el,from:'fn:'+f.id,to:`agin:${a.id}@*`}]});
        }
      }else{
        const cid=`in:${a.id}:${inp}`;
        const el=mkPath('#7f95b8','input'+(selAggs.has(a.id)?' hl-sel':'')+(PB.selCables.has(cid)?' sel':''),cid);
        PB.cables.push({id:cid,kind:'input',agg:a.id,fnKey:inp,wild:false,
                        segs:[{el,from:'fn:'+inp,to:`agin:${a.id}@i${k}`}]});
      }
    });
  });
  (d.links||[]).forEach(l=>{
    const st=pbCableStatus(l);
    const selCls=PB.selCables.has(l.id)?' sel':'';
    const hl=l.status==='unavailable'?' hl-off'
      :l.pc===selPc&&(l.status==='active'||l.status==='fallback')?' hl-live'
      :l.pc===selPc?' hl-sel':'';
    const from=PB.portNode['aggout:'+l.src]?'aggout:'+l.src:(PB.portNode['fn:'+l.src]?'fn:'+l.src:'dev:'+l.src);
    const segs=[];
    const e1=mkPath(PB_COLORS[l.transport]||'#888',st.cls+selCls+hl,l.id);
    segs.push({el:e1,from,to:'tin:'+l.transport});
    const e2=mkPath(PB_COLORS[l.transport]||'#888',st.cls+selCls+hl,l.id);
    segs.push({el:e2,from:'tout:'+l.transport,to:`pcin:${l.pc}@${l.transport}`});
    PB.cables.push({id:l.id,kind:'output',agg:l.src,transport:l.transport,pc:l.pc,
                    status:l.status,backup:l.backup,target:l.target,segs});
  });
  /* temporary cable: being dragged or first half of a pending link */
  if(PB.pending){
    const el=mkPath(PB_COLORS[PB.pending.transport]||'#888','pending','');
    PB.tempCables.push({el,from:'aggout:'+PB.pending.agg,to:'tin:'+PB.pending.transport});
  }
  if(PB.dragCable&&PB.dragCable.el&&!PB.dragCable.el.parentNode){
    /* the drag survives a refresh: reattach the provisional cable */
    svg.appendChild(PB.dragCable.el);
    PB.tempCables.push({el:PB.dragCable.el,from:PB.dragCable.fromKey,to:PB.dragCable.to});
  }
  /* ports: selected pc's reachable ports green; the emitting
   * transport's in/out ports yellow (win over green) */
  document.querySelectorAll('#pb-node-layer .pb-port').forEach(p=>{
    const k=p.dataset.port||'';
    p.classList.remove('hl-sel','hl-live');
    if(k.startsWith('pcin:')&&k.slice(5).split('@')[0]===selPc)p.classList.add('hl-sel');
    if(k.startsWith('tout:')&&selTr.has(k.slice(5)))p.classList.add('hl-sel');
    if((k.startsWith('tout:')||k.startsWith('tin:'))&&liveTr.has(k.slice(5)))p.classList.add('hl-live');
    if(k.startsWith('pcin:')&&liveTr.has(k.split('@')[1]||'')&&k.slice(5).split('@')[0]===selPc)
      p.classList.add('hl-live');
  });
  pbVPT();pbUpdateCables();
  /* don't clobber a form being edited in the inspector */
  const insp=document.getElementById('pb-inspector');
  if(!insp||!insp.contains(document.activeElement))pbShowInspector();
}

/* ---------- node interactions ---------- */

function pbNodeDown(ev,e){
  if(ev.button!==0)return;
  ev.preventDefault();
  const id=e.dataset.nid,s=pbToGraph(ev),o=PB.pos[id].slice();
  let moved=false;
  const move=x=>{
    const g=pbToGraph(x);
    if(!moved&&Math.abs(g[0]-s[0])+Math.abs(g[1]-s[1])<4/PB.zoom)return;
    moved=true;
    PB.pos[id]=[o[0]+g[0]-s[0],o[1]+g[1]-s[1]];
    e.style.left=PB.pos[id][0]+'px';e.style.top=PB.pos[id][1]+'px';
    pbScheduleCables();           /* cables synced on every frame */
  };
  const up=x=>{
    removeEventListener('pointermove',move);removeEventListener('pointerup',up);
    if(!moved){                   /* click without movement → select */
      PB.selNode=id;if(!x.ctrlKey)PB.selCables.clear();
      pbShowInspector();
    }else{pbSave();pbUpdateCables();}
  };
  addEventListener('pointermove',move);addEventListener('pointerup',up);
}

/* ---------- cable selection ---------- */

function pbCableDown(ev,cid){
  ev.stopPropagation();
  if(ev.button!==0)return;
  if(ev.ctrlKey||ev.metaKey){
    if(PB.selCables.has(cid))PB.selCables.delete(cid);else PB.selCables.add(cid);
  }else{
    if(!PB.selCables.has(cid)||PB.selCables.size>1){PB.selCables.clear();PB.selCables.add(cid);}
  }
  PB.selNode=null;pbApplyCableSelection();pbShowInspector();
}
function pbApplyCableSelection(){
  document.querySelectorAll('#pb-svg .pb-cable').forEach(el=>{
    const on=el.dataset.cable&&PB.selCables.has(el.dataset.cable);
    el.classList.toggle('sel',!!on);
  });
}
function pbCableById(cid){return PB.cables.find(c=>c.id===cid)}

/* delete selected cables: backend call → real route disabled → HID
 * states released → config persisted → graph refreshed */
async function pbDeleteSelected(){
  const ids=[...PB.selCables];if(!ids.length)return;
  const live=ids.map(pbCableById).some(c=>c&&(c.status==='active'||c.status==='fallback'));
  if(live&&!confirm(`${ids.length>1?'These links carry':'This link carries'} the live keyboard/mouse stream. Interrupt?`))return;
  let ok=0,fail=0;
  for(const cid of ids){
    const c=pbCableById(cid);if(!c)continue;
    const r=c.kind==='input'
      ?await api('/api/aggregation-link',{json:{op:'input-del',agg:c.agg,fn:c.fnKey}})
      :await api('/api/aggregation-link',{json:{op:'output-del',agg:c.agg,transport:c.transport,pc:c.pc}});
    ((r?.reply||'').startsWith('OK')?ok++:fail++);
  }
  PB.selCables.clear();
  pbToast(fail?`${ok} removed, ${fail} refused`:(ids.length>1?`${ok} links removed`:'link removed'));
  pbRefresh();
}

/* ---------- selection rectangle + panning ---------- */

function pbCanvasDown(e){
  if(e.target.closest('.pb-node')||e.target.closest('.pb-cable')||e.target.closest('.pb-port'))return;
  const pan=e.button===1||e.shiftKey||PB.space;
  if(pan){
    const o=PB.pan.slice(),s=[e.clientX,e.clientY];
    const move=x=>{PB.pan=[o[0]+x.clientX-s[0],o[1]+x.clientY-s[1]];pbVPT()};
    const up=()=>{removeEventListener('pointermove',move);removeEventListener('pointerup',up);pbSave()};
    addEventListener('pointermove',move);addEventListener('pointerup',up);return;
  }
  if(e.button!==0)return;
  /* rubber-band: rectangle in graph coords */
  const g0=pbToGraph(e),svg=document.getElementById('pb-svg');
  const el=document.createElementNS('http://www.w3.org/2000/svg','path');
  el.setAttribute('class','pb-rubber');svg.appendChild(el);
  PB.rubber={x0:g0[0],y0:g0[1],x1:g0[0],y1:g0[1],el,additive:e.ctrlKey||e.metaKey};
  const move=x=>{const g=pbToGraph(x);PB.rubber.x1=g[0];PB.rubber.y1=g[1];pbScheduleCables()};
  const up=()=>{
    removeEventListener('pointermove',move);removeEventListener('pointerup',up);
    const r=PB.rubber;el.remove();PB.rubber=null;
    const rx0=Math.min(r.x0,r.x1),rx1=Math.max(r.x0,r.x1),ry0=Math.min(r.y0,r.y1),ry1=Math.max(r.y0,r.y1);
    const tiny=(rx1-rx0)<3&&(ry1-ry0)<3;
    if(!r.additive)PB.selCables.clear();
    if(!tiny){
      for(const c of PB.cables){
        let hit=false;
        for(const s of c.segs){
          const a=pbPortPos(s.from),b=pbPortPos(s.to);if(!a||!b)continue;
          for(const t of[0,.25,.5,.75,1]){
            const px=a[0]+(b[0]-a[0])*t,py=a[1]+(b[1]-a[1])*t;
            if(px>=rx0&&px<=rx1&&py>=ry0&&py<=ry1){hit=true;break}
          }
          if(hit)break;
        }
        if(hit)PB.selCables.add(c.id);
      }
    }
    PB.selNode=null;pbApplyCableSelection();pbShowInspector();
  };
  addEventListener('pointermove',move);addEventListener('pointerup',up);
}

/* ---------- dragging new cables ---------- */

/* data-port = "kind:id" — the id itself contains ':' (v:pid@bus:fn) */
function pbPort(p){const s=p.dataset.port,i=s.indexOf(':');return{kind:s.slice(0,i),id:s.slice(i+1)}}

/* compatible ports highlighted during a drag — works both ways */
const PB_ACCEPT={
  fn:['agin'],dev:['tin'],agin:['fn'],aggout:['tin'],tin:['aggout'],tout:['pcin'],pcin:['tout'],
};
const PB_IN2OUT={agin:'fn',tin:'aggout',pcin:'tout'}; /* in-kind -> expected out-kind */
function pbHotPorts(kind,on,srcId){
  document.querySelectorAll('#pb-node-layer .pb-port').forEach(p=>{
    const k=pbPort(p).kind;
    let hot=!!on&&(PB_ACCEPT[kind]||[]).includes(k);
    /* a transport output only reaches the pc port of the same transport */
    if(hot&&kind==='tout'&&k==='pcin')
      hot=p.dataset.port.endsWith('@'+srcId);
    p.classList.toggle('hot',hot);
  });
}
/* port nearest to the drop point within a radius (graph coords) */
function pbNearestPort(g,radius){
  let best=null,bd=radius*radius;
  document.querySelectorAll('#pb-node-layer .pb-port').forEach(p=>{
    const o=PB.portOff[p.dataset.port],n=PB.portNode[p.dataset.port];
    if(!o||!n||!PB.pos[n])return;
    const dx=PB.pos[n][0]+o[0]-g[0],dy=PB.pos[n][1]+o[1]-g[1],d=dx*dx+dy*dy;
    if(d<bd){bd=d;best=p}
  });
  return best;
}

function pbPortDown(ev,p){
  ev.preventDefault();ev.stopPropagation();
  const src=pbPort(p);
  /* provisional cable created immediately: visible during the drag */
  const svg=document.getElementById('pb-svg');
  const el=document.createElementNS('http://www.w3.org/2000/svg','path');
  el.setAttribute('class','pb-cable dragging');
  el.setAttribute('stroke',src.kind==='aggout'||src.kind==='tout'?'#4ecb8d':'#7f95b8');
  svg.appendChild(el);
  PB.dragCable={src,fromKey:p.dataset.port,to:pbToGraph(ev),el};
  PB.tempCables.push({el,from:p.dataset.port,to:PB.dragCable.to});
  pbHotPorts(src.kind,true,src.id);
  const move=e=>{
    PB.dragCable.to=pbToGraph(e);
    /* also tracks the nearest port to preview snapping */
    const near=pbNearestPort(PB.dragCable.to,26/PB.zoom+14);
    PB.tempCables[PB.tempCables.length-1].to=near?near.dataset.port:PB.dragCable.to;
    pbScheduleCables();
  };
  const up=e=>{
    removeEventListener('pointermove',move);removeEventListener('pointerup',up);
    const g=pbToGraph(e);
    let t=document.elementFromPoint(e.clientX,e.clientY);
    if(!t||!t.classList.contains('pb-port'))t=pbNearestPort(g,34/PB.zoom+16);
    const dst=t&&t.classList.contains('pb-port')?pbPort(t):null;
    el.remove();
    PB.tempCables=PB.tempCables.filter(x=>x.el!==el);
    pbHotPorts(src.kind,false,src.id);
    PB.dragCable=null;
    pbDrop(src,dst,g);
    pbRender();
  };
  addEventListener('pointermove',move);addEventListener('pointerup',up);
  pbScheduleCables();
}
async function pbDrop(src,dst,g){
  if(!dst){
    if(g)pbToast('Drop on a highlighted port (compatible ports are outlined).');
    return;
  }
  /* reverse drag: from an input port towards an output */
  if(PB_IN2OUT[src.kind]===dst.kind){const t=src;src=dst;dst=t;}
  if(src.kind==='fn'&&dst.kind==='agin'){
    /* port "agin:<agg>@<key>" — the key is just an anchor point */
    const r=await api('/api/aggregation-link',{json:{op:'input-add',agg:dst.id.split('@')[0],fn:src.id}});
    pbReply(r,'input added');pbRefresh();return;
  }
  if(src.kind==='aggout'&&dst.kind==='tin'){
    if(dst.id==='usbip-real')return pbToast('USB/IP real takes a physical device, never an aggregator.');
    PB.pending={agg:src.id,transport:dst.id};
    pbToast('Now wire the transport output to the PC. Esc to cancel.');
    pbRender();return;
  }
  if(src.kind==='tout'&&dst.kind==='pcin'){
    /* dst.id = "<pc>@<transport>" — the port is per-transport */
    const[dpc,dtr]=dst.id.split('@');
    if(dtr!==src.id)return pbToast(`${TR_LABEL[src.id]||src.id} output only reaches a ${TR_LABEL[src.id]||src.id} port.`);
    /* the port must be in a usable state — the daemon validates too */
    const pc=(PB.data.pcs||[]).find(p=>p.id===dpc);
    const cap=(pc?.caps||{})[dtr]||{s:'unknown'};
    if(!['unconfigured','disconnected','available','active'].includes(cap.s))
      return pbToast(`${TR_LABEL[dtr]||dtr} on ${pc?.name||dpc}: ${cap.why||cap.s} — probe/fix it in the Machines tab.`);
    if(!(PB.pending&&PB.pending.transport===src.id))
      return pbToast('First wire an aggregator output to this transport.');
    /* default target: the pc's declared addr or the global udp target */
    const target=src.id==='udp-zero'
      ?(pc?.addr?pc.addr+':7210':(PB.cfg?.udp_target||''))
      :'';
    const r=await api('/api/aggregation-link',{json:{op:'output-add',agg:PB.pending.agg,transport:src.id,pc:dpc,target,backup:'0'}});
    PB.pending=null;pbReply(r,'route enabled');pbRefresh();return;
  }
  if((src.kind==='fn'||src.kind==='dev')&&dst.kind==='tin')
    return pbToast(dst.id==='usbip-real'
      ?'USB/IP real export: backend not integrated yet.'
      :'A function goes through an aggregator first (input port on the left), then the aggregator wires to the transport.');
  if(src.kind==='fn'&&dst.kind==='tin')return;
  if(src.kind==='aggout'&&dst.kind==='pcin')
    return pbToast('An aggregator links to a transport; the transport reaches the PC.');
  if(src.kind==='tout'&&dst.kind==='agin')
    return pbToast('Reversed: data flows hardware → aggregator → transport → PC.');
  pbToast(`Invalid connection: ${src.kind} → ${dst.kind}. Flow: hardware → aggregator → transport → PC.`);
}
function pbReply(r,ok){const s=(r?.reply||'').trim();pbToast(s.startsWith('OK')?ok:'refused: '+(s||'daemon offline'))}

/* ---------- inspector ---------- */

function pbShowAddPc(){
  const e=document.getElementById('pb-inspector');
  e.innerHTML='<h3>Add a PC</h3><p class="hint">No transport will be enabled automatically.</p><input id="pb-pc-name" placeholder="name"><input id="pb-pc-addr" placeholder="IP or DNS (optional)"><input id="pb-pc-os" placeholder="OS (optional)"><button class="action" id="pb-pc-save">Add</button>';
  e.querySelector('#pb-pc-save').onclick=async()=>{
    const r=await api('/api/pc',{json:{name:e.querySelector('#pb-pc-name').value.trim(),addr:e.querySelector('#pb-pc-addr').value.trim(),os:e.querySelector('#pb-pc-os').value.trim()}});
    pbReply(r,'PC added');pbRefresh();
  };
}
function pbSlug(s){return s.toLowerCase().normalize('NFD').replace(/[̀-ͯ]/g,'').replace(/[^a-z0-9]+/g,'-').replace(/^-|-$/g,'').slice(0,45)||'agregateur'}
function pbShowAddAgg(){
  const e=document.getElementById('pb-inspector');
  e.innerHTML='<h3>Add a HID aggregator</h3><p class="hint">Once inputs and an output are wired, its reports are merged in the engine.</p><input id="pb-agg-name" placeholder="name, e.g. Desk"><select id="pb-agg-profile"><option value="hid-composite">HID composite (keyboard, mouse, multimedia)</option><option value="keyboard">keyboard + multimedia</option><option value="mouse">mouse</option></select><button class="action" id="pb-agg-save">Add</button>';
  e.querySelector('#pb-agg-save').onclick=async()=>{
    const name=e.querySelector('#pb-agg-name').value.trim();if(!name)return;
    const r=await api('/api/aggregator',{json:{op:'add',id:pbSlug(name),name,profile:e.querySelector('#pb-agg-profile').value}});
    pbReply(r,'aggregator added');pbRefresh();
  };
}
function pbLinkCard(c,i){
  if(c.kind==='input'){
    const f=pbFunction(c.fnKey);
    return`<div class="pb-card"><b>input</b>
      <div class="kv"><span class="k">source</span><span class="v">${esc(f?(PKFN_LABEL[f.kind]||f.kind):c.fnKey)}</span></div>
      <div class="kv"><span class="k">aggregator</span><span class="v">${esc(c.agg)}</span></div>
      ${c.wild?'<div class="hint">from the wildcard — deleting removes only this</div>':''}
      <button class="action danger" data-delc="${i}">Delete</button></div>`;
  }
  const st=pbCableStatus(c);
  return`<div class="pb-card"><b>link ${esc(c.agg)} → ${TR_LABEL[c.transport]||c.transport} → ${esc(c.pc)}</b>
    <div class="kv"><span class="k">state</span><span class="v">${st.label}</span></div>
    ${c.target?`<div class="kv"><span class="k">target</span><span class="v">${esc(c.target)}</span></div>`:''}
    <button class="action danger" data-delc="${i}">Delete</button></div>`;
}
function pbShowInspector(){
  const e=document.getElementById('pb-inspector'),d=PB.data;
  if(!d||d.error)return;
  const sel=[...PB.selCables].map(pbCableById).filter(Boolean);
  if(sel.length){
    e.innerHTML=`<h3>${sel.length} cable${sel.length>1?'s':''} selected</h3>`+
      sel.map(pbLinkCard).join('')+
      (sel.length>1?`<button class="action danger" id="pb-del-all">Delete all (${sel.length})</button>`:'');
    e.querySelectorAll('[data-delc]').forEach(b=>b.onclick=async()=>{
      const c=sel[+b.dataset.delc];
      PB.selCables=new Set([c.id]);await pbDeleteSelected();
    });
    const all=e.querySelector('#pb-del-all');
    if(all)all.onclick=pbDeleteSelected;
    return;
  }
  if(PB.selNode){
    const[kind,id]=PB.selNode.split(':');
    if(kind==='dev'){
      const x=d.devices.find(v=>v.id===id);
      e.innerHTML=`<h3>physical device</h3><div class="kv"><span class="k">name</span><span class="v">${esc(x.name)}</span></div><div class="kv"><span class="k">identity</span><span class="v">${esc(x.id)}</span></div><p class="hint">Drag a function to an aggregator to route it. "Raw USB" is reserved for USB/IP real.</p>`;
      return;
    }
    if(kind==='agg'){
      const a=(d.aggregators||[]).find(v=>v.id===id);
      const chips=(a.inputs||[]).map(fn=>{
        const lbl=fn==='*'?'all (wildcard)':esc((pbFunction(fn)||{}).kind?(PKFN_LABEL[pbFunction(fn).kind]):fn);
        return`<span class="pb-chip">${lbl}<button data-inpdel="${esc(fn)}">×</button></span>`;
      }).join('')||'<span class="hint">no input — drag a function to the input port</span>';
      /* routing detail: selected pc, selection mode, emitting
       * transport and the standby group — real engine state */
      const myLinks=(d.links||[]).filter(l=>l.src===a.id);
      const pcName=l=>((d.pcs||[]).find(p=>p.id===l.pc)||{}).name||l.pc;
      const live=myLinks.find(l=>l.status==='active'||l.status==='fallback');
      const standbys=myLinks.filter(l=>l!==live);
      const mode=a.sel_mode==='manual'?`manual (${a.manual_tr})`:'auto (usb > udp > usbip > bt)';
      const trRows=standbys.map(l=>{
        const st=pbCableStatus(l);
        return`<div class="kv"><span class="k">${TR_LABEL[l.transport]||l.transport}</span><span class="v">${st.label}</span></div>`;
      }).join('');
      e.innerHTML=`<h3>HID aggregator</h3>
        <div class="kv"><span class="k">name</span><span class="v">${esc(a.name)}</span></div>
        <div class="kv"><span class="k">profile</span><span class="v">${a.profile}</span></div>
        <div class="kv"><span class="k">inputs</span><span class="v">${chips}</span></div>
        <hr>
        <div class="kv"><span class="k">selected pc</span><span class="v">${live?esc(pcName(live)):(PB.selPc||'none')}</span></div>
        <div class="kv"><span class="k">mode</span><span class="v">${mode}</span></div>
        <div class="kv"><span class="k">active transport</span><span class="v">${live?esc(TR_LABEL[live.transport]||live.transport):'none'}</span></div>
        ${standbys.length?`<div class="pb-sub" style="margin-top:4px">failover group:</div>${trRows}`:''}
        <hr>
        <button id="pb-del-agg" class="action danger">Delete aggregator</button>`;
      e.querySelectorAll('[data-inpdel]').forEach(b=>b.onclick=async()=>{
        const r=await api('/api/aggregation-link',{json:{op:'input-del',agg:a.id,fn:b.dataset.inpdel}});
        pbReply(r,'input removed');pbRefresh();
      });
      e.querySelector('#pb-del-agg').onclick=async()=>{
        if(!confirm(`Delete ${a.name} and all its links?`))return;
        const r=await api('/api/aggregator',{json:{op:'del',id:a.id}});
        pbReply(r,'aggregator deleted');PB.selNode=null;pbRefresh();
      };
      return;
    }
    if(kind==='pc'){
      const p=d.pcs.find(v=>v.id===id);
      e.innerHTML=`<h3>target PC</h3><div class="kv"><span class="k">name</span><span class="v">${esc(p.name)}</span></div><div class="kv"><span class="k">identifier</span><span class="v">${esc(p.id)}</span></div><div class="kv"><span class="k">address</span><span class="v">${esc(p.addr||'—')}</span></div><div class="kv"><span class="k">OS</span><span class="v">${esc(p.os||'—')}</span></div><p class="hint">Transports to this PC are wired in the graph.</p>`;
      return;
    }
    if(kind==='tr'){
      e.innerHTML=`<h3>${TR_LABEL[id]||id}</h3><p class="hint">Physical or network transport. Availability reflects real backend state.</p>`;
      return;
    }
  }
  e.innerHTML='<h3>Routing</h3>'+
    '<p class="hint">Every cable is a real route: function → aggregator → transport → PC.</p>'+
    '<p class="hint"><b>Selection</b>: click a cable, Ctrl+click to add, drag on the background for a rectangle. <b>Delete</b> removes cables (real routes). <b>Esc</b> deselects.</p>'+
    '<p class="hint"><b>Pan</b>: middle button or Shift+drag. <b>Zoom</b>: wheel.</p>';
}
function pbToast(s){const e=document.getElementById('pb-toast');e.textContent=s;e.classList.add('show');clearTimeout(pbToast.h);pbToast.h=setTimeout(()=>e.classList.remove('show'),4200)}
async function pbRefresh(){
  try{PB.data=await api('/api/graph')}catch(_){PB.data={error:'offline'}}
  pbRender();
}

/* ---------- init ---------- */

function pbInit(){
  pbLoad();
  api('/api/config').then(c=>{PB.cfg=c}).catch(()=>{});
  const c=document.getElementById('pb-canvas');
  c.addEventListener('wheel',e=>{
    e.preventDefault();
    const g=pbToGraph(e),z=Math.min(2.5,Math.max(.4,PB.zoom*(e.deltaY<0?1.1:.9))),r=c.getBoundingClientRect();
    PB.pan=[e.clientX-r.left-g[0]*z,e.clientY-r.top-g[1]*z];PB.zoom=z;
    pbVPT();pbSave();pbScheduleCables();
  },{passive:false});
  c.addEventListener('pointerdown',pbCanvasDown);
  addEventListener('resize',()=>pbScheduleCables());
  addEventListener('keydown',e=>{
    if(e.code==='Space'&&e.target===document.body)PB.space=true;
    if(e.key==='Escape'){
      if(PB.pending){PB.pending=null;pbRender();}
      PB.selCables.clear();PB.selNode=null;
      pbApplyCableSelection();pbShowInspector();return;
    }
    if((e.key==='Delete'||e.key==='Backspace')){
      const t=e.target;
      if(t&&(t.matches('input,textarea,select')||t.isContentEditable))return;
      if(PB.selCables.size){e.preventDefault();pbDeleteSelected();}
    }
  });
  addEventListener('keyup',e=>{if(e.code==='Space')PB.space=false});
  document.getElementById('pb-fit').onclick=()=>{PB.zoom=1;PB.pan=[0,0];pbVPT();pbSave();pbScheduleCables()};
  document.getElementById('pb-reset').onclick=()=>{PB.pos={};pbSave();pbRender()};
  document.getElementById('pb-add-pc').onclick=pbShowAddPc;
  document.getElementById('pb-add-agg').onclick=pbShowAddAgg;
  pbRefresh();
}
