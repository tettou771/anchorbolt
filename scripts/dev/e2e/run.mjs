// Drives headless Chrome over CDP for scripts/dev/e2e-smoke.sh: the
// vectors in the browser, then C++ -> browser and browser -> C++. All of it
// twice: with the browser's own ML-KEM / ML-DSA when it has them, and with
// server/dashboard/noble-pqc.js.
//   node run.mjs <anchorbolt> <chrome> <work dir> <vectors.json>...
// Env: CHROME_TMPDIR (a short dir; Chrome's sockets live there).
import { spawn, execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL, fileURLToPath } from 'node:url';

const [BIN, CHROME, WORK, ...VECTORS] = process.argv.slice(2);
const HERE = path.dirname(fileURLToPath(import.meta.url));
const DASH = path.resolve(HERE, '../../../server/dashboard');
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

fs.mkdirSync(WORK + '/chrome-profile', { recursive: true });
fs.mkdirSync(WORK + '/home', { recursive: true });
const page = WORK + '/page.html';
fs.writeFileSync(page, `<!doctype html><meta charset="utf-8"><title>e2e</title>
<script src="${pathToFileURL(DASH + '/noble-pqc.js')}"></script>
<script src="${pathToFileURL(DASH + '/e2e.js')}"></script>
<script src="${pathToFileURL(HERE + '/tests.js')}"></script>
<p>ready</p>\n`);

// The page of T.leakTests(): the same, but every Uint8Array e2e.js makes is
// kept in LEAK.all.
const leakPage = WORK + '/leak.html';
fs.writeFileSync(leakPage, fs.readFileSync(page, 'utf8').replace(/(<script src="[^"]*\/e2e\.js">)/, `<script>
globalThis.LEAK = { all: [], Plain: Uint8Array };
globalThis.Uint8Array = class extends LEAK.Plain {
  constructor(...a) { super(...a); LEAK.all.push(this); }
  static get [Symbol.species]() { return Uint8Array; }
};
</script>
$1`));

// Port 0: Chrome takes a free port and writes it to DevToolsActivePort in its
// profile. A number picked here may already belong to something else.
const portFile = WORK + '/chrome-profile/DevToolsActivePort';
const log = fs.openSync(WORK + '/chrome.out', 'a');
const chrome = spawn(CHROME, ['--headless=new', '--remote-debugging-port=0',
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
    try {
      const port = parseInt(fs.readFileSync(portFile, 'utf8'), 10);
      const list = await fetch(`http://127.0.0.1:${port}/json/list`, { signal: AbortSignal.timeout(2000) });
      target = (await list.json()).find((t) => t.type === 'page');
    } catch {}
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

  const load = async (file) => {
    await send('Page.navigate', { url: pathToFileURL(file).href });
    let ready = false;
    for (let i = 0; i < 100 && !ready; i++) {
      try { ready = await ev(`location.pathname.endsWith('/${path.basename(file)}') && typeof T === "object" && typeof E2E === "object" && isSecureContext`); } catch {}
      if (!ready) await sleep(100);
    }
    if (!ready) throw new Error('test page did not load');
  };
  await load(page);
  console.log('browser: ' + await ev('T.ua()'));

  // An array is HPKE vectors; the two other files say what they are.
  const files = VECTORS.map((f) => {
    // Preserve the holder's i64/u64 endpoints before JS rounds JSON numbers.
    const text = fs.readFileSync(f, 'utf8').replace(/("(?:nowMs|holderGeneration|maxGenerationStep)"\s*:\s*)(-?\d+)/g, '$1"$2"');
    const j = JSON.parse(text);
    return { name: path.basename(f), text, run: Array.isArray(j) ? 'runVectors' : j.kat ? 'runKat' : 'runSuiteVectors' };
  });
  // Signatures that hold only with the cofactor: C++ accepts them, and this is
  // what Chrome answers (always WebCrypto, whatever the mode). The test pages
  // only report it; here a change from Chrome's recorded answer fails.
  const CHROME_ED = 'refused';
  for (const [k, v] of Object.entries(await ev('T.edDiffer()'))) {
    console.log(`js Ed25519 ${k}: ${v} (C++ accepts it)`);
    if (v !== CHROME_ED) { console.log(`  FAIL Chrome's answer was ${CHROME_ED}; see "Limit" in docs/ARCHITECTURE.md`); bad++; }
  }
  for (const mode of ['native', 'js']) {
    if (!await ev(`T.use('${mode}')`)) {
      console.log(`js SKIP: this browser has no MLKEM768-X25519 and ML-DSA-44 in WebCrypto; only the noble path is tested`);
      continue;
    }
    const w = `${WORK}/${mode}`;
    fs.mkdirSync(w, { recursive: true });

    // 1. The vectors, low-order points, layouts.
    for (const f of files) report(`js ${mode} ${f.name}`, await ev(`T.${f.run}(${f.text})`));
    if (mode === 'native')
      for (const [k, v] of Object.entries(await ev('T.nativeKemProbe()'))) console.log(`js native KEM alone: ${k}: ${v}`);

    // 2. Keys, the browser's tenant, and local tamper tests.
    report(`js ${mode} keys`, await ev('T.importTests()'));
    report(`js ${mode} user key`, await ev('T.userKeyTests()'));
    fs.writeFileSync(w + '/tenant.json', JSON.stringify(await ev('T.makeTenant()')));
    report(`js ${mode} local`, await ev('T.localTests()'));
    report(`js ${mode} envelopes`, await ev('T.envelopeTests()'));
    report(`js ${mode} statements`, await ev('T.statementTests()'));
    report(`js ${mode} off`, await ev('T.offTests()'));
    report(`js ${mode} interfaces`, await ev('T.interfaceTests()'));
    report(`js ${mode} counters`, await ev('T.counterTests()'));

    // 3. C++ seals to the browser's tenant; the browser opens.
    runCpp(['cross-seal', w + '/tenant.json', w + '/cpp-out.json', w + '/cpp-state.json']);
    const cppOut = fs.readFileSync(w + '/cpp-out.json', 'utf8');
    const fromCpp = await ev(`T.openCpp(${cppOut})`);
    report(`cpp -> js ${mode}`, fromCpp);
    // Shown in the smoke output: C++ signed, the browser verified.
    console.log(`cpp -> js ${mode}: C++-signed rotation and off ${fromCpp.statementsOk ? 'verified' : 'NOT verified'} by the browser`);

    // 4. The browser seals and signs rotation/off statements; C++ opens and verifies.
    const js = await ev(`T.sealForCpp(${cppOut})`);
    report(`js ${mode} seal`, js);
    fs.writeFileSync(w + '/js-out.json', JSON.stringify(js.jsOut));
    runCpp(['cross-open', w + '/cpp-state.json', w + '/tenant.json', w + '/js-out.json']);
    console.log(`js ${mode} bench: ` + await ev('T.bench()'));
  }

  await load(leakPage);
  for (const mode of ['native', 'js'])
    if (await ev(`T.use('${mode}')`)) report(`js ${mode} wiping`, await ev('T.leakTests()'));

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
