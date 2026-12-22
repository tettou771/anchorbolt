// Drives headless Chrome over CDP for scripts/dev/dashboard-smoke.sh: the
// dashboard loads under its Content Security Policy, the login works, and
// clicking through the wall, an app's detail view (thumbnail, time slider,
// status image, live view), the approvals panel and every settings tab
// causes no CSP or Trusted Types violation and no script error, and starts
// no Worker. Then the same build with serve --e2e-preview: the E2E Worker
// starts and passes its selftest, and the Trusted Types policies are the
// ones allowed, in the page and in the Worker.
//   node run.mjs <server url> <app id> <operator token file> <chrome> <work dir> <preview server url>
// Env: CHROME_TMPDIR (a short dir; Chrome's sockets live there), CDP_PORT
// (Chrome's debugging port; default a random one in 18800-18939, apart from
// the server's ports in dashboard-smoke.sh).
import { spawn, execFileSync } from 'node:child_process';
import fs from 'node:fs';

const [URL, APP, TOKFILE, CHROME, WORK, PURL] = process.argv.slice(2);
const TOKEN = fs.readFileSync(TOKFILE, 'utf8').trim();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

fs.mkdirSync(WORK + '/chrome-profile', { recursive: true });
fs.mkdirSync(WORK + '/home', { recursive: true });
const port = +process.env.CDP_PORT || 18800 + Math.floor(Math.random() * 140);
const log = fs.openSync(WORK + '/chrome.out', 'a');
const chrome = spawn(CHROME, ['--headless=new', '--remote-debugging-port=' + port,
  '--remote-debugging-address=127.0.0.1', '--user-data-dir=' + WORK + '/chrome-profile', '--no-first-run',
  '--no-default-browser-check', '--disable-extensions', '--disable-sync', '--disable-background-networking',
  '--disable-component-update', '--no-proxy-server', '--password-store=basic', '--use-mock-keychain',
  '--window-size=1440,900', 'about:blank'],
  { stdio: ['ignore', log, log],
    env: { ...process.env, TMPDIR: process.env.CHROME_TMPDIR || WORK, HOME: WORK + '/home' } });
// The PID and its start time (as dashboard-smoke.sh reads it), so a cleanup
// stops this Chrome only, never a process that got the PID later.
const startOf = (pid) => {
  try { return fs.readFileSync(`/proc/${pid}/stat`, 'utf8').replace(/^.*\) /, '').split(' ')[19]; } catch {}
  try { return execFileSync('ps', ['-o', 'lstart=', '-p', String(pid)]).toString().trim(); } catch { return ''; }
};
fs.writeFileSync(WORK + '/chrome.pid', String(chrome.pid));
fs.writeFileSync(WORK + '/chrome.start', startOf(chrome.pid));

let bad = 0;
const check = (what, ok, more = '') => {
  console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${more ? ' (' + more + ')' : ''}`);
  if (!ok) bad++;
};
// What the page reported that it should not have: CSP and Trusted Types
// violations (the event, in every document), console errors, exceptions,
// and the browser's own error log lines. Expected: 401s from the API before
// the login (the page asks, then shows its login), and /favicon.ico (none).
const problems = [];
const expected = (t) => /status of 401/.test(t) || /favicon\.ico/.test(t);
// Workers the pages start (Target.attachedToTarget): {url, sessionId}.
const workers = [];

let exitCode = 1;
try {
  let target;
  for (let i = 0; i < 150 && !target; i++) {
    try { target = (await (await fetch(`http://127.0.0.1:${port}/json/list`)).json()).find((t) => t.type === 'page'); } catch {}
    if (!target) await sleep(100);
  }
  if (!target) throw new Error('Chrome did not start (see ' + WORK + '/chrome.out)');
  const ws = new WebSocket(target.webSocketDebuggerUrl);
  let id = 0;
  const pending = new Map();
  ws.onmessage = (ev) => {
    const m = JSON.parse(ev.data);
    if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); return; }
    // A Worker: what it reports goes to the same list (a Worker's CSP
    // violations come as its console's security messages); it runs once
    // its console is watched.
    if (m.method === 'Target.attachedToTarget') {
      const s = m.params.sessionId;
      workers.push({ url: m.params.targetInfo.url, type: m.params.targetInfo.type, sessionId: s });
      Promise.all([send('Runtime.enable', {}, s), send('Log.enable', {}, s)])
        .then(() => send('Runtime.runIfWaitingForDebugger', {}, s));
      return;
    }
    const at = m.sessionId ? 'worker ' : '';
    if (m.method === 'Page.javascriptDialogOpening') send('Page.handleJavaScriptDialog', { accept: false });
    if (m.method === 'Runtime.bindingCalled' && m.params.name === 'abViolation') problems.push(at + 'violation: ' + m.params.payload);
    if (m.method === 'Runtime.consoleAPICalled' && m.params.type === 'error')
      problems.push(at + 'console.error: ' + JSON.stringify(m.params.args.map((a) => a.value ?? a.description)).slice(0, 300));
    if (m.method === 'Runtime.exceptionThrown')
      problems.push(at + 'exception: ' + JSON.stringify(m.params.exceptionDetails.exception?.description || m.params.exceptionDetails.text).slice(0, 300));
    if (m.method === 'Log.entryAdded' && (m.params.entry.level === 'error' || m.params.entry.source === 'security')) {
      const t = m.params.entry.text + ' ' + (m.params.entry.url || '');
      if (!expected(t)) problems.push(at + 'log: ' + t.slice(0, 300));
    }
  };
  await new Promise((r) => (ws.onopen = r));
  const send = (method, params = {}, sessionId) => new Promise((res) => {
    const i = ++id; pending.set(i, res); ws.send(JSON.stringify({ id: i, method, params, ...(sessionId && { sessionId }) }));
  });
  const ev = async (expr, sessionId) => {
    const m = await send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true }, sessionId);
    if (m.error || m.result.exceptionDetails) throw new Error('eval: ' + JSON.stringify(m.error || m.result.exceptionDetails).slice(0, 800));
    return m.result.result.value;
  };
  const until = async (expr, ms = 8000) => {
    for (let i = 0; i < ms / 100; i++) { try { if (await ev(expr)) return true; } catch {} await sleep(100); }
    return false;
  };
  const go = async (url) => { await send('Page.navigate', { url }); await sleep(800); };
  const click = async (sel, ms = 700) => {
    const found = await ev(`(() => { const e = document.querySelector(${JSON.stringify(sel)}); if (e) e.click(); return !!e; })()`);
    check('click ' + sel, found);
    await sleep(ms);
  };
  await send('Page.enable'); await send('Runtime.enable'); await send('Log.enable');
  await send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: true, flatten: true });
  // Every document reports its violations through a binding (CDP's, not the
  // page's: the page's CSP does not apply to it).
  await send('Runtime.addBinding', { name: 'abViolation' });
  await send('Page.addScriptToEvaluateOnNewDocument', { source:
    `document.addEventListener('securitypolicyviolation', e => abViolation(e.effectiveDirective + ' ' +
      e.blockedURI + ' ' + e.sourceFile + ':' + e.lineNumber + ' ' + (e.sample || '')));` });

  // 1. Not signed in: the page and its login overlay.
  await go(URL + '/');
  check('dashboard loads (script ran, login shown)',
        await until(`typeof refresh === 'function' && !document.getElementById('login').hidden`));
  check('without --e2e-preview: no E2E selftest on the page', await ev(`!('e2eSelftest' in document.documentElement.dataset)`));
  check('stylesheet applied', await ev(`getComputedStyle(document.body).backgroundColor === 'rgb(22, 24, 29)'`));
  // The listener sees a violation: an HTML string into innerHTML is refused
  // (Trusted Types), and reported once.
  const before = problems.length;
  const refused = await ev(`(() => { try { document.createElement('div').innerHTML = '<b>x</b>'; return false; } catch (e) { return e instanceof TypeError; } })()`);
  await sleep(300);
  check('Trusted Types refuse an HTML string, and the smoke sees the report',
        refused && problems.slice(before).some((p) => /^violation: require-trusted-types-for /.test(p)),
        problems.slice(before).join(' | '));
  problems.length = before;

  // 2. Login through the page itself.
  await ev(`document.getElementById('loginTok').value = ${JSON.stringify(TOKEN)}`);
  await click('#loginBtn', 1500);
  check('login with an operator token', await until(`document.getElementById('login').hidden &&
    !document.getElementById('gearBtn').hidden`));
  check('the app is on the wall', await until(`!!document.getElementById('app-${APP}')`));
  check('its thumbnail loads', await until(`(() => { const i = document.querySelector('#app-${APP} .thumbWrap img');
    return i && !i.hidden && i.complete && i.naturalWidth > 0; })()`));

  // 3. The detail view.
  await click(`#app-${APP}`, 2500);
  check('detail open', await until(`!document.getElementById('detail').hidden`));
  check('status image loads', await until(`(() => { const i = document.querySelector('#dImages figure img');
    return i && i.complete && i.naturalWidth > 0; })()`));
  check('a graph is drawn', await until(`!!document.querySelector('#dGraphs .graph canvas')`));
  check('time slider shown', await until(`!document.getElementById('dScrubWrap').hidden`, 10000));
  await click('#dScrubPlay', 1200);
  await click('#dScrubPlay', 300);
  check('play / pause glyphs', await ev(`document.getElementById('dScrubPlay').textContent === '\\u25B6'`));
  await click('#dLogErr', 300); await click('#dLogErr', 300);
  check('Live button shown', await until(`!document.getElementById('dLiveBtn').hidden &&
    !document.getElementById('dBtns').hidden`, 10000));
  // The live view: fetch() of /api/live/<id>/stream (one chunked response,
  // frames as records), each frame shown through a blob: URL.
  await click('#dLiveBtn', 500);
  check('live frames arrive and show (stream over fetch, blob: images)', await until(`(() => {
    const i = document.getElementById('dLiveImg');
    return !document.getElementById('dLiveWrap').hidden && i.complete && i.naturalWidth > 0 && i.src.startsWith('blob:'); })()`, 15000));
  await ev(`document.querySelector('#dLiveModes [data-mode=detail]')?.click()`); await sleep(800);
  await click('#dLiveExpand', 500);
  await ev(`setLiveExpanded(false)`);
  await click('#dLiveClose', 500);
  await click('#dClose', 500);

  // 4. Approvals and the settings tabs (each pane loads its list).
  await ev(`document.getElementById('apprBtn').hidden = false`);   // shown only while some wait
  await click('#apprBtn', 800); await click('#apprBtn', 300);
  await click('#gearBtn', 1200);
  check('settings open', await until(`!document.getElementById('settings').hidden`));
  for (const p of ['pOps', 'pNotify', 'pAi', 'pApps']) {
    await click(`.sTab[data-pane=${p}]`, 900);
    check(`settings tab ${p}`, await ev(`!document.getElementById('${p}').hidden`));
  }
  await click('.sTab[data-pane=pNotify]', 900);
  await click('#sSinkAdd', 500);
  // The webhook guide opens in a new tab (target=_blank, rel=noopener; the
  // dashboard has Cross-Origin-Opener-Policy: same-origin).
  // A real click (CDP input): a script's click() would meet the popup blocker.
  const at = await ev(`(() => { const r = document.querySelector('#pNotify .sHelpLink').getBoundingClientRect();
    return [r.x + r.width / 2, r.y + r.height / 2]; })()`);
  for (const type of ['mousePressed', 'mouseReleased'])
    await send('Input.dispatchMouseEvent', { type, x: at[0], y: at[1], button: 'left', clickCount: 1 });
  let guide = false;
  for (let i = 0; i < 50 && !guide; i++) {
    const tabs = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
    guide = tabs.some((t) => t.type === 'page' && t.url === URL + '/help/notify' && /webhook setup/.test(t.title));
    if (!guide) await sleep(100);
  }
  check('webhook guide opens in a new tab', guide,
        guide ? '' : JSON.stringify((await (await fetch(`http://127.0.0.1:${port}/json/list`)).json()).map((t) => [t.type, t.url, t.title])) + ' at ' + at);
  await click('#sClose', 300);
  await click('#logoutBtn', 1500);
  check('logout shows the login again', await until(`!document.getElementById('login').hidden`));

  // 5. The guide and an image on their own, under their CSPs: the guide
  // styled by its stylesheet; the thumbnail shown by the browser's own image
  // viewer, which styles itself inline (the image's CSP allows that).
  await go(URL + '/help/notify');
  check('webhook guide styled', await until(`getComputedStyle(document.body).maxWidth === '720px'`));
  await ev(`fetch('/api/login', {method: 'POST', headers: {'Content-Type': 'application/json'},
    body: JSON.stringify({token: ${JSON.stringify(TOKEN)}})}).then(r => r.status)`);
  await go(URL + '/api/thumb/' + APP);
  check('a thumbnail opened on its own shows', await until(`document.images.length === 1 && document.images[0].naturalWidth > 0`));
  check('without --e2e-preview: no page started a Worker', workers.length === 0, JSON.stringify(workers));

  // 6. serve --e2e-preview: the E2E Worker. The page's one Trusted Types
  // policy is kept where this test can reach it (a CDP script, run before
  // the page's own; the page cannot see it otherwise).
  await send('Page.addScriptToEvaluateOnNewDocument', { source:
    `if (self.trustedTypes) { const made = {}, create = trustedTypes.createPolicy.bind(trustedTypes);
       Object.defineProperty(self, 'abPolicies', { value: made });
       trustedTypes.createPolicy = (name, rules) => (made[name] = create(name, rules)); }` });
  await go(PURL + '/');
  check('preview: dashboard loads', await until(`typeof refresh === 'function'`));
  check('preview: the Worker passes its selftest', await until(`/^pass /.test(document.documentElement.dataset.e2eSelftest)`, 60000),
        await ev(`document.documentElement.dataset.e2eSelftest`));
  console.log('  data-e2e-selftest="' + await ev(`document.documentElement.dataset.e2eSelftest`) + '"');
  // The Worker's path, as the page's E2E script names it.
  const previewJs = await ev(`[...document.scripts].map((s) => s.src).find((u) => /e2e-preview/.test(u)) || ''`);
  const WORKER = ((previewJs && await (await fetch(previewJs)).text()) || '').match(/\/assets\/e2e-worker\.[0-9a-f]{16}\.js/)?.[0] || '';
  const w = workers.find((x) => x.type === 'worker');
  check('preview: one Worker, the E2E Worker', workers.length === 1 && w && w.url === PURL + WORKER,
        JSON.stringify(workers.map((x) => [x.type, x.url])));
  check('preview: no default Trusted Types policy', await ev(`trustedTypes.defaultPolicy === null`));

  // What must be refused, and reported (the page's as a violation event and
  // a console line, a Worker's as a console line only): then taken out of
  // the list, as the innerHTML test above does.
  const refusedHere = async (what, expr, directive, sessionId) => {
    const before = problems.length;
    const threw = await ev(`(() => { try { ${expr}; return false; } catch (e) { return e instanceof TypeError; } })()`, sessionId);
    await sleep(300);
    const seen = problems.slice(before);
    check(what, threw && seen.some((p) => p.includes(directive)), seen.join(' | ') || 'no report');
    problems.length = before;
  };
  await refusedHere(`preview page: createPolicy('x') refused`, `trustedTypes.createPolicy('x', {})`, 'trusted-types');
  await refusedHere(`preview page: a second policy of the Worker's name refused`,
    `trustedTypes.createPolicy('anchorbolt-e2e-worker', {})`, 'trusted-types');
  await refusedHere('preview page: new Worker() with a string refused', `new Worker(${JSON.stringify(WORKER)})`, 'require-trusted-types-for');
  check(`preview page: the policy makes the Worker's URL`,
        await ev(`String(abPolicies['anchorbolt-e2e-worker'].createScriptURL(${JSON.stringify(WORKER)})) === ${JSON.stringify(WORKER)}`));
  const others = [WORKER + '?x', WORKER + '#x', PURL + WORKER, WORKER.replace('e2e-worker', 'e2e'), WORKER.toUpperCase(),
    '/assets/dashboard.0000000000000000.js', 'data:text/javascript,1', 'blob:' + PURL + '/x', 'https://example.com' + WORKER, ''];
  const made = await ev(`${JSON.stringify(others)}.filter((u) => { try { abPolicies['anchorbolt-e2e-worker'].createScriptURL(u); return true; }
    catch (e) { return !(e instanceof TypeError); } })`);
  check(`preview page: the policy makes no other URL (${others.length} tried)`, made.length === 0, made.join(' '));

  // In the Worker: its own CSP (the Worker's response), not the page's.
  if (w) {
    await refusedHere(`preview Worker: createPolicy('x') refused`, `trustedTypes.createPolicy('x', {})`, 'trusted-types', w.sessionId);
    await refusedHere(`preview Worker: the page's policy name refused (its CSP is its own, not the page's)`,
      `trustedTypes.createPolicy('anchorbolt-e2e-worker', {})`, 'trusted-types', w.sessionId);
    await refusedHere('preview Worker: importScripts() with a string refused', `importScripts(${JSON.stringify(WORKER)})`,
      'TrustedScriptURL', w.sessionId);
    check('preview Worker: the core is loaded', await ev(`typeof E2E === 'object' && typeof E2E_PQC === 'object'`, w.sessionId));
  }

  console.log(problems.length ? `problems (${problems.length}):` : 'no CSP / Trusted Types violation, console error or exception');
  for (const p of problems) console.log('  ' + p);
  check('zero violations and errors', problems.length === 0);
  console.log(bad ? `RESULT: ${bad} failure(s)` : 'RESULT: all passed');
  exitCode = bad ? 1 : 0;
  ws.close();
} catch (e) {
  console.log('ERROR ' + (e.stack || e));
} finally {
  if (chrome.exitCode === null) {
    const exited = new Promise((r) => chrome.once('exit', r));
    chrome.kill('SIGTERM');
    await Promise.race([exited, sleep(5000)]);
  }
  try { fs.rmSync(WORK + '/chrome-profile', { recursive: true, force: true }); } catch {}
}
process.exit(exitCode);
