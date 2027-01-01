// Workflow designer flow (slice D2): toolbox inserts commands and blocks into
// nested lists, block settings, completions from the server's scopes, server
// problems pinned to the activity, keyboard Move, drag and drop, inputs and
// outputs, Esc handling, and a lossless round trip through JSON and a save.
// Drives the real UI and reads results back through the API.
//
// usage: node designer-flow.mjs <baseUrl> <outDir> [width=1440] [height=900]
// needs: a running agent with the echo plugin and admin auth (see SKILL.md "Run it").
// note:  saves a job named "designer-flow-job" (deleted first if it exists).
import { openBrowser, sleep } from './cdp.mjs';

const [base, out, W = '1440', H = '900'] = process.argv.slice(2);
if (!base || !out) { console.error('usage: node designer-flow.mjs <baseUrl> <outDir> [width] [height]'); process.exit(2); }
const b = await openBrowser({ out, width: +W, height: +H });
const { ev, check, val } = b;
const S = JSON.stringify;
// The job store keeps JSON with sorted keys: compare canonically.
const canon = (v) => Array.isArray(v) ? v.map(canon) : v && typeof v === 'object' ? Object.fromEntries(Object.keys(v).sort().map(k => [k, canon(v[k])])) : v;
const same = (a, b) => S(canon(a)) === S(canon(b));
const api = (method, path, body) => ev(`fetch(${S(path)},{method:${S(method)},headers:{Authorization:sessionStorage.getItem('orcha_auth'),'Content-Type':'application/json'}${body ? `,body:${S(S(body))}` : ''}}).then(r=>r.json())`);
const def = async () => { await ev(`document.querySelector('.tab[data-deftab=json]').click(); 1`); await sleep(400); const d = JSON.parse(await val('jDef')); await ev(`document.querySelector('.tab[data-deftab=visual]').click(); 1`); await sleep(400); return d; };
const click = (sel) => ev(`(()=>{const e=document.querySelector(${S(sel)}); if(!e) return false; e.click(); return true;})()`);
const type = (sel, v) => ev(`(()=>{const e=document.querySelector(${S(sel)}); if(!e) return false; e.focus(); e.value=${S(v)}; e.dispatchEvent(new Event('input',{bubbles:true})); return true;})()`);
const choose = (sel, v) => ev(`(()=>{const e=document.querySelector(${S(sel)}); if(!e) return false; e.value=${S(v)}; e.dispatchEvent(new Event('change',{bubbles:true})); return true;})()`);
const P = (p) => `[data-p='${S(p)}']`;
const L = (segs, at) => `[data-list='${S(segs)}'][data-at="${at}"]`;
const settled = async () => { await sleep(700); return b.until(`(k=>k==='ok'||k==='err'||k==='warn')(document.getElementById('dzStatus').dataset.kind) && document.getElementById('dzStatus').dataset.kind`, 6000); };
const addBlock = async (segs, at, kind) => { check(`open toolbox ${S(segs)}@${at}`, await click(L(segs, at))); await sleep(100); check(`add ${kind}`, await click(`.dz-tool [data-act="tool-block"][data-kind="${kind}"]`)); await sleep(150); };
const addCmd = async (segs, at, cmd) => { await click(L(segs, at)); await sleep(100); await choose('.dz-tool select', cmd); check(`add ${cmd} step in ${S(segs)}`, await click('.dz-tool [data-act="tool-cmd"]')); await sleep(150); };

await b.login(base, '#/jobs');
for (const j of ((await api('GET', '/api/jobs')).jobs || []).filter(x => x.name === 'designer-flow-job')) await api('DELETE', '/api/jobs/' + j.id);
await ev(`localStorage.removeItem('orcha_deftab'); document.getElementById('newJob').click(); 1`); await sleep(1200);
check('designer shows the default steps', await ev(`document.querySelectorAll('#defSteps .dz-card').length`) === 2);
check('checked on the server', await settled() === 'ok', await b.text('#dzStatus'));

// An if block at the end; its condition gets completions from the scopes.
await addBlock([], 2, 'if');
check('settings open on a new block', await ev(`!!document.querySelector(${S(`${P([2])} details.dz-props-box[open]`)})`));
await ev(`document.querySelector(${S(`${P([2])}[data-f="expr:if"]`)}).focus(); 1`); await sleep(150);
check('completions list earlier names', await b.until(`[...document.querySelectorAll('.dz-refs:not([hidden]) .dz-ref')].map(x=>x.dataset.ins).includes('steps.greet.output')`, 4000));
check('insert a completion', await click(`.dz-refs:not([hidden]) .dz-ref[data-ins="steps.greet.output"]`));
await type(`${P([2])}[data-f="expr:if"]`, "steps.greet.output.echoed == 'Hello from Orcha'");
check('valid after the condition', await settled() === 'ok', await b.text('#dzStatus'));

// A broken expression: the problem is pinned to the block.
await type(`${P([2])}[data-f="expr:if"]`, 'steps.greet.output ==');
check('problem shown', await settled() === 'err');
check('problem pinned to the if card', await ev(`document.querySelector(${S(`.dz-card${P([2])}`)}).classList.contains('dz-invalid') && !document.querySelector(${S(`.dz-card${P([2])} > .dz-problem`)}).hidden`));
await b.shot('d1-problem');
await type(`${P([2])}[data-f="expr:if"]`, "steps.greet.output.echoed == 'Hello from Orcha'");
check('problem cleared', await settled() === 'ok' && await ev(`!document.querySelector('.dz-invalid')`));

// then: a command; else added; a foreach over an input inside else.
await addCmd([2, 'then'], 0, 'echo');
await type(`${P([2, 'then', 0])}[data-f="param"][data-pname="message"]`, 'then ran');
await click(`[data-act="add-else"]${P([2])}`); await sleep(150);
await addBlock([2, 'else'], 0, 'foreach');
await click('.dz-io > summary'); await sleep(100);
await click('[data-act="io-add"][data-io="in"]'); await sleep(100);
await type('[data-io="in"][data-key="input1"][data-f="name"]', 'hosts');
await choose('[data-io="in"][data-key="hosts"][data-f="type"]', 'array');
await type('[data-io="in"][data-key="hosts"][data-f="default"]', '["a","b"]');
await type(`${P([2, 'else', 0])}[data-f="expr:foreach"]`, 'inputs.hosts');
await type(`${P([2, 'else', 0])}[data-f="num:max_parallel"]`, '2');
await addCmd([2, 'else', 0, 'steps'], 0, 'echo');
await ev(`document.querySelector(${S(`${P([2, 'else', 0, 'steps', 0])}[data-pname="message"]`)}).focus(); 1`); await sleep(100);
check('loop.item offered in the body', await b.until(`[...document.querySelectorAll('.dz-refs:not([hidden]) .dz-ref')].some(x=>x.dataset.ins==='{{loop.item}}')`, 4000));
await type(`${P([2, 'else', 0, 'steps', 0])}[data-pname="message"]`, 'host {{loop.item}}');
await click('[data-act="io-add"][data-io="out"]'); await sleep(100);
await type('[data-io="out"][data-key="output1"][data-f="value"]', '{{step3.output}}');
check('valid with inputs, loop and outputs', await settled() === 'ok', await b.text('#dzStatus'));

// Branches (named, completion any) and a try with a filtered catch.
await addBlock([], 3, 'branches');
// Naming a bare-list branch changes the paths inside it: they must follow at once
// (no other re-render in between), and the name field keeps focus.
await type(`${P([3])}[data-f="branchname:1"]`, 'slow');
check('named branch: its list path follows', await ev(`!!document.querySelector(${S(L([3, 'branches', 1, 'steps'], 0))}) && !document.querySelector(${S(L([3, 'branches', 1], 0))})`));
check('named branch: name field keeps focus', await ev(`document.activeElement && document.activeElement.dataset.f==='branchname:1'`));
await addCmd([3, 'branches', 1, 'steps'], 0, 'echo');
await type(`${P([3, 'branches', 1, 'steps', 0])}[data-pname="message"]`, 'in slow');
check('typing inside a named branch is kept', (await def()).steps[3].branches[1].steps[0].params.message === 'in slow');
await choose(`${P([3])}[data-f="completion"]`, 'any');
await addCmd([3, 'branches', 0], 0, 'echo');
await addBlock([], 4, 'try');
await addCmd([4, 'try'], 0, 'echo');
await ev(`document.querySelector(${S(`${P([4])}[data-f="catch-some"]`)}).click(); 1`); await sleep(150);
await ev(`document.querySelector(${S(`${P([4])}[data-f="catch-on"][data-kind="timeout"]`)}).click(); 1`); await sleep(150);
await addCmd([4, 'catch', 'steps'], 0, 'echo');
await ev(`document.querySelector(${S(`${P([4, 'catch', 'steps', 0])}[data-pname="message"]`)}).focus(); 1`); await sleep(100);
check('error.* offered in catch', await b.until(`[...document.querySelectorAll('.dz-refs:not([hidden]) .dz-ref')].some(x=>x.dataset.ins==='{{error.message}}')`, 4000));
await type(`${P([4, 'catch', 'steps', 0])}[data-pname="message"]`, 'caught {{error.message}}');
check('valid with branches and try', await settled() === 'ok', await b.text('#dzStatus'));
await b.shot('d2-tree');
await ev(`document.documentElement.dataset.theme='dark'; 1`); await sleep(150);
await b.shot('d2-tree-dark');
await ev(`document.querySelector('#defSteps').scrollIntoView(); document.querySelector('.dz-io > summary') && document.querySelector('.dz-io').scrollIntoView(); 1`); await sleep(150);
await b.shot('d2-io-dark');
await ev(`document.documentElement.dataset.theme='light'; 1`);

// Keyboard Move: "repeat" (item 1) into the try body.
await click(`[data-act="move"]${P([1])}`); await sleep(150);
check('move banner', await ev(`!!document.querySelector('.dz-moving')`));
check('focus on the first target', await ev(`document.activeElement && document.activeElement.dataset.act==='move-here'`));
// Esc cancels the move and keeps the editor open.
await b.key('Escape', 'Escape', 27); await sleep(150);
check('Esc cancels move, editor stays', await ev(`!document.querySelector('.dz-moving') && document.getElementById('modal').classList.contains('show')`));
await click(`[data-act="move"]${P([1])}`); await sleep(150);
check('move into try body', await click(`[data-act="move-here"]${L([4, 'try'], 1)}`)); await sleep(200);
let d = await def();
check('moved', d.steps[3].try[1] && d.steps[3].try[1].name === 'repeat' && d.steps.length === 4, d.steps.map(s => s.name || s.command || Object.keys(s)[0]));
check('moved step now refers to a step it can see', await settled() === 'ok', await b.text('#dzStatus'));

// Esc closes an open toolbox, not the editor.
await click(L([], 0)); await sleep(100);
await b.key('Escape', 'Escape', 27); await sleep(150);
check('Esc closes the toolbox only', await ev(`!document.querySelector('.dz-tool') && document.getElementById('modal').classList.contains('show')`));

// Drag and drop: the try's first step to the top level end.
await ev(`(()=>{const g=document.querySelector(${S(`.dz-grip${P([3, 'try', 0])}`)}); const t=document.querySelector(${S(`.dz-ins${L([], 4)}`)}); const dt=new DataTransfer();
  g.dispatchEvent(new DragEvent('dragstart',{bubbles:true,dataTransfer:dt})); t.dispatchEvent(new DragEvent('dragover',{bubbles:true,cancelable:true,dataTransfer:dt}));
  t.dispatchEvent(new DragEvent('drop',{bubbles:true,cancelable:true,dataTransfer:dt})); g.dispatchEvent(new DragEvent('dragend',{bubbles:true,dataTransfer:dt})); return 1;})()`);
await sleep(200);
d = await def();
check('dragged to the end', d.steps.length === 5 && d.steps[4].command === 'echo' && d.steps[3].try.length === 1, d.steps.map(s => Object.keys(s).join('/')));

// Structure written as the engine expects.
const e = d.steps;
check('if/else/foreach shape', e[1].if.startsWith('steps.greet') && e[1].then[0].params.message === 'then ran' && e[1].else[0].foreach === 'inputs.hosts' && e[1].else[0].max_parallel === 2 && e[1].else[0].steps[0].params.message === 'host {{loop.item}}', e[1]);
check('branches shape', e[2].completion === 'any' && Array.isArray(e[2].branches[0]) && e[2].branches[1].name === 'slow' && e[2].branches[1].steps.length === 1, e[2]);
check('try shape', S(e[3].catch.on) === S(['command', 'timeout']) && e[3].catch.steps.length === 1 && e[3].try[0].name === 'repeat', e[3]);
check('inputs and outputs', S(d.inputs) === S({ hosts: { type: 'array', default: ['a', 'b'] } }) && d.outputs.output1 === '{{step3.output}}', [d.inputs, d.outputs]);

// Round trip: JSON -> visual -> save, then the API returns the same definition.
const before = S(d);
await ev(`document.getElementById('jName').value='designer-flow-job'; 1`);
await click('#modalSave'); await b.until(`!document.getElementById('modal').classList.contains('show')`, 6000);
const saved = ((await api('GET', '/api/jobs')).jobs || []).find(x => x.name === 'designer-flow-job');
check('saved definition is the edited one', saved && same(saved.definition, JSON.parse(before)), saved && saved.definition);

// Reopen: unedited fields survive a visual save byte for byte.
if (saved) {
  const extraDef = Object.assign({ timeout_ms: 60000, custom_key: { keep: true } }, saved.definition);
  extraDef.steps[0].retry = { max_attempts: 2 }; extraDef.steps[2].description = 'kept';
  const put = await api('PUT', '/api/jobs/' + saved.id, { name: 'designer-flow-job', definition: extraDef, enabled: true });
  check('extra fields stored', put && !put.error, put);
  await b.login(base, '#/jobs/' + saved.id); await sleep(600);   // reload: the page caches jobs
  await click('#editJob'); await sleep(1200);
  check('reopens in the designer', await ev(`document.querySelectorAll('#defSteps .dz-card').length`) > 5);
  await b.shot('d3-reopen');
  await click('#modalSave'); await b.until(`!document.getElementById('modal').classList.contains('show')`, 6000);
  const again = (await api('GET', '/api/jobs/' + saved.id));
  check('unedited fields kept', same((again.job || again).definition, extraDef), (again.job || again).definition);
}
await b.finish();
