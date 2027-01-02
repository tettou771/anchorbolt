// Drives headless Chrome over CDP for scripts/dev/dashboard-smoke.sh: the
// dashboard loads under its Content Security Policy, the login works, and
// clicking through the wall, an app's detail view (thumbnail, time slider,
// status image, live view), the approvals panel and every settings tab
// causes no CSP or Trusted Types violation and no script error.
// The app sends CPU % and memory figures with no caps; the optional second app (no CPU or
// memory fields) refuses commands but keeps images. Its detail view must send no tool commands.
// The third app is at its daily log limit: its lamp, its notice and the
// confirmation that deletes today's log, as admin, operator and viewer. Creating
// <flood file> makes its venue fill the day again.
// Remote desktop rows show IDs and links to admins, only tool names to viewers.
//   node run.mjs <server url> <app id> <operator token file> <chrome> <work dir> <refusing app id without CPU> <data dir> <operator-free url> <operator-free data dir> <server binary> <app id at its log limit> <flood file>
// Env: CHROME_TMPDIR (a short dir; Chrome's sockets live there), CDP_PORT
// (Chrome's debugging port, supplied by dashboard-smoke.sh via lib/ports.sh).
// SMOKE_PORT_MIN / SMOKE_PORT_MAX set the automatic range in that script.
import { spawn, execFileSync } from 'node:child_process';
import fs from 'node:fs';
import { createHash } from 'node:crypto';

const [URL, APP, TOKFILE, CHROME, WORK, APP2, DATA, BOOT_URL, BOOT_DATA, SBIN, APP3, FLOOD] = process.argv.slice(2);
const TOKEN = fs.readFileSync(TOKFILE, 'utf8').trim();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

fs.mkdirSync(WORK + '/chrome-profile', { recursive: true });
fs.mkdirSync(WORK + '/home', { recursive: true });
if (process.env.CDP_PORT === undefined) throw new Error('CDP_PORT is required; run dashboard-smoke.sh');
const port = process.env.CDP_PORT;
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
const tabs = async () => (await fetch(`http://127.0.0.1:${port}/json/list`,
  { signal: AbortSignal.timeout(2000) })).json();
let chromeError;
chrome.on('error', (error) => { chromeError = error; });
let lockedPaths = [];
const expected = (t) => /status of 401/.test(t) || /favicon\.ico/.test(t) ||
  (/status of 503/.test(t) && lockedPaths.some((path) => t.includes(path)));

let exitCode = 1;
try {
  let target;
  const chromeDeadline = performance.now() + 60000;
  while (!target && performance.now() < chromeDeadline) {
    if (chromeError || chrome.exitCode !== null || chrome.signalCode !== null) break;
    try { target = (await tabs()).find((t) => t.type === 'page'); } catch {}
    if (!target) await sleep(100);
  }
  if (!target) throw new Error('Chrome did not start (see ' + WORK + '/chrome.out)');
  const ws = new WebSocket(target.webSocketDebuggerUrl);
  let id = 0;
  const pending = new Map();
  let socketFailure;
  let rejectOpen;
  const failSocket = (reason) => {
    socketFailure = new Error('CDP websocket ' + reason);
    rejectOpen?.(socketFailure);
    for (const { reject } of pending.values()) reject(socketFailure);
    pending.clear();
  };
  ws.onclose = () => failSocket('closed');
  ws.onerror = () => failSocket('error');
  ws.onmessage = (ev) => {
    const m = JSON.parse(ev.data);
    if (m.id && pending.has(m.id)) { pending.get(m.id).resolve(m); return; }
    if (m.method === 'Page.javascriptDialogOpening') send('Page.handleJavaScriptDialog', { accept: false }).catch((e) => problems.push(e.message));
    if (m.method === 'Runtime.bindingCalled' && m.params.name === 'abViolation') problems.push('violation: ' + m.params.payload);
    if (m.method === 'Runtime.consoleAPICalled' && m.params.type === 'error')
      problems.push('console.error: ' + JSON.stringify(m.params.args.map((a) => a.value ?? a.description)).slice(0, 300));
    if (m.method === 'Runtime.exceptionThrown')
      problems.push('exception: ' + JSON.stringify(m.params.exceptionDetails.exception?.description || m.params.exceptionDetails.text).slice(0, 300));
    if (m.method === 'Log.entryAdded' && (m.params.entry.level === 'error' || m.params.entry.source === 'security')) {
      const t = m.params.entry.text + ' ' + (m.params.entry.url || '');
      if (!expected(t)) problems.push('log: ' + t.slice(0, 300));
    }
  };
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('CDP websocket open timed out after 30 s')), 30000);
    rejectOpen = (error) => { clearTimeout(timer); reject(error); };
    ws.onopen = () => { clearTimeout(timer); rejectOpen = null; resolve(); };
  });
  const send = (method, params = {}) => new Promise((resolve, reject) => {
    if (socketFailure) { reject(socketFailure); return; }
    const i = ++id;
    const finish = (callback, value) => { clearTimeout(timer); pending.delete(i); callback(value); };
    const timer = setTimeout(() => finish(reject, new Error(`CDP ${method} timed out after 30 s`)), 30000);
    pending.set(i, { resolve: (value) => finish(resolve, value), reject: (error) => finish(reject, error) });
    try { ws.send(JSON.stringify({ id: i, method, params })); }
    catch (error) { finish(reject, new Error(`CDP ${method}: ${error.message}`)); }
  });
  const ev = async (expr) => {
    const m = await send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true });
    if (m.error || m.result.exceptionDetails) throw new Error('eval: ' + JSON.stringify(m.error || m.result.exceptionDetails).slice(0, 800));
    return m.result.result.value;
  };
  const until = async (expr, ms = 20000) => {
    const deadline = performance.now() + ms;
    while (performance.now() < deadline) {
      try { if (await ev(expr)) return true; }
      catch (error) { if (socketFailure || /^CDP /.test(error.message)) throw error; }
      await sleep(100);
    }
    return false;
  };
  const go = async (url) => {
    await send('Page.navigate', { url });
    if (!await until(`location.href === ${JSON.stringify(url)} && document.readyState === 'complete'`))
      throw new Error('precondition: page did not load within 20 s: ' + url);
  };
  const click = async (sel) => {
    const available = await until(`(() => { const e = document.querySelector(${JSON.stringify(sel)});
      return !!e && !e.disabled && e.getClientRects().length > 0; })()`);
    if (!available) throw new Error('precondition: click target did not render within 20 s: ' + sel);
    const found = await ev(`(() => { const e = document.querySelector(${JSON.stringify(sel)}); if (e) e.click(); return !!e; })()`);
    check('click ' + sel, found);
  };
  // One POST answered 500: the button says so, then gets its label back, and the page stays.
  const failsVisibly = async (sel, path, text) => {
    const button = `document.querySelector(${JSON.stringify(sel)})`;
    const label = await ev(`(() => { const real = window.fetch;
      window.fetch = (input, init) => {
        if (input !== ${JSON.stringify(path)}) return real.call(window, input, init);
        window.fetch = real;
        return Promise.resolve(new Response('', {status: 500}));
      };
      window.stayed = true;
      const label = ${button}.textContent; ${button}.click(); return label; })()`);
    check(sel + ' says "' + text + '"', await until(`${button}.textContent === ${JSON.stringify(text)}`, 2500));
    check(sel + ' gets its label back', await until(`${button}.textContent === ${JSON.stringify(label)} && window.stayed`));
  };
  const refreshesWhenGone = async (sel, path) => {
    await ev(`(() => { const real = window.fetch;
      window.fetch = (input, init) => {
        if (input !== ${JSON.stringify(path)}) return real.call(window, input, init);
        window.fetch = real;
        return Promise.resolve(new Response('', {status: 404}));
      };
      window.goneButton = document.querySelector(${JSON.stringify(sel)});
      window.goneButton.click(); })()`);
    check(sel + ' refreshes its list after 404', await until(`!window.goneButton.isConnected &&
      window.goneButton.textContent !== 'revoke failed' && !!document.querySelector(${JSON.stringify(sel)})`));
    await ev(`delete window.goneButton`);
  };
  const withRegistryLock = async (file, paths, run) => {
    if (!DATA) throw new Error('data dir is required for registry lock checks');
    const helper = spawn('python3', ['-u', '-c', `import fcntl, sys
with open(sys.argv[1], 'a') as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    print('locked', flush=True)
    sys.stdin.read(1)
`, DATA + '/' + file], { stdio: ['pipe', 'pipe', 'inherit'] });
    helper.stdin.on('error', (error) => problems.push('registry lock helper: ' + error.message));
    const helperExit = new Promise((resolve) => helper.once('close', resolve));
    try {
      await new Promise((resolve, reject) => {
        const timer = setTimeout(() => reject(new Error('registry lock helper did not become ready')), 10000);
        helper.once('error', (error) => { clearTimeout(timer); reject(error); });
        helper.once('exit', () => { clearTimeout(timer); reject(new Error('registry lock helper exited before ready')); });
        helper.stdout.once('data', (data) => {
          clearTimeout(timer);
          if (data.toString().trim() === 'locked') resolve();
          else reject(new Error('unexpected registry lock helper reply'));
        });
      });
      lockedPaths = paths;
      await run();
    } finally {
      helper.stdin.end('release\n');
      check('registry lock helper released: ' + file, await helperExit === 0);
      lockedPaths = [];
    }
  };
  await send('Page.enable'); await send('Runtime.enable'); await send('Log.enable');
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
  check('existing operator: no setup line', await ev(`(async () => {
    const options = await (await fetch('/api/login/options')).json();
    return !('operators' in options) && document.getElementById('loginSetup').hidden;
  })()`));
  check('stylesheet applied', await ev(`getComputedStyle(document.body).backgroundColor === 'rgb(30, 37, 47)'`));
  // The listener sees a violation: an HTML string into innerHTML is refused
  // (Trusted Types), and reported once.
  const before = problems.length;
  const refused = await ev(`(() => { try { document.createElement('div').innerHTML = '<b>x</b>'; return false; } catch (e) { return e instanceof TypeError; } })()`);
  const reportDeadline = performance.now() + 5000;
  while (!problems.slice(before).some((p) => /^violation: require-trusted-types-for /.test(p)) &&
         performance.now() < reportDeadline) await sleep(50);
  check('Trusted Types refuse an HTML string, and the smoke sees the report',
        refused && problems.slice(before).some((p) => /^violation: require-trusted-types-for /.test(p)),
        problems.slice(before).join(' | '));
  problems.length = before;

  // 2. Login through the page itself.
  await ev(`document.getElementById('loginTok').value = ${JSON.stringify(TOKEN)}`);
  await click('#loginBtn');
  check('login with an operator token', await until(`document.getElementById('login').hidden &&
    !document.getElementById('gearBtn').hidden`));
  check('the app is on the wall', await until(`!!document.getElementById('app-${APP}')`));
  check('its thumbnail loads', await until(`(() => { const i = document.querySelector('#app-${APP} .thumb img');
    return i && !i.hidden && i.complete && i.naturalWidth > 0; })()`));

  // 3. The detail view.
  await click(`#app-${APP}`);
  check('detail open', await until(`!document.getElementById('detail').hidden`));
  check('remote desktop: four installed tools', await until(`document.querySelectorAll('#dRd .rdRow').length === 4`));
  for (const [tool, id, href] of [
    ['rustdesk', '123456789', 'rustdesk://123456789'],
    ['anydesk', '987654321', 'anydesk:987654321']
  ]) {
    check(`remote desktop: ${tool} ID and link`, await ev(`(() => {
      const row = document.querySelector('#dRd [data-tool=${tool}]');
      return row.querySelector('.rdId').textContent === ${JSON.stringify(id)} &&
        row.querySelector('a').getAttribute('href') === ${JSON.stringify(href)};
    })()`));
  }
  check('remote desktop: TeamViewer shows its ID with Copy ID, no link and no command', await ev(`(() => {
    const row = document.querySelector('#dRd [data-tool=teamviewer]');
    return row.querySelector('.rdId').textContent === '1122334455' && !row.querySelector('a') &&
      [...row.querySelectorAll('button')].map(b => b.textContent).join() === 'Copy ID' &&
      !/Copy command/.test(document.getElementById('dRd').textContent) && !document.querySelector('#dRd [title]');
  })()`));
  check('remote desktop: Copy ID copies the ID, for each tool that has one', await ev(`(async () => {
    const clipboard = navigator.clipboard;
    const descriptor = Object.getOwnPropertyDescriptor(clipboard, 'writeText');
    const copied = [];
    Object.defineProperty(clipboard, 'writeText', {configurable: true, value: async text => { copied.push(text); }});
    try {
      for (const button of [...document.querySelectorAll('#dRd button')].filter(b => b.textContent === 'Copy ID')) {
        button.click(); await Promise.resolve();
      }
      return copied.join() === '123456789,987654321,1122334455';
    } finally {
      if (descriptor) Object.defineProperty(clipboard, 'writeText', descriptor);
      else delete clipboard.writeText;
    }
  })()`));
  check('remote desktop: Chrome account note and link, password tip shown', await ev(`(() => {
    const row = document.querySelector('#dRd [data-tool=chrome-remote-desktop]');
    return row.querySelector('.rdNote').textContent ===
      'installed (no ID). The page lists this PC only if it is registered to the Google account you sign in with.' &&
      row.querySelector('a').getAttribute('href') === 'https://remotedesktop.google.com/access' &&
      !document.getElementById('dRdTip').hidden;
  })()`));
  check('remote desktop: changing role rebuilds unchanged report rows', await ev(`(() => {
    const role = myRole, app = lastApps.find(a => a.id === ${JSON.stringify(APP)});
    try {
      myRole = 'viewer'; renderRd(app);
      const rows = [...document.querySelectorAll('#dRd .rdRow')];
      return rows.length === 4 && rows.every(r => r.children.length === 2 &&
        r.querySelector('.rdNote').textContent === 'installed') && !document.querySelector('#dRd a, #dRd button');
    } finally { myRole = role; renderRd(app); }
  })()`));
  check('missing caps: Restart and tool console shown', await until(`
    !document.getElementById('dBtns').hidden && !document.getElementById('dRestart').hidden &&
    document.getElementById('dConsole').getClientRects().length > 0`));
  check('status image loads', await until(`(() => { const i = document.querySelector('#dImages figure img');
    return i && i.complete && i.naturalWidth > 0; })()`));
  check('a graph is drawn', await until(`!!document.querySelector('#dGraphs .graph canvas')`));
  // CPU %: in the stats line right after fps, and its graph right after fps.
  check('stats line shows CPU after fps', await until(`/\\d+ fps · CPU [\\d.]+ %/.test(document.getElementById('dStats').textContent)`),
        await ev(`document.getElementById('dStats').textContent`));
  const labels = `[...document.querySelectorAll('#dGraphs .graph .glabel span:first-child')].map(s => s.textContent)`;
  // The stand-in venue sends the process's and the machine's memory: their graphs follow.
  check('CPU graph right after fps, then the memory graphs',
        await until(`(${labels}).join('|') === 'fps|CPU (%)|process MB|machine free MB'`),
        await ev(`(${labels}).join('|')`));
  check('memory graphs are drawn', await ev(`[...document.querySelectorAll('#dGraphs .graph')].slice(2).every(g => {
    const c = g.querySelector('canvas'); return !!c && c.width > 0 && c.height > 0; })`));
  check('CPU graph has its tooltip', await ev(`/one busy core/.test(document.querySelector('#dGraphs .graph:nth-child(2)').title)`));
  check('wall card shows no CPU', await ev(`!/CPU/.test(document.querySelector('#app-${APP}').textContent)`));
  check('time slider shown', await until(`!document.getElementById('dScrubWrap').hidden`, 10000));
  await click('#dScrubPlay');
  await click('#dScrubPlay');
  check('play / pause glyphs', await ev(`document.getElementById('dScrubPlay').textContent === '\\u25B6'`));
  await click('#dLogErr'); await click('#dLogErr');
  check('Live button shown', await until(`!document.getElementById('dLiveBtn').hidden &&
    !document.getElementById('dBtns').hidden`, 10000));
  // The live view: fetch() of /api/live/<id>/stream (one chunked response,
  // frames as records), each frame shown through a blob: URL.
  await click('#dLiveBtn');
  check('live frames arrive and show (stream over fetch, blob: images)', await until(`(() => {
    const i = document.getElementById('dLiveImg');
    return !document.getElementById('dLiveWrap').hidden && i.complete && i.naturalWidth > 0 && i.src.startsWith('blob:'); })()`, 15000));
  await click('#dLiveModes [data-mode=detail]');
  check('detail live mode selected', await until(`document.querySelector('#dLiveModes [data-mode=detail]').classList.contains('on')`));
  await click('#dLiveExpand');
  await ev(`setLiveExpanded(false)`);
  await click('#dLiveClose');
  await ev(`document.getElementById('dEvents').append('kept')`);
  await failsVisibly('#dAckBtn', '/api/alert/' + APP + '/clear', 'clear failed');
  check('failed clear keeps the event list', await ev(`/kept/.test(document.getElementById('dEvents').textContent)`));
  await failsVisibly('#shareBadge', '/api/share/exit', 'leaving failed');
  await click('#dClose');

  // No CPU fields, and explicit refusals. Watch fetches before opening the
  // detail, including its initial loadTools, the screenshot and the live view.
  if (APP2) {
    check('second app on the wall', await until(`!!document.getElementById('app-${APP2}')`));
    await ev(`(() => {
      window.refusalFetch = window.fetch;
      window.refusalCommands = [];
      window.refusalRefreshes = 0;
      window.fetch = async (input, init) => {
        if (input === ${JSON.stringify('/api/command/' + APP2)}) {
          try { window.refusalCommands.push(JSON.parse(init.body).action); }
          catch { window.refusalCommands.push('unparseable'); }
        }
        const response = await window.refusalFetch.call(window, input, init);
        if (input !== '/api/apps') return response;
        window.refusalRefreshes++;
        if (!window.refusalLift) return response;
        const apps = await response.json();   // as if the venue came back without the option
        const app = apps.find(a => a.id === ${JSON.stringify(APP2)});
        Object.assign(app.health.venue.caps, {call: true, control: window.refusalLift === 'control'});
        return new Response(JSON.stringify(apps), {status: response.status, headers: response.headers});
      };
    })()`);
    await click(`#app-${APP2}`);
    await ev(`document.getElementById('dReboot').click()`);
    check('reboot question says what a reboot on Windows does to other programs', await ev(`
      document.getElementById('dRebootText').textContent.includes('On Windows the reboot is forced: other programs are closed without saving.') &&
      document.getElementById('dReboot').title.includes('closed without saving')`), await ev(`document.getElementById('dRebootText').textContent`));
    await ev(`document.getElementById('dRebootNo').click()`);
    check('no-CPU app: stats line without CPU', await until(`detailId === ${JSON.stringify(APP2)} && /fps/.test(document.getElementById('dStats').textContent) &&
          !/CPU/.test(document.getElementById('dStats').textContent)`),
          await ev(`document.getElementById('dStats').textContent`));
    check('no-CPU app: no CPU graph', await until(`(${labels})[0] === 'fps' && !(${labels}).includes('CPU (%)')`),
          await ev(`(${labels}).join('|')`));
    // It sends no memory figures either: a graph without readings is left out.
    check('app without memory figures: no memory graph', await ev(`(${labels}).join('|') === 'fps'`),
          await ev(`(${labels}).join('|')`));
    check('refusing app: Live and Screenshot shown', await until(`
      !document.getElementById('dBtns').hidden && !document.getElementById('dLiveBtn').hidden &&
      !document.getElementById('dShot').hidden`));
    check('refusing app: Restart, Update, Rollback and Reboot hidden', await ev(`
      ['dRestart', 'dUpdate', 'dRollback', 'dReboot'].every(id => document.getElementById(id).hidden)`));
    check('refusing app: tool console not displayed', await ev(`
      getComputedStyle(document.getElementById('dConsole')).display === 'none'`));
    check('refusing app: MCP line names the refusals', await ev(`
      document.getElementById('dMcp').textContent.includes('refused at the venue: restart, tool calls, update, reboot')`));
    // Capture the download target so Chrome need not save a file or open its
    // download UI; fetch that same URL to check the stored thumbnail exists.
    await ev(`window.refusalDownload = triggerDownload;
      window.refusalShot = null;
      triggerDownload = (href, filename) => { window.refusalShot = {href, filename}; }`);
    await click('#dShot');
    check('refusing app: Screenshot uses the stored thumbnail', await until(`
      window.refusalShot && window.refusalShot.href.startsWith(${JSON.stringify('/api/thumb/' + APP2 + '?dl=')})`));
    check('refusing app: screenshot thumbnail is available', await ev(`(async () => {
      if (!window.refusalShot) return false;
      const response = await fetch(window.refusalShot.href);
      return response.ok && (response.headers.get('Content-Type') || '').startsWith('image/jpeg') &&
        (await response.blob()).size > 0;
    })()`));
    await ev(`triggerDownload = window.refusalDownload; delete window.refusalDownload`);
    await click('#dLiveBtn');
    check('refusing app: live picture still loads', await until(`(() => {
      const i = document.getElementById('dLiveImg');
      return !document.getElementById('dLiveWrap').hidden && i.complete && i.naturalWidth > 0 && i.src.startsWith('blob:');
    })()`, 15000));
    check('refusing app: control toggle hidden even with control:true', await ev(`
      document.getElementById('dCtlToggle').hidden && !document.getElementById('dCtl').checked`));
    const refreshes = await ev('window.refusalRefreshes');
    check('refusing app: dashboard refreshes while live is open', await until(`window.refusalRefreshes > ${refreshes}`));
    check('refusing app: control toggle stays hidden after refresh', await ev(`document.getElementById('dCtlToggle').hidden`));
    check('refusing app: no list_tools or call command sent', await ev(`
      window.refusalCommands.length === 0`), await ev('window.refusalCommands.join(", ")'));
    // The refusal ends while the detail view and live are open: tools are
    // listed first, control comes back once the app's input tools are known.
    await ev(`window.refusalLift = 'call'`);
    check('refusal lifted: tool console shown and its tools asked for', await until(`
      document.getElementById('dConsole').getClientRects().length > 0 && window.refusalCommands.includes('list_tools')`));
    check('refusal lifted: no control toggle before the input tools are known', await ev(`document.getElementById('dCtlToggle').hidden`));
    await ev(`window.refusalLift = 'control'`);
    check('refusal lifted: control toggle shown', await until(`!document.getElementById('dCtlToggle').hidden`));
    check('refusal lifted: the tools were asked for once', await ev(`window.refusalCommands.join() === 'list_tools'`), await ev('window.refusalCommands.join()'));
    await click('#dLiveClose');
    await click('#dClose');
    await ev(`window.fetch = window.refusalFetch; delete window.refusalFetch`);
  }

  // 3a. Graphs are drawn by time. The page gets rows the test controls, and every
  // stroke, dot and text on a graph's canvas is recorded, so positions are the drawn ones.
  await ev(`(() => {
    window.graphFetch = window.fetch; window.graphDaysAsked = 0; window.graphRowsNow = null; window.graphZoneNow = null;
    window.fetch = (input, init) => {
      if (input === ${JSON.stringify('/api/days/' + APP)}) {
        graphDaysAsked++;
        if (graphZoneNow) return Promise.resolve(new Response(JSON.stringify({ zone: graphZoneNow })));
      }
      if (graphRowsNow && input === ${JSON.stringify('/api/history/' + APP)})
        return Promise.resolve(new Response(JSON.stringify(graphRowsNow)));
      return graphFetch.call(window, input, init);
    };
    const proto = CanvasRenderingContext2D.prototype, real = window.graphReal = {};
    const on = (name, note) => {
      real[name] = proto[name];
      proto[name] = function (...args) { note(this, this.canvas.drawn ||= { path: [], strokes: [], dots: [], texts: [] }, args); return real[name].apply(this, args); };
    };
    on('clearRect', (c) => { c.canvas.drawn = { path: [], strokes: [], dots: [], texts: [] }; });
    on('beginPath', (c, d) => { d.path = []; });
    on('moveTo', (c, d, [x, y]) => d.path.push([x, y]));
    on('lineTo', (c, d, [x, y]) => d.path.push([x, y]));
    on('arc', (c, d, [x, y, r]) => d.path.push([x, y, r]));
    on('stroke', (c, d) => d.strokes.push({ width: c.lineWidth, faint: c.globalAlpha < 1, path: d.path }));
    on('fill', (c, d) => d.dots.push({ faint: c.globalAlpha < 1, x: d.path[0][0] }));
    on('fillText', (c, d, [text, x, y]) => d.texts.push({ text, x, y, width: c.measureText(text).width }));
    // The graph with that label: its width, its line as runs of x, its dots and its texts.
    window.graphOf = label => {
      const g = [...document.querySelectorAll('#dGraphs .graph')].find(g => g.querySelector('.glabel span').textContent === label);
      if (!g) return null;
      const c = g.querySelector('canvas'), d = c.drawn;
      return { w: c.clientWidth, h: c.clientHeight, value: g.querySelector('.gval').textContent,
               runs: d.strokes.filter(s => s.width === 1.5).map(s => s.path.map(p => p[0])),
               faint: d.strokes.filter(s => s.faint).length,
               ticks: d.strokes.filter(s => s.path.length === 2 && s.path[0][0] === s.path[1][0] && s.path[0][1] === 0).map(s => s.path[0][0]),
               dots: d.dots.filter(p => !p.faint).map(p => p.x), texts: d.texts };
    };
    window.graphAt = (clock, fps, more = {}) => ({ at: '2027-01-02T' + clock, health: {
      app: { fps, rssBytes: 200 * 1048576 }, venue: { machine: { memAvailBytes: 4096 * 1048576 }, ...more } } });
  })()`);
  const realZone = await ev(`(async () => (await (await graphFetch.call(window, ${JSON.stringify('/api/days/' + APP)})).json()).zone)()`);
  await click(`#app-${APP}`);
  check("graph: the server's zone is at the start of the time axis", typeof realZone === 'string' && realZone !== '' &&
        await until(`graphOf('fps')?.texts.some(t => t.text === ${JSON.stringify(realZone)} && t.x === 0 && t.y === graphOf('fps').h - 3)`), realZone);
  const polls = await ev(`(async () => { const before = graphDaysAsked; for (let i = 0; i < 3; i++) await renderDetail(); return [before, graphDaysAsked]; })()`);
  check('graph: the zone is asked for once, not on every poll', polls.join() === '1,1', polls.join());
  await ev(`closeDetail()`);

  // A browser in another zone, whose clocks went forward at 02:00 on 2027-03-14.
  await send('Emulation.setTimezoneOverride', { timezoneId: 'America/New_York' });
  // Every 3 s for 5 min with one unanswered poll; nothing for 5 min; one row;
  // nothing for 5 min; then uneven steps. visitors stops with the first part;
  // the app sends none of these custom values now.
  await ev(`(() => {
    const clock = s => new Date(Date.UTC(2027, 0, 2, 10) + s * 1000).toISOString().slice(11, 19);
    const custom = (...values) => ({ custom: { values } });
    const queue = { name: 'queue', value: 3, mode: 'graph' }, room = { name: 'room', value: 21, mode: 'status' };
    graphZoneNow = 'UTC+09:00';
    graphZone = { id: '', day: '', text: '' };   // ask again, also when the fixture's day is today
    graphRowsNow = [];
    for (let s = 0; s <= 300; s += 3) {
      const row = graphAt(clock(s), 60, custom({ name: 'visitors', value: s, mode: 'graph' }, queue, room));
      if (s === 120) delete row.health.app;
      graphRowsNow.push(row);
    }
    graphRowsNow.push(graphAt(clock(600), 60, custom(queue, room)));
    for (const s of [900, 902, 906, 915, 925, 928, 931]) graphRowsNow.push(graphAt(clock(s), 50, custom(queue, room)));
    for (let s = 935; s <= 1200; s += 5) graphRowsNow.push(graphAt(clock(s), 50, custom(queue, room)));
    window.graphX = (g, s) => 40 + s / 1200 * (g.w - 44);
    window.graphEnds = (g, want) => g.runs.length === want.length && g.runs.every((r, i) =>
      Math.abs(r[0] - graphX(g, want[i][0])) < 0.01 && Math.abs(r[r.length - 1] - graphX(g, want[i][1])) < 0.01);
  })()`);
  await click(`#app-${APP}`);
  check('graph: fixture shown', await until(`graphOf('fps')?.texts.some(t => t.text === 'UTC+09:00') && !!graphOf('visitors')`));
  const graphDrawn = async (label) => JSON.stringify(await ev(`(g => g && { w: g.w, runs: g.runs.map(r => [r[0], r[r.length - 1], r.length]), dots: g.dots })(graphOf('${label}'))`));
  check('graph: the line breaks at gaps and at an unanswered poll, each part where its time is',
        await ev(`graphEnds(graphOf('fps'), [[0, 117], [123, 300], [900, 915], [925, 1200]])`), await graphDrawn('fps'));
  check('graph: a value the app itself does not give goes on through the unanswered poll',
        await ev(`graphEnds(graphOf('machine free MB'), [[0, 300], [900, 915], [925, 1200]])`), await graphDrawn('machine free MB'));
  check('graph: uneven steps are spaced by time', await ev(`(() => { const g = graphOf('fps'), r = g.runs[2];
    return r.length === 4 && [900, 902, 906, 915].every((s, i) => Math.abs(r[i] - graphX(g, s)) < 0.01); })()`), await graphDrawn('fps'));
  check('graph: a row alone between two gaps is a dot', await ev(`(() => { const g = graphOf('fps');
    return g.dots.length === 1 && Math.abs(g.dots[0] - graphX(g, 600)) < 0.01; })()`), await graphDrawn('fps'));
  check('graph: a custom value that stopped is drawn where it was, and ends there',
        await ev(`graphEnds(graphOf('visitors'), [[0, 300]])`), await graphDrawn('visitors'));
  check('graph: one graph per value the rows have, none for a status value or one no row has', await until(
        `(${labels}).join('|') === 'fps|process MB|machine free MB|queue|visitors'`), await ev(`(${labels}).join('|')`));
  check("graph: time labels are the server's clock at their own grid lines, in any browser zone", await ev(`(() => {
    const g = graphOf('fps'), marks = g.texts.filter(t => /^\\d\\d:\\d\\d$/.test(t.text));
    return g.ticks.length === 3 && g.ticks.every((x, i) => Math.abs(x - graphX(g, i * 600)) < 0.01) &&
      marks.some(t => t.text === '10:10' && Math.abs(t.x - g.ticks[1] - 3) < 0.01) && marks.some(t => t.text === '10:20') &&
      marks.every(t => t.x >= 0 && t.x + t.width <= g.w);
  })()`), JSON.stringify(await ev(`graphOf('fps').texts`)));
  const hover = (s) => ev(`(() => {
    const c = document.querySelector('#dGraphs .graph canvas'), g = graphOf('fps');
    c.onmousemove({ clientX: c.getBoundingClientRect().left + graphX(g, ${s}) });
    const text = graphOf('fps').texts.map(t => t.text).filter(t => /\\d\\d:\\d\\d:\\d\\d/.test(t)).join();
    c.onmouseleave();
    return text;
  })()`);
  const hovers = [await hover(600), await hover(450), await hover(1200)];
  check('graph: the readout is the nearest row in time, and nothing in a gap',
        /^60 +10:10:00$/.test(hovers[0]) && hovers[1] === '' && /^50 +10:20:00$/.test(hovers[2]), hovers.join(' | '));

  // A whole day, with the hour the browser's own clock skips.
  await ev(`(() => {
    graphRowsNow = Array.from({ length: 1153 }, (_, i) => {
      const row = graphAt('', 60);
      row.at = new Date(Date.UTC(2027, 2, 14) + i * 75000).toISOString().slice(0, 19);
      return row;
    });
    return renderDetail();
  })()`);
  check('graph: a whole day is one line with labels that do not touch', await until(`(() => {
    const g = graphOf('fps');
    if (!g || g.runs.length !== 1 || g.runs[0].length !== 1153) return false;
    const step = (g.w - 44) / 1152;
    const marks = g.texts.filter(t => t.y === g.h - 3).sort((a, b) => a.x - b.x);
    return g.runs[0].every((x, i) => Math.abs(x - 40 - i * step) < 0.01) && marks.some(t => t.text === '12:00') &&
      marks.every((t, i) => !i || t.x >= marks[i - 1].x + marks[i - 1].width);
  })()`), JSON.stringify(await ev(`graphOf('fps').texts`)));

  // Rows as versions before 0.13.0 stored them: alone, then before newer ones.
  const older = `Array.from({ length: 20 }, (_, i) => ({ at: '2027-01-02T09:59:' + String(i * 3).padStart(2, '0'), health: { fps: 60, rssBytes: 1e8 } }))`;
  await ev(`(() => { graphRowsNow = ${older}; return renderDetail(); })()`);
  check('graph: rows from before 0.13.0 give no graph, and a line that says so', await until(`(${labels}).length === 0 &&
    document.getElementById('dGraphNote').getClientRects().length > 0 && /before 0\\.13\\.0/.test(document.getElementById('dGraphNote').textContent)`));
  await ev(`(() => { graphRowsNow = ${older}.concat([graphAt('10:00:00', 60), graphAt('10:00:03', 60)]); return renderDetail(); })()`);
  check('graph: they do not stop newer rows from being drawn', await until(`graphOf('fps')?.runs.length === 1 &&
    graphOf('fps').runs[0].length === 2 && !document.getElementById('dGraphNote').hidden`), await graphDrawn('fps'));
  await ev(`(() => { graphRowsNow = [graphAt('10:00:00', 60), { at: '2027-01-02T10:00:03', health: null },
    { at: '2027-01-02T10:00:06', health: { venue: { custom: { values: 'x' } } } },
    { at: '2027-01-02T10:00:09', health: { app: {}, venue: { custom: { values: [null, { name: 'n', value: 'text', mode: 'graph' }] } } } }];
    return renderDetail(); })()`);
  check('graph: rows without figures do not break the page, and the line about old rows goes', await until(`(${labels}).join('|') === 'fps|process MB|machine free MB' &&
    graphOf('fps').dots.length === 1 && document.getElementById('dGraphNote').hidden`), await ev(`(${labels}).join('|')`));
  await ev(`(() => { const values = n => ({ custom: { values: Array.from({ length: n }, (_, i) => ({ name: 'v' + i, value: i, mode: 'graph' })) } });
    graphRowsNow = [graphAt('10:00:00', 60, values(70)), graphAt('10:00:03', 60, values(2))]; return renderDetail(); })()`);
  check('graph: at most 60 custom values are drawn, and the rest is said', await until(`(${labels}).filter(l => /^v\\d+$/.test(l)).length === 60 &&
    (${labels}).includes('v1') && document.getElementById('dGraphNote').textContent === '10 more custom values are not drawn.'`),
        await ev(`document.getElementById('dGraphNote').textContent`));

  // Phone width: one graph per line, nothing wider than the page.
  await send('Emulation.setDeviceMetricsOverride', { width: 390, height: 844, deviceScaleFactor: 2, mobile: true });
  await ev(`(() => { graphRowsNow = [0, 3, 6, 600, 603].map(s => graphAt('10:' + String(Math.floor(s / 60)).padStart(2, '0') + ':0' + s % 60, 60)); return renderDetail(); })()`);
  check('graph: at phone width each graph is as wide as the page allows, with its gap', await until(`(() => {
    const g = graphOf('fps'), end = s => 40 + s / 603 * (g.w - 44);
    return g.w > 250 && g.w < 390 && document.documentElement.scrollWidth <= 390 &&
      new Set([...document.querySelectorAll('#dGraphs .graph')].map(e => e.getBoundingClientRect().left)).size === 1 &&
      g.runs.length === 2 && Math.abs(g.runs[0][2] - end(6)) < 0.01 && Math.abs(g.runs[1][0] - end(600)) < 0.01;
  })()`), await graphDrawn('fps'));
  await send('Emulation.clearDeviceMetricsOverride');
  await send('Emulation.setTimezoneOverride', { timezoneId: '' });
  await click('#dClose');
  await ev(`(() => {
    window.fetch = graphFetch;
    Object.assign(CanvasRenderingContext2D.prototype, graphReal);
    for (const k of ['graphFetch', 'graphReal', 'graphOf', 'graphAt', 'graphX', 'graphEnds', 'graphRowsNow', 'graphZoneNow', 'graphDaysAsked']) delete window[k];
  })()`);

  // 3b. Tables by app id: ids that name a property of every object are apps like
  // any other, and nothing is written into Object or its prototype.
  const odd = await ev(`(async () => {
    const real = window.fetch;
    const apps = await (await real('/api/apps')).json();
    const like = apps.find(a => a.id === ${JSON.stringify(APP)});
    const health = Object.assign({}, like.health, { app: Object.assign({}, like.health.app, { uptimeSec: 100 }) });
    const odd = ['__proto__', 'constructor', 'toString'].map(id => Object.assign({}, like, { id, health, thumbSeq: 0, alerts: 0 }));
    window.fetch = (input, init) => input === '/api/apps'
      ? Promise.resolve(new Response(JSON.stringify(apps.concat(odd)))) : real.call(window, input, init);
    try {
      await refresh();
      const cards = odd.map(a => document.getElementById('app-' + a.id));
      return { cards: cards.map(c => c ? c.querySelector('.title').textContent + ': ' + c.querySelector('.up').textContent : 'none').join(' | '),
               clean: ['up', 'upAt', 'quiet', 'every', 'age', 'ageAt'].every(k => !(k in {}) && !Object.hasOwn(Object, k)) &&
                      typeof ({}).toString === 'function' };
    } finally { window.fetch = real; await refresh(); }
  })()`);
  check('apps named __proto__, constructor and toString are cards with their own counters',
        /^__proto__: up [^|]+ \| constructor: up [^|]+ \| toString: up [^|]+$/.test(odd.cards), odd.cards);
  check('nothing was written into Object or its prototype', odd.clean);
  check('those cards are gone with their apps', await ev(`!document.getElementById('app-constructor') && document.querySelectorAll('#grid .card').length === lastApps.filter(a => !a.hidden).length`));

  // 3b'. What ended (/api/alert per app): a few apps asked at a time, a failed
  // answer asked for once more, and a second failure not kept as an answer.
  const past = await ev(`(async () => {
    const real = window.fetch;
    const apps = await (await real('/api/apps')).json();
    const like = apps.find(a => a.id === ${JSON.stringify(APP)});
    const more = Array.from({ length: 10 }, (_, i) => Object.assign({}, like, { id: 'past-' + i, thumbSeq: 0, alerts: 1 }));
    const asked = new Map();
    let flying = 0, most = 0;
    window.fetch = async (input, init) => {
      if (input === '/api/apps') return new Response(JSON.stringify(apps.concat(more)));
      if (typeof input !== 'string' || !input.startsWith('/api/alert/past-')) return real.call(window, input, init);
      const id = input.slice('/api/alert/'.length);
      asked.set(id, (asked.get(id) || 0) + 1);
      most = Math.max(most, ++flying);
      await new Promise(r => setTimeout(r, 30));
      flying--;
      // past-9 never answers; the others answer the second time.
      if (id === 'past-9' || asked.get(id) === 1) return new Response('no', { status: 500 });
      return new Response(JSON.stringify({ alerts: [{ event: 'restart', text: 'exited with code 1', at: '2026-01-01T00:00:00' }] }));
    };
    try {
      await refresh();
      await new Promise(r => setTimeout(r, 1000));
      await refresh();
      await new Promise(r => setTimeout(r, 300));
      return { most, asked: [...asked.values()].join(''), failedKept: pastCache.get('past-9').key,
               rows: [...document.querySelectorAll('#attnPastRows .pname')].filter(e => e.textContent.startsWith('past-')).length };
    } finally { window.fetch = real; await refresh(); }
  })()`);
  check('what ended: at most four apps asked at once', past.most > 1 && past.most <= 4, String(past.most));
  check('what ended: a failed answer is asked for once more, and not again on the next poll', past.asked === '2222222222', past.asked);
  check('what ended: nine answers are shown, the failed one is not kept as answered', past.rows === 9 && past.failedKept === null,
        past.rows + ' rows, key ' + past.failedKept);

  // 3c. Approval rows hold still under the pointer. The page gets a list the test controls.
  const appr = (id, ageSec) => JSON.stringify({ id, app: APP, action: 'restart', requestedBy: 'smoke-ai', status: 'pending', ageSec, expiresInSec: 500 });
  await ev(`(() => {
    window.smokeFetch = window.fetch; window.smokeApprovals = []; window.smokeDecided = [];
    window.fetch = (input, init) => input === '/api/approvals'
      ? Promise.resolve(new Response(JSON.stringify(window.smokeApprovals)))
      : input === '/api/approvals/decide'
      ? (window.smokeDecided.push(JSON.parse(init.body)), Promise.resolve(new Response('{}')))
      : window.smokeFetch.call(window, input, init);
    window.smokeAt = e => { const r = e.querySelector('.aact').getBoundingClientRect(); return Math.round(r.left) + ',' + Math.round(r.top); };
  })()`);
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: 3, y: 3 });
  check('approval: each action has its unclipped note; reboot keeps it after approval', await ev(`(async () => {
    const note = 'On Windows the reboot is forced: other programs are closed without saving.';
    const restartNote = 'A restart during an update ends the update.';
    smokeApprovals.push({ ...${appr('ap-reboot', 3)}, action: 'reboot' }, ${appr('ap-restart', 2)});
    try {
      await pollApprovals();
      const rows = document.querySelectorAll('#attnApprovals .arow');
      const text = [...rows[0].querySelectorAll('.awhat')].find(e => e.textContent === note);
      const restartText = [...rows[1].querySelectorAll('.awhat')].find(e => e.textContent === restartNote);
      const pending = [text, restartText].every(e => e && e.clientWidth > 0 && e.scrollWidth <= e.clientWidth) &&
        !rows[1].textContent.includes(note) && !rows[0].textContent.includes(restartNote);
      smokeApprovals[0].status = 'approved';
      await pollApprovals();
      renderApprovals();
      const decided = document.querySelectorAll('#apprPanel .arow')[1];
      return pending && /approved/.test(decided.textContent) && decided.textContent.includes(note);
    } finally {
      smokeApprovals.length = 0;
      await pollApprovals();
      renderApprovals();
    }
  })()`));
  check('approval: a pending request is a row on the wall', await ev(`(async () => {
    smokeApprovals.push(${appr('ap-mmmmmm', 40)});
    await pollApprovals();
    window.smokeRow = document.querySelector('#attnApprovals .arow');
    return !!smokeRow && smokeRow.getClientRects().length > 0 && /Restart/.test(smokeRow.textContent) && /40 s ago/.test(smokeRow.textContent);
  })()`));
  await sleep(700);
  // The server lists by id: the new request comes first in its list.
  const second = await ev(`(async () => {
    const before = smokeAt(smokeRow);
    smokeApprovals.unshift(${appr('ap-aaaaaa', 1)});
    await pollApprovals();
    const rows = [...document.querySelectorAll('#attnApprovals .arow')];
    smokeRow.querySelector('.go').click();           // inside the half second
    await new Promise(r => setTimeout(r, 100));
    return { still: rows[0] === smokeRow && smokeAt(smokeRow) === before,
             below: rows.length === 2 && rows[1] !== smokeRow && /1 s ago/.test(rows[1].textContent),
             held: smokeDecided.length === 0 };
  })()`);
  check('approval: a second request does not move the first row', second.still);
  check('approval: the new request is the row below', second.below);
  check('approval: Approve within half a second of a new row does nothing', second.held);
  check('approval: a row that ages stays the same element', await ev(`(async () => {
    smokeApprovals.find(a => a.id === 'ap-mmmmmm').ageSec = 43;
    await pollApprovals();
    return document.querySelector('#attnApprovals .arow') === smokeRow && /43 s ago/.test(smokeRow.textContent);
  })()`));
  await sleep(700);
  check('approval: Approve after the half second decides that request', await ev(`(async () => {
    smokeRow.querySelector('.go').click();
    await new Promise(r => setTimeout(r, 100));
    return JSON.stringify(smokeDecided) === '[{"id":"ap-mmmmmm","approve":true}]';
  })()`), await ev('JSON.stringify(smokeDecided)'));
  // A request that someone else decides while the pointer is over the list: its row
  // stays in its place and says how it ended, so the next row does not come up under
  // the pointer. The pointer here is the browser's own (CDP), over the second row's Approve.
  const spot = await ev(`(() => {
    const rows = [...document.querySelectorAll('#attnApprovals .arow')];
    window.smokeRowB = rows[1];
    rows[1].scrollIntoView({ block: 'center' });
    const r = rows[1].querySelector('.go').getBoundingClientRect();
    return { x: Math.round(r.left + r.width / 2), y: Math.round(r.top + r.height / 2) };
  })()`);
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: spot.x, y: spot.y });
  const stays = await ev(`(async () => {
    const before = smokeAt(smokeRowB);
    Object.assign(smokeApprovals.find(a => a.id === 'ap-mmmmmm'), { status: 'approved', decidedBy: 'someone' });
    await pollApprovals();
    const rows = [...document.querySelectorAll('#attnApprovals .arow')];
    return { over: document.getElementById('attnApprovals').matches(':hover'),
             kept: rows.length === 2 && /approved by someone/.test(rows[0].textContent) && !rows[0].querySelector('button'),
             still: rows[1] === smokeRowB && smokeAt(smokeRowB) === before, at: before + ' -> ' + smokeAt(smokeRowB),
             count: document.getElementById('attnAskRule').textContent };
  })()`);
  check('approval: the pointer is over the list', stays.over);
  check('approval: a request decided by someone else keeps its row, without buttons', stays.kept);
  check('approval: the row below it stays where it is', stays.still, stays.at);
  check('approval: the heading counts only what still waits', stays.count === 'Waiting for you / 1', stays.count);
  await sleep(700);
  for (const type of ['mousePressed', 'mouseReleased'])
    await send('Input.dispatchMouseEvent', { type, x: spot.x, y: spot.y, button: 'left', clickCount: 1 });
  check('approval: a press at that place decides the request under it', await until(
    `JSON.stringify(smokeDecided[smokeDecided.length - 1]) === '{"id":"ap-aaaaaa","approve":true}'`, 3000),
    await ev('JSON.stringify(smokeDecided)'));
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: 3, y: 3 });
  check('approval: the kept row goes when the pointer has left', await until(`(() => {
    const rows = [...document.querySelectorAll('#attnApprovals .arow')];
    return rows.length === 1 && rows[0] === smokeRowB;
  })()`, 3000));
  // The kept rows have a limit: 25 requests come and go under a pointer that stays.
  const spot2 = await ev(`(() => { const r = smokeRowB.querySelector('.go').getBoundingClientRect();
    return { x: Math.round(r.left + r.width / 2), y: Math.round(r.top + r.height / 2) }; })()`);
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: spot2.x, y: spot2.y });
  const kept = await ev(`(async () => {
    const more = Array.from({ length: 25 }, (_, i) => Object.assign(${appr('ap-k', 5)}, { id: 'ap-k' + String(i).padStart(2, '0'), ageSec: 30 - i }));
    smokeApprovals.push(...more);
    await pollApprovals();
    const shown = document.querySelectorAll('#attnApprovals .arow').length;
    smokeApprovals.splice(smokeApprovals.length - 25, 25);
    await pollApprovals();
    const rows = [...document.querySelectorAll('#attnApprovals .arow')];
    return { over: document.getElementById('attnApprovals').matches(':hover'), shown,
             kept: rows.filter(r => !r.querySelector('button') && /no longer waiting/.test(r.textContent)).length,
             waiting: rows.filter(r => r.querySelector('button')).length, first: rows[0] === smokeRowB };
  })()`);
  check('approval: at most 20 rows are kept under a pointer that stays', kept.over && kept.shown === 26 && kept.kept === 20 && kept.waiting === 1 && kept.first,
        JSON.stringify(kept));
  await send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: 3, y: 3 });
  check('approval: they go when the pointer has left', await until(`document.querySelectorAll('#attnApprovals .arow').length === 1`, 3000));
  check('approval: the rows go with their requests', await ev(`(async () => {
    window.fetch = window.smokeFetch;
    await pollApprovals();
    return document.querySelectorAll('#attnApprovals .arow').length === 0 && document.getElementById('attnAsk').hidden;
  })()`));

  // 3d. The daily log limit (serve --max-log-mb-per-day 1).
  const q3 = (sel) => `document.querySelector(${JSON.stringify(sel)})`;
  const shown = (sel) => `!!${q3(sel)} && ${q3(sel)}.getClientRects().length > 0`;
  const text = (sel) => ev(`${q3(sel)}.textContent`);
  const app3 = `lastApps.find(a => a.id === ${JSON.stringify(APP3)})`;
  const card3 = `#app-${APP3}`;
  const clearPath = '/api/log/' + APP3 + '/clear';
  check('log limit: lamp on the wall card, which is not dimmed', await until(`${shown(card3 + ' .flag')} &&
    ${q3(card3 + ' .flag')}.textContent === 'Log limit' && !${q3(card3)}.classList.contains('off')`));
  check('log limit: no lamp on the other cards', await ev(`[${JSON.stringify(APP)}, ${JSON.stringify(APP2)}].every(id =>
    [...document.querySelectorAll('#app-' + id + ' .flag')].every(f => f.hidden))`));
  check('log limit: a row in Not ok, and the counts add up', await ev(`(() => {
    const row = [...document.querySelectorAll('#attnNow .arow')].find(r => r.querySelector('.aname').textContent === ${JSON.stringify(APP3)});
    const log = ${app3}.log;
    return !!row && row.textContent.includes('daily log limit (1 MB) reached at ' + log.sinceText) &&
      row.textContent.includes('not stored until ' + log.resetsText) &&
      document.getElementById('summary').textContent.includes('1 not ok') &&
      document.getElementById('summary').textContent.includes('2 ok');
  })()`), await text('#summary'));
  check('log limit: a second lamp when the app has another problem', await ev(`(() => {
    const v = appView({ ...${app3}, health: { venue: { responding: false } } });
    return v.chip === 'Not responding' && v.also === 'Log limit' && v.problem.what.includes('daily log limit');
  })()`));
  await click(`#app-${APP}`);
  check('log limit: below it, the usage and no notice', await until(`detailId === ${JSON.stringify(APP)} && ${shown('#dLogUse')} &&
    /^today \\d\\.\\d \\/ 1 MB$/.test(document.getElementById('dLogUse').textContent) && document.getElementById('dCap').hidden`),
    await text('#dLogUse'));
  check('log limit: no usage without a limit', await ev(`(() => {
    renderCap({ log: { bytes: 5000, limitBytes: 0, full: false } });
    return document.getElementById('dLogUse').hidden && document.getElementById('dCap').hidden; })()`));
  await click('#dClose');
  await click(card3);
  check('log limit: usage, notice and button in the app', await until(`${shown('#dCapBtn')} &&
    /^today 1\\.\\d \\/ 1 MB$/.test(document.getElementById('dLogUse').textContent) &&
    document.getElementById('dState').textContent === 'Log limit'`), await text('#dLogUse'));
  const notice = await text('#dCapText');
  check('log limit: the notice says from when, until when, and how much is missing', await ev(`(() => {
    const log = ${app3}.log, t = document.getElementById('dCapText').textContent;
    return /^\\d\\d:\\d\\d \\S+$/.test(log.sinceText) && /^00:00 \\S+$/.test(log.resetsText) &&
      t.startsWith('Daily log limit (1 MB) reached at ' + log.sinceText + '. New log lines are not stored until ' + log.resetsText + ',') &&
      /[\\d,]+ lines \\([\\d.]+ [KM]B\\) were not stored today; only the log files on the venue PC have them\\.$/.test(t);
  })()`), notice);
  check('log limit: the alert names the same time', await until(`[...document.querySelectorAll('#dEvents .ev-alert')].some(e =>
    e.textContent.includes('not stored until ' + ${app3}.log.resetsText))`));
  check('log limit: it comes before the live log', await ev(`!!(document.getElementById('dCapBtn')
    .compareDocumentPosition(document.getElementById('dLog')) & Node.DOCUMENT_POSITION_FOLLOWING)`));
  check('log limit: the server\'s own row stands out in the log', await until(`[...document.querySelectorAll('#dLog .ll.cap')].some(e =>
    e.textContent.includes('daily log limit reached (1 MB)'))`));
  check('log limit: a --no-disk venue has no log files to point at', await ev(`(() => {
    const app = ${app3}; renderCap({ ...app, log: { ...app.log, venueKeeps: false } });
    const t = document.getElementById('dCapText').textContent; renderCap(app);
    return /are not kept anywhere \\(the venue runs with --no-disk\\)\\.$/.test(t); })()`));
  await ev(`document.getElementById('dWhyLog').click()`);
  check('log limit: Show the log brings the notice into view', await until(`(() => {
    const r = document.getElementById('dCapBtn').getBoundingClientRect(); return r.top >= 0 && r.bottom <= innerHeight; })()`));

  // The confirmation. Nothing is sent before Delete; Cancel and Esc close only the question.
  const openAsk = async () => {
    await click('#dCapBtn');
    check('clear: the question counts what is stored, then Delete can be pressed',
      await until(`${shown('#dCapGo')} && !document.getElementById('dCapGo').disabled`), await text('#dCapWhat'));
  };
  await ev(`(() => { window.capFetch = window.fetch; window.capPosts = []; window.capReply = null;
    window.fetch = (input, init) => {
      if (input !== ${JSON.stringify(clearPath)} || (init || {}).method !== 'POST') return window.capFetch.call(window, input, init);
      window.capPosts.push(init.body);
      return window.capReply ? window.capReply() : window.capFetch.call(window, input, init);
    }; })()`);
  await openAsk();
  check('clear: it says what is deleted, that it is final, and what stays', await ev(`(async () => {
    const r = await (await fetch(${JSON.stringify(clearPath)})).json(), t = id => document.getElementById(id).textContent;
    return r.lines > 1000 && t('dCapTitle') === 'Delete today\\'s log of "${APP3}"?' &&
      t('dCapWhat') === fmtBytes(r.bytes) + ' (' + r.lines.toLocaleString('en-US') + ' lines) stored on ' + r.day +
        ' will be deleted from this server. This cannot be undone.' &&
      t('dCapAfter').includes('Past days, events and images are kept') && t('dCapAfter').includes('up to 1 MB');
  })()`), await text('#dCapWhat'));
  check('clear: Delete does not have the focus', await ev(`document.activeElement === document.getElementById('dCapNo')`));
  check('clear: the download comes before Delete and has today\'s log', await ev(`(async () => {
    const a = document.getElementById('dCapDl'), go = document.getElementById('dCapGo');
    const r = await fetch(a.getAttribute('href')), b = new Uint8Array(await r.arrayBuffer());
    return a.getClientRects().length > 0 && a.hasAttribute('download') && r.ok && b.length > 1000000 && b[0] === 0x50 && b[1] === 0x4b &&
      !!(a.compareDocumentPosition(go) & Node.DOCUMENT_POSITION_FOLLOWING); })()`));
  await ev(`document.getElementById('dCapDl').addEventListener('click', e => e.preventDefault(), { once: true })`);   // no file in this test
  await click('#dCapDl');
  check('clear: the download is noted', await ev(`document.getElementById('dCapDlNote').textContent === 'download started'`));
  await click('#dCapNo');
  check('clear: Cancel closes the question', await ev(`document.getElementById('dCapAsk').hidden &&
    document.activeElement === document.getElementById('dCapBtn') && ${shown('#dCapBtn')}`));
  await openAsk();
  await ev(`document.activeElement.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))`);
  check('clear: Esc closes the question, not the app', await ev(`document.getElementById('dCapAsk').hidden &&
    !document.getElementById('detail').hidden`));
  check('clear: nothing was sent', await ev(`window.capPosts.length === 0`));
  for (const [what, reply, want] of [
    ['another day', `Promise.resolve(new Response('{"ok":false,"error":"day_changed"}', { status: 409 }))`, 'The day has changed on the server'],
    ['a failure', `Promise.resolve(new Response('could not clear it', { status: 500 }))`, 'Not deleted: could not clear it'],
    ['no answer', `Promise.reject(new TypeError('network error'))`, 'it is not known whether the log was deleted']]) {
    await ev(`window.capReply = () => ${reply}`);
    await openAsk();
    await click('#dCapGo');
    check('clear: ' + what + ' is said', await until(`document.getElementById('dCapDone').textContent.includes(${JSON.stringify(want)}) &&
      document.getElementById('dCapDone').classList.contains('err') && ${shown('#dCapBtn')}`, 5000), await text('#dCapDone'));
  }
  await ev(`window.capReply = null; window.capPosts = []`);
  const clearsLog = async (who) => {
    await openAsk();
    await click('#dCapGo');
    check(who + ': Delete says what was deleted and the button goes', await until(`/^Deleted [\\d.]+ [KM]B \\([\\d,]+ lines\\)\\. New lines are stored again\\.$/
      .test(document.getElementById('dCapDone').textContent) && !document.getElementById('dCapDone').hidden &&
      document.getElementById('dCapAsk').hidden && document.getElementById('dCapBtn').getClientRects().length === 0`), await text('#dCapDone'));
  };
  const logStartsAfterClear = (by) => until(`(() => { const rows = [...document.querySelectorAll('#dLog .ll')];
    return rows.length > 1 && rows[0].classList.contains('cap') && rows[0].textContent.includes(${JSON.stringify("today's log was cleared by " + by)}) &&
      rows.slice(1).every(r => !r.classList.contains('cap')); })()`);
  await clearsLog('admin');
  check('clear: one request, with the day of the question', await ev(`window.capPosts.length === 1 &&
    JSON.parse(window.capPosts[0]).day === ${app3}.log.day`));
  check('clear: the live log starts over, with the new lines', await logStartsAfterClear('smoke:'), await ev(`document.getElementById('dLog').textContent.slice(0, 200)`));
  check('clear: the lamp and the Not ok row go', await until(`${q3(card3 + ' .flag')}.hidden &&
    ![...document.querySelectorAll('#attnNow .aname')].some(e => e.textContent === ${JSON.stringify(APP3)})`));
  check('clear: the usage starts over', await until(`document.getElementById('dLogUse').textContent === 'today 0.0 / 1 MB'`));
  await ev(`window.fetch = window.capFetch; delete window.capFetch`);
  const fillAgain = async () => {
    fs.writeFileSync(FLOOD, '');
    check('log limit: reached again, the button is back and the old answer gone', await until(`detailId !== ${JSON.stringify(APP3)}
      ? ${app3}.log.full : ${shown('#dCapBtn')} && document.getElementById('dCapDone').hidden`, 30000));
  };
  await fillAgain();

  const mintOperator = (name, role) => {
    const token = execFileSync(SBIN, ['token', 'operator', 'new', name, '--role', role, '--data', DATA],
      { cwd: WORK, encoding: 'utf8', timeout: 10000 }).match(/op-[0-9a-f]+/)?.[0];
    if (!token) throw new Error('precondition: token was not minted: ' + name);
    return token;
  };
  // An AI client's request: a readable row. Approved while the question is open here.
  const aiToken = mintOperator('logai', 'operator');
  await click('#dCapBtn');
  const asked = fetch(URL + '/mcp', { method: 'POST', signal: AbortSignal.timeout(40000),
    headers: { 'Content-Type': 'application/json', Authorization: 'Bearer ' + aiToken },
    body: JSON.stringify({ jsonrpc: '2.0', id: 1, method: 'tools/call', params: { name: 'clear_today_log', arguments: { app: APP3 } } }) })
    .then((r) => r.json()).catch((e) => ({ error: String(e) }));
  check('clear by an AI client: the approval says what, which app and which day', await until(`(() => {
    const row = document.querySelector('#attnApprovals .arow'); if (!row) return false;
    return row.querySelector('.verb').textContent === "Clear today's log" && row.querySelector('.aname').textContent.endsWith(${JSON.stringify(APP3)}) &&
      row.textContent.includes('Deletes the log stored on this server for ' + ${app3}.log.day + '. This cannot be undone.');
  })()`), await ev(`document.getElementById('attnApprovals').textContent`));
  check('clear by an AI client: the approval offers today\'s zip, for today only', await until(`(() => {
    const a = document.querySelector('#attnApprovals .arow a'), waiting = apprList.find(x => x.action === 'clear-log');
    return !!a && a.textContent === "Download today's log" && a.hasAttribute('download') && a.getClientRects().length > 0 &&
      a.getAttribute('href') === ${JSON.stringify('/api/logdownload/' + APP3 + '?range=today')} &&
      a.getAttribute('href') === document.getElementById('dCapDl').getAttribute('href') &&
      !approvalRow({ ...waiting, args: { day: '2020-01-02' } }).row.querySelector('a') &&
      !approvalRow({ ...waiting, status: 'denied' }).row.querySelector('a'); })()`));
  await sleep(700);
  await ev(`document.querySelector('#attnApprovals .go').click()`);
  const answer = await asked;
  check('clear by an AI client: done after the approval', /"cleared":\s*true/.test(answer.result?.content?.[0]?.text || ''), JSON.stringify(answer).slice(0, 200));
  check('clear by an AI client: the open question closes and says so', await until(`document.getElementById('dCapAsk').hidden &&
    document.getElementById('dCapDone').textContent.includes('no longer at its limit')`), await text('#dCapDone'));
  check('clear by an AI client: the live log starts over here too', await logStartsAfterClear('logai'), await ev(`document.getElementById('dLog').textContent.slice(0, 200)`));

  // A past day with lines that were not stored (the page gets the answer from the test).
  check('log limit: a past day says how much is missing', await ev(`(async () => {
    const real = window.fetch, sel = document.getElementById('dLogDate');
    window.fetch = (input, init) => String(input).endsWith('?date=2020-01-02')
      ? Promise.resolve(new Response(JSON.stringify({ next: 0, lines: [], notStored: { lines: 1234, bytes: 2097152, from: '01:00:00', to: '02:00:00', limitBytes: 1048576 } })))
      : real.call(window, input, init);
    try {
      sel.append(new Option('2020-01-02', '2020-01-02'));
      sel.value = '2020-01-02'; sel.dispatchEvent(new Event('change'));
      await new Promise(r => setTimeout(r, 300));
      const note = document.getElementById('dLogNote'), past = !note.hidden &&
        note.textContent === '1,234 lines (2.0 MB) of this day were not stored: daily log limit 1 MB.';
      sel.value = ''; sel.dispatchEvent(new Event('change'));
      return past && note.hidden;
    } finally { window.fetch = real; }
  })()`), await text('#dLogNote'));
  await click('#dClose');

  // 4. Approvals and the settings tabs (each pane loads its list).
  await ev(`document.getElementById('apprBtn').hidden = false`);   // shown only while some wait
  await click('#apprBtn'); await click('#apprBtn');
  await click('#gearBtn');
  check('settings open', await until(`!document.getElementById('settings').hidden`));
  for (const p of ['pOps', 'pNotify', 'pAi', 'pApps']) {
    await click(`.sTab[data-pane=${p}]`);
    check(`settings tab ${p}`, await ev(`!document.getElementById('${p}').hidden`));
  }
  await ev(`(async () => { const real = window.fetch;
    window.fetch = (input, init) => input === '/api/admin/operators'
      ? Promise.resolve(new Response(JSON.stringify([
          {name: 'invalid', role: 'admin', scope: [], scopeInvalid: true},
          {name: 'valid', role: 'viewer', scope: []}])))
      : input === '/api/admin/shares'
      ? Promise.resolve(new Response(JSON.stringify([
          {id: 'invalid', scope: [], scopeInvalid: true}, {id: 'valid', scope: []}])))
      : real.call(window, input, init);
    try { await loadSettingsOps(); await loadSettingsShares(); } finally { window.fetch = real; } })()`);
  check('invalid operator scope says invalid - no apps, empty scope still says all',
    await ev(`Array.from(document.querySelectorAll('#sOps input')).map(i => i.placeholder).join('|') === 'invalid - no apps|all'`));
  check('invalid share scope says invalid - no apps, empty scope still says all',
    await ev(`Array.from(document.querySelectorAll('#sShares tr')).map(r => r.cells[0].textContent).join('|') === 'invalid - no apps|all'`));
  for (const [status, me] of [
    [200, {open: true}], [200, {open: false}], [200, {}], [200, {open: 'true'}],
    [401, {open: true}], [201, {open: true}], [204, null], [403, {}], [500, {}], [0, null]
  ]) {
    const text = status !== 200 && status !== 401 ? 'could not load the operators'
      : status === 200 && me.open === true ? 'open mode — no operators registered'
      : 'no operator is left: create one on the server with anchorbolt-server token operator new';
    check(`empty operators with identity ${status || 'network error'} ${JSON.stringify(me)}`, await ev(`(async () => {
      const real = window.fetch;
      let asked = false;
      window.fetch = (input, init) => input === '/api/admin/operators'
        ? Promise.resolve(new Response('[]'))
        : input === '/api/me'
        ? (asked = true, ${status
          ? `Promise.resolve(new Response(${me === null ? 'null' : JSON.stringify(JSON.stringify(me))}, {status: ${status}}))`
          : `Promise.reject(new TypeError('network error'))`})
        : real.call(window, input, init);
      try {
        await loadSettingsOps();
        return asked && document.getElementById('sOps').textContent === ${JSON.stringify(text)};
      } finally { window.fetch = real; }
    })()`));
  }
  // A failed request is not an empty list.
  await ev(`(async () => { const real = window.fetch;
    window.fetch = (input, init) => /^\\/api\\/admin\\/(agents|operators|shares)$/.test(input)
      ? Promise.resolve(new Response('', {status: 500})) : real.call(window, input, init);
    try { await loadSettingsApps(); await loadSettingsOps(); await loadSettingsShares(); } finally { window.fetch = real; } })()`);
  check('settings say when the apps, operators or shares cannot be loaded',
    await ev(`document.getElementById('sApps').textContent === 'could not load the apps' &&
      document.getElementById('sOps').textContent === 'could not load the operators' &&
      document.getElementById('sShares').textContent === 'could not load the share links'`));
  await ev(`Promise.all([loadSettingsApps(), loadSettingsOps(), loadSettingsShares()]).then(() => 0)`);
  await ev(`window.realConfirm = window.confirm; window.confirm = () => true`);
  try {
    await failsVisibly('#sApps button[title="Revoke this token"]', '/api/admin/agent/revoke', 'revoke failed');
    await refreshesWhenGone('#sApps button[title="Revoke this token"]', '/api/admin/agent/revoke');
    await click('.sTab[data-pane=pOps]');
    await click('#sShareAdd');
    const shareButton = `document.querySelector('#sShares button[title="Revoke this share link"]')`;
    check('share link appears', await until(`!!${shareButton}`));
    await refreshesWhenGone('#sShares button[title="Revoke this share link"]', '/api/admin/share/revoke');
    await withRegistryLock('shares.lock', ['/api/admin/share/revoke', '/api/admin/shares'], async () => {
      await click('#sShares button[title="Revoke this share link"]');
      check('locked share revoke says revoke failed', await until(`${shareButton}.textContent === 'revoke failed'`));
      check('locked share revoke keeps its row and restores the button', await until(`${shareButton}.textContent === '' &&
        ${shareButton}.classList.contains('sXBtn')`));
      await ev(`loadSettingsShares()`);
      check('locked share list shows a failure', await ev(`document.getElementById('sShares').textContent === 'could not load the share links'`));
    });
    await ev(`loadSettingsShares()`);
    check('share list recovers after unlocking', await until(`!!${shareButton}`));
    await click('#sShares button[title="Revoke this share link"]');
    check('share revoke retry refreshes the list', await until(`document.getElementById('sShares').textContent === 'no share links yet'`));
  } finally {
    await ev(`window.confirm = window.realConfirm; delete window.realConfirm`);
  }
  await click('.sTab[data-pane=pNotify]');
  if (!await until(`!!document.querySelector('#sSinks tr')`))
    throw new Error('precondition: settings notification list did not render within 20 s');
  await click('#sSinkAdd');
  if (!await until(`!!document.querySelector('#sSinks input') && !document.getElementById('sSinkSave').hidden`))
    throw new Error('precondition: new notification row did not render within 20 s');
  // The webhook guide opens in a new tab (target=_blank, rel=noopener; the
  // dashboard has Cross-Origin-Opener-Policy: same-origin).
  // A real click (CDP input): a script's click() would meet the popup blocker.
  let at;
  const clickGuide = async () => {
    at = await ev(`(() => { const r = document.querySelector('#pNotify .sHelpLink').getBoundingClientRect();
      return [r.x + r.width / 2, r.y + r.height / 2]; })()`);
    for (const type of ['mousePressed', 'mouseReleased'])
      await send('Input.dispatchMouseEvent', { type, x: at[0], y: at[1], button: 'left', clickCount: 1 });
  };
  await clickGuide();
  let guide = false, retried = false, lastTabs = [];
  const guideStart = performance.now(), guideDeadline = guideStart + 20000;
  while (!guide && performance.now() < guideDeadline) {
    try { lastTabs = await tabs(); } catch {}
    guide = lastTabs.some((t) => t.type === 'page' && t.url === URL + '/help/notify' && /webhook setup/.test(t.title));
    if (!guide && !retried && performance.now() - guideStart >= 10000 &&
        !lastTabs.some((t) => t.type === 'page' && t.id !== target.id)) {
      await clickGuide(); retried = true;
    }
    if (!guide) await sleep(100);
  }
  check('webhook guide opens in a new tab', guide,
        guide ? '' : JSON.stringify(lastTabs.map((t) => [t.type, t.url, t.title])) + ' at ' + at);
  const tokenWarning = 'the new token is valid, but the disk did not confirm the change: replace it again later, or check the disk';
  await click('.sTab[data-pane=pOps]');
  for (const warning of [tokenWarning, '']) {
    await ev(`(() => { const real = window.fetch;
      window.fetch = (input, init) => {
        if (input !== '/api/admin/operator/new') return real.call(window, input, init);
        window.fetch = real;
        const reply = {name: 'preview', token: 'op-preview'};
        if (${JSON.stringify(warning)}) reply.warning = ${JSON.stringify(warning)};
        return Promise.resolve(new Response(JSON.stringify(reply), {status: 200}));
      };
      document.getElementById('sOpName').value = 'preview'; })()`);
    await click('#sOpAdd');
    check(warning ? 'new token shows disk warning' : 'new token omits absent disk warning',
      await until(`(() => { const e = document.getElementById('sOpToken');
        return !e.hidden && e.textContent.includes('op-preview') &&
          e.textContent.includes(${JSON.stringify(tokenWarning)}) === ${!!warning}; })()`));
  }
  // Re-creating oneself must leave the one-time token visible across a refresh.
  await click('.sTab[data-pane=pOps]');
  await ev(`document.getElementById('sOpName').value = 'smoke';
    document.getElementById('sOpRole').value = 'admin'`);
  await click('#sOpAdd');
  const tokenShown = `!document.getElementById('sOpToken').hidden &&
    /op-[0-9a-f]{64}/.test(document.getElementById('sOpToken').textContent)`;
  check('re-create own operator shows the new token', await until(tokenShown));
  const tokenText = await ev(`document.getElementById('sOpToken').textContent`);
  const newToken = tokenText.match(/op-[0-9a-f]{64}/)?.[0] || '';
  await sleep(4500);
  check('re-created admin stays signed in after refresh', await ev(`document.getElementById('login').hidden`));
  check('one-time token remains visible after refresh', await ev(`(${tokenShown}) &&
    document.getElementById('sOpToken').textContent === ${JSON.stringify(tokenText)}`));
  await click('#sClose');
  await failsVisibly('#logoutBtn', '/api/logout', 'logout failed');
  check('failed logout stays signed in', await ev(`document.getElementById('login').hidden &&
    !document.getElementById('logoutBtn').hidden`));
  if (!DATA) throw new Error('data dir is required for the locked logout check');
  const cookies = (await send('Network.getCookies', { urls: [URL] })).result.cookies;
  const oldCookie = cookies.find((c) => c.name === 'abtoken');
  if (!oldCookie) throw new Error('precondition: signed-in session cookie missing');
  await withRegistryLock('sessions.lock', ['/api/logout'], async () => {
    const label = await ev(`document.getElementById('logoutBtn').textContent`);
    await click('#logoutBtn');
    check('locked logout says logout failed', await until(`document.getElementById('logoutBtn').textContent === 'logout failed'`));
    check('locked logout keeps the operator signed in', await ev(`(async () => {
      const response = await fetch('/api/me');
      return response.status === 200 && (await response.json()).name === 'smoke' &&
        document.getElementById('login').hidden;
    })()`));
    check('locked logout button recovers', await until(`document.getElementById('logoutBtn').textContent === ${JSON.stringify(label)}`));
  });
  await click('#logoutBtn');
  check('logout retry shows the login again', await until(`!document.getElementById('login').hidden`));
  const oldSessionReply = await fetch(URL + '/api/me', {
    headers: { Cookie: 'abtoken=' + oldCookie.value }, signal: AbortSignal.timeout(5000)
  });
  check('logout retry invalidates the old cookie', oldSessionReply.status === 401);

  // 4b. The page that connects an AI client (server/src/OAuth.cpp), under its own
  // nonce policy and at a phone's width. Signed out it asks to sign in; signed in
  // (below, after step 5's login) it asks what the client may do.
  const oauthPage = await (async () => {
    const redirect = 'http://127.0.0.1:9/callback';   // never followed: nothing is allowed here
    const reply = await fetch(URL + '/oauth/register', { method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ client_name: 'Smoke client', redirect_uris: [redirect] }), signal: AbortSignal.timeout(5000) });
    const query = new URLSearchParams({ client_id: (await reply.json()).client_id, redirect_uri: redirect,
      response_type: 'code', code_challenge_method: 'S256',
      code_challenge: createHash('sha256').update('smoke').digest('base64url'),
      state: 's', resource: URL + '/mcp', scope: 'fleet:operate' });
    return URL + '/oauth/authorize?' + query;
  })();
  // In the page: is the element drawn, and inside the width of the screen?
  const seen = `(e => { if (!e) return false; const r = e.getBoundingClientRect();
    return r.width > 0 && r.height > 0 && r.left >= 0 && r.right <= innerWidth; })`;
  const phone = () => send('Emulation.setDeviceMetricsOverride', { width: 390, height: 844, deviceScaleFactor: 1, mobile: true });
  await phone();
  await go(oauthPage);
  const signIn = await ev(`(() => {
    const seen = ${seen}, name = document.querySelector('.name'), form = document.getElementById('login');
    return { look: getComputedStyle(document.body).backgroundColor,
             name: !!name && name.textContent === 'Smoke client' && seen(name),
             form: !!form && seen(document.getElementById('tok')) && seen(form.querySelector('button')) &&
                   form.querySelector('button').textContent === 'Sign in',
             noAnswer: !document.getElementById('allow') && !document.getElementById('deny'),
             fits: document.documentElement.scrollWidth <= innerWidth };
  })()`);
  check('OAuth sign-in page: the dashboard look', signIn.look === 'rgb(30, 37, 47)', signIn.look);
  check('OAuth sign-in page: the client name is shown at 390 px', signIn.name);
  check('OAuth sign-in page: the field and Sign in are shown, Allow and Deny are not', signIn.form && signIn.noAnswer);
  check('OAuth sign-in page: nothing runs out of the screen', signIn.fits);
  await send('Emulation.clearDeviceMetricsOverride');

  // 5. The guide and an image on their own, under their CSPs: the guide
  // styled by its stylesheet; the thumbnail shown by the browser's own image
  // viewer, which styles itself inline (the image's CSP allows that).
  await go(URL + '/help/notify');
  check('webhook guide styled', await until(`getComputedStyle(document.body).maxWidth === '720px'`));
  await ev(`fetch('/api/login', {method: 'POST', headers: {'Content-Type': 'application/json'},
    body: JSON.stringify({token: ${JSON.stringify(newToken)}})}).then(r => r.status)`);
  await go(URL + '/api/thumb/' + APP);
  check('a thumbnail opened on its own shows', await until(`document.images.length === 1 && document.images[0].naturalWidth > 0`));

  // 5b. Signed in: the consent page (see 4b).
  await phone();
  await go(oauthPage);
  const consent = await ev(`(() => {
    const seen = ${seen}, q = s => document.querySelector(s);
    const name = q('.name'), deny = q('#deny'), allow = q('#allow');
    const read = q('input[name=access][value=read]'), operate = q('input[name=access][value=operate]');
    return { name: !!name && name.textContent === 'Smoke client' && seen(name),
             who: /Signed in as smoke/.test((q('#as') || {}).textContent || ''),
             access: !!read && !!operate && read.checked && !operate.checked &&
                     seen(read.closest('.choice')) && seen(operate.closest('.choice')) &&
                     /Read only/.test(read.closest('.choice').textContent) && /Read and operate/.test(operate.closest('.choice').textContent),
             order: !!deny && !!allow && seen(deny) && seen(allow) &&
                    !!(deny.compareDocumentPosition(allow) & Node.DOCUMENT_POSITION_FOLLOWING) &&
                    deny.getBoundingClientRect().left < allow.getBoundingClientRect().left,
             focus: !document.querySelector('[autofocus]') && document.activeElement === document.body,
             allow: allow ? getComputedStyle(allow).backgroundColor : '', text: getComputedStyle(document.body).color,
             fits: document.documentElement.scrollWidth <= innerWidth };
  })()`);
  check('OAuth consent page: the client name is shown at 390 px', consent.name);
  check('OAuth consent page: it says who is signed in', consent.who);
  check('OAuth consent page: Read only is chosen, and both accesses are shown', consent.access);
  check('OAuth consent page: Deny comes before Allow, both on the screen', consent.order);
  check('OAuth consent page: nothing has the focus when it opens', consent.focus);
  check('OAuth consent page: Allow is the mid blue key, not the brightest surface', consent.allow === 'rgb(49, 98, 128)', consent.allow);
  check('OAuth consent page: nothing runs out of the screen', consent.fits);
  await send('Emulation.clearDeviceMetricsOverride');

  // An operator clears it too.
  const signInAs = async (name, role) => {
    const token = mintOperator(name, role);
    await go(URL + '/');
    await click('#logoutBtn');
    await until(`!document.getElementById('login').hidden`);
    await ev(`document.getElementById('loginTok').value = ${JSON.stringify(token)}`);
    await click('#loginBtn');
    check('signed in as ' + role, await until(`myRole === ${JSON.stringify(role)} && document.getElementById('login').hidden`));
  };
  await signInAs('logoperator', 'operator');
  await until(`!!${app3}`);
  await fillAgain();
  await click(card3);
  await until(shown('#dCapBtn'));
  await clearsLog('operator');
  check('operator: the live log starts over', await logStartsAfterClear('logoperator:'));
  await click('#dClose');
  await fillAgain();

  // Who the page is for comes first: what it asks and gets while loading, in order.
  // A waiting AI call with arguments, a share link opened over an operator's login,
  // then a viewer: neither gets a button, an argument or anything of that operator.
  const MARK = 'only-for-who-decides';
  const adminCookie = (await fetch(URL + '/api/login', { method: 'POST', headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ token: newToken }) })).headers.getSetCookie().map((c) => c.split(';')[0]).join('; ');
  const asAdmin = async (path, body) => (await fetch(URL + path, { method: body ? 'POST' : 'GET',
    headers: { 'Content-Type': 'application/json', Cookie: adminCookie }, body: body && JSON.stringify(body) })).text().then((t) => { try { return JSON.parse(t); } catch { return t; } });
  const aiCall = async () => {   // queue one, give its id
    fetch(URL + '/mcp', { method: 'POST', headers: { 'Content-Type': 'application/json', Authorization: 'Bearer ' + aiToken },
      body: JSON.stringify({ jsonrpc: '2.0', id: 1, method: 'tools/call',
        params: { name: 'app_call', arguments: { app: APP, tool: 'set_text', args: { text: MARK } } } }) }).catch(() => {});
    for (let i = 0; i < 100; i++) {
      const a = (await asAdmin('/api/approvals')).find((x) => x.action === 'call' && x.status === 'pending');
      if (a) return a.id;
      await sleep(100);
    }
    throw new Error('precondition: the AI call was not queued');
  };
  const deny = (id) => asAdmin('/api/approvals/decide', { id, approve: false });
  const row = `document.querySelector('#attnApprovals .arow')`;
  const nothingOfTheOperator = `!document.documentElement.outerHTML.includes('${MARK}') &&
    !JSON.stringify([apprList, [...apprSeen], [...apprGone], lastApps]).includes('${MARK}')`;
  // Shown, readable, without a button, and alive: its age moves, and it goes when decided.
  const readOnlyRow = async (who, callId) => {
    check(who + ': what waits is shown, without Approve, Deny or the arguments', await until(`!!${row} && ${row}.textContent.includes('set_text') &&
      document.getElementById('attnAskRule').textContent === 'Waiting for approval / 1'`) &&
      await ev(`(() => { renderApprovals(); return !document.querySelector('#attnApprovals button, #apprPanel button') && ${nothingOfTheOperator}; })()`),
      await ev(`document.getElementById('attn').textContent.slice(0, 200)`));
    const was = await ev(`${row}?.textContent`);
    check(who + ': the row is kept fresh', await until(`!!${row} && ${row}.textContent !== ${JSON.stringify(was)}`, 10000));
    await deny(callId);
    check(who + ': the row goes when someone else decides', await until(`!${row} && document.getElementById('attnAsk').hidden`, 10000));
  };
  const recorder = (await send('Page.addScriptToEvaluateOnNewDocument', { source: `(() => {
    const real = window.fetch; window.loadLog = []; window.cardsSeen = new Set();
    window.fetch = async (input, init) => {
      const e = { path: String(input), body: '' }; loadLog.push(e);
      const r = await real.call(window, input, init);
      if (/json/.test(r.headers.get('Content-Type') || '')) e.body = await r.clone().text();
      return r;
    };
    new MutationObserver(() => { for (const c of document.querySelectorAll('#grid .card')) cardsSeen.add(c.dataset.id); })
      .observe(document, { childList: true, subtree: true });
  })();` })).result.identifier;
  let waitingCall = await aiCall();
  await go(URL + '/');
  check('operator: sees the waiting call with its arguments and buttons', await until(`!!${row} && ${row}.textContent.includes('${MARK}') &&
    !!${row}.querySelector('.go')`));
  check('operator: the page asks who it is for before anything else', await ev(`loadLog[0].path === '/api/me' && loadLog.length > 2`),
    await ev(`loadLog.slice(0, 4).map(e => e.path).join()`));
  const shareToken = (await asAdmin('/api/admin/share/new', { scope: ['app:' + APP] })).token;
  await send('Page.navigate', { url: URL + '/?share=' + shareToken });
  check('share link over an operator login: the shared view opens', await until(`typeof refresh === 'function' && myRole === 'viewer' &&
    !document.getElementById('shareBadge').hidden && lastApps.length > 0`));
  check('share link over an operator login: signed in and identified before any other request', await ev(`(() => {
    const first = loadLog.slice(0, 2).map(e => e.path).join(), me = JSON.parse(loadLog[1].body);
    return first === '/api/login,/api/me' && me.share === true && me.role === 'viewer'; })()`), await ev(`loadLog.slice(0, 5).map(e => e.path).join()`));
  await readOnlyRow('share link over an operator login', waitingCall);
  check('share link over an operator login: no answer or card was the operator\'s', await ev(`(() => {
    const lists = loadLog.filter(e => e.path === '/api/apps' && e.body);
    return lists.length > 1 && lists.every(e => JSON.parse(e.body).every(a => a.id === ${JSON.stringify(APP)})) &&
      loadLog.every(e => !e.body.includes('${MARK}')) && [...cardsSeen].join() === ${JSON.stringify(APP)}; })()`),
    await ev(`[...cardsSeen].join()`));
  // The session of this browser changes under the page, as from another tab: the
  // share link is left, then one is opened while the operator's own page is open.
  const nothingMore = `(() => { window.stale = true;
    new MutationObserver(() => {
      const more = [
        document.querySelectorAll('#grid .card').length > 1 && 'another card',
        (document.querySelector('#attnApprovals button, #apprPanel button') ||
         ['attnApprovals', 'apprPanel'].some(id => document.getElementById(id).textContent.includes('${MARK}'))) && 'approvals to decide',
        document.querySelector('#dRd .rdId, #dRd .rdAlias, #dRd a, #dRd button') && 'remote desktop details',
      ].filter(Boolean).join(', ');
      if (more) console.error('in the stale shared view: ' + more);
    }).observe(document.body, { childList: true, characterData: true, subtree: true }); })()`;
  const openRd = async () => {   // the detail with the remote desktop box
    await click(`#app-${APP}`);
    await until(`document.querySelectorAll('#dRd .rdRow').length === 4`);
  };
  waitingCall = await aiCall();
  await until(`!!${row}`);
  await openRd();
  await ev(nothingMore);
  await ev(`fetch('/api/share/exit', { method: 'POST' }).then(() => 0)`);
  check('share link left in another tab: the page loads again as the operator', await until(`!window.stale && typeof refresh === 'function' &&
    !sharedView && myRole === 'operator' && !!${row}`, 10000));
  await send('Page.removeScriptToEvaluateOnNewDocument', { identifier: recorder });
  await ev(`window.stale = true`);
  await ev(`fetch('/api/login', { method: 'POST', headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ token: ${JSON.stringify(shareToken)} }) }).then(() => 0)`);
  check('share link opened in another tab: its list is not taken for the operator\'s', await until(`!${row} && stale && myRole === 'operator'`, 10000));
  await ev(`fetch('/api/share/exit', { method: 'POST' }).then(() => 0)`);
  await go(URL + '/');
  check('back as the operator: the buttons are there', await until(`!!${row} && !!${row}.querySelector('.go')`));

  // The share link ends while its page is open. The page's own polls are held, so
  // that what the server answers to the stale page is seen first.
  const allApps = await ev(`lastApps.map(a => a.id).sort().join()`);
  const endsWell = async (how, end) => {
    const { token } = await asAdmin('/api/admin/share/new', { scope: ['app:' + APP], days: 1 });
    await send('Page.navigate', { url: URL + '/?share=' + token });
    check(how + ': the shared view was open', await until(`typeof refresh === 'function' && sharedView && lastApps.length === 1 && !!${row} &&
      document.querySelectorAll('#grid .card').length === 1`));
    await openRd();
    await ev(`(() => { window.stale = true; window.heldFetch = window.fetch; window.fetch = () => new Promise(() => {}); })()`);
    await end(createHash('sha256').update(token).digest('hex'));
    const answers = await ev(`(async () => { const a = [];
      for (const path of ['/api/apps', '/api/approvals', '/api/thumb/${APP}', '/api/log/${APP}', '/api/logdownload/${APP}?range=today', '/api/tenant'])
        a.push((await heldFetch(path)).status);
      for (let i = 0; i < 2; i++) a.push((await heldFetch('/api/approvals/decide', { method: 'POST',
        headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ id: ${JSON.stringify(waitingCall)}, approve: false }) })).status);
      return a.join(); })()`);
    check(how + ': every request of the stale page is refused, a decision too, also the second time', answers === '401,401,401,401,401,401,401,401', answers);
    check(how + ': the call still waits', (await asAdmin('/api/approvals')).some((x) => x.id === waitingCall && x.status === 'pending'));
    await ev(nothingMore);
    await ev(`window.fetch = window.heldFetch`);
    check(how + ': the page loads again as the operator, with everything of his', await until(`!window.stale && typeof refresh === 'function' &&
      !sharedView && myRole === 'operator' && document.getElementById('shareBadge').hidden && document.getElementById('login').hidden &&
      lastApps.map(a => a.id).sort().join() === ${JSON.stringify(allApps)} && !!${row} && !!${row}.querySelector('.go')`, 10000),
      await ev(`document.getElementById('who').textContent`));
  };
  await endsWell('share link revoked', async (key) => asAdmin('/api/admin/share/revoke',
    { id: (await asAdmin('/api/admin/shares')).find((x) => key.startsWith(x.id)).id }));
  await endsWell('share link expired', (key) => {
    const file = DATA + '/config/shares.json', shares = JSON.parse(fs.readFileSync(file, 'utf8'));
    shares[key].expires = 1;
    fs.writeFileSync(file, JSON.stringify(shares));
  });
  await deny(waitingCall);
  check('operator: the row goes when someone else decides', await until(`!${row}`, 10000));

  // A real viewer session receives no remote desktop IDs, in app state either.
  const viewerCreated = execFileSync(SBIN, ['token', 'operator', 'new', 'rdviewer', '--role', 'viewer', '--data', DATA],
    { cwd: WORK, encoding: 'utf8', timeout: 10000 });
  const viewerToken = viewerCreated.match(/op-[0-9a-f]+/)?.[0];
  if (!viewerToken) throw new Error('precondition: viewer token was not minted');
  await go(URL + '/');
  await click('#logoutBtn');
  check('remote desktop: viewer login form shown', await until(`!document.getElementById('login').hidden`));
  await ev(`document.getElementById('loginTok').value = ${JSON.stringify(viewerToken)}`);
  await click('#loginBtn');
  check('remote desktop: signed in as viewer', await until(`myRole === 'viewer' && document.getElementById('login').hidden`));
  await click(`#app-${APP}`);
  check('remote desktop: viewer sees four names and installed only, no links, buttons or tip', await until(`(() => {
    const rows = [...document.querySelectorAll('#dRd .rdRow')];
    const names = ['RustDesk', 'AnyDesk', 'TeamViewer', 'Chrome Remote Desktop'].sort();
    return !document.getElementById('detail').hidden && !document.getElementById('dRdWrap').hidden &&
      rows.length === 4 && JSON.stringify(rows.map(r => r.querySelector('.rdName')?.textContent).sort()) === JSON.stringify(names) &&
      rows.every(r => r.childNodes.length === 2 && r.children[0].className === 'rdName' &&
        r.children[1].className === 'rdNote' && r.children[1].textContent === 'installed') &&
      !document.querySelector('#dRdWrap a, #dRdWrap button') && document.getElementById('dRdTip').hidden &&
      document.getElementById('dRdTip').getClientRects().length === 0;
  })()`));
  check('remote desktop: viewer box text, HTML attributes and app state contain no IDs or alias', await ev(`(() => {
    const box = document.getElementById('dRdWrap');
    const contents = [box.textContent, box.outerHTML, JSON.stringify(lastApps)];
    return lastApps.some(a => a.id === ${JSON.stringify(APP)}) &&
      ['123456789', '987654321', '1122334455', 'studio-pc@ad'].every(s => contents.every(c => !c.includes(s)));
  })()`));

  await click('#dClose');
  check('log limit: a viewer sees the lamp', await until(`${shown(card3 + ' .flag')} && ${q3(card3 + ' .flag')}.textContent === 'Log limit'`));
  await click(card3);
  check('log limit: a viewer sees the usage and the notice, without the button', await until(`${shown('#dCapText')} && ${shown('#dLogUse')} &&
    document.getElementById('dCapBtn').getClientRects().length === 0 && document.getElementById('dCapAsk').hidden`));
  await sleep(3500);
  check("log limit: ...also after the next poll", await ev(`(() => {
    return ${shown('#dCapText')} && document.getElementById('dCapBtn').getClientRects().length === 0; })()`));

  await click('#dClose');
  await readOnlyRow('viewer', await aiCall());
  fetch(URL + '/mcp', { method: 'POST', headers: { 'Content-Type': 'application/json', Authorization: 'Bearer ' + aiToken },
    body: JSON.stringify({ jsonrpc: '2.0', id: 1, method: 'tools/call', params: { name: 'clear_today_log', arguments: { app: APP3 } } }) }).catch(() => {});
  check('viewer: a waiting clear has no link and no button', await until(`!!${row} && ${row}.textContent.includes("Clear today's log")`) &&
    await ev(`!document.querySelector('#attnApprovals a, #attnApprovals button')`));
  await deny((await asAdmin('/api/approvals')).find((a) => a.action === 'clear-log' && a.status === 'pending').id);

  // A share link that ends with no login underneath: signed out, and nothing of it stays.
  await click('#logoutBtn');
  await until(`!document.getElementById('login').hidden`);
  const lone = (await asAdmin('/api/admin/share/new', { scope: ['app:' + APP] })).token;
  await send('Page.navigate', { url: URL + '/?share=' + lone });
  check('share link without a login: the shared view opens', await until(`typeof refresh === 'function' && sharedView && !!document.getElementById('app-${APP}')`));
  await asAdmin('/api/admin/share/revoke', { id: createHash('sha256').update(lone).digest('hex') });
  check('share link without a login, revoked: the sign-in form, and no app', await until(`typeof refresh === 'function' && !sharedView &&
    !document.getElementById('login').hidden && !document.querySelector('#grid .card') && !lastApps.length`, 10000));

  // The same sign-in page accepts an operator created beside the running server.
  await go(BOOT_URL + '/');
  check('no operator: setup line above the field', await until(`(() => {
    const setup = document.getElementById('loginSetup');
    const field = document.getElementById('loginTok');
    return !document.getElementById('login').hidden && !setup.hidden &&
      setup.textContent.includes('No operator exists yet. On the server, run:') &&
      setup.querySelector('code').textContent === 'anchorbolt-server token operator new <your name> --role admin' &&
      !!(setup.compareDocumentPosition(field) & Node.DOCUMENT_POSITION_FOLLOWING) &&
      getComputedStyle(setup.querySelector('code')).userSelect === 'text';
  })()`));
  await ev('window.bootstrapPage = true');
  const created = execFileSync(SBIN, ['token', 'operator', 'new', 'first', '--role', 'admin'],
    { cwd: WORK, encoding: 'utf8', timeout: 10000 });
  const bootstrapToken = created.match(/op-[0-9a-f]+/)?.[0];
  check('command finds the running server data dir for the same OS user',
        !!bootstrapToken && fs.existsSync(BOOT_DATA + '/config/operators.json'));
  check('operator creation needed no page reload', await ev('window.bootstrapPage === true'));
  await ev(`document.getElementById('loginTok').value = ${JSON.stringify(bootstrapToken || '')}`);
  await click('#loginBtn');
  check('same page signs in after operator creation', await until(`document.getElementById('login').hidden &&
    !document.getElementById('gearBtn').hidden`));
  await click('#logoutBtn');
  check('setup line absent after an operator exists', await until(`!document.getElementById('login').hidden &&
    document.getElementById('loginSetup').hidden`));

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
