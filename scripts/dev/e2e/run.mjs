// Drives headless Chrome over CDP for scripts/dev/e2e-smoke.sh: the RFC
// vectors in the browser, then C++ -> browser and browser -> C++.
//   node run.mjs <anchorbolt> <chrome> <work dir> <vectors.json>
// Env: CHROME_TMPDIR (a short dir; Chrome's sockets live there).
import { spawn, execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL, fileURLToPath } from 'node:url';

const [BIN, CHROME, WORK, VECTORS] = process.argv.slice(2);
const HERE = path.dirname(fileURLToPath(import.meta.url));
const MODULE = path.resolve(HERE, '../../../server/dashboard/e2e.js');
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

fs.mkdirSync(WORK + '/chrome-profile', { recursive: true });
fs.mkdirSync(WORK + '/home', { recursive: true });
const page = WORK + '/page.html';
fs.writeFileSync(page, `<!doctype html><meta charset="utf-8"><title>e2e</title>
<script src="${pathToFileURL(MODULE)}"></script>
<script src="${pathToFileURL(HERE + '/tests.js')}"></script>
<p>ready</p>\n`);

const port = 18400 + Math.floor(Math.random() * 1500);
const log = fs.openSync(WORK + '/chrome.out', 'a');
const chrome = spawn(CHROME, ['--headless=new', '--remote-debugging-port=' + port,
  '--remote-debugging-address=127.0.0.1', '--user-data-dir=' + WORK + '/chrome-profile', '--no-first-run',
  '--no-default-browser-check', '--disable-extensions', '--disable-sync', '--disable-background-networking',
  '--disable-component-update', '--no-proxy-server', '--password-store=basic', '--use-mock-keychain', 'about:blank'],
  { stdio: ['ignore', log, log],
    env: { ...process.env, TMPDIR: process.env.CHROME_TMPDIR || WORK, HOME: WORK + '/home' } });
fs.writeFileSync(WORK + '/chrome.pid', String(chrome.pid));

let bad = 0;
const report = (name, r) => {
  for (const n of r.notes || []) console.log('  ' + n);
  console.log(`${name}: ${r.checks - r.failures.length}/${r.checks} checks passed`);
  for (const f of r.failures.slice(0, 20)) console.log('  FAIL ' + f);
  bad += r.failures.length;
};
const runCpp = (args) => {
  try {
    console.log(execFileSync(BIN, ['e2e-selftest', ...args]).toString().trim());
  } catch (e) {
    console.log((e.stdout || '').toString().trim() || String(e));
    bad++;
  }
};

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
    if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); }
  };
  await new Promise((r) => (ws.onopen = r));
  const send = (method, params = {}) => new Promise((res) => {
    const i = ++id; pending.set(i, res); ws.send(JSON.stringify({ id: i, method, params }));
  });
  const ev = async (expr) => {
    const m = await send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true });
    if (m.error || m.result.exceptionDetails) throw new Error('eval: ' + JSON.stringify(m.error || m.result.exceptionDetails).slice(0, 800));
    return m.result.result.value;
  };

  await send('Page.navigate', { url: pathToFileURL(page).href });
  let ready = false;
  for (let i = 0; i < 100 && !ready; i++) {
    try { ready = await ev('typeof T === "object" && typeof E2E === "object" && isSecureContext'); } catch {}
    if (!ready) await sleep(100);
  }
  if (!ready) throw new Error('test page did not load');
  console.log('browser: ' + await ev('T.ua()'));

  // 1. RFC 9180 / RFC 8032 vectors, low-order points, layouts.
  const vectors = fs.readFileSync(VECTORS, 'utf8');
  report('js vectors', await ev(`T.runVectors(${vectors})`));

  // 2. The browser's tenant (private keys non-extractable) and local tamper tests.
  const tenant = await ev('T.makeTenant()');
  console.log('tenant private key extractable: ' + tenant.privateExtractable);
  if (tenant.privateExtractable) bad++;
  fs.writeFileSync(WORK + '/tenant.json', JSON.stringify(tenant));
  report('js local', await ev('T.localTests()'));

  // 3. C++ seals to the browser's tenant; the browser opens.
  runCpp(['cross-seal', WORK + '/tenant.json', WORK + '/cpp-out.json', WORK + '/cpp-state.json']);
  const cppOut = fs.readFileSync(WORK + '/cpp-out.json', 'utf8');
  report('cpp -> js', await ev(`T.openCpp(${cppOut})`));

  // 4. The browser seals (and signs a venue cert and a rotation); C++ opens.
  const js = await ev(`T.sealForCpp(${cppOut})`);
  report('js seal', js);
  fs.writeFileSync(WORK + '/js-out.json', JSON.stringify(js.jsOut));
  runCpp(['cross-open', WORK + '/cpp-state.json', WORK + '/tenant.json', WORK + '/js-out.json']);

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
  // The Chrome profile holds nothing secret, but it is large; keep the logs.
  try { fs.rmSync(WORK + '/chrome-profile', { recursive: true, force: true }); } catch {}
}
process.exit(exitCode);
