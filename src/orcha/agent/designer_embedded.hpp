//
// designer_embedded.hpp - The workflow designer (docs/wf-visual-designer.md,
// slice D2), served at GET /admin/designer.js and loaded by the admin page
// (dashboard_embedded.hpp), which creates it with window.OrchaDesigner(ui).
// One vanilla script, no build step and no external assets (admin-ui rules);
// never write the sequence )JS" in it.
//

#pragma once

namespace Orcha::Agent {

inline constexpr const char kDesignerJs[] = R"JS(// Orcha workflow designer (docs/wf-visual-designer.md, slice D2): a
// structured editor for the activity tree (commands and blocks, nested),
// with inputs/outputs, server validation pinned to activities and
// completions from the server's scopes. The admin page creates it with its
// own helpers: window.OrchaDesigner(ui). No build step, no external assets.
(function(){
  'use strict';
  const CSS_TEXT = `
    .dz-list { display:flex; flex-direction:column; }
    .dz-card { border:1px solid var(--line); border-radius:8px; background:var(--panel); min-width:0; }
    .dz-card.dz-block { background:var(--bg-sunken); }
    .dz-card.dz-invalid { border-color:var(--err); box-shadow:0 0 0 1px var(--err); }
    .dz-card.dz-is-moving { outline:2px dashed var(--accent); outline-offset:2px; opacity:.75; }
    .dz-hd { display:flex; flex-wrap:wrap; align-items:center; gap:6px 8px; padding:6px 8px; border-bottom:1px solid var(--line); background:var(--panel-2); border-radius:8px 8px 0 0; }
    .dz-hd .n { min-width:22px; height:22px; padding:0 4px; border-radius:6px; background:var(--accent-soft); color:var(--accent); display:inline-grid; place-items:center; font-size:11.5px; font-weight:600; }
    .dz-block > .dz-hd .n { background:var(--panel); color:var(--fg-2); border:1px solid var(--line); }
    .dz-hd .cmd { font-weight:600; font-family:var(--mono); font-size:12.5px; overflow-wrap:anywhere; }
    .dz-hd .dz-kind { font-weight:600; font-size:12.5px; text-transform:uppercase; letter-spacing:.04em; color:var(--fg-2); }
    .dz-hd .dz-desc { font-size:12px; }
    .dz-hd .sp { flex:1; }
    .dz-hd .tag { display:inline-flex; align-items:center; gap:4px; white-space:nowrap; }
    .dz-acts { display:inline-flex; gap:2px; flex-wrap:wrap; }
    .dz-grip { cursor:grab; color:var(--faint); display:inline-flex; touch-action:none; }
    .dz-grip:active { cursor:grabbing; }
    .dz-bd { padding:10px; display:flex; flex-direction:column; gap:8px; min-width:0; }
    .dz-problem { margin:8px 10px 0; padding:8px 10px; border-radius:6px; font-size:12.5px; color:var(--err); border:1px solid var(--err); background:var(--panel); overflow-wrap:anywhere; }
    .dz-card .param { display:grid; grid-template-columns:140px minmax(0,1fr); gap:10px; align-items:start; margin-bottom:0; }
    .dz-card .param .pname { font-size:12.5px; color:var(--fg-2); padding-top:7px; font-family:var(--mono); overflow-wrap:anywhere; }
    .dz-card .param .pname .req { color:var(--err); margin-left:2px; }
    .dz-card .param .pname .opt { color:var(--faint); font-family:var(--font); font-size:11.5px; }
    .dz-card .param .pdesc { font-size:11.5px; color:var(--muted); margin-top:4px; }
    .dz-card .param input[type=checkbox] { margin-top:9px; }
    .dz-card textarea.input { min-height:90px; }
    .dz-props { display:flex; flex-direction:column; gap:8px; padding:8px 0 2px; }
    .dz-props-box > summary { cursor:pointer; list-style:none; display:flex; align-items:center; gap:6px; font-family:var(--mono); font-size:12.5px; color:var(--fg); overflow-wrap:anywhere; padding:2px 0; }
    .dz-props-box > summary::-webkit-details-marker { display:none; }
    .dz-props-box > summary .chev { transition:transform .15s; flex:none; }
    .dz-props-box[open] > summary .chev { transform:rotate(90deg); }
    .dz-note { margin:0; font-size:11.5px; color:var(--muted); }
    .dz-sec { border-left:2px solid var(--line-strong); padding:2px 0 2px 10px; min-width:0; }
    .dz-sec-hd { display:flex; flex-wrap:wrap; align-items:center; gap:6px 8px; margin-bottom:2px; }
    .dz-sec-hd .input { height:28px; width:auto; flex:1 1 140px; min-width:0; }
    .dz-sec-lbl { font-size:11.5px; font-weight:600; text-transform:uppercase; letter-spacing:.05em; color:var(--muted); }
    .dz-sec-add { display:flex; flex-wrap:wrap; gap:6px; }
    .dz-inline { display:inline-flex; align-items:center; gap:6px; font-size:12px; color:var(--muted); flex:1 1 160px; min-width:0; }
    .dz-cols { display:grid; grid-template-columns:repeat(auto-fit, minmax(240px, 1fr)); gap:10px; }
    .dz-ins { display:flex; align-items:center; gap:6px; width:100%; min-height:24px; margin:2px 0; padding:2px 8px; border:1px dashed transparent; border-radius:6px; background:none; color:var(--faint); font:inherit; font-size:12px; cursor:pointer; text-align:left; }
    .dz-ins span { opacity:0; }
    .dz-ins:hover, .dz-ins:focus-visible { border-color:var(--line-strong); color:var(--accent); }
    .dz-ins:hover span, .dz-ins:focus-visible span, .dz-ins.dz-empty span { opacity:1; }
    .dz-ins.dz-empty { border-color:var(--line-strong); color:var(--muted); min-height:34px; }
    .dz-ins.dz-target { border-color:var(--accent); color:var(--accent); background:var(--accent-soft); min-height:30px; }
    .dz-dragging .dz-ins { border-color:var(--line-strong); min-height:30px; }
    .dz-ins.dz-over { border-color:var(--accent); background:var(--accent-soft); color:var(--accent); }
    .dz-gap { height:6px; }
    .dz-tool { border:1px solid var(--accent); border-radius:8px; padding:10px; margin:4px 0; background:var(--panel); display:flex; flex-direction:column; gap:8px; box-shadow:var(--shadow-sm); }
    .dz-tool-row { display:flex; flex-wrap:wrap; gap:8px; align-items:center; }
    .dz-tool-row select { flex:1 1 220px; min-width:0; }
    .dz-tool-row .sp { flex:1; }
    .dz-tool-kinds { display:flex; flex-wrap:wrap; gap:6px; }
    .dz-moving { position:sticky; top:0; z-index:2; align-items:center; }
    .dz-moving span { flex:1; }
    .dz-on { border:0; padding:0; margin:0; display:flex; flex-wrap:wrap; gap:4px 12px; font-size:12.5px; }
    .dz-on legend { font-size:12px; color:var(--muted); padding:0; margin-bottom:2px; }
    .dz-chk { display:inline-flex; align-items:center; gap:4px; font-size:12.5px; white-space:nowrap; }
    .dz-num { max-width:160px; }
    .dz-sel { width:auto; max-width:100%; }
    .dz-refs { display:flex; flex-wrap:wrap; gap:4px; margin-top:6px; align-items:center; }
    .dz-ref { cursor:pointer; font-family:var(--mono); font-size:11.5px; border:1px solid var(--line); background:var(--panel-2); color:var(--fg); }
    .dz-ref:hover { border-color:var(--accent); color:var(--accent); }
    .dz-io { border:1px solid var(--line); border-radius:8px; margin-bottom:10px; background:var(--panel); }
    .dz-io > summary { cursor:pointer; list-style:none; display:flex; flex-wrap:wrap; align-items:center; gap:8px; padding:8px 10px; font-size:13px; }
    .dz-io > summary::-webkit-details-marker { display:none; }
    .dz-io > summary .chev { transition:transform .15s; }
    .dz-io[open] > summary .chev { transform:rotate(90deg); }
    .dz-io-bd { padding:0 10px 10px; display:flex; flex-direction:column; gap:6px; }
    .dz-io-hd { font-size:12.5px; font-weight:600; margin-top:6px; }
    .dz-io-hd .hint { font-weight:400; margin-left:4px; }
    .dz-io-row { display:grid; grid-template-columns:minmax(90px,1fr) 110px minmax(90px,1fr) auto minmax(90px,1.4fr) auto; gap:6px; align-items:center; }
    .dz-io-row.dz-io-out { grid-template-columns:minmax(90px,1fr) minmax(120px,3fr) auto; }
    .dz-io-row .input { min-width:0; }
    #dzStatus { display:flex; align-items:center; gap:8px; font-size:12.5px; color:var(--muted); min-height:28px; margin:4px 0; flex-wrap:wrap; }
    #dzStatus[data-kind=ok] svg { color:var(--ok); }
    #dzStatus[data-kind=err] { color:var(--err); }
    #dzStatus[data-kind=warn] svg { color:var(--warn); }
    #dzStatus span { overflow-wrap:anywhere; min-width:0; flex:1; }
    @media (max-width:820px){
      .dz-card .param { grid-template-columns:1fr; gap:4px; }
      .dz-card .param .pname { padding-top:0; }
      .dz-io-row { grid-template-columns:1fr 1fr; border-bottom:1px solid var(--line); padding-bottom:8px; }
      .dz-io-row .dz-io-def { grid-column:1 / -1; }
      .dz-io-row.dz-io-out { grid-template-columns:1fr auto; }
      .dz-io-row.dz-io-out .input:nth-of-type(2) { grid-column:1 / 2; }
      .dz-sec { padding-left:4px; border-left-width:1px; }
      .dz-bd { padding:6px 4px; }
      .dz-hd { padding:6px 4px; }
      .dz-card .input { min-width:0; width:100%; }
      .dz-ins span { opacity:1; }
    }`;
  window.OrchaDesigner = function(ui){
    const esc = ui.esc, icon = ui.icon;
    if(!document.getElementById('dzStyle')){
      const st=document.createElement('style'); st.id='dzStyle'; st.textContent=CSS_TEXT; document.head.appendChild(st);
    }
    const J = v => JSON.stringify(v);
    let root = [];          // the definition's steps (edited in place)
    let extra = {};         // the definition's other fields (inputs, outputs, ...)
    let host = null, ioHost = null, statusEl = null;
    let tool = null;        // open toolbox: {list: segs, at}
    let moving = null;      // item being moved with the keyboard: segs
    let dragging = null;    // item being dragged: segs
    let scopes = null, inputsInfo = [], problem = null;   // from the server
    let checkSeq = 0, checkTimer = null, ioOpen = false;

    const KINDS = [
      {k:'sequence', label:'Sequence', desc:'Activities in order, as a group', make:()=>({sequence:[]})},
      {k:'if', label:'If', desc:'Then, or else, by a condition', make:()=>({if:'', then:[]})},
      {k:'switch', label:'Switch', desc:'The case whose value matches', make:()=>({switch:'', cases:[{when:'', steps:[]}], default:[]})},
      {k:'branches', label:'Branches', desc:'Lists run at the same time', make:()=>({branches:[[], []]})},
      {k:'foreach', label:'For each', desc:'The body once per item of an array', make:()=>({foreach:'', steps:[]})},
      {k:'while', label:'While', desc:'The body while a condition holds', make:()=>({while:'', max_iterations:10, steps:[]})},
      {k:'try', label:'Try', desc:'Catch failures, clean up in finally', make:()=>({try:[], catch:[]})},
      {k:'fail', label:'Fail', desc:'Fail with a message', make:()=>({fail:''})}
    ];
    const KIND_LABEL = Object.fromEntries(KINDS.map(x=>[x.k, x.label]));
    const CATCH_KINDS = ['command','validation','not_found','circuit_open','timeout','limit'];
    const INPUT_TYPES = ['any','string','integer','number','boolean','object','array'];

    // -- Tree access: a path is the list of keys from the steps array --------
    const getAt = segs => segs.reduce((o,s)=> (o==null ? undefined : o[s]), root);
    const isObj = v => !!v && typeof v==='object' && !Array.isArray(v);
    const isItem = v => isObj(v);
    const isPrefix = (a, b) => a.length<=b.length && a.every((s,i)=>s===b[i]);
    const loc = segs => 'steps'+segs.map(s=> typeof s==='number' ? '['+s+']' : '.'+s).join('');
    const parseLoc = l => {
      if(typeof l!=='string' || !l.startsWith('steps')) return null;
      const out=[]; const re=/\.([A-Za-z_]+)|\[(\d+)\]/g; let m, at=5;
      while((m=re.exec(l)) && m.index===at){ out.push(m[1]!==undefined ? m[1] : Number(m[2])); at=re.lastIndex; }
      return out;
    };
    const readPath = el => { try { return JSON.parse(el.dataset.p); } catch(e){ return null; } };
    const readList = el => { try { return JSON.parse(el.dataset.list); } catch(e){ return null; } };
    // Activities inside a block (not counting the block itself).
    function countIn(b){
      if(!isObj(b)) return 0;
      let n=0;
      const list = l => { if(Array.isArray(l)) l.forEach(x=>{ n+=1+(ui.isBlockItem(x)?countIn(x):0); }); };
      ['sequence','then','else','default','try','finally','steps'].forEach(k=>list(b[k]));
      list(ui.catchList(b.catch));
      if(Array.isArray(b.branches)) b.branches.forEach(br=>list(ui.branchList(br)));
      if(Array.isArray(b.cases)) b.cases.forEach(c=>list(c && c.steps));
      return n;
    }
    function labelOf(it){
      if(!isObj(it)) return 'activity';
      const nm = typeof it.name==='string' && it.name ? ' “'+it.name+'”' : '';
      if(ui.isBlockItem(it)) return (KIND_LABEL[ui.blockKind(it)]||'block').toLowerCase()+' block'+nm;
      return (typeof it.command==='string' && it.command ? it.command : 'command')+' step'+nm;
    }

    // -- Changes --------------------------------------------------------------
    function changed(structural, p){
      ui.onChange();
      if(structural) render();
      else if(p) refreshSummary(p);
      checkSoon();
    }
    // A block's one-line summary follows its fields as they are typed.
    function refreshSummary(p){
      const it=getAt(p); if(!ui.isBlockItem(it) || !host) return;
      const el=host.querySelector('.dz-card[data-p="'+cssEsc(J(p))+'"] > .dz-bd > .dz-props-box > summary .dz-sum');
      if(el) el.textContent=summaryOf(it, ui.blockKind(it));
    }
    function setField(obj, key, value){ if(value===undefined) delete obj[key]; else obj[key]=value; }
    function moveItem(from, toList, at){
      if(isPrefix(from, toList)) return false;              // into itself
      const src=getAt(from.slice(0,-1)), fi=from[from.length-1], dst=getAt(toList);
      if(!Array.isArray(src) || !Array.isArray(dst)) return false;
      const [item]=src.splice(fi,1);
      if(src===dst && fi<at) at--;
      dst.splice(at, 0, item);
      return toList.concat(at);
    }
    // Paths of an item after the tree changed: found again by identity.
    function pathOf(target){
      const walk = (list, segs) => {
        if(!Array.isArray(list)) return null;
        for(let i=0;i<list.length;i++){
          const it=list[i], p=segs.concat(i);
          if(it===target) return p;
          if(!isObj(it)) continue;
          for(const [key, child] of childLists(it, p)){ const r=walk(child, key); if(r) return r; }
        }
        return null;
      };
      return walk(root, []);
    }
    // [segs, list] of every list a block holds.
    function childLists(b, p){
      if(!ui.isBlockItem(b)) return [];
      const out=[]; const add=(segs)=>{ const l=getAt(segs); if(Array.isArray(l)) out.push([segs, l]); };
      ['sequence','then','else','default','try','finally','steps'].forEach(k=>{ if(Array.isArray(b[k])) add(p.concat(k)); });
      if(b.catch!==undefined) add(Array.isArray(b.catch) ? p.concat('catch') : p.concat('catch','steps'));
      if(Array.isArray(b.branches)) b.branches.forEach((br,k)=> add(Array.isArray(br) ? p.concat('branches',k) : p.concat('branches',k,'steps')));
      if(Array.isArray(b.cases)) b.cases.forEach((c,k)=> add(p.concat('cases',k,'steps')));
      return out;
    }

    // -- Server check (POST /api/definitions/validate) -------------------------
    function checkSoon(){ clearTimeout(checkTimer); checkTimer=setTimeout(check, 450); }
    async function check(){
      const seq=++checkSeq;
      setStatus('busy', 'Checking…');
      try {
        const r = await ui.api('/api/definitions/validate', {method:'POST', json: ui.currentDef()});
        if(seq!==checkSeq) return;
        if(r && r.scopes) scopes=r.scopes;
        if(r && Array.isArray(r.inputs)) inputsInfo=r.inputs;
        if(r && r.valid){
          problem=null;
          setStatus('ok', 'No problems found · '+ui.plural(Number(r.activities)||0,'activity','activities'));
        } else {
          const e=(r && Array.isArray(r.errors) && r.errors[0]) || {message:'The definition is not valid'};
          problem={message:String(e.message||''), path: typeof e.path==='string' ? e.path : ''};
          setStatus('err', problem.message);
        }
      } catch(e){
        if(seq!==checkSeq) return;
        problem=null;
        setStatus('warn', 'Could not check the definition: '+e.message);
      }
      markProblem();
      // The focused field's completions follow the new scopes.
      const a=document.activeElement;
      if(a && host && host.contains(a) && a.dataset && a.dataset.refs) showRefs(a);
    }
    function setStatus(kind, text){
      if(!statusEl) return;
      statusEl.dataset.kind=kind;
      const showBtn = kind==='err' && problemPath() ? ' <button type="button" class="btn ghost sm" data-act="show-problem">Show</button>' : '';
      statusEl.innerHTML = (kind==='ok'?icon('check'):kind==='err'?icon('warn'):kind==='warn'?icon('warn'):'')+'<span>'+esc(text)+'</span>'+showBtn;
    }
    // The activity the problem names: the deepest item on its path.
    function problemPath(){
      if(!problem || !problem.path) return null;
      const segs=parseLoc(problem.path); if(!segs) return null;
      for(let n=segs.length; n>0; n--){
        const p=segs.slice(0,n);
        if(typeof p[p.length-1]==='number' && isItem(getAt(p))) return p;
      }
      return null;
    }
    function markProblem(){
      if(!host) return;
      host.querySelectorAll('.dz-card.dz-invalid').forEach(c=>{ c.classList.remove('dz-invalid'); c.removeAttribute('aria-invalid'); });
      host.querySelectorAll('.dz-problem').forEach(x=>{ x.hidden=true; x.textContent=''; });
      const p=problemPath(); if(!p) return;
      const card=host.querySelector('.dz-card[data-p="'+cssEsc(J(p))+'"]'); if(!card) return;
      card.classList.add('dz-invalid'); card.setAttribute('aria-invalid','true');
      // The field it names may be in the block's settings: show them.
      const props=card.querySelector(':scope > .dz-bd > .dz-props-box');
      if(props && !props.open){ props.open=true; const it=getAt(p); if(it) openProps.add(it); }
      const box=card.querySelector(':scope > .dz-problem'); if(box){ box.hidden=false; box.textContent=problem.message; }
    }
    const cssEsc = s => (window.CSS && CSS.escape) ? CSS.escape(s) : s.replace(/["\\]/g,'\\$&');

    // -- Rendering ------------------------------------------------------------
    function render(){
      if(!host) return;
      const banner = moving ? `<div class="alert info dz-moving" role="status">${icon('info')}<span>Moving the ${esc(labelOf(getAt(moving)))}: choose <strong>Move here</strong> where it should go.</span><button type="button" class="btn sm" data-act="cancel-move">Cancel</button></div>` : '';
      host.innerHTML = banner + renderList([], 'the workflow');
      renderIo();
      markProblem();
    }
    function insertPoint(segs, at, n, where){
      const isTool = tool && J(tool.list)===J(segs) && tool.at===at;
      if(isTool) return renderTool(segs, at, where);
      if(moving){
        const from=moving, sameList=J(from.slice(0,-1))===J(segs), fi=from[from.length-1];
        if(isPrefix(from, segs) || (sameList && (at===fi || at===fi+1))) return '<div class="dz-gap"></div>';
        return `<button type="button" class="dz-ins dz-target" data-act="move-here" data-list="${esc(J(segs))}" data-at="${at}" aria-label="Move here: position ${at+1} of ${esc(where)}">${icon('down')}Move here</button>`;
      }
      const empty = n===0;
      return `<button type="button" class="dz-ins${empty?' dz-empty':''}" data-act="ins" data-list="${esc(J(segs))}" data-at="${at}" aria-label="Add an activity ${empty?'to':'at position '+(at+1)+' of'} ${esc(where)}">${icon('plus')}<span>${empty?'Add an activity':'Add'}</span></button>`;
    }
    function renderTool(segs, at, where){
      const cmds = ui.commands();
      const m = ui.manifests() || {};
      const opts = cmds.map(c=>`<option value="${esc(c)}">${esc(c)}${m[c]&&m[c].description?' — '+esc(m[c].description):m[c]?'':' (raw JSON params)'}</option>`).join('');
      return `<div class="dz-tool" role="group" aria-label="Add an activity to ${esc(where)}" data-list="${esc(J(segs))}" data-at="${at}">
        <div class="dz-tool-row"><select class="input" data-tool="cmd" aria-label="Command"><option value="">Command step…</option>${opts}</select>
          <button type="button" class="btn primary sm" data-act="tool-cmd">Add step</button></div>
        <div class="dz-tool-kinds">${KINDS.map(x=>`<button type="button" class="btn sm" data-act="tool-block" data-kind="${x.k}" title="${esc(x.desc)}">${esc(x.label)}</button>`).join('')}</div>
        <div class="dz-tool-row"><span class="hint">Blocks hold other activities.</span><span class="sp"></span><button type="button" class="btn ghost sm" data-act="tool-close">Cancel</button></div>
      </div>`;
    }
    function renderList(segs, where){
      const list=getAt(segs); const arr=Array.isArray(list)?list:[];
      let h=`<div class="dz-list" data-list="${esc(J(segs))}">`;
      arr.forEach((it,i)=>{ h += insertPoint(segs, i, arr.length, where) + renderItem(segs.concat(i), it, i, arr.length); });
      h += insertPoint(segs, arr.length, arr.length, where);
      return h+'</div>';
    }
    function actions(p, i, n, it){
      const lbl=esc(labelOf(it));
      return `<span class="dz-acts">
        <button type="button" class="btn ghost sm icon" data-act="up" data-p="${esc(J(p))}" ${i===0?'disabled':''} title="Move up" aria-label="Move the ${lbl} up">${icon('up')}</button>
        <button type="button" class="btn ghost sm icon" data-act="down" data-p="${esc(J(p))}" ${i===n-1?'disabled':''} title="Move down" aria-label="Move the ${lbl} down">${icon('down')}</button>
        <button type="button" class="btn ghost sm" data-act="move" data-p="${esc(J(p))}" title="Move to another list" aria-label="Move the ${lbl} to another place">Move</button>
        <button type="button" class="btn ghost sm icon" data-act="del" data-p="${esc(J(p))}" title="Remove" aria-label="Remove the ${lbl}">${icon('trash')}</button>
      </span>`;
    }
    function renderItem(p, it, i, n){
      const P=esc(J(p));
      if(!isObj(it)){
        return `<div class="dz-card" data-p="${P}"><div class="dz-hd"><span class="n">${i+1}</span><span class="cmd">not an object</span><span class="sp"></span>${actions(p,i,n,it)}</div>
          <div class="dz-problem" hidden></div><div class="dz-bd"><div class="hint">Edit this item in the JSON tab.</div></div></div>`;
      }
      const block=ui.isBlockItem(it), kind=block?ui.blockKind(it):'';
      const isMoving = moving && J(moving)===J(p);
      const title = block ? `<span class="dz-kind">${esc(KIND_LABEL[kind]||kind)}</span>` : `<span class="cmd">${esc(it.command||'(no command)')}</span>`;
      const m = !block && ui.manifests() && ui.manifests()[it.command];
      const sub = block ? '' : m ? (m.description?`<span class="muted dz-desc">${esc(m.description)}</span>`:'') : '<span class="badge plain unknown" title="No manifest for this command">raw</span>';
      return `<div class="dz-card${block?' dz-block dz-k-'+kind:''}${isMoving?' dz-is-moving':''}" data-p="${P}">
        <div class="dz-hd"><span class="dz-grip" draggable="true" data-p="${P}" title="Drag to move" aria-hidden="true">${icon('grip')}</span><span class="n">${i+1}</span>${title}${sub}<span class="sp"></span>${chips(it, block)}${actions(p,i,n,it)}</div>
        <div class="dz-problem" hidden></div>
        <div class="dz-bd">${block ? renderBlockBody(p, it, kind) : renderCommandBody(p, it, m)}</div>
      </div>`;
    }
    function chips(it, block){
      const c=[];
      if(!block && it.parallel===true) c.push('<span class="tag" title="Runs at the same time as the following steps (edit in JSON/YAML)">parallel</span>');
      if(!block && Number(it.timeout_ms)>0) c.push(`<span class="tag" title="Step time limit (edit in JSON/YAML)">${icon('clock')}${esc(ui.fmtMs(it.timeout_ms))}</span>`);
      if(!block && isObj(it.retry)){
        const n=Number.isInteger(it.retry.max_attempts) ? it.retry.max_attempts : 3;
        c.push(`<span class="tag" title="Retried on failure: the command may run up to ${n} times (edit in JSON/YAML)">retry ×${n}</span>`);
      }
      return c.join('');
    }
    // A labelled field; refs: "expr" (expression) or "tpl" (placeholders) completions.
    function field(label, ctrl, hint, refs){
      return `<div class="param"><div class="pname">${label}</div><div>${ctrl}${refs?'<div class="dz-refs" hidden></div>':''}${hint?`<div class="pdesc">${hint}</div>`:''}</div></div>`;
    }
    function textInput(p, f, value, attrs){
      return `<input class="input" type="text" data-p="${esc(J(p))}" data-f="${esc(f)}" value="${esc(value==null?'':String(value))}" ${attrs||''} />`;
    }
    function numInput(p, f, value, attrs){
      return `<input class="input dz-num" type="number" data-p="${esc(J(p))}" data-f="${esc(f)}" value="${Number.isFinite(Number(value)) && value!=='' && value!=null ? esc(String(value)) : ''}" ${attrs||''} />`;
    }
    function nameField(p, it, hint){
      return field('name <span class="opt">optional</span>', textInput(p, 'name', it.name, 'placeholder="e.g. build" spellcheck="false"'), hint);
    }
    function renderCommandBody(p, it, m){
      const params = isObj(it.params) ? it.params : {};
      const nm = typeof it.name==='string' && it.name ? it.name : 'NAME';
      let h = nameField(p, it, `Later activities read its output as <code>{{steps.${esc(nm)}.output}}</code>.`);
      if(m && Array.isArray(m.parameters)) h += m.parameters.map(pm=>paramField(p, pm, params[pm.name])).join('');
      else {
        const draft=draftGet(it, 'rawparams');
        h += field('params <span class="opt">JSON</span>', `<textarea class="input${draft!==undefined?' invalid':''}" data-p="${esc(J(p))}" data-f="rawparams" spellcheck="false" data-refs="tpl" aria-label="params (JSON)">${esc(draft!==undefined?draft:J2(params))}</textarea>`, '', true);
      }
      return h;
    }
    const J2 = v => JSON.stringify(v, null, 2);
    // Text that would be read as JSON (a number, true, a quoted string, ...).
    const looksJson = v => /^\s*(\[|\{|"|-?\d|true\b|false\b|null\b)/.test(v);
    function paramField(p, pm, value){
      const req = pm.required ? '<span class="req" title="Required">*</span>' : '';
      const label = esc(pm.name)+req;
      const desc = pm.description ? esc(pm.description) : '';
      const v = value===undefined ? ui.paramDefault(pm) : value;
      const base = `data-p="${esc(J(p))}" data-f="param" data-pname="${esc(pm.name)}"`;
      if(pm.type==='bool') return field(label, `<input type="checkbox" ${base} data-ptype="bool" ${v===true?'checked':''} aria-label="${esc(pm.name)}" />`, desc);
      // Text, so it can also hold a placeholder ({{inputs.count}}); digits are stored as a number.
      if(pm.type==='int') return field(label, `<input class="input" type="text" inputmode="numeric" ${base} data-ptype="int" data-refs="tpl" value="${v===''||v==null?'':esc(String(v))}" placeholder="${esc(pm.example||'')}" aria-label="${esc(pm.name)}" spellcheck="false" />`, desc, true);
      if(pm.type==='object') return field(label, kvRows(p, pm.name, isObj(v)?v:{}), desc);
      return field(label, `<input class="input" type="text" ${base} data-ptype="string" data-refs="tpl" value="${esc(v==null?'':(typeof v==='string'?v:J(v)))}" placeholder="${esc(pm.example||'')}" aria-label="${esc(pm.name)}" spellcheck="false" />`, desc, true);
    }
    function kvRows(p, pname, obj){
      const P=esc(J(p)), N=esc(pname);
      const rows=Object.entries(obj).map(([k,val],ri)=>`<div class="kv-row">
        <input class="input" type="text" data-p="${P}" data-f="kvk" data-pname="${N}" data-ri="${ri}" value="${esc(k)}" placeholder="key" aria-label="${N} key ${ri+1}" />
        <input class="input" type="text" data-p="${P}" data-f="kvv" data-pname="${N}" data-ri="${ri}" ${typeof val==='string'?'':'data-json="1"'} value="${esc(val==null?'':(typeof val==='string'?val:J(val)))}" placeholder="value" aria-label="${N} value ${ri+1}" />
        <button type="button" class="btn ghost sm icon" data-act="kvdel" data-p="${P}" data-pname="${N}" data-ri="${ri}" title="Remove" aria-label="Remove ${N} entry ${ri+1}">${icon('x')}</button></div>`).join('');
      return `<div class="kv-rows">${rows}<button type="button" class="kv-add" data-act="kvadd" data-p="${P}" data-pname="${N}">+ Add entry</button></div>`;
    }
    function section(label, segs, extraBtn){
      return `<div class="dz-sec"><div class="dz-sec-hd"><span class="dz-sec-lbl">${label}</span>${extraBtn||''}</div>${renderList(segs, label.replace(/<[^>]+>/g,''))}</div>`;
    }
    function sbtn(act, p, label, more){ return `<button type="button" class="btn ghost sm" data-act="${act}" data-p="${esc(J(p))}" ${more||''}>${label}</button>`; }
    function exprField(p, key, it, label, hint){
      return field(label, textInput(p, 'expr:'+key, it[key], `data-refs="expr" spellcheck="false" placeholder="${key==='foreach'?'e.g. inputs.hosts':key==='switch'?'e.g. inputs.env':'e.g. steps.check.output.status == 200'}" aria-label="${esc(KIND_LABEL[key]||key)} expression"`), hint, true);
    }
    function timeoutField(p, it){
      return field('timeout_ms <span class="opt">optional</span>', numInput(p, 'num:timeout_ms', it.timeout_ms, 'min="1" placeholder="no limit" aria-label="Block time limit in milliseconds"'), 'A limit for everything in the block; passing it fails the block as timed out.');
    }
    function renderBlockBody(p, b, kind){
      let props='', lists='';
      if(kind==='fail'){
        props = field('message', textInput(p, 'text:fail', b.fail, 'data-refs="tpl" placeholder="Why the workflow fails" aria-label="Failure message"'), 'Placeholders are allowed.', true) + nameField(p, b);
        return `<div class="dz-props">${props}</div>`;
      }
      if(kind==='sequence'){
        lists = section('activities', p.concat('sequence'));
      } else if(kind==='if'){
        props = exprField(p, 'if', b, 'condition', 'True runs <em>then</em>, false runs <em>else</em>.');
        lists = section('then', p.concat('then')) + (Array.isArray(b.else)
          ? section('else', p.concat('else'), sbtn('rm-else', p, 'Remove else'))
          : `<div class="dz-sec-add">${sbtn('add-else', p, '+ Add else')}</div>`);
      } else if(kind==='switch'){
        props = exprField(p, 'switch', b, 'value', 'The first case whose value equals it runs. With no match and no default, the block fails.');
        const cases = Array.isArray(b.cases) ? b.cases : [];
        lists = cases.map((c,k)=>{
          // A string that would read as JSON is shown quoted, so "3" stays a string.
          const w = c && c.when!==undefined ? (typeof c.when==='string' && !looksJson(c.when) ? c.when : J(c.when)) : '';
          const when = `<label class="dz-inline">when ${textInput(p, 'when:'+k, w, `spellcheck="false" placeholder="prod" aria-label="Case ${k+1} value"`)}</label>`;
          return `<div class="dz-sec"><div class="dz-sec-hd"><span class="dz-sec-lbl">case ${k+1}</span>${when}${sbtn('rm-case', p, 'Remove case', `data-k="${k}" aria-label="Remove case ${k+1}"`)}</div>${renderList(p.concat('cases',k,'steps'), 'case '+(k+1))}</div>`;
        }).join('') + `<div class="dz-sec-add">${sbtn('add-case', p, '+ Add case')}${Array.isArray(b.default)?'':' '+sbtn('add-default', p, '+ Add default')}</div>`
          + (Array.isArray(b.default) ? section('default', p.concat('default'), sbtn('rm-default', p, 'Remove default')) : '');
        props += '<div class="pdesc dz-note">A case value is text; write JSON (<code>3</code>, <code>true</code>, <code>["a","b"]</code>) for numbers, booleans or several values.</div>';
      } else if(kind==='branches'){
        const c = b.completion===undefined || b.completion==='all' ? 'all' : b.completion==='any' ? 'any' : 'n';
        const nCtl = c==='n' ? ' '+numInput(p, 'num:completion', b.completion, 'min="1" max="64" aria-label="Branches that must succeed" style="width:90px"') : '';
        props = field('completion', `<select class="input dz-sel" data-p="${esc(J(p))}" data-f="completion" aria-label="Completion">
            <option value="all" ${c==='all'?'selected':''}>All branches must succeed</option>
            <option value="any" ${c==='any'?'selected':''}>Any one branch succeeds</option>
            <option value="n" ${c==='n'?'selected':''}>A number of branches succeed</option></select>${nCtl}`, 'Once that is reached, the other branches are cancelled.');
        const brs = Array.isArray(b.branches) ? b.branches : [];
        lists = '<div class="dz-cols">' + brs.map((br,k)=>{
          const named = isObj(br);
          const segs = named ? p.concat('branches',k,'steps') : p.concat('branches',k);
          const nm = textInput(p, 'branchname:'+k, named ? br.name : '', `placeholder="name (optional)" spellcheck="false" aria-label="Branch ${k+1} name"`);
          return `<div class="dz-sec dz-col"><div class="dz-sec-hd"><span class="dz-sec-lbl">branch ${k+1}</span>${nm}${brs.length>1?sbtn('rm-branch', p, icon('x'), `data-k="${k}" title="Remove branch" aria-label="Remove branch ${k+1}"`):''}</div>${renderList(segs, 'branch '+(k+1))}</div>`;
        }).join('') + '</div>' + (brs.length<64 ? `<div class="dz-sec-add">${sbtn('add-branch', p, '+ Add branch')}</div>` : '');
      } else if(kind==='foreach'){
        props = exprField(p, 'foreach', b, 'items', 'An expression giving an array (from inputs or a step’s output). The body reads <code>loop.item</code> and <code>loop.index</code>.')
          + field('max_parallel <span class="opt">optional</span>', numInput(p, 'num:max_parallel', b.max_parallel, 'min="1" max="64" placeholder="1" aria-label="Iterations at once"'), 'Iterations at once (default 1: in order).');
        lists = section('body', p.concat('steps'));
      } else if(kind==='while'){
        props = exprField(p, 'while', b, 'condition', b.test==='after' ? 'Tested after each iteration: it can read the body’s step names.' : 'Tested before each iteration.')
          + field('test', `<select class="input dz-sel" data-p="${esc(J(p))}" data-f="test" aria-label="When the condition is tested">
              <option value="before" ${b.test!=='after'?'selected':''}>Before each iteration</option>
              <option value="after" ${b.test==='after'?'selected':''}>After each iteration</option></select>`, '')
          + field('max_iterations', numInput(p, 'num:max_iterations', b.max_iterations, 'min="1" max="100000" required aria-label="Most iterations"'), 'Reaching it fails the block (a catchable limit).');
        lists = section('body', p.concat('steps'));
      } else if(kind==='try'){
        const hasCatch = b.catch!==undefined, hasFinally = Array.isArray(b.finally);
        const catchSegs = Array.isArray(b.catch) ? p.concat('catch') : p.concat('catch','steps');
        const on = isObj(b.catch) && Array.isArray(b.catch.on) ? b.catch.on : null;
        const filter = hasCatch ? `<fieldset class="dz-on"><legend>Catches</legend>
            <label><input type="radio" name="on-${esc(J(p))}" data-p="${esc(J(p))}" data-f="catch-all" ${on?'':'checked'} /> every catchable failure</label>
            <label><input type="radio" name="on-${esc(J(p))}" data-p="${esc(J(p))}" data-f="catch-some" ${on?'checked':''} /> only:</label>
            ${CATCH_KINDS.map(k=>`<label class="dz-chk"><input type="checkbox" data-p="${esc(J(p))}" data-f="catch-on" data-kind="${k}" ${on&&on.includes(k)?'checked':''} ${on?'':'disabled'} /> ${k}</label>`).join('')}
          </fieldset>` : '';
        lists = section('try', p.concat('try'))
          + (hasCatch ? `<div class="dz-sec"><div class="dz-sec-hd"><span class="dz-sec-lbl">catch</span>${sbtn('rm-catch', p, 'Remove catch')}</div>${filter}<div class="pdesc dz-note">Reads <code>error.message</code>, <code>error.failure</code> and <code>error.path</code>. If catch succeeds, the block succeeds.</div>${renderList(catchSegs, 'catch')}</div>`
                      : `<div class="dz-sec-add">${sbtn('add-catch', p, '+ Add catch')}</div>`)
          + (hasFinally ? section('finally', p.concat('finally'), sbtn('rm-finally', p, 'Remove finally'))
                        : `<div class="dz-sec-add">${sbtn('add-finally', p, '+ Add finally')}</div>`);
        if(hasFinally) props += field('finally_timeout_ms <span class="opt">optional</span>', numInput(p, 'num:finally_timeout_ms', b.finally_timeout_ms, 'min="1" max="300000" placeholder="30000" aria-label="Finally time limit in milliseconds"'), 'Time for finally once the try is stopped.');
      }
      props = props + nameField(p, b, 'Later activities read the block’s output (its last activity’s) by this name.') + timeoutField(p, b);
      return `<details class="dz-props-box"${openProps.has(b)?' open':''}><summary>${icon('chev','chev')}<span class="dz-sum">${esc(summaryOf(b, kind))}</span></summary><div class="dz-props">${props}</div></details>${lists}`;
    }
    function summaryOf(b, kind){
      const expr = k => typeof b[k]==='string' && b[k] ? b[k] : '(no expression)';
      const nm = typeof b.name==='string' && b.name ? ' · '+b.name : '';
      if(kind==='if') return 'if '+expr('if')+nm;
      if(kind==='switch') return 'switch '+expr('switch')+nm;
      if(kind==='foreach') return 'for each in '+expr('foreach')+(Number(b.max_parallel)>1?' · '+b.max_parallel+' at once':'')+nm;
      if(kind==='while') return 'while '+expr('while')+' · at most '+(Number.isInteger(b.max_iterations)?b.max_iterations:'?')+nm;
      if(kind==='branches') return (b.completion===undefined||b.completion==='all'?'all must succeed':b.completion==='any'?'any one succeeds':b.completion+' must succeed')+nm;
      return 'Settings'+nm;
    }
    // Which block settings panels are open survives a re-render (not saved).
    const openProps = new WeakSet();
    // Text that does not parse yet (raw params, JSON values) is kept as typed
    // across re-renders, by owner object and field, until it parses.
    const drafts = new WeakMap();
    const draftGet = (o, k) => (o && drafts.get(o) || {})[k];
    function draftSet(o, k, v){ if(!o) return; const d=drafts.get(o)||{}; if(v===undefined) delete d[k]; else d[k]=v; drafts.set(o, d); }

    // -- Inputs and outputs -----------------------------------------------------
    function renderIo(){
      if(!ioHost) return;
      const inputs = isObj(extra.inputs) ? extra.inputs : null;
      const outputs = isObj(extra.outputs) ? extra.outputs : null;
      const ni = inputs ? Object.keys(inputs).length : 0, no = outputs ? Object.keys(outputs).length : 0;
      const inRows = inputs ? Object.entries(inputs).map(([name, d], r)=>{
        const R=`data-io="in" data-key="${esc(name)}"`;
        const nameCtl = `<input class="input" type="text" ${R} data-f="name" value="${esc(name)}" spellcheck="false" aria-label="Input ${r+1} name" />`;
        const del = `<button type="button" class="btn ghost sm icon" data-act="io-del" ${R} title="Remove input" aria-label="Remove input ${r+1}">${icon('trash')}</button>`;
        if(!isObj(d)) return `<div class="dz-io-row">${nameCtl}<span class="hint">Not an object: edit it in the JSON tab.</span>${del}</div>`;
        const type = typeof d.type==='string' ? d.type : 'any';
        const isStr = type==='string';
        const dd = draftGet(d, 'default');
        const defText = dd!==undefined ? dd : d.default===undefined ? '' : (isStr && typeof d.default==='string' && !looksJson(d.default) ? d.default : J(d.default));
        return `<div class="dz-io-row">${nameCtl}
          <select class="input" ${R} data-f="type" aria-label="Input ${r+1} type">${INPUT_TYPES.map(t=>`<option ${t===type?'selected':''}>${t}</option>`).join('')}${INPUT_TYPES.includes(type)?'':`<option selected>${esc(type)}</option>`}</select>
          <input class="input dz-io-def${dd!==undefined?' invalid':''}" type="text" ${R} data-f="default" value="${esc(defText)}" placeholder="required (no default)" spellcheck="false" aria-label="Input ${r+1} default" ${d.sensitive===true?'disabled title="A sensitive input has no default"':''} />
          <label class="dz-chk" title="Shown and stored as ***; only for strings"><input type="checkbox" ${R} data-f="sensitive" ${d.sensitive===true?'checked':''} ${isStr||d.sensitive===true?'':'disabled'} aria-label="Input ${r+1} sensitive" /> sensitive</label>
          <input class="input dz-io-desc" type="text" ${R} data-f="description" value="${esc(typeof d.description==='string'?d.description:'')}" placeholder="description" aria-label="Input ${r+1} description" />
          ${del}</div>`;
      }).join('') : '';
      const outRows = outputs ? Object.entries(outputs).map(([name, v], r)=>{
        const R=`data-io="out" data-key="${esc(name)}"`;
        const isStr = typeof v==='string';
        const od = draftGet(outputs, 'json:'+name);
        return `<div class="dz-io-row dz-io-out"><input class="input" type="text" ${R} data-f="name" value="${esc(name)}" spellcheck="false" aria-label="Output ${r+1} name" />
          <input class="input${od!==undefined?' invalid':''}" type="text" ${R} data-f="${isStr?'value':'json'}" value="${esc(od!==undefined?od:isStr?v:J(v))}" placeholder="{{steps.NAME.output}}" spellcheck="false" aria-label="Output ${r+1} value${isStr?'':' (JSON)'}" />
          <button type="button" class="btn ghost sm icon" data-act="io-del" ${R} title="Remove output" aria-label="Remove output ${r+1}">${icon('trash')}</button></div>`;
      }).join('') : '';
      ioHost.innerHTML = `<details class="dz-io"${ioOpen?' open':''}><summary>${icon('chev','chev')}<strong>Inputs and outputs</strong><span class="muted">${esc(ui.plural(ni,'input'))}, ${esc(ui.plural(no,'output'))}</span></summary>
        <div class="dz-io-bd">
          <div class="dz-io-hd">Inputs <span class="hint">Values a run is started with; activities read them as <code>{{inputs.NAME}}</code>. A default makes one optional (JSON, or text for a string).</span></div>
          ${inRows || '<div class="hint">No inputs declared.</div>'}
          <button type="button" class="kv-add" data-act="io-add" data-io="in">+ Add input</button>
          <div class="dz-io-hd">Outputs <span class="hint">What a finished run returns, from its steps’ outputs (evaluated after every step succeeded).</span></div>
          ${outRows || '<div class="hint">No outputs.</div>'}
          <button type="button" class="kv-add" data-act="io-add" data-io="out">+ Add output</button>
        </div></details>`;
    }
    function renameKey(obj, from, to){
      const entries=Object.entries(obj);
      Object.keys(obj).forEach(k=>delete obj[k]);
      entries.forEach(([k,v])=>{ obj[k===from?to:k]=v; });
    }
    function freeName(obj, base){ let n=1, k=base+n; while(Object.prototype.hasOwnProperty.call(obj,k)) k=base+(++n); return k; }
    function onIoInput(t){
      const which=t.dataset.io, key=t.dataset.key, f=t.dataset.f;
      const objKey = which==='in' ? 'inputs' : 'outputs';
      const obj = extra[objKey]; if(!isObj(obj) || !Object.prototype.hasOwnProperty.call(obj, key)) return;
      if(f==='name'){
        const v=t.value.trim();
        const ok = v!=='' && (v===key || !Object.prototype.hasOwnProperty.call(obj, v));
        t.classList.toggle('invalid', !ok); t.setAttribute('aria-invalid', ok?'false':'true');
        if(!ok || v===key) return;
        if(which==='out'){ const od=draftGet(obj, 'json:'+key); draftSet(obj, 'json:'+key); if(od!==undefined) draftSet(obj, 'json:'+v, od); }
        renameKey(obj, key, v);
        t.closest('.dz-io-row').querySelectorAll('[data-key]').forEach(x=>{ x.dataset.key=v; });
        changed(false); return;
      }
      if(which==='out'){
        if(f==='value'){ obj[key]=t.value; changed(false); }
        else { try { obj[key]=JSON.parse(t.value); draftSet(obj, 'json:'+key); t.classList.remove('invalid'); changed(false); } catch(e){ draftSet(obj, 'json:'+key, t.value); t.classList.add('invalid'); } }
        return;
      }
      const d=obj[key]; if(!isObj(d)) return;
      if(f==='type'){ setField(d, 'type', t.value==='any' && d.type===undefined ? undefined : t.value); if(t.value!=='string' && d.sensitive===true) delete d.sensitive; changed(true); return; }
      if(f==='description'){ setField(d, 'description', t.value===''?undefined:t.value); changed(false); return; }
      if(f==='sensitive'){ setField(d, 'sensitive', t.checked?true:undefined); if(t.checked) delete d.default; changed(true); return; }
      if(f==='default'){
        const v=t.value;
        draftSet(d, 'default');
        if(v===''){ delete d.default; t.classList.remove('invalid'); changed(false); return; }
        // For a string input, text is the value (write JSON, e.g. "007" or null, for anything else).
        if(d.type==='string' && !looksJson(v)){ d.default=v; t.classList.remove('invalid'); changed(false); return; }
        try { d.default=JSON.parse(v); t.classList.remove('invalid'); changed(false); }
        catch(e){ draftSet(d, 'default', v); t.classList.add('invalid'); }
      }
    }

    // -- Completions --------------------------------------------------------------
    // The names an activity sees: the server's links (its list up to it, a
    // list it sees whole, then the same from its parent activity).
    function namesAt(where, s){
      const acts = scopes.activities || {}, lists = scopes.lists || {};
      const out=[]; const add=n=>{ if(typeof n==='string' && n && !out.includes(n)) out.push(n); };
      let list=s.list, upto=Number(s.index)||0;
      for(let guard=0; list && lists[list] && guard<100; guard++){
        const l=lists[list], names=Array.isArray(l.names)?l.names:[];
        for(let k=0;k<upto && k<names.length;k++) add(names[k]);
        if(l.sees && lists[l.sees] && Array.isArray(lists[l.sees].names)) lists[l.sees].names.forEach(add);
        const parent = l.parent && acts[l.parent];
        if(!parent) break;
        list=parent.list; upto=Number(parent.index)||0;
      }
      return out;
    }
    function refsFor(p, mode, forKey){
      const s = scopes && scopes.activities && scopes.activities[loc(p)];
      if(!s) return null;
      const out=[];
      const tpl = x => mode==='tpl' ? '{{'+x+'}}' : x;
      const lists = scopes.lists || {};
      const cond = forKey==='while' && s.condition_list && lists[s.condition_list] && Array.isArray(lists[s.condition_list].names) ? lists[s.condition_list].names.filter(n=>typeof n==='string') : [];
      const names = namesAt(loc(p), s).concat(cond);
      Array.from(new Set(names)).forEach(n=>out.push(tpl(/^[A-Za-z_][A-Za-z0-9_]*$/.test(n) ? 'steps.'+n+'.output' : "steps['"+n+"'].output")));
      const pos = Number(s.positions)||0;
      for(let k=1;k<=Math.min(pos, 20);k++) out.push(tpl('step'+k+'.output'));
      inputsInfo.forEach(x=>{ if(mode==='tpl' || !x.sensitive) out.push(tpl('inputs.'+x.name)); });
      if(s.loop){ out.push(tpl('loop.item'), tpl('loop.index')); (s.loops||[]).forEach(n=>out.push(tpl('loops.'+n+'.item'), tpl('loops.'+n+'.index'))); }
      if(s.error) ['message','failure','path'].forEach(k=>out.push(tpl('error.'+k)));
      if(mode==='tpl' && Array.isArray(extra.secrets)) extra.secrets.forEach(n=>{ if(typeof n==='string') out.push('{{secrets.'+n+'}}'); });
      return out;
    }
    function showRefs(input){
      const box = input.parentElement && input.parentElement.querySelector(':scope > .dz-refs'); if(!box) return;
      const p = readPath(input); if(!p) return;
      const f = input.dataset.f||'';
      const list = refsFor(p, input.dataset.refs, f.startsWith('expr:') ? f.slice(5) : '');
      box.hidden=false;
      if(!list){ box.innerHTML='<span class="hint">Names to insert appear after the next check.</span>'; return; }
      if(!list.length){ box.innerHTML='<span class="hint">Nothing earlier to refer to.</span>'; return; }
      box.setAttribute('role','group'); box.setAttribute('aria-label','Names to insert');
      box.innerHTML = '<span class="hint">Insert:</span>'+list.map(x=>`<button type="button" class="tag dz-ref" data-act="ref" data-ins="${esc(x)}">${esc(x)}</button>`).join('');
    }
    function insertAtCursor(input, text){
      const v=input.value, a=input.selectionStart==null?v.length:input.selectionStart, b=input.selectionEnd==null?v.length:input.selectionEnd;
      input.value=v.slice(0,a)+text+v.slice(b);
      const at=a+text.length; try { input.setSelectionRange(at, at); } catch(e){}
      input.dispatchEvent(new Event('input', {bubbles:true}));
    }

    // -- Events -------------------------------------------------------------------
    function onInput(ev){
      const t=ev.target;
      if(t.dataset.io){ onIoInput(t); return; }
      const p=readPath(t); if(!p) return;
      const it=getAt(p); if(!isObj(it)) return;
      const f=t.dataset.f||'';
      if(f==='name'){ setField(it, 'name', t.value===''?undefined:t.value); changed(false, p); return; }
      if(f==='param'){
        if(!isObj(it.params)) it.params={};
        const pn=t.dataset.pname, pt=t.dataset.ptype;
        if(pt==='bool') it.params[pn]=t.checked;
        else if(pt==='int'){ const v=t.value.trim(); it.params[pn] = v==='' ? '' : /^-?\d+$/.test(v) ? parseInt(v,10) : t.value; }
        else it.params[pn]=t.value;
        changed(false); return;
      }
      if(f==='kvk' || f==='kvv'){
        if(!isObj(it.params)) it.params={};
        const next={};
        t.closest('.kv-rows').querySelectorAll('.kv-row').forEach(row=>{
          const k=row.querySelector('[data-f="kvk"]').value, vi=row.querySelector('[data-f="kvv"]'), v=vi.value;
          // A value that was not a string stays JSON (a number stays a number).
          let val=v; if(vi.dataset.json){ try { val=JSON.parse(v); } catch(e){ val=v; } }
          if(k!=='') next[k]=val;
        });
        it.params[t.dataset.pname]=next; changed(false); return;
      }
      if(f==='rawparams'){
        try { const v=JSON.parse(t.value||'{}'); if(!isObj(v)) throw new Error('not an object'); it.params=v; draftSet(it, 'rawparams'); t.classList.remove('invalid'); changed(false); }
        catch(e){ draftSet(it, 'rawparams', t.value); t.classList.add('invalid'); }
        return;
      }
      if(f.startsWith('expr:')){ it[f.slice(5)]=t.value; changed(false, p); return; }
      if(f==='text:fail'){ it.fail=t.value; changed(false); return; }
      if(f.startsWith('num:')){
        const key=f.slice(4), n=parseInt(t.value,10);
        if(key==='completion'){ it.completion = isNaN(n) ? 1 : n; changed(false, p); return; }
        setField(it, key, isNaN(n)?undefined:n); changed(false, p); return;
      }
      if(f.startsWith('when:')){
        const k=Number(f.slice(5)); const c=Array.isArray(it.cases)&&it.cases[k]; if(!isObj(c)) return;
        const v=t.value; let val=v;
        if(looksJson(v)){ try { val=JSON.parse(v); } catch(e){ val=v; } }
        c.when=val; changed(false); return;
      }
      if(f.startsWith('branchname:')){
        const k=Number(f.slice(11)); if(!Array.isArray(it.branches)) return;
        const br=it.branches[k], v=t.value.trim();
        // Naming a bare-list branch makes it {name, steps} (and back): the
        // paths inside it change, so the tree is drawn again.
        let flipped=false;
        if(v){ if(isObj(br)) br.name=v; else { it.branches[k]={name:v, steps:Array.isArray(br)?br:[]}; flipped=true; } }
        else if(isObj(br)){ delete br.name; if(Object.keys(br).length===1 && Array.isArray(br.steps)){ it.branches[k]=br.steps; flipped=true; } }
        if(flipped){
          const pos=t.selectionStart; changed(true); focusField(p, 'branchname:'+k);
          const el=host.querySelector('[data-p="'+cssEsc(J(p))+'"][data-f="branchname:'+k+'"]'); if(el && pos!=null){ try { el.setSelectionRange(pos,pos); } catch(e){} }
        } else changed(false);
        return;
      }
    }
    function onChange(ev){
      const t=ev.target;
      if(t.dataset.io){ if(t.tagName==='SELECT' || t.type==='checkbox') onIoInput(t); return; }
      const p=readPath(t); if(!p) return;
      const it=getAt(p); if(!isObj(it)) return;
      const f=t.dataset.f||'';
      if(f==='param' && t.dataset.ptype==='bool'){ onInput(ev); return; }
      if(f==='completion'){
        if(t.value==='all') delete it.completion;
        else if(t.value==='any') it.completion='any';
        else it.completion = Number.isInteger(it.completion) ? it.completion : Math.max(1, (Array.isArray(it.branches)?it.branches.length:2)-1);
        keepOpen(it); changed(true); focusField(p, t.value==='n' ? 'num:completion' : 'completion'); return;
      }
      if(f==='test'){ setField(it, 'test', t.value==='after'?'after':undefined); keepOpen(it); changed(true); focusField(p, 'test'); return; }
      if(f==='catch-all' || f==='catch-some' || f==='catch-on'){
        const list = ui.catchList(it.catch) || [];
        if(f==='catch-all'){ it.catch = isObj(it.catch) ? withoutOn(it.catch, list) : list; }
        else if(f==='catch-some'){
          const c=isObj(it.catch)?it.catch:null;
          const on=c && Array.isArray(c.on) && c.on.length ? c.on : ['command'];
          it.catch = c ? Object.assign(c, {on}) : {on, steps:list};
        }
        else {
          const on = isObj(it.catch) && Array.isArray(it.catch.on) ? it.catch.on.slice() : [];
          const k=t.dataset.kind, i=on.indexOf(k);
          if(t.checked && i<0) on.push(k); else if(!t.checked && i>=0) on.splice(i,1);
          if(!on.length){ t.checked=true; ui.toast('Catch at least one kind, or choose “every catchable failure”', 'err'); return; }
          it.catch.on = CATCH_KINDS.filter(x=>on.includes(x)).concat(on.filter(x=>!CATCH_KINDS.includes(x)));
        }
        changed(true); focusField(p, f==='catch-on' ? 'catch-on' : f, t.dataset.kind); return;
      }
    }
    function withoutOn(c, list){
      const rest=Object.assign({}, c); delete rest.on;
      return Object.keys(rest).length===1 && Array.isArray(rest.steps) ? list : rest;
    }
    function keepOpen(it){ openProps.add(it); }
    function focusField(p, f, kind){
      const sel='[data-p="'+cssEsc(J(p))+'"][data-f="'+f+'"]'+(kind?'[data-kind="'+kind+'"]':'');
      const el=host.querySelector(sel); if(el) el.focus();
    }
    function focusCard(p, act){
      const card=host.querySelector('.dz-card[data-p="'+cssEsc(J(p))+'"]'); if(!card) return;
      const b = (act && card.querySelector(':scope > .dz-hd button[data-act="'+act+'"]:not([disabled])')) || card.querySelector(':scope > .dz-hd button[data-act]:not([disabled])');
      if(b) b.focus(); card.scrollIntoView({block:'nearest'});
    }
    function focusIns(segs, at){
      const b=host.querySelector('[data-list="'+cssEsc(J(segs))+'"][data-at="'+at+'"]'); if(b) b.focus();
    }
    function openTool(segs, at){
      tool={list:segs, at}; moving=null; render();
      const sel=host.querySelector('.dz-tool select'); if(sel) sel.focus();
    }
    function closeTool(refocus){
      const t=tool; tool=null; render();
      if(refocus && t) focusIns(t.list, t.at);
    }
    function insert(segs, at, item){
      const list=getAt(segs); if(!Array.isArray(list)) return;
      list.splice(at, 0, item); tool=null;
      changed(true);
      const p=pathOf(item); if(!p) return;
      const card=host.querySelector('.dz-card[data-p="'+cssEsc(J(p))+'"]');
      if(card){
        card.scrollIntoView({block:'nearest'});
        // A block's expression (or a fail message) first, else the first field.
        const f=card.querySelector('.dz-bd [data-f^="expr:"], .dz-bd [data-f="text:fail"]') || card.querySelector('.dz-bd input:not([type=checkbox]):not([type=radio]), .dz-bd textarea');
        (f||card.querySelector('button')).focus();
      }
    }
    function onClick(ev){
      if(ev.target.closest('summary') && ev.target.closest('.dz-props-box')){
        const card=ev.target.closest('.dz-card'); const p=card&&readPath(card); const it=p&&getAt(p);
        const det=ev.target.closest('details');
        if(it) setTimeout(()=>{ if(det.open) openProps.add(it); else openProps.delete(it); }, 0);
        return;
      }
      if(ev.target.closest('summary') && ev.target.closest('.dz-io')){ setTimeout(()=>{ const d=ioHost.querySelector('.dz-io'); ioOpen=!!(d&&d.open); }, 0); return; }
      const b=ev.target.closest('button[data-act]'); if(!b || b.disabled) return;
      const act=b.dataset.act;
      if(act==='ref'){
        const box=b.closest('.dz-refs'); const input=box && box.parentElement.querySelector('input,textarea');
        if(input){ insertAtCursor(input, b.dataset.ins); input.focus(); }
        return;
      }
      if(act==='show-problem'){ const p=problemPath(); if(p) focusCard(p); return; }
      if(act==='io-add'){
        const key = b.dataset.io==='in' ? 'inputs' : 'outputs';
        if(!isObj(extra[key])) extra[key]={};
        const name=freeName(extra[key], b.dataset.io==='in'?'input':'output');
        extra[key][name] = b.dataset.io==='in' ? {type:'string'} : '';
        ioOpen=true; changed(false); renderIo();
        const rows=ioHost.querySelectorAll(`[data-io="${b.dataset.io}"][data-f="name"]`); const last=rows[rows.length-1]; if(last){ last.focus(); last.select(); }
        return;
      }
      if(act==='io-del'){
        const key = b.dataset.io==='in' ? 'inputs' : 'outputs';
        if(isObj(extra[key])){ delete extra[key][b.dataset.key]; if(!Object.keys(extra[key]).length) delete extra[key]; }
        changed(false); renderIo();
        const next=ioHost.querySelector(`[data-act="io-add"][data-io="${b.dataset.io}"]`); if(next) next.focus();
        return;
      }
      if(act==='ins'){ openTool(readList(b), Number(b.dataset.at)); return; }
      if(act==='tool-close'){ closeTool(true); return; }
      if(act==='tool-cmd' || act==='tool-block'){
        const box=b.closest('.dz-tool'), segs=readList(box), at=Number(box.dataset.at);
        if(act==='tool-cmd'){
          const sel=box.querySelector('select'); const cmd=sel.value;
          if(!cmd){ sel.focus(); ui.toast('Select a command to add','err'); return; }
          insert(segs, at, {command:cmd, params:ui.defaultParamsFor(cmd)});
        } else {
          const k=KINDS.find(x=>x.k===b.dataset.kind); if(!k) return;
          const item=k.make(); openProps.add(item); insert(segs, at, item);
        }
        return;
      }
      if(act==='cancel-move'){ const m=moving; moving=null; render(); if(m) focusCard(m, 'move'); return; }
      if(act==='move-here'){
        if(!moving) return;
        const item=getAt(moving); const to=moveItem(moving, readList(b), Number(b.dataset.at));
        moving=null; changed(true); const p=pathOf(item); if(p) focusCard(p, 'move');
        if(!to) ui.toast('An activity cannot move into itself','err');
        return;
      }
      const p=readPath(b); if(!p) return;
      const it=getAt(p);
      if(act==='up' || act==='down'){
        const list=getAt(p.slice(0,-1)), i=p[p.length-1], j=act==='up'?i-1:i+1;
        if(!Array.isArray(list) || j<0 || j>=list.length) return;
        [list[i], list[j]]=[list[j], list[i]];
        changed(true); focusCard(p.slice(0,-1).concat(j), act); return;
      }
      if(act==='move'){ moving=p; tool=null; render(); const first=host.querySelector('.dz-target'); if(first) first.focus(); return; }
      if(act==='del'){
        const remove=()=>{
          const list=getAt(p.slice(0,-1)), i=p[p.length-1];
          list.splice(i,1); changed(true);
          if(list.length) focusCard(p.slice(0,-1).concat(Math.min(i, list.length-1)), 'del'); else focusIns(p.slice(0,-1), 0);
        };
        const n=countIn(it);
        if(n>0) ui.confirmDialog('Remove this '+labelOf(it)+'?', 'It holds '+ui.plural(n,'activity','activities')+', which are removed with it. Closing the editor without saving brings them back.', 'Remove block').then(ok=>{ if(ok) remove(); });
        else remove();
        return;
      }
      if(act==='kvadd'){
        if(!isObj(it.params)) it.params={};
        const pn=b.dataset.pname; const obj=isObj(it.params[pn]) ? it.params[pn] : (it.params[pn]={});
        if(obj['']===undefined) obj['']='';
        changed(true);
        const blank=Array.from(host.querySelectorAll('[data-p="'+cssEsc(J(p))+'"][data-f="kvk"][data-pname="'+cssEsc(pn)+'"]')).find(x=>x.value===''); if(blank) blank.focus();
        return;
      }
      if(act==='kvdel'){
        const pn=b.dataset.pname, ri=Number(b.dataset.ri); const obj=isObj(it.params)&&it.params[pn];
        if(isObj(obj)){ const k=Object.keys(obj)[ri]; if(k!==undefined) delete obj[k]; changed(true); }
        return;
      }
      // Block structure.
      const k=Number(b.dataset.k);
      const add=(key, value, focus)=>{ it[key]=value; keepOpen(it); changed(true); if(focus) focusIns(focus, 0); };
      if(act==='add-else') return add('else', [], p.concat('else'));
      if(act==='rm-else' || act==='rm-default' || act==='rm-finally' || act==='rm-catch'){
        const key=act.slice(3); const list = key==='catch' ? ui.catchList(it.catch) : it[key];
        const n=Array.isArray(list) ? list.reduce((s,x)=>s+1+countIn(x),0) : 0;
        const go=()=>{ delete it[key]; if(key==='finally') delete it.finally_timeout_ms; changed(true); focusCard(p); };
        if(n>0) ui.confirmDialog('Remove '+key+'?', 'It holds '+ui.plural(n,'activity','activities')+', which are removed with it.', 'Remove '+key).then(ok=>{ if(ok) go(); });
        else go();
        return;
      }
      if(act==='add-default') return add('default', [], p.concat('default'));
      if(act==='add-catch') return add('catch', [], p.concat('catch'));
      if(act==='add-finally') return add('finally', [], p.concat('finally'));
      if(act==='add-case'){ if(!Array.isArray(it.cases)) it.cases=[]; it.cases.push({when:'', steps:[]}); changed(true); focusField(p, 'when:'+(it.cases.length-1)); return; }
      if(act==='add-branch'){ if(!Array.isArray(it.branches)) it.branches=[]; it.branches.push([]); changed(true); focusIns(p.concat('branches', it.branches.length-1), 0); return; }
      if(act==='rm-case' || act==='rm-branch'){
        const key = act==='rm-case' ? 'cases' : 'branches'; const arr=it[key]; if(!Array.isArray(arr) || !arr[k]) return;
        const list = act==='rm-case' ? arr[k].steps : ui.branchList(arr[k]);
        const n=Array.isArray(list) ? list.reduce((s,x)=>s+1+countIn(x),0) : 0;
        const go=()=>{ arr.splice(k,1); changed(true); focusCard(p); };
        const what = act==='rm-case' ? 'case '+(k+1) : 'branch '+(k+1);
        if(n>0) ui.confirmDialog('Remove '+what+'?', 'It holds '+ui.plural(n,'activity','activities')+', which are removed with it.', 'Remove '+(act==='rm-case'?'case':'branch')).then(ok=>{ if(ok) go(); });
        else go();
        return;
      }
    }
    function onKeydown(ev){
      if(ev.key!=='Escape' || !host || !host.isConnected || host.offsetParent===null) return;
      if(tool){ ev.stopPropagation(); ev.preventDefault(); closeTool(true); return; }
      if(moving){ ev.stopPropagation(); ev.preventDefault(); const m=moving; moving=null; render(); focusCard(m, 'move'); }
    }
    let refsTimer=null;
    function onFocusIn(ev){
      const t=ev.target;
      if(t.dataset && t.dataset.refs){ clearTimeout(refsTimer); host.querySelectorAll('.dz-refs').forEach(x=>{ if(x.parentElement!==t.parentElement){ x.hidden=true; x.innerHTML=''; } }); showRefs(t); }
      else if(t.closest && t.closest('.dz-refs')) clearTimeout(refsTimer);
    }
    // A completions box stays while focus is in its field or on its chips.
    function onFocusOut(){
      clearTimeout(refsTimer);
      refsTimer=setTimeout(()=>{
        if(!host) return;
        host.querySelectorAll('.dz-refs:not([hidden])').forEach(box=>{
          const input=box.parentElement.querySelector('[data-refs]');
          if(!box.contains(document.activeElement) && document.activeElement!==input){ box.hidden=true; box.innerHTML=''; }
        });
      }, 150);
    }
    function onMouseDown(ev){ if(ev.target.closest('.dz-ref')) ev.preventDefault(); }   // keep the field focused
    // Drag and drop (a mouse alternative to Move).
    function onDragStart(ev){
      const g=ev.target.closest && ev.target.closest('.dz-grip'); if(!g){ return; }
      dragging=readPath(g); if(!dragging) return;
      try { ev.dataTransfer.setData('text/plain', labelOf(getAt(dragging))); ev.dataTransfer.effectAllowed='move'; } catch(e){}
      host.classList.add('dz-dragging');
      const card=g.closest('.dz-card'); if(card) card.classList.add('dz-is-moving');
    }
    function dropTarget(ev){
      const t=ev.target.closest && ev.target.closest('.dz-ins'); if(!t || !dragging) return null;
      const segs=readList(t); if(!segs || isPrefix(dragging, segs)) return null;
      return t;
    }
    function onDragOver(ev){ const t=dropTarget(ev); if(!t) return; ev.preventDefault(); host.querySelectorAll('.dz-over').forEach(x=>x!==t&&x.classList.remove('dz-over')); t.classList.add('dz-over'); }
    function onDragLeave(ev){ const t=ev.target.closest && ev.target.closest('.dz-ins'); if(t) t.classList.remove('dz-over'); }
    function onDrop(ev){
      const t=dropTarget(ev); if(!t) return;
      ev.preventDefault();
      const item=getAt(dragging); moveItem(dragging, readList(t), Number(t.dataset.at));
      dragging=null; host.classList.remove('dz-dragging'); changed(true);
      const p=pathOf(item); if(p) focusCard(p);
    }
    function onDragEnd(){ dragging=null; if(host){ host.classList.remove('dz-dragging'); host.querySelectorAll('.dz-over,.dz-is-moving').forEach(x=>x.classList.remove('dz-over','dz-is-moving')); } }

    // -- Public ---------------------------------------------------------------------
    function attach(el){
      el.addEventListener('input', onInput);
      el.addEventListener('change', onChange);
      el.addEventListener('click', onClick);
    }
    return {
      // host: the activity tree; io: the inputs/outputs panel; status: the check line.
      mount(h, io, status){
        host=h; ioHost=io; statusEl=status;
        attach(host); attach(ioHost); statusEl.addEventListener('click', onClick);
        // Esc first cancels a Move or closes the toolbox, wherever focus is,
        // before the editor's own Esc closes it.
        document.addEventListener('keydown', onKeydown, true);
        host.addEventListener('focusin', onFocusIn); host.addEventListener('focusout', onFocusOut);
        host.addEventListener('mousedown', onMouseDown);
        host.addEventListener('dragstart', onDragStart); host.addEventListener('dragover', onDragOver);
        host.addEventListener('dragleave', onDragLeave); host.addEventListener('drop', onDrop); host.addEventListener('dragend', onDragEnd);
      },
      // The definition's steps and its other fields, edited in place.
      load(steps, rest){ root=Array.isArray(steps)?steps:[]; extra=isObj(rest)?rest:{}; tool=null; moving=null; problem=null; scopes=null; inputsInfo=[]; checkSeq++; },
      render(){ render(); checkSoon(); },
      // Appends a command step to the top-level list (the "Add step" bar).
      addCommand(cmd){
        insert([], root.length, {command:cmd, params:ui.defaultParamsFor(cmd)});
      },
      // Stops pending checks (the editor closed or left the visual tab).
      stop(){ clearTimeout(checkTimer); checkSeq++; }
    };
  };
})();
)JS";

} // namespace Orcha::Agent
