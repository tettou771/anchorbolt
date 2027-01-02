// Red == offline: the wall shows the SERVER's offline verdict — the very
// flag that fires the offline notification (--offline-after) — so the dot
// and the page are one state, never two thresholds drifting apart. Real
// crashes surface earlier anyway, via the restart/down incident badges.
let myRole = null;   // null = open mode (everything allowed), once pageOf is set
// Whose page this is: who /api/me named when the page loaded. null = not known
// yet, and then nothing else is asked: a share link opened over a login would
// get its first answers as that login.
let pageOf = null;
let sharedView = false;   // the page of a share link
let leaving = false;      // that link has ended and the page loads again: nothing more is shown
function identityKey(me) { return JSON.stringify([!!me.open, me.name || '', me.role || '', !!me.share]); }
// Is this browser still who the page is for? The session changes when a share link
// is opened, left or ended, also in another tab. null = no answer.
async function samePage() {
  try {
    const r = await fetch('/api/me');
    if (!r.ok && r.status !== 401) return null;
    return r.ok && identityKey(await r.json()) === pageOf;
  } catch { return null; }
}
function canDecide() { return myRole !== 'viewer'; }   // approvals; the server enforces it
// Command groups this server sends (serve --allow-commands); null = all.
let allowedCmds = null;
function cmdOk(group) { return !allowedCmds || allowedCmds.includes(group); }

// A colour or font from the page's tokens (dashboard.css :root), for canvas and script-set styles.
function cssVar(name) { return getComputedStyle(document.documentElement).getPropertyValue(name).trim(); }

// An element with a class and text: the page builds its DOM this way, never
// from HTML strings (it requires Trusted Types).
function el(tag, cls, text) {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined) e.textContent = text;
  return e;
}

// A state is a lamp and a word (.mark), never a box: boxes are for pressing.
// tone: bad (crash, hang) | warn (offline). still = the lamp does not flash: an
// offline with no scheduled hours, which may be how the venue is run. The lamps
// of the page flash together: each starts at the same point of the period.
const LAMP_MS = 4200;
function setMark(e, tone, text, still) {
  e.classList.toggle('still', !!still);
  if (e.textContent !== text) e.textContent = text;
  if (e.dataset.tone === tone) return;
  e.dataset.tone = tone;
  e.style.setProperty('--phase', -(performance.now() % LAMP_MS) + 'ms');
}
function mark(tone, text, still) { const e = el('span', 'mark'); setMark(e, tone, text, still); return e; }

function showLogin() {
  document.getElementById('login').hidden = false;
  document.getElementById('loginTok').focus();
  const sso = document.getElementById('loginOidc');
  sso.href = '/auth/oidc/login?return=' + encodeURIComponent(location.pathname + location.search);
  const setup = document.getElementById('loginSetup');
  setup.hidden = true;
  fetch('/api/login/options').then(r => r.ok ? r.json() : null).then(options => {
    sso.hidden = options?.oidc !== true;
    setup.hidden = options?.operators !== false;
  }).catch(() => { sso.hidden = true; });
}

async function doLogin() {
  // One field, two credentials: exactly 6 digits posts to the login-code
  // path (mints a session), anything else is treated as an op-... token.
  const val = document.getElementById('loginTok').value.trim();
  if (!val) return;
  const r = /^\d{6}$/.test(val)
    ? await fetch('/api/login/code', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ code: val }) })
    : await fetch('/api/login', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ token: val }) });
  if (r.ok) location.reload();
  else document.getElementById('loginErr').textContent = 'invalid token or code';
}
document.getElementById('loginBtn').addEventListener('click', doLogin);
document.getElementById('loginTok').addEventListener('keydown', e => {
  if (e.key === 'Enter') doLogin();
});
document.getElementById('addDevice').addEventListener('click', async () => {
  const btn = document.getElementById('addDevice');
  try {
    const j = await (await fetch('/api/my/login-code', { method: 'POST' })).json();
    btn.textContent = 'code ' + j.code + ' · 10 min';
    setTimeout(() => { btn.textContent = 'Login code'; }, 60000);
  } catch {
    btn.textContent = 'failed';
    setTimeout(() => { btn.textContent = 'Login code'; }, 3000);
  }
});

// POST for a button; on failure the button says so for 3 s.
async function postFrom(btn, path, failed, body, goneOk = false) {
  try {
    const r = await (body === undefined ? fetch(path, { method: 'POST' }) : stPost(path, body));
    if (r.ok || (goneOk && r.status === 404)) return true;
  } catch {}
  if (btn.textContent !== failed) {
    const label = btn.textContent, classes = btn.className;
    btn.classList.replace('sXBtn', 'sBtn');
    btn.textContent = failed;
    setTimeout(() => { btn.textContent = label; btn.className = classes; }, 3000);
  }
  return false;
}

document.getElementById('shareBadge').addEventListener('click', async e => {
  if (await postFrom(e.currentTarget, '/api/share/exit', 'leaving failed'))
    location.reload();   // back to the login that was underneath
});

document.getElementById('logoutBtn').addEventListener('click', async e => {
  if (await postFrom(e.currentTarget, '/api/logout', 'logout failed')) location.reload();
});

// The server enforces roles regardless; this only hides what a viewer
// cannot use anyway.
let settingsAdmin = false;
function applyRole(me) {
  if (Array.isArray(me.commands)) allowedCmds = me.commands;
  if (me.liveIdleSec > 0) liveIdleSec = me.liveIdleSec;   // serve --live-idle-minutes
  // Open mode: admin already true, gear stays visible (server still enforces
  // rank 3 on every admin endpoint regardless of what the UI shows).
  if (!me.open) {
    myRole = me.role;
    document.getElementById('who').textContent = me.name + ' \u00b7 ' + me.role;
    document.getElementById('logoutBtn').hidden = false;
    if (me.role === 'viewer') {
      for (const id of ['dRestart', 'dUpdate', 'dRollback', 'dReboot', 'dAckBtn', 'dConsole']) {
        const el = document.getElementById(id);
        if (el) el.style.display = 'none';
      }
    }
  }
  // The gear opens the settings page. Everyone with a login has the AI clients
  // they connected there; the other tabs are for an admin (or open mode).
  if (me.open || !me.share) document.getElementById('gearBtn').hidden = false;
  settingsAdmin = !!(me.open || me.role === 'admin');
  for (const t of document.querySelectorAll('.sTab'))
    t.hidden = !settingsAdmin && t.dataset.pane !== 'pAi';
  // Share overlay with a real login underneath: offer the way back.
  if (me.share && me.hasLogin) document.getElementById('shareBadge').hidden = false;
  // Self-service device add: any real login, but not through a share overlay.
  if (!me.open && !me.share) document.getElementById('addDevice').hidden = false;
}

// ---- approvals: queued AI mutating calls (fleet /mcp) --------------------
// Pending ones are rows in "Waiting for you" with Approve / Deny (operator+;
// the server enforces role + scope regardless). Viewers and share links see that
// something waits, without buttons; the server leaves the arguments out. The
// header button opens the recent ones, decided included.
let apprOpen = false;
let apprList = [];
const apprErr = new Map();        // approval id -> why the last decision was refused
const apprArgsOpen = new Set();   // approval ids whose arguments are unfolded
// The pending ids in the order they are shown: oldest first, and a row that is
// shown keeps its place. A new request goes below, wherever the server lists it.
let apprOrder = [];
// Requests that stopped waiting (decided by someone, or run out) while the pointer
// was over their list: the row stays where it is and says how it ended, so the
// next row does not come up under the pointer. They go when the pointer has left.
const apprGone = new Map();   // approval id -> the request as last seen
// No more than this many are kept: a pointer left over a list (or a tab in the
// background) must not collect a row for every request that comes and goes.
const APPR_KEPT_MAX = 20;
// Approve and Deny do nothing before this time (performance.now()): a row was
// just added or is not where it was, and the press may have been aimed at another.
let apprHoldUntil = 0;
const APPR_HOLD_MS = 500;
// The rows of what waits, in order: pending ones, and those of apprGone in their place.
function waitingRows() {
  return apprOrder.map(id => apprList.find(a => a.id === id) ||
                             Object.assign({}, apprGone.get(id), { status: 'no longer waiting' }));
}
function apprPointerOver() {
  return ['attnApprovals', 'apprPanel'].some(id => document.getElementById(id).matches(':hover'));
}
// Called with a new list, and when the pointer leaves a list.
function orderApprovals() {
  const pending = apprList.filter(a => a.status === 'pending');
  const over = apprPointerOver();
  if (!over) apprGone.clear();
  for (const id of apprOrder)
    if (over && !apprGone.has(id) && !pending.some(a => a.id === id)) apprGone.set(id, apprSeen.get(id));
  while (apprGone.size > APPR_KEPT_MAX) apprGone.delete(apprGone.keys().next().value);   // the oldest first
  const fresh = pending.filter(a => !apprOrder.includes(a.id))
                       .sort((a, b) => b.ageSec - a.ageSec || (a.id < b.id ? -1 : 1));
  apprOrder = apprOrder.filter(id => apprGone.has(id) || pending.some(a => a.id === id)).concat(fresh.map(a => a.id));
  apprSeen.clear();
  for (const a of pending) apprSeen.set(a.id, a);
  for (const [id, a] of apprGone) apprSeen.set(id, a);
}
const apprSeen = new Map();   // approval id -> the pending request, from the last list
for (const id of ['attnApprovals', 'apprPanel'])
  document.getElementById(id).addEventListener('pointerleave', () => {
    if (!apprGone.size) return;
    orderApprovals();
    if (apprOpen) renderApprovals();
    renderAttention();
  });
async function pollApprovals() {
  if (!pageOf) return;
  let list = [];
  try {
    const r = await fetch('/api/approvals');
    if (!r.ok && r.status !== 401) return;
    if (r.ok) list = await r.json();
  } catch { return; }
  if (list.length) {
    const same = await samePage();   // asked after the list
    if (same === null) return;
    if (!same) {
      list = [];
      if (sharedView) signedOut();
    }
  }
  apprList = list;
  orderApprovals();
  const n = list.filter(a => a.status === 'pending').length;
  const btn = document.getElementById('apprBtn');
  document.getElementById('apprN').textContent = n ? String(n) : '';
  btn.classList.toggle('pri', n > 0 && canDecide());
  // Keep the button while the panel is open even if the list just emptied.
  btn.hidden = list.length === 0 && !apprOpen;
  if (apprOpen) renderApprovals();
  renderAttention();
}

// Rows that stay: a row is built once per id and is the same element for as long
// as its sig is, so a press is never lost to a redraw; tick() sets the text that ages.
// kept: Map id -> { row, sig, tick }, one per list. items: [{ id, sig, ... }] in order.
function keepRows(box, kept, items, build) {
  const rows = items.map(it => {
    let k = kept.get(it.id);
    if (!k || k.sig !== it.sig) { k = build(it); k.sig = it.sig; kept.set(it.id, k); }
    k.tick(it);
    return k.row;
  });
  const ids = new Set(items.map(it => it.id));
  for (const id of [...kept.keys()]) if (!ids.has(id)) kept.delete(id);
  const cur = [...box.children];
  if (cur.length !== rows.length || cur.some((c, i) => c !== rows[i])) box.replaceChildren(...rows);
}
function setText(e, text) { if (e.textContent !== text) e.textContent = text; }

// Where the buttons of each pending row are, per list. A row that is new, or not
// where it was at the last look, starts the hold. inPage: measured in the page
// (the wall); else inside the box, which scrolls by itself (the panel).
const apprAt = new Map();   // box id -> Map(approval id -> "x,y")
function holdIfMoved(box, kept, inPage) {
  const was = apprAt.get(box.id) || new Map(), at = new Map();
  if (box.getClientRects().length) {
    const b = box.getBoundingClientRect();
    const ox = inPage ? -scrollX : b.left - box.scrollLeft, oy = inPage ? -scrollY : b.top - box.scrollTop;
    for (const id of apprOrder) {
      const act = kept.has(id) && kept.get(id).row.querySelector('.aact');
      if (!act) continue;
      const r = act.getBoundingClientRect();
      at.set(id, Math.round(r.left - ox) + ',' + Math.round(r.top - oy));
      if (was.get(id) !== at.get(id)) apprHoldUntil = performance.now() + APPR_HOLD_MS;
    }
  }
  apprAt.set(box.id, at);
}

// A name for a word from the server, or the word itself (never a property every object has).
function named(table, key) { return Object.prototype.hasOwnProperty.call(table, key) ? table[key] : key; }
const APPR_VERB = { restart: 'Restart', reboot: 'Reboot machine', update: 'Update', rollback: 'Roll back', call: 'Call tool',
                    'clear-log': "Clear today's log" };
const APPR_DONE = { ok: 'ran', failed: 'failed', unknown: 'outcome unknown' };
const REBOOT_NOTE = 'On Windows the reboot is forced: other programs are closed without saving.';
const RESTART_NOTE = 'A restart during an update ends the update.';

// One approval as a row (for keepRows): pending ones carry the buttons, decided ones say how it ended.
function approvalSig(a) {
  return JSON.stringify([a.status, a.decidedBy || '', a.outcome || '', apprErr.get(a.id) || '', clearDownload(a)]);
}
// A waiting request to clear today's log: where to download that log first, or ''.
// Only while the asked day is the server's today and has a log: the "today" zip
// is the newest day's.
function clearDownload(a) {
  if (a.action !== 'clear-log' || a.status !== 'pending' || !canDecide()) return '';
  const log = (lastApps.find(x => x.id === a.app) || {}).log || {};
  return log.bytes > 0 && log.day === (a.args || {}).day ? todayZip(a.app) : '';
}
function todayZip(id) { return '/api/logdownload/' + encodeURIComponent(id) + '?range=today'; }
function approvalRow(a) {
  const pending = a.status === 'pending';
  const row = el('div', 'arow ap');
  const line = el('span', 'aline');
  const name = el('span', 'aname');
  name.append(el('span', 'verb', named(APPR_VERB, a.action)), a.app);
  let what = 'asked by ' + a.requestedBy + (a.requestedVia ? ' (' + a.requestedVia + ')' : '');
  if (!pending) what += ' · ' + a.status + (a.decidedBy ? ' by ' + a.decidedBy : '');
  if (!pending && a.outcome) what += ' · ' + named(APPR_DONE, a.outcome);
  const whatEl = el('span', 'awhat');
  line.append(name, whatEl);
  if (a.action === 'reboot') line.append(el('span', 'awhat', REBOOT_NOTE));
  if (a.action === 'restart') line.append(el('span', 'awhat', RESTART_NOTE));
  if (a.action === 'clear-log') {
    const day = (a.args || {}).day;
    line.append(el('span', 'awhat', 'Deletes the log stored on this server' + (day ? ' for ' + day : '') +
                                    '. This cannot be undone.'));
    const href = clearDownload(a);
    if (href) {
      const dl = el('a', 'btn sm', "Download today's log");
      dl.href = href;
      dl.download = '';
      dl.title = 'a zip, with the images of today';
      line.append(dl);
    }
  }
  // The tool's arguments (operator+ only; a call's args over 16 KB come as their size).
  if (a.action === 'call' && a.args !== undefined) {
    const d = el('details', 'args');
    d.open = apprArgsOpen.has(a.id);
    d.addEventListener('toggle', () => { if (d.open) apprArgsOpen.add(a.id); else apprArgsOpen.delete(a.id); });
    d.append(el('summary', '', (a.tool || '') + ' ' + JSON.stringify(a.args)),
             el('pre', '', JSON.stringify(a.args, null, 2)));
    line.append(d);
  } else if (a.action === 'call' && a.argsBytes) {
    line.append(el('span', 'args big', (a.tool || '') + ' · args too large to show ('
                                        + Math.ceil(a.argsBytes / 1024) + ' KB)'));
  } else if (a.action === 'call' && a.tool) {
    line.append(el('span', 'awhat', a.tool));
  }
  const act = el('span', 'aact');
  if (pending && canDecide()) {
    const ok = el('button', 'btn sm go', 'Approve');
    const no = el('button', 'btn sm', 'Deny');
    ok.addEventListener('click', () => decideApprovalUi(a.id, true));
    no.addEventListener('click', () => decideApprovalUi(a.id, false));
    act.append(ok, no);
  }
  row.append(line, act);
  if (apprErr.has(a.id)) row.append(el('span', 'err', apprErr.get(a.id)));
  return { row, tick: now => setText(whatEl, what + ' · ' + fmtShort(now.ageSec) + ' ago') };
}
function approvalItems(list) { return list.map(a => Object.assign({}, a, { sig: approvalSig(a) })); }

// The panel: what waits (in the wall's order), then what was decided, newest first.
const apprPanelRows = new Map();
function renderApprovals() {
  const box = document.getElementById('apprPanel');
  const decided = apprList.filter(a => a.status !== 'pending' && !apprGone.has(a.id)).sort((a, b) => a.ageSec - b.ageSec);
  const list = waitingRows().concat(decided);
  if (!list.length) {
    apprPanelRows.clear();
    if (!box.querySelector('.empty')) box.replaceChildren(el('div', 'empty arow', 'No approvals.'));
    return;
  }
  keepRows(box, apprPanelRows, approvalItems(list), approvalRow);
  holdIfMoved(box, apprPanelRows, false);
}

async function decideApprovalUi(id, approve) {
  if (performance.now() < apprHoldUntil) return;   // the rows just moved
  apprErr.delete(id);
  try {
    const r = await fetch('/api/approvals/decide', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({id, approve})});
    if (!r.ok) apprErr.set(id, 'Not done: ' + (await r.text() || r.status));
  } catch { apprErr.set(id, 'Not done: no answer from the server'); }
  pollApprovals();
}

document.getElementById('apprBtn').addEventListener('click', () => {
  apprOpen = !apprOpen;
  document.getElementById('apprPanel').hidden = !apprOpen;
  if (apprOpen) { renderApprovals(); pollApprovals(); }
});
// Browsers slow the timers of a hidden tab: ask at once when it is shown again.
document.addEventListener('visibilitychange', () => { if (!document.hidden) pollApprovals(); });

// The session this page is for has ended. In a shared view the share link was
// revoked, has expired or was left in another tab: load the page again, as the
// login underneath or signed out.
function signedOut() {
  if (sharedView) { leaving = true; location.reload(); return; }
  showLogin();
  // A share link opened in another tab may have ended: this drops its cookie.
  fetch('/api/me').catch(() => {});
}

// Who the page is for; false while signed out or without an answer.
async function askIdentity() {
  try {
    let r = await fetch('/api/me');
    // The cookie of an ended share link goes with that answer: ask without it.
    if (r.status === 401) r = await fetch('/api/me');
    if (r.status === 401) { showLogin(); return false; }
    if (!r.ok) return false;
    const me = await r.json();
    applyRole(me);
    pageOf = identityKey(me);
    sharedView = !!me.share;
    return true;
  } catch { return false; }
}

(async () => {
  // Share link: ?share=<token> logs in read-only, then we strip it from the URL
  // so the token isn't left sitting in the address bar / history.
  const share = new URLSearchParams(location.search).get('share');
  if (share) {
    try { await fetch('/api/login', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({token: share})}); } catch {}
    history.replaceState(null, '', location.pathname);
  }
  while (!await askIdentity()) await new Promise(r => setTimeout(r, 3000));
  // Everything that asks for data starts here.
  refresh();
  pollApprovals();
  setInterval(refresh, 3000);
  setInterval(pollApprovals, 3000);
})();
const seq = new Map();  // app id -> last rendered thumbSeq (wall)
let lastApps = [];
let detailId = null;
let dThumbSeq = -1;

// ---- screenshot scrubber ----
// The slider is spaced by TIME, not by frame count, so a gap with no screenshots
// reads as a gap (the image just doesn't change through it) instead of looking
// like a normal interval where nothing happened.
let thumbLive = true;    // false while a past frame is pinned by the slider
let thumbTimes = [];     // YYYYMMDD-HHMMSS ascending
let thumbEpochs = [];    // ms, parallel to thumbTimes
let scrubDate = '';      // '' = today (slider's max = live); else a past day (static)
let scrubPlay = null;

function tsEpoch(ts) {
  return new Date(+ts.slice(0, 4), +ts.slice(4, 6) - 1, +ts.slice(6, 8),
                  +ts.slice(9, 11), +ts.slice(11, 13), +ts.slice(13, 15)).getTime();
}
function frameAt(t) {                       // newest frame at or before time t; -1 if none
  let idx = -1;
  for (let i = 0; i < thumbEpochs.length && thumbEpochs[i] <= t; i++) idx = i;
  return idx;
}
function showFrame(i) {
  if (i < 0 || i >= thumbTimes.length) return;
  const img = document.querySelector('#dThumbWrap img');
  img.src = '/api/thumb/' + encodeURIComponent(detailId) + '?ts=' + thumbTimes[i];
  img.hidden = false;
}

// date '' = today (newest = live); a YYYY-MM-DD past day is all historical.
async function loadThumbTimes(id, date = '') {
  scrubDate = date;
  thumbTimes = [];
  const q = date ? '?date=' + encodeURIComponent(date) : '';
  try { thumbTimes = (await (await fetch('/api/thumbtimes/' + encodeURIComponent(id) + q)).json()).times || []; } catch {}
  thumbEpochs = thumbTimes.map(tsEpoch);
  const sc = document.getElementById('dScrub');
  const has = thumbTimes.length > 0;
  document.getElementById('dScrubWrap').hidden = !has;
  if (has) {
    sc.min = thumbEpochs[0];
    sc.max = thumbEpochs[thumbEpochs.length - 1];
    sc.step = Math.max(1000, Math.floor((sc.max - sc.min) / 800));
    sc.value = sc.max;                      // newest
  }
  if (date) { thumbLive = false; if (has) showFrame(thumbTimes.length - 1); }
  else { thumbLive = true; }
  updateScrubLabel();
}

function updateScrubLabel() {
  const sc = document.getElementById('dScrub');
  const badge = document.getElementById('dScrubTime');
  if (!scrubDate && +sc.value >= +sc.max) { badge.textContent = 'live'; badge.classList.add('live'); return; }
  badge.classList.remove('live');
  const ts = thumbTimes[frameAt(+sc.value)] || thumbTimes[0];
  const day = scrubDate || 'today';
  badge.textContent = ts ? day + ' ' + ts.slice(9, 11) + ':' + ts.slice(11, 13) : day;
}

function stopScrubPlay() {
  if (scrubPlay) { clearInterval(scrubPlay); scrubPlay = null; }
  const b = document.getElementById('dScrubPlay');
  if (b) b.textContent = '\u25B6';   // play glyph
}

document.getElementById('dScrub').addEventListener('input', () => {
  const sc = document.getElementById('dScrub');
  const t = +sc.value;
  if (!scrubDate && t >= +sc.max) {         // today's newest = live
    thumbLive = true;
    dThumbSeq = -1;                          // force a live refresh next poll
  } else {
    thumbLive = false;
    showFrame(frameAt(t));
  }
  updateScrubLabel();
});

document.getElementById('dScrubPlay').addEventListener('click', () => {
  if (scrubPlay) { stopScrubPlay(); return; }
  if (thumbTimes.length < 2) return;
  document.getElementById('dScrubPlay').textContent = '\u2759\u2759';   // pause glyph
  const sc = document.getElementById('dScrub');
  // Timelapse steps frame-by-frame (skipping gaps), moving the time slider to
  // each frame's timestamp; loops back to the first at the end.
  let i = Math.max(0, frameAt(+sc.value));
  scrubPlay = setInterval(() => {
    i = (i + 1) % thumbTimes.length;
    sc.value = thumbEpochs[i];
    sc.dispatchEvent(new Event('input'));
  }, 200);                                             // ~5 fps timelapse
});

// up 9h09m02s: seconds always, so the wall can count it up every second.
function fmtUptime(t) {
  t = Math.max(0, Math.floor(t));
  const d = Math.floor(t / 86400), h = Math.floor(t / 3600) % 24, m = Math.floor(t / 60) % 60, sec = t % 60;
  const p2 = n => String(n).padStart(2, '0');
  return (d ? d + 'd ' + h + 'h' + p2(m) + 'm' : h ? h + 'h' + p2(m) + 'm' : m + 'm') + p2(sec) + 's';
}

// Coarse "how long ago" — sec/min/hours/days/weeks/months/years, one unit.
function fmtAgo(s) {
  s = Math.floor(s);
  if (s < 60) return s + ' sec';
  const m = Math.floor(s / 60);        if (m < 60) return m + (m === 1 ? ' min' : ' mins');
  const h = Math.floor(m / 60);        if (h < 24) return h + (h === 1 ? ' hour' : ' hours');
  const d = Math.floor(h / 24);        if (d < 7)  return d + (d === 1 ? ' day' : ' days');
  if (d < 30) { const w = Math.floor(d / 7);   return w + (w === 1 ? ' week' : ' weeks'); }
  if (d < 365) { const mo = Math.floor(d / 30); return mo + (mo === 1 ? ' month' : ' months'); }
  const y = Math.floor(d / 365);       return y + (y === 1 ? ' year' : ' years');
}

// Short "how long": 40 s, 7 min, 3 h, 2 days (the wall's right-hand column).
function fmtShort(s) {
  s = Math.max(0, Math.floor(s || 0));
  if (s < 60) return s + ' s';
  if (s < 3600) return Math.floor(s / 60) + ' min';
  if (s < 86400) return Math.floor(s / 3600) + ' h';
  const d = Math.floor(s / 86400);
  return d + (d === 1 ? ' day' : ' days');
}

// Absolute wall-clock of the last report (from ageSec), e.g. 2026-07-18 11:00:00.
function lastSeenStamp(ageSec) {
  const d = new Date(Date.now() - ageSec * 1000);
  const p = n => String(n).padStart(2, '0');
  return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' '
       + p(d.getHours()) + ':' + p(d.getMinutes());
}

// Detail view: the absolute last-seen matters (until when was it visible), so
// show the timestamp with the relative age in parens.
// "clock is N min ahead/behind": the venue's clock against the server's, as
// seen on its last request (only reported from 30 s on). Stored times do not
// depend on it; it is shown so someone fixes the machine's time sync.
function skewNote(app) {
  const s = app.clockSkewSec || 0;
  if (!s) return '';
  const a = Math.abs(s);
  const amount = a < 120 ? a + ' s' : Math.round(a / 60) + ' min';
  return 'clock ' + amount + (s > 0 ? ' ahead' : ' behind');
}

// CPU % (100 = one busy core): whole numbers, one decimal below 10.
function fmtCpu(v) {
  return v < 10 ? v.toFixed(1) : v.toFixed(0);
}

function statsLine(app) {
  if (!app.reported) return 'waiting for first report';
  const h = (app.health || {}).app || {};
  const v = (app.health || {}).venue || {};
  const parts = [];
  if (skewNote(app)) parts.push(skewNote(app));
  if (h.fps !== undefined) parts.push(h.fps.toFixed(0) + ' fps');
  if (typeof v.cpuPercent === 'number') parts.push('CPU ' + fmtCpu(v.cpuPercent) + ' %');
  if (h.width) parts.push(h.width + 'x' + h.height);
  if (h.uptimeSec !== undefined && !app.offline) parts.push('up ' + fmtUptime(h.uptimeSec));
  if (app.offline && app.hours === 'out')     // else the line under the title says it
    parts.push('last seen ' + lastSeenStamp(app.ageSec) + ' (' + fmtAgo(app.ageSec) + ' ago)');
  return parts.join(' · ');
}

// ---- detail view ----

function openDetail(id) {
  detailId = id;
  dThumbSeq = -1;
  logCursor = 0;
  evCursor = 0;
  logErrOnly = false;
  logLiveMode = true;
  capReset();
  document.getElementById('dLogNote').hidden = true;
  document.getElementById('dLogDate').value = '';
  loadLogDays(id);
  thumbLive = true;
  stopScrubPlay();
  document.getElementById('dScrubWrap').hidden = true;
  loadThumbTimes(id);
  document.getElementById('dLogErr').classList.remove('on');
  document.getElementById('dEvWrap').hidden = true;
  document.getElementById('dEvents').replaceChildren();
  document.getElementById('dImages').replaceChildren();
  document.getElementById('dLog').replaceChildren(
    Object.assign(document.createElement('div'), {className: 'empty', textContent: 'no log lines yet'}));
  document.getElementById('dResult').textContent = '';
  document.getElementById('dRebootAsk').hidden = true;
  descClose('dDesc');                 // an edit in progress belongs to the previous app
  stopLiveView();                     // a fresh app starts with live view closed
  document.getElementById('detail').hidden = false;
  if (myRole !== 'viewer') loadTools(id);
  renderDetail();
}

function closeDetail() {
  stopLiveView();
  stopScrubPlay();
  detailId = null;
  document.getElementById('detail').hidden = true;
}
document.getElementById('dClose').addEventListener('click', closeDetail);
document.getElementById('detail').addEventListener('click', e => {
  if (e.target === document.getElementById('detail')) closeDetail();
});
document.addEventListener('keydown', e => { if (e.key === 'Escape') closeDetail(); });

function fmtVal(v) {
  if (Math.abs(v - Math.round(v)) < 1e-9) return String(Math.round(v));
  const a = Math.abs(v);
  return a >= 100 ? v.toFixed(0) : a >= 1 ? v.toFixed(1) : v.toFixed(2);
}

// Nice round step covering range/target (Heckbert-style: 1, 2, 2.5, 5 x 10^n)
function niceStep(range, target) {
  const raw = range / target;
  const mag = Math.pow(10, Math.floor(Math.log10(raw)));
  for (const m of [1, 2, 2.5, 5]) if (raw <= m * mag) return m * mag;
  return 10 * mag;
}

function niceTimeStepSec(spanSec, target) {
  for (const s of [5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800])
    if (spanSec / target <= s) return s;
  return 21600;
}

// A heartbeat's "at" is the server's wall clock without a zone. It is read and
// written as if it were UTC, so the browser's own zone and its clock changes
// never move a point or a label.
function rowTime(at) { return Date.parse(String(at).slice(0, 19) + 'Z'); }
function clockText(t, seconds) { return new Date(t).toISOString().slice(11, seconds ? 19 : 16); }

// The time axis the graphs of these rows share: from the first row to the last.
// Rows further apart than gap (three times the usual distance) are not joined.
function timeAxis(rows) {
  const times = rows.map(e => rowTime(e.at));
  const known = times.filter(isFinite);
  const t1 = known.length ? known[known.length - 1] : 0;
  const t0 = known.length && known[0] < t1 ? known[0] : t1 - 60000;
  const steps = known.slice(1).map((t, i) => t - known[i]).filter(d => d > 0).sort((a, b) => a - b);
  return { times, t0, t1, gap: steps.length ? 3 * steps[steps.length >> 1] : Infinity };
}

// Line graph over time with nice-number bounds, subtle grid (values + time),
// and a hover crosshair showing the value/time under the cursor. axis: what
// timeAxis() gives, pts[i] belongs to axis.times[i]; the line breaks at a
// missing value and over axis.gap, and a point with no neighbour is a dot.
// opt.faint: a second series drawn as a faint line; opt.guide: a value the
// range always covers (from 0) and marks with a brighter line; opt.zone: the
// time zone of the labels, written at the start of the time axis.
function makeGraph(canvas, pts, axis, color, opt = {}) {
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth, h = canvas.clientHeight;
  canvas.width = w * dpr; canvas.height = h * dpr;
  const ctx = canvas.getContext('2d');
  ctx.scale(dpr, dpr);
  const faint = opt.faint || [];
  const valid = pts.filter(p => p != null && isFinite(p));
  if (!valid.length) return;

  const all = valid.concat(faint.filter(p => p != null && isFinite(p)));
  if (opt.guide != null) all.push(0, opt.guide);
  let lo = Math.min(...all), hi = Math.max(...all);
  if (hi - lo < 1e-9) { const pad = Math.max(Math.abs(hi) * 0.1, 1); lo -= pad; hi += pad; }
  const step = niceStep(hi - lo, 2);      // few enough that the labels never touch
  const min = Math.floor(lo / step) * step;
  const max = Math.ceil(hi / step) * step;

  const PADB = 16;                  // room for the zone and time labels
  const PADT = 12;                  // room for the topmost value label
  const plotH = h - PADB;
  const PADL = 40;                  // the value labels' gutter
  const { times, t0, t1, gap } = axis;
  const plotW = Math.max(w - PADL - 4, 1);
  const X = t => PADL + (t - t0) / (t1 - t0) * plotW;
  const Y = v => plotH - 3 - (v - min) / (max - min) * (plotH - 3 - PADT);

  // What to draw of a series: runs of points that belong together.
  const has = (series, i) => series[i] != null && isFinite(series[i]) && isFinite(times[i]);
  const runsOf = series => {
    const runs = [];
    let last = null;
    series.forEach((p, i) => {
      if (!has(series, i)) { last = null; return; }
      if (last === null || times[i] - last > gap) runs.push([]);
      runs[runs.length - 1].push([X(times[i]), Y(p)]);
      last = times[i];
    });
    return runs;
  };
  const runs = runsOf(pts), faintRuns = runsOf(faint);

  function render(hoverI) {
    ctx.clearRect(0, 0, w, h);
    ctx.font = '10px ' + cssVar('--mono');

    // horizontal grid + value labels (on nice-number ticks)
    for (let v = min; v <= max + step * 1e-6; v += step) {
      const y = Y(v);
      ctx.strokeStyle = cssVar('--line');
      ctx.lineWidth = 1;
      ctx.beginPath(); ctx.moveTo(PADL, y); ctx.lineTo(w, y); ctx.stroke();
      ctx.fillStyle = cssVar('--subtle');
      ctx.textAlign = 'right'; ctx.fillText(fmtVal(v), PADL - 7, y + 3.5); ctx.textAlign = 'left';
    }

    // the zone, then vertical grid + time labels (on nice time steps)
    ctx.fillStyle = cssVar('--subtle');
    let free = opt.zone ? ctx.measureText(opt.zone).width + 8 : 0;   // labels never touch
    if (opt.zone) ctx.fillText(opt.zone, 0, h - 3);
    const ts = niceTimeStepSec((t1 - t0) / 1000, 3) * 1000;
    for (let t = Math.ceil(t0 / ts) * ts; t <= t1; t += ts) {
      const x = X(t);
      ctx.strokeStyle = cssVar('--line');
      ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, plotH); ctx.stroke();
      const lbl = clockText(t, ts < 60000);
      const tw = ctx.measureText(lbl).width;
      const lx = Math.min(x + 3, w - tw - 2);
      if (lx < free) continue;
      ctx.fillText(lbl, lx, h - 3);
      free = lx + tw + 6;
    }

    if (opt.guide != null) {
      ctx.strokeStyle = cssVar('--frame');
      ctx.lineWidth = 1;
      ctx.beginPath(); ctx.moveTo(PADL, Y(opt.guide)); ctx.lineTo(w, Y(opt.guide)); ctx.stroke();
    }

    // the series (the faint one first, under the main line)
    const line = (series, width, alpha) => {
      ctx.strokeStyle = ctx.fillStyle = color; ctx.lineWidth = width; ctx.globalAlpha = alpha;
      for (const run of series) {
        ctx.beginPath();
        if (run.length === 1) { ctx.arc(run[0][0], run[0][1], width, 0, 2 * Math.PI); ctx.fill(); continue; }
        run.forEach(([x, y], i) => i ? ctx.lineTo(x, y) : ctx.moveTo(x, y));
        ctx.stroke();
      }
      ctx.globalAlpha = 1;
    };
    line(faintRuns, 1, 0.35);
    line(runs, 1.5, 1);

    // hover crosshair + readout
    if (hoverI >= 0) {
      const x = X(times[hoverI]), y = Y(pts[hoverI]);
      ctx.strokeStyle = cssVar('--frame');
      ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, plotH); ctx.stroke();
      ctx.fillStyle = color;
      ctx.beginPath(); ctx.arc(x, y, 3, 0, 2 * Math.PI); ctx.fill();

      let lbl = fmtVal(pts[hoverI]);
      if (faint[hoverI] != null && isFinite(faint[hoverI])) lbl += ' (' + fmtVal(faint[hoverI]) + ')';
      lbl += '  ' + clockText(times[hoverI], true);
      ctx.font = '11px ' + cssVar('--mono');
      const tw = ctx.measureText(lbl).width;
      const lx = (x + 10 + tw + 6 > w) ? x - tw - 14 : x + 10;
      ctx.fillStyle = cssVar('--lift');
      ctx.fillRect(lx - 5, 4, tw + 10, 17);
      ctx.strokeStyle = cssVar('--frame');
      ctx.strokeRect(lx - 5, 4, tw + 10, 17);
      ctx.fillStyle = cssVar('--text');
      ctx.fillText(lbl, lx, 16);
    }
  }

  render(-1);
  canvas.onmousemove = e => {
    // The nearest point in time; none in the middle of a gap.
    const t = t0 + (e.clientX - canvas.getBoundingClientRect().left - PADL) / plotW * (t1 - t0);
    let best = -1;
    pts.forEach((p, i) => {
      if (has(pts, i) && (best < 0 || Math.abs(times[i] - t) < Math.abs(times[best] - t))) best = i;
    });
    const near = Math.max(gap, 8 / plotW * (t1 - t0));
    render(best >= 0 && Math.abs(times[best] - t) <= near ? best : -1);
  };
  canvas.onmouseleave = () => render(-1);
}

// The graphs to draw for these heartbeats, each with one value per row (null =
// none): fps, CPU, memory, then every custom value a row marks mode=graph, the
// newest rows' first. Only what the rows hold counts, not what the app sends
// now; a value no row has gets no graph. Rows from before 0.13.0 kept their
// figures directly under health: they are counted in old and give no values.
const MAX_CUSTOM_GRAPHS = 60;
function graphsOf(rows) {
  const part = (e, name) => (e.health || {})[name] || {};
  const num = v => typeof v === 'number' ? v : null;
  const mb = v => typeof v === 'number' ? v / 1048576 : null;
  const valuesOf = e => {
    const vs = (part(e, 'venue').custom || {}).values;
    return Array.isArray(vs) ? vs.filter(x => x && typeof x.value === 'number') : [];
  };
  const thread = rows.map(e => num(part(e, 'venue').cpuThreadMaxPercent));
  // The busiest thread is not measured on Windows venues: no faint line.
  const hasThread = thread.some(p => p !== null);
  const graphs = [
    { label: 'fps', pts: rows.map(e => num(part(e, 'app').fps)) },
    { label: 'CPU (%)', guide: 100, faint: thread,
      title: 'CPU time used by this app. 100% is one busy core, so a multi-threaded app ' +
             'can go above 100%.' + (hasThread ? ' The faint line is its busiest thread.' : ''),
      pts: rows.map(e => num(part(e, 'venue').cpuPercent)) },
    // Process RSS, optional private memory and machine-wide available memory.
    // Sokol-tracked bytes stay in the JSONL for deep dives but aren't graphed.
    { label: 'process MB', pts: rows.map(e => mb(part(e, 'app').rssBytes ?? part(e, 'app').memoryBytes)) },
    { label: 'private MB', pts: rows.map(e => mb(part(e, 'app').privateBytes)) },
    { label: 'machine free MB', pts: rows.map(e => mb((part(e, 'venue').machine || {}).memAvailBytes || null)) },
  ];
  const custom = new Map();   // name -> its points
  const more = new Set();
  for (let i = rows.length; i--;)
    for (const v of valuesOf(rows[i]))
      if (v.mode === 'graph' && !custom.has(v.name)) {
        if (custom.size < MAX_CUSTOM_GRAPHS) custom.set(v.name, rows.map(() => null));
        else more.add(v.name);
      }
  rows.forEach((e, i) => {
    for (const v of valuesOf(e)) {
      const pts = custom.get(v.name);
      if (pts && pts[i] === null) pts[i] = v.value;
    }
  });
  custom.forEach((pts, name) => graphs.push({ label: name, pts }));
  const old = rows.filter(e => {
    const h = e.health || {};
    return h.app === undefined && h.venue === undefined && typeof h.fps === 'number';
  }).length;
  return { graphs: graphs.filter(g => g.pts.some(p => p !== null)), old, more: more.size };
}

// The server's zone for the day shown, asked once per app and day.
let graphZone = { id: '', day: '', text: '' };
let graphRows = [];

async function askGraphZone(id, day) {
  const zone = graphZone = { id, day, text: '' };
  try { zone.text = (await (await fetch('/api/days/' + encodeURIComponent(id))).json()).zone || ''; } catch {}
  if (zone.text && graphZone === zone && detailId === id) drawGraphs();
}

function drawGraphs() {
  const cont = document.getElementById('dGraphs');
  // Don't rebuild while the pointer is inspecting a graph — a rebuild would
  // wipe the hover crosshair mid-read. Data resumes once the mouse leaves.
  if (cont.matches(':hover')) return;
  const { graphs, old, more } = graphsOf(graphRows);
  const axis = timeAxis(graphRows);
  const note = document.getElementById('dGraphNote');
  note.textContent = [
    old ? 'Heartbeats in the format from before 0.13.0 are not drawn.' : '',
    more ? more + ' more custom values are not drawn.' : '',
  ].filter(Boolean).join(' ');
  note.hidden = !note.textContent;
  cont.replaceChildren(...graphs.map(g => {
    const box = el('div', 'graph');
    if (g.title) box.title = g.title;
    const label = el('div', 'glabel');
    label.append(el('span', '', g.label), el('span', 'gval', fmtVal(g.pts.findLast(p => p !== null))));
    box.append(label, document.createElement('canvas'));
    return box;
  }));
  graphs.forEach((g, i) => makeGraph(cont.children[i].querySelector('canvas'), g.pts, axis, cssVar('--accent'),
                                     { faint: g.faint, guide: g.guide, zone: graphZone.text }));
}

async function renderDetail() {
  if (!detailId) return;
  const app = lastApps.find(a => a.id === detailId);
  if (!app) return;

  const dv = appView(app), ds = document.getElementById('dState');
  ds.hidden = !dv.chip;
  if (dv.chip) setMark(ds, dv.tone, dv.chip, dv.still);
  const dw = document.getElementById('dWhy');
  dw.hidden = !dv.problem;
  document.getElementById('dWhyText').textContent = dv.problem ? dv.problem.what : '';
  document.getElementById('dWhyLog').hidden = !logFull(app);
  document.getElementById('dTitle').textContent = app.id;
  const dg = document.getElementById('dGroup');
  dg.hidden = !app.group;
  if (app.group) dg.textContent = app.group;
  // The action buttons ride the command channel, so they only make sense when
  // the venue polls it and the operator can act. Update/Rollback show
  // only if the app allows update (it advertises this), Reboot only if the
  // venue allows it; Restart unless the venue refuses it. All of them only if
  // this server sends that command. Viewers get no action row.
  const v = (app.health || {}).venue || {};
  const caps = v.caps || {};
  // caps.screenshots === false: the venue runs --no-screenshots and refuses
  // every image request, so offer none (missing = not said yet = allowed).
  const noImg = caps.screenshots === false;
  const refused = [['restart', 'restart'], ['call', 'tool calls'], ['update', 'update']]
    .filter(([key]) => caps[key] === false).map(([, label]) => label);
  if ((app.refuses || []).includes('reboot')) refused.push('reboot');
  document.getElementById('dMcp').textContent = (caps.mcp
    ? 'MCP: ' + caps.mcp + ' · control: ' + (caps.control ? 'yes' : 'no') : '')
    + (noImg ? (caps.mcp ? ' · ' : '') + 'images: off (--no-screenshots at the venue)' : '')
    + (refused.length ? ' · refused at the venue: ' + refused.join(', ') : '');
  document.getElementById('dPanel').classList.toggle('noimg', noImg);
  document.getElementById('dShot').hidden = noImg;
  // Live images remain available when tool calls are refused. Operators and
  // up only (the server refuses viewers and share links too). null = open mode.
  const liveOk = !noImg && cmdOk('live') && myRole !== 'viewer';
  document.getElementById('dLiveBtn').hidden = !liveOk;
  if (!liveOk && liveOn) stopLiveView();
  // The refusal can come or go while live is open (the venue was restarted);
  // once it is gone, control returns when the app lists its input tools again.
  if (liveOn && ((caps.call === false) !== liveCallsRefused || (liveControlBack && caps.control)))
    updateLiveControl(caps);
  document.getElementById('dMcpHint').hidden = !(app.live && caps.mcp === 'closed');
  const canOperate = myRole !== 'viewer';   // null (open mode) / operator / admin
  document.getElementById('dBtns').hidden = !app.live || !canOperate;
  // Commands this server does not send (--allow-commands) get no control.
  document.getElementById('dRestart').hidden = caps.restart === false || !cmdOk('restart');
  document.getElementById('dUpdate').hidden = !caps.update || !cmdOk('update');
  document.getElementById('dRollback').hidden = !caps.update || !cmdOk('update');
  // caps.reboot: the venue allows it and can reboot (missing = not said).
  const canReboot = !!caps.reboot && cmdOk('reboot');
  document.getElementById('dReboot').hidden = !canReboot;
  if (!canReboot) document.getElementById('dRebootAsk').hidden = true;
  document.getElementById('dConsole').style.display =
    (myRole === 'viewer' || caps.call === false || !cmdOk('call')) ? 'none' : '';
  if (caps.call === false) {
    toolsRefused = true;
    document.getElementById('dTool').replaceChildren(new Option('the venue refuses tool calls', ''));
  } else if (toolsRefused && app.live) {
    toolsRefused = false;
    if (canOperate) loadTools(app.id);   // calls are taken again: list them
  }
  const h = (app.health || {}).app || {};
  const extra = [];
  if (v.git) extra.push('@' + v.git);
  if (h.version) extra.push(h.version);
  const mem = h.rssBytes ?? h.memoryBytes;
  if (mem) extra.push((mem / 1048576).toFixed(0) + ' MB');
  document.getElementById('dStats').textContent =
    [statsLine(app), ...extra].filter(Boolean).join(' · ');
  renderRd(app);
  renderDesc(app);
  renderCap(app);

  // Live thumbnail (same seq mechanism as the wall) — paused while scrubbing.
  if (!noImg && thumbLive && app.thumbSeq > 0 && dThumbSeq !== app.thumbSeq) {
    dThumbSeq = app.thumbSeq;
    const img = document.querySelector('#dThumbWrap img');
    img.src = '/api/thumb/' + encodeURIComponent(app.id) + '?s=' + app.thumbSeq;
    img.hidden = false;
  }

  // Status chips (mode=status custom values)
  const custom = (v.custom && v.custom.values) || [];
  const chips = custom.filter(v => v.mode === 'status').map(v => {
    const el = document.createElement('span');
    el.className = 'chip';
    const b = document.createElement('b');
    b.textContent = v.name;
    el.appendChild(b);
    el.appendChild(document.createTextNode(String(v.value)));
    return el;
  });
  document.getElementById('dValues').replaceChildren(...chips);

  // Custom images (statusImage streams)
  syncImages(app);

  await pollLog(app.id);
  await pollEvents(app.id);

  // Graphs: today's newest heartbeats (at most 1,200, an hour at one every 3 s)
  let hist = [];
  try {
    hist = await (await fetch('/api/history/' + encodeURIComponent(app.id))).json();
  } catch { return; }
  if (detailId !== app.id || !Array.isArray(hist)) return;   // closed/switched while fetching
  graphRows = hist;
  const day = hist.length ? String(hist[hist.length - 1].at).slice(0, 10) : '';
  if (day && (graphZone.id !== app.id || graphZone.day !== day)) askGraphZone(app.id, day);
  drawGraphs();
}

// ---- remote control (restart + tool console) ----

async function sendCommand(id, body) {
  try {
    return await (await fetch('/api/command/' + encodeURIComponent(id), {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body),
    })).json();
  } catch {
    return { ok: false, error: 'server unreachable' };
  }
}

// Live-view input: queued on the server and not waited on (fire and forget;
// it lands with the venue's next live frame).
function sendInput(id, body) {
  fetch('/api/input/' + encodeURIComponent(id), {
    method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body),
  }).catch(() => {});
}

document.getElementById('dRestart').addEventListener('click', async () => {
  if (!detailId || !confirm('Restart "' + detailId + '"?')) return;
  const btn = document.getElementById('dRestart');
  btn.disabled = true;
  const r = await sendCommand(detailId, { action: 'restart' });
  showResult(r);
  setTimeout(() => { btn.disabled = false; }, 3000);
});

document.getElementById('dUpdate').addEventListener('click', async () => {
  if (!detailId || !confirm('Update "' + detailId + '"?\n\nRuns the update pipeline on the venue machine ' +
      '(default: git pull → trusscli update → trusscli build --release --yes). ' +
      'If there is something to build, the app is stopped while it builds and starts again afterwards, also when the build fails. Restart ends a running update. Progress streams into the log below.')) return;
  const btn = document.getElementById('dUpdate');
  btn.disabled = true;
  showResult(await sendCommand(detailId, { action: 'update' }));
  setTimeout(() => { btn.disabled = false; }, 3000);
});

document.getElementById('dRollback').addEventListener('click', async () => {
  if (!detailId || !confirm('Roll back "' + detailId + '" to the previous binary and restart?')) return;
  const btn = document.getElementById('dRollback');
  btn.disabled = true;
  showResult(await sendCommand(detailId, { action: 'rollback' }));
  setTimeout(() => { btn.disabled = false; }, 3000);
});

// Reboot is confirmed in the page; starting the app afterwards depends on the machine setup.
document.getElementById('dReboot').addEventListener('click', () => {
  if (!detailId) return;
  document.getElementById('dRebootText').textContent = 'Reboot the machine running "' + detailId +
    '"? The app stops and the machine restarts. Whether the app runs again afterwards depends on how that machine is set up to start it. ' +
    'Every other app on that machine goes down too. ' +
    REBOOT_NOTE;
  document.getElementById('dRebootAsk').hidden = false;
});
document.getElementById('dRebootNo').addEventListener('click', () => {
  document.getElementById('dRebootAsk').hidden = true;
});
document.getElementById('dRebootGo').addEventListener('click', async () => {
  if (!detailId) return;
  const btn = document.getElementById('dRebootGo');
  btn.disabled = true;
  showResult({ ok: true, result: 'reboot requested; waiting for the venue...' });
  showResult(await sendCommand(detailId, { action: 'reboot' }));
  document.getElementById('dRebootAsk').hidden = true;
  btn.disabled = false;
});

function triggerDownload(href, filename) {
  const a = document.createElement('a');
  a.href = href; a.download = filename;
  document.body.appendChild(a); a.click(); a.remove();
}

// Compact timestamp for filenames, e.g. 20260718-110000.
function fileStamp() {
  const d = new Date(), p = n => String(n).padStart(2, '0');
  return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + '-'
       + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
}

// Instant screenshot -> download. The button lives in the live-gated row, so it
// relays tc_get_screenshot for a fresh full-res PNG. Refused calls or a relay
// failure use the last thumbnail on the server.
document.getElementById('dShot').addEventListener('click', async () => {
  if (!detailId) return;
  const id = detailId;
  const btn = document.getElementById('dShot');
  const app = lastApps.find(a => a.id === id);
  btn.disabled = true;
  btn.textContent = 'Grabbing...';
  try {
    if (app && app.live && cmdOk('call') && !venueCallsRefused(id)) {
      const r = await sendCommand(id, { action: 'call', tool: 'tc_get_screenshot', args: { format: 'png' } });
      if (r.ok === true && r.result && r.result.data && r.result.mimeType &&
          typeof r.result.data === 'string' && typeof r.result.mimeType === 'string') {
        const ext = r.result.mimeType.indexOf('jpeg') >= 0 ? 'jpg' : 'png';
        triggerDownload('data:' + r.result.mimeType + ';base64,' + r.result.data,
                        id + '-' + fileStamp() + '.' + ext);
        return;
      }
    }
    // fallback: latest stored thumbnail (JPEG); cache-bust so it's the newest
    triggerDownload('/api/thumb/' + encodeURIComponent(id) + '?dl=' + Date.now(),
                    id + '-' + fileStamp() + '-thumb.jpg');
  } finally {
    if (detailId === id) { btn.disabled = false; btn.textContent = 'Screenshot'; }
  }
});

function venueCallsRefused(id) {
  const app = lastApps.find(a => a.id === id);
  return ((((app || {}).health || {}).venue || {}).caps || {}).call === false;
}

let toolsRefused = false;   // the tool list shown is the venue's refusal
async function loadTools(id) {
  const sel = document.getElementById('dTool');
  toolsRefused = venueCallsRefused(id);
  if (toolsRefused) {
    sel.replaceChildren(new Option('the venue refuses tool calls', ''));
    return;
  }
  if (!cmdOk('call')) {
    sel.replaceChildren(new Option('tool calls are not available on this server', ''));
    return;
  }
  sel.replaceChildren(new Option('loading tools...', ''));
  const r = await sendCommand(id, { action: 'list_tools' });
  if (detailId !== id) return;
  if (venueCallsRefused(id)) {
    sel.replaceChildren(new Option('the venue refuses tool calls', ''));
    return;
  }
  const tools = (r.ok === true && r.result && r.result.tools) ? r.result.tools : [];
  sel.replaceChildren(...(tools.length
    ? tools.map(t => {
        const o = new Option(t.name, t.name);
        o.title = t.description || '';
        return o;
      })
    : [new Option(r.error || 'no tools (agent offline?)', '')]));
}

function showResult(r) {
  const pre = document.getElementById('dResult');
  pre.classList.toggle('err', r.ok !== true);
  let payload = r.ok === true ? (r.result ?? {}) : (r.error || 'failed');
  // Images come back as base64 — show them, don't dump the string.
  if (r.ok === true && payload && typeof payload === 'object' && payload.data && payload.mimeType &&
      typeof payload.data === 'string' && typeof payload.mimeType === 'string') {
    pre.classList.remove('err');
    pre.replaceChildren(Object.assign(new Image(), {
      src: 'data:' + payload.mimeType + ';base64,' + payload.data,
      className: 'resultImg',
    }));
    return;
  }
  pre.textContent = typeof payload === 'string' ? payload : JSON.stringify(payload, null, 2);
}

document.getElementById('dRun').addEventListener('click', async () => {
  if (!detailId) return;
  const tool = document.getElementById('dTool').value;
  if (!tool) return;
  let args = {};
  const raw = document.getElementById('dArgs').value.trim();
  if (raw) {
    try {
      args = JSON.parse(raw);
    } catch {
      showResult({ ok: false, error: 'args is not valid JSON' });
      return;
    }
  }
  showResult({ ok: true, result: '...' });
  showResult(await sendCommand(detailId, { action: 'call', tool, args }));
});

// ---- live view + remote control ----

let liveOn = false;
let liveCallsRefused = false;
let liveControlBack = false;   // the refusal ended, control not offered again yet
let liveTimer = null;

document.getElementById('dLiveBtn').addEventListener('click', () => {
  if (liveOn) stopLiveView(); else startLiveView();
});
document.getElementById('dLiveClose').addEventListener('click', stopLiveView);

function startLiveView() {
  if (!detailId || myRole === 'viewer') return;
  liveOn = true;
  document.getElementById('dLiveBtn').classList.add('on');
  document.getElementById('dLiveWrap').hidden = false;
  document.getElementById('dLiveStatus').textContent = 'waiting for stream...';
  liveShownWin = null;
  const ctlApp = lastApps.find(a => a.id === detailId);
  liveCallsRefused = false;
  updateLiveControl((((ctlApp || {}).health || {}).venue || {}).caps || {});
  document.getElementById('dCtl').checked = false;
  document.getElementById('dLiveStage').classList.remove('ctl');
  liveSlow = liveFast = 0;
  liveChangedAt = Date.now();   // the first frames were sized before we asked
  liveShown = [];
  liveStreamRetryAt = 0;
  liveLastInput = Date.now();
  setLivePaused(false);
  if (liveWatch) clearInterval(liveWatch);
  liveWatch = setInterval(liveTick, 50);
  openLiveStream();
}

function stopLiveView() {
  liveOn = false;
  if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
  if (liveWatch) { clearInterval(liveWatch); liveWatch = null; }
  if (liveAbort) { liveAbort.abort(); liveAbort = null; }
  livePollGen++;
  closeLiveStream();
  liveMode = '';
  setLivePaused(false);
  showLiveViewMode(null);
  document.getElementById('dLiveBtn').classList.remove('on');
  document.getElementById('dLiveWrap').hidden = true;
  liveDown = null;
  liveHover = null;
  setLiveCrop(null);
  setLiveExpanded(false);
  const img = document.getElementById('dLiveImg');
  img.onload = img.onerror = null;
  img.removeAttribute('src');
  img.style.width = img.style.height = '';
  if (liveUrl) { URL.revokeObjectURL(liveUrl); liveUrl = null; }
  if (liveLoadingUrl) { URL.revokeObjectURL(liveLoadingUrl); liveLoadingUrl = null; }
  liveNext = null;
}

// Frame width this browser asks for (?w=): the venue streams at most the
// smallest w of the browsers watching. Never wider than the frame can be
// shown here (device pixels), never under 320; stepped down while the
// download cannot keep up. On the stream (liveStreamAdapt): once a second,
// from the frames that arrived; when polling (liveAdapt): per fetch, a frame
// whose download (headers to last byte, so the round trip does not count)
// takes over 200 ms twice in a row steps w down; 20 fetches in a row whose
// download would stay under 100 ms one step wider step it up.
const kLiveLadder = [1920, 1280, 960, 640, 480, 320];
const liveViewer = Math.random().toString(36).slice(2, 10);
let liveCap = Infinity;      // stepped-down limit (Infinity = as wide as shown)
let liveSlow = 0, liveFast = 0, liveChangedAt = 0;
let liveAbort = null, liveUrl = null;

// Widest frame the stage can show, in device pixels.
function liveShowPx() {
  const st = document.getElementById('dLiveStage').getBoundingClientRect();
  const img = document.getElementById('dLiveImg');
  const app = lastApps.find(a => a.id === detailId);
  const h = ((app && app.health) || {}).app || {};
  const aspect = img.naturalWidth && img.naturalHeight ? img.naturalWidth / img.naturalHeight
               : h.width && h.height ? h.width / h.height : 16 / 10;
  const css = Math.min(st.width, st.height * aspect) || st.width || 960;
  return Math.max(320, Math.round(css * (window.devicePixelRatio || 1)));
}
function liveWant() { return Math.max(320, Math.min(liveCap, liveShowPx())); }

// One fetch measured: step liveCap down or up.
function liveAdapt(dlMs, frameW) {
  if (liveDetail()) { liveCap = Infinity; liveSlow = liveFast = 0; return; }   // the width is not given up
  const w = liveWant(), now = Date.now();
  if (now - liveChangedAt < 3000) { liveSlow = liveFast = 0; return; }   // frames sized before the change
  liveSlow = dlMs > 200 ? liveSlow + 1 : 0;
  if (liveSlow >= 2) {
    const down = kLiveLadder.find(x => x < w);
    if (down) { liveCap = down; liveChangedAt = now; }
    liveSlow = liveFast = 0;
    return;
  }
  if (liveCap === Infinity) { liveFast = 0; return; }
  const up = kLiveLadder.slice().reverse().find(x => x > w) || Infinity;
  const next = Math.min(up, liveShowPx());
  const scale = next / Math.max(1, frameW || w);
  liveFast = dlMs * scale * scale < 100 ? liveFast + 1 : 0;
  if (liveFast >= 20 && now - liveChangedAt >= 5000) {
    liveCap = next >= liveShowPx() ? Infinity : up;
    liveChangedAt = now;
    liveFast = 0;
  }
}

// One second of the stream measured: frames that arrived, the server's
// frames in between that it skipped because this browser was still reading
// the one before (the seq gaps), and how long the records took to come in
// (first to last byte; one that came in one piece counts 0). The link time
// over the second is how busy the download was.
//   - down one step after 2 s in a row with over a quarter of the server's
//     frames skipped: the download does not keep up
//   - up one step after 10 s in a row with none skipped and the link busy
//     under half the time even with one step wider frames (busy × scale²)
//   - nothing moves for 3 s after a change (5 s before the next step up)
function liveStreamAdapt(win, frameW) {
  if (liveDetail()) { liveCap = Infinity; liveSlow = liveFast = 0; return; }
  const w = liveWant(), now = Date.now();
  if (now - liveChangedAt < 3000) { liveSlow = liveFast = 0; return; }
  const made = win.frames + win.skipped;
  liveSlow = made >= 4 && win.skipped * 4 > made ? liveSlow + 1 : 0;
  if (liveSlow >= 2) {
    const down = kLiveLadder.find(x => x < w);
    if (down) { liveCap = down; liveChangedAt = now; }
    liveSlow = liveFast = 0;
    return;
  }
  if (liveCap === Infinity) { liveFast = 0; return; }
  const up = kLiveLadder.slice().reverse().find(x => x > w) || Infinity;
  const next = Math.min(up, liveShowPx());
  const scale = next / Math.max(1, frameW || w);
  liveFast = win.frames > 0 && win.skipped === 0 && win.linkMs / 1000 * scale * scale < 0.5 ? liveFast + 1 : 0;
  if (liveFast >= 10 && now - liveChangedAt >= 5000) {
    liveCap = next >= liveShowPx() ? Infinity : up;
    liveChangedAt = now;
    liveFast = 0;
  }
}

// Size the img to fit the stage (a small frame is scaled up too). The img
// box keeps the frame's aspect, so liveToApp's mapping stays exact.
function fitLiveImg(img) {
  const st = document.getElementById('dLiveStage').getBoundingClientRect();
  if (!img.naturalWidth || !img.naturalHeight || !st.width || !st.height) return;
  const k = Math.min(st.width / img.naturalWidth, st.height / img.naturalHeight);
  img.style.width = Math.floor(img.naturalWidth * k) + 'px';
  img.style.height = Math.floor(img.naturalHeight * k) + 'px';
}

// Show a frame (stream or poll): f = { blob, crop, step, seq, t, info, win,
// done(img, ok) }; win = the app's window for it, { w, h, dpi } in points
// (null = the server did not say). One decodes at a time; a newer frame arriving meanwhile
// replaces the one waiting (liveNext), so a slow decode skips frames instead
// of queueing them.
let liveLoadingUrl = null, liveNext = null;
let liveShown = [];          // when frames were shown, the last second (fps)
function showLiveFrame(f) {
  if (liveLoadingUrl) { liveNext = f; return; }
  const img = document.getElementById('dLiveImg');
  const url = URL.createObjectURL(f.blob);
  liveLoadingUrl = url;
  img.dataset.seq = f.seq;
  img.dataset.t = f.t || '';
  const next = () => {
    liveLoadingUrl = null;
    const n = liveNext;
    liveNext = null;
    if (n && liveOn) showLiveFrame(n);
  };
  img.onload = () => {
    if (liveUrl && liveUrl !== url) URL.revokeObjectURL(liveUrl);
    liveUrl = url;
    liveShownWin = f.win || null;
    fitLiveImg(img);
    setLiveCrop(f.crop);
    const now = performance.now();
    liveShown.push(now);
    while (liveShown.length && now - liveShown[0] > 1000) liveShown.shift();
    if (f.done) f.done(img, true);
    if (livePaused) { next(); return; }
    const st = document.getElementById('dLiveStatus');
    st.textContent = (liveMode === 'stream' ? 'streaming' : 'polling') + ' · ' + img.naturalWidth + ' px · ' +
                     liveShown.length + ' fps';
    st.dataset.mode = liveMode;
    st.dataset.fps = liveShown.length;
    st.title = 'frame ' + img.naturalWidth + '×' + img.naturalHeight + ' px' +
               (f.step !== null && f.step !== undefined ? ', venue step ' + f.step : '') +
               (liveViewModeCur ? ', mode ' + liveViewModeCur.mode : '') +
               '; this browser asks for ≤ ' + liveWant() + ' px (' + f.info + ')' +
               (liveMode === 'poll' && liveFallbackWhy ? '; polling: ' + liveFallbackWhy : '') +
               (f.crop ? '; full-resolution crop ' + f.crop.w + '×' + f.crop.h + ' px at the mouse' : '');
    next();
  };
  img.onerror = () => {
    URL.revokeObjectURL(url);
    if (f.done) f.done(img, false);
    next();
  };
  img.src = url;
}

// Fetch a frame, then show it; the next fetch is scheduled only once this
// one is done, so a slow frame can't pile up requests. The stream stops ~5s
// after these polls cease, so leaving the view IS the stop signal. Polling
// is the fallback when the stream does not work (see openLiveStream).
let livePollGen = 0;         // a new chain of polls (fallback, close) ends the old one
async function pollLiveFrame() {
  liveTimer = null;
  if (!liveOn || !detailId || liveMode !== 'poll') return;
  const id = detailId, w = liveWant(), gen = livePollGen;
  const ctl = new AbortController();
  liveAbort = ctl;
  let blob = null, step = null, dl = 0, crop = null, win = null;
  // fw: the frame's drawn width in device px; a venue frame this wide needs no crop.
  const fw = Math.round(document.getElementById('dLiveImg').getBoundingClientRect().width * (window.devicePixelRatio || 1));
  const hover = liveHover ? '&fx=' + liveHover.fx.toFixed(4) + '&fy=' + liveHover.fy.toFixed(4) +
                            (fw > 0 ? '&fw=' + fw : '') : '';
  try {
    const r = await fetch('/api/live/' + encodeURIComponent(id) + '?w=' + w + '&v=' + liveViewer + hover +
                          '&idle=' + Math.round(liveIdleNow()) + '&s=' + Date.now(),
                          { signal: ctl.signal, cache: 'no-store' });
    const t1 = performance.now();
    if (r.status === 409) { if (gen === livePollGen) pauseLive(); return; }   // the server: idle
    const m = r.headers.get('X-Live-Mode');
    if (m) showLiveViewMode({ mode: m, by: liveDecode(r.headers.get('X-Live-Mode-By') || '') });
    if (r.ok) {   // 404 until the first frame lands
      step = r.headers.get('X-Live-Step');
      win = liveWin(r.headers.get('X-Live-Window'));
      blob = await r.blob();
      dl = performance.now() - t1;
      // The frame's crop follows its JPEG: "<bytes>,<x>,<y>,<w>,<h>,<srcW>,<srcH>" (px).
      const c = (r.headers.get('X-Live-Crop') || '').split(',').map(Number);
      if (c.length === 7 && c.every(Number.isFinite) && c[0] > 0 && c[0] < blob.size && c[5] > 0 && c[6] > 0) {
        crop = { blob: blob.slice(blob.size - c[0], blob.size, 'image/jpeg'),
                 x: c[1], y: c[2], w: c[3], h: c[4], sw: c[5], sh: c[6] };
        blob = blob.slice(0, blob.size - c[0], 'image/jpeg');
      }
    }
  } catch (e) {}
  if (liveAbort === ctl) liveAbort = null;
  if (!liveOn || detailId !== id || liveMode !== 'poll' || gen !== livePollGen) return;
  if (!blob) { scheduleLive(); return; }
  showLiveFrame({ blob, crop, step, seq: '', t: '', win,
                  info: 'last download ' + Math.round(dl) + ' ms, ' + Math.round(blob.size / 1024) + ' KB',
                  done: (img, ok) => {
                    if (gen !== livePollGen) return;
                    if (ok) liveAdapt(dl, img.naturalWidth);
                    scheduleLive();
                  } });
}
function scheduleLive() {
  if (!liveOn || liveMode !== 'poll' || liveTimer) return;
  // Time to try the stream again.
  if (Date.now() >= liveStreamRetryAt) { openLiveStream(); return; }
  liveTimer = setTimeout(pollLiveFrame, 110);   // ~9 fps
}

// The stream (GET /api/live/<id>/stream): one response, one record per
// frame, [u32 header length][header JSON][frame JPEG][crop JPEG]. The server
// writes the newest frame once the one before is read, so a slow link gets
// fewer frames, not older ones. What the stream request cannot carry (w and
// the mouse) goes by POST /api/live/<id>/view when it changes (at most every
// 50 ms) and once a second anyway. Polling takes over when the stream is
// refused (an older server, too many streams), breaks, or brings no frame
// for 3 s (5 s before the first); the stream is tried again 30 s later.
let liveMode = '';           // 'stream' | 'poll' ('' = closed)
let liveStream = null;       // { ctl, opened, frames, lastAt, win }
let liveStreamRetryAt = 0, liveFallbackWhy = '';
let liveWatch = null;        // the 50 ms timer: /view, the watchdog, the window
let liveViewSent = { key: '', at: 0, busy: false };

function openLiveStream() {
  if (!liveOn || !detailId || livePaused) return;
  closeLiveStream();
  livePollGen++;
  liveMode = 'stream';
  const id = detailId;
  const s = { ctl: new AbortController(), opened: Date.now(), frames: 0, lastAt: 0, lastSeq: 0,
              win: { start: performance.now(), frames: 0, skipped: 0, bytes: 0, linkMs: 0, frameW: 0 } };
  liveStream = s;
  liveViewSent = { key: '', at: 0, busy: false };
  readLiveStream(s, id);
}
function closeLiveStream() {
  if (!liveStream) return;
  const s = liveStream;
  liveStream = null;
  s.ctl.abort();
}
// A tab in the background shows nothing: it gives up its stream (a
// connection of the browser's few per host) or stops polling, and picks the
// stream up again when shown. The venue stops streaming meanwhile if no one
// else watches.
document.addEventListener('visibilitychange', () => {
  if (!liveOn || livePaused) return;
  if (document.hidden) {
    closeLiveStream();
    if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
    if (liveAbort) { liveAbort.abort(); liveAbort = null; }
    livePollGen++;
    liveMode = 'hidden';
  } else if (liveMode === 'hidden') {
    liveStreamRetryAt = 0;
    openLiveStream();
  }
});
function liveFallback(why) {
  if (livePaused) return;
  closeLiveStream();
  if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
  if (liveAbort) { liveAbort.abort(); liveAbort = null; }
  livePollGen++;
  liveMode = 'poll';
  liveFallbackWhy = why;
  liveStreamRetryAt = Date.now() + 30000;
  pollLiveFrame();
}

async function readLiveStream(s, id) {
  let r = null;
  try {
    r = await fetch('/api/live/' + encodeURIComponent(id) + '/stream?w=' + liveWant() + '&v=' + liveViewer +
                    '&idle=' + Math.round(liveIdleNow()), { signal: s.ctl.signal, cache: 'no-store' });
  } catch (e) {}
  if (liveStream !== s) return;
  if (r && r.status === 409) { pauseLive(); return; }   // the server: this browser is idle
  if (!r || !r.ok || !r.body) {
    if (r && r.status === 401) { liveFallback('sign in'); return; }
    liveFallback(r ? (r.status === 503 ? 'the server has no stream free' : 'stream HTTP ' + r.status) : 'stream failed');
    return;
  }
  const reader = r.body.getReader();
  // The bytes read, as the pieces they came in: a record's parts are taken
  // off the front without gluing the pieces together (only the 4-byte
  // length and the small header are copied into one).
  const q = { parts: [], size: 0 };
  const take = n => {
    const out = [];
    while (n > 0) {
      const p = q.parts[0];
      if (p.length <= n) { out.push(p); q.parts.shift(); n -= p.length; q.size -= p.length; }
      else { out.push(p.subarray(0, n)); q.parts[0] = p.subarray(n); q.size -= n; n = 0; }
    }
    return out;
  };
  const glue = ps => {
    if (ps.length === 1) return ps[0];
    const b = new Uint8Array(ps.reduce((a, p) => a + p.length, 0));
    let o = 0;
    for (const p of ps) { b.set(p, o); o += p.length; }
    return b;
  };
  let hl = -1, hdr = null;   // the record being read: its header length, then its header
  let recStart = 0;          // when its first byte came
  const dec = new TextDecoder();
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done || liveStream !== s) break;
      const now = performance.now();
      if (!q.size && hl < 0) recStart = now;
      q.parts.push(value);
      q.size += value.length;
      while (liveStream === s) {
        if (hl < 0) {
          if (q.size < 4) break;
          const b = glue(take(4));
          hl = ((b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]) >>> 0;
          if (hl > 65536) throw new Error('bad record');
        }
        if (!hdr) {
          if (q.size < hl) break;
          hdr = JSON.parse(dec.decode(glue(take(hl))));
        }
        const fb = hdr.frame >>> 0, c = hdr.crop || null, cb = c ? c.bytes >>> 0 : 0;
        if (q.size < fb + cb) break;
        const blob = new Blob(take(fb), { type: 'image/jpeg' });
        const cparts = take(cb);
        let crop = null;
        if (c && cb > 0 && c.sourceWidth > 0 && c.sourceHeight > 0)
          crop = { blob: new Blob(cparts, { type: 'image/jpeg' }),
                   x: c.x, y: c.y, w: c.w, h: c.h, sw: c.sourceWidth, sh: c.sourceHeight };
        const h = hdr, bytes = 4 + hl + fb + cb;
        hl = -1;
        hdr = null;
        liveStreamFrame(s, h, blob, crop, bytes, now - recStart);
        recStart = now;
      }
    }
  } catch (e) {}
  reader.cancel().catch(() => {});
  if (liveStream !== s) return;   // closed or replaced
  liveStream = null;
  if (!liveOn || detailId !== id) return;
  // The server ends a stream now and then (it was open long, or no frames
  // came): open the next one at once if frames were coming, else poll.
  if (livePaused) return;
  if (s.frames > 0 && Date.now() - s.lastAt < liveStallMs()) openLiveStream();
  else liveFallback('the stream ended');
}

// Records queueing up (where serve has no TCP_NOTSENT_LOWAT, the kernel can
// hold seconds of them for a slow link): a record's age when its first byte
// came (now - its time on the wire, linkMs - t, so a large frame's own
// download does not count) beyond the smallest seen on this stream (the
// clocks' skew cancels out) by over kLiveBacklogMs. Reopening the stream
// drops the queue (the record that came whole is shown first); w goes a step
// down (not in detail).
const kLiveBacklogMs = 1000;
let liveReopens = 0;
function liveStreamFrame(s, hdr, blob, crop, bytes, linkMs) {
  const w = s.win;
  const kbs = Math.round(w.lastKBs || 0);
  const hw = hdr.window || {};
  const frame = { blob, crop, step: hdr.step, seq: hdr.seq, t: hdr.t,
                  win: liveWin([hw.width, hw.height, hw.dpiScale].join(',')),
                  info: 'stream ' + kbs + ' KB/s, ' + Math.round(blob.size / 1024) + ' KB a frame',
                  done: (img, ok) => { if (ok) w.frameW = img.naturalWidth; } };
  if (hdr.t > 0) {
    const age = Date.now() - linkMs - hdr.t;
    s.minAge = Math.min(s.minAge ?? age, age);
    if (age - s.minAge > kLiveBacklogMs) {
      showLiveFrame(frame);
      const down = liveDetail() ? null : kLiveLadder.find(x => x < liveWant());
      if (down) liveCap = down;
      liveChangedAt = Date.now();
      liveReopens++;
      openLiveStream();
      return;
    }
  }
  if (s.lastSeq && hdr.seq > s.lastSeq + 1) w.skipped += Math.min(hdr.seq - s.lastSeq - 1, 1000);
  s.lastSeq = hdr.seq;
  s.frames++;
  s.lastAt = Date.now();
  w.frames++;
  w.bytes += bytes;
  w.linkMs += linkMs;
  showLiveFrame(frame);
}

// Every 50 ms while the live view is open: on the stream, tell the server
// about w and the mouse (/view), watch for a stalled stream, and once a
// second adapt w from the frames that came.
function liveTick() {
  if (!liveOn || livePaused) return;
  // No input for the idle limit: stop (expanded and fullscreen too).
  if (liveIdleNow() > liveIdleSec) { pauseLive(); return; }
  const s = liveStream;
  if (liveMode !== 'stream' || !s) return;
  const now = Date.now();
  if (now - (s.frames ? s.lastAt : s.opened) > (s.frames ? liveStallMs() : Math.max(5000, liveStallMs()))) {
    liveFallback(s.frames ? 'no frame for ' + liveStallMs() / 1000 + ' s' : 'no frame on the stream');
    return;
  }
  const w = s.win, t = performance.now();
  if (t - w.start >= 1000) {
    w.lastKBs = w.bytes / 1024 / ((t - w.start) / 1000);
    liveStreamAdapt(w, w.frameW);
    s.win = { start: t, frames: 0, skipped: 0, bytes: 0, linkMs: 0, frameW: w.frameW, lastKBs: w.lastKBs };
  }
  sendLiveView();
}

function sendLiveView() {
  const id = detailId;
  const fw = Math.round(document.getElementById('dLiveImg').getBoundingClientRect().width * (window.devicePixelRatio || 1));
  const v = { w: liveWant(), v: liveViewer };
  if (liveHover) {
    v.fx = +liveHover.fx.toFixed(4);
    v.fy = +liveHover.fy.toFixed(4);
    if (fw > 0) v.fw = fw;
  }
  const key = JSON.stringify(v), now = Date.now();
  if (liveViewSent.busy || (key === liveViewSent.key && now - liveViewSent.at < 1000)) return;
  liveViewSent = { key, at: now, busy: true };
  const sent = liveViewSent;
  // idle (seconds since the last input) rides along but is not part of the
  // key: it changes every second by itself.
  v.idle = Math.round(liveIdleNow());
  postLiveView(id, v).finally(() => { sent.busy = false; });
}

// Control needs input tools, operator access and permission to call at the venue.
// Missing caps.call preserves the behavior of older venues.
function updateLiveControl(caps) {
  liveControlBack = liveCallsRefused && caps.call !== false && !caps.control;
  liveCallsRefused = caps.call === false;
  const canControl = myRole !== 'viewer' && cmdOk('call') && caps.call !== false && !!caps.control;
  document.getElementById('dCtlToggle').hidden = !canControl;
  const ctl = document.getElementById('dCtl');
  if (!canControl && ctl.checked) {
    ctl.checked = false;
    ctl.dispatchEvent(new Event('change'));
  }
}

function ctlOn() { return document.getElementById('dCtl').checked; }

document.getElementById('dCtl').addEventListener('change', e => {
  document.getElementById('dLiveStage').classList.toggle('ctl', e.target.checked);
  if (e.target.checked) document.getElementById('dLiveImg').focus();
});

// The app's window for the frame shown (points, what tc_mouse_* takes;
// frames are in px, scaled down for bandwidth and by the display's scale,
// e.g. 1924 px for 1539 pt at 125 %).
let liveShownWin = null;   // { w, h, dpi } from the frame's own record (null = not said)
// "<w>,<h>,<dpiScale>" (X-Live-Window, or the stream header's window) -> { w, h, dpi }.
function liveWin(s) {
  const v = (s || '').split(',').map(Number);
  return v.length === 3 && v[0] > 0 && v[1] > 0 && v.every(Number.isFinite) ? { w: v[0], h: v[1], dpi: v[2] } : null;
}
// The window size clicks map to: the frame's own record first, then the
// app's health. null when neither says (right after an app restart, before
// health and with a venue that does not say): the frame's px are no guide.
function liveAppSize() {
  if (liveShownWin) return liveShownWin;
  const app = lastApps.find(a => a.id === detailId);
  const h = ((app && app.health) || {}).app || {};
  return h.width > 0 && h.height > 0 ? { w: h.width, h: h.height } : null;
}
// Map a pointer event on the frame to the app's window coords (points);
// null = the window's size is not known yet (send nothing).
function liveToApp(e) {
  const size = liveAppSize();
  if (!size) return null;
  const img = document.getElementById('dLiveImg');
  const aw = size.w, ah = size.h;
  const r = img.getBoundingClientRect();
  if (!r.width || !r.height) return null;
  const x = Math.max(0, Math.min(aw - 1, Math.round((e.clientX - r.left) / r.width * aw)));
  const y = Math.max(0, Math.min(ah - 1, Math.round((e.clientY - r.top) / r.height * ah)));
  return { x, y };
}
let liveWaitTimer = null;
function liveWaitHint() {
  const el = document.getElementById('dLiveWait');
  el.hidden = false;
  clearTimeout(liveWaitTimer);
  liveWaitTimer = setTimeout(() => { el.hidden = true; }, 2500);
}

// ---- live modes and the idle pause ----
// One live mode per app (serve keeps it; the last pick wins, for everyone
// watching): speed, balanced (default) or detail. The switch picks it through
// POST /view {mode}; every /view reply (and a poll's X-Live-Mode headers)
// says the mode now and who picked it. A server before the modes replies 204
// and sends no headers: the switch stays hidden.
//
// No input (mouse, click, key, scroll, touch) on this page for serve's idle
// limit (--live-idle-minutes, /api/me liveIdleSec) pauses the live view, in
// the expanded view and fullscreen too: the stream or the polls stop and the
// frame says so until a click. /view, the stream and the poll carry the
// seconds since the last input (idle), so serve stops counting this browser
// as watching by then too (and answers 409 when it already does).
let liveIdleSec = 300;
let liveLastInput = Date.now();
let livePaused = false;
let liveViewModeCur = null;   // { mode, by } as serve said last (null = not said)
for (const ev of ['mousemove', 'mousedown', 'click', 'keydown', 'wheel', 'scroll', 'touchstart', 'pointerdown'])
  window.addEventListener(ev, () => { liveLastInput = Date.now(); }, { capture: true, passive: true });
function liveIdleNow() { return Math.max(0, (Date.now() - liveLastInput) / 1000); }
function liveDetail() { return !!liveViewModeCur && liveViewModeCur.mode === 'detail'; }
// Detail frames are large and come as fast as the link carries them: wait
// longer before taking a quiet stream for a broken one.
function liveStallMs() { return liveDetail() ? 15000 : 3000; }
function liveDecode(x) { try { return decodeURIComponent(x); } catch (e) { return x; } }
function liveIdleText(sec) { return sec % 60 === 0 ? sec / 60 + ' min' : sec + ' s'; }

function setLivePaused(on) {
  livePaused = on;
  const p = document.getElementById('dLivePaused');
  p.hidden = !on;
  if (on) p.textContent = 'Paused after ' + liveIdleText(liveIdleSec) + ' without input. Click to resume.';
}
function pauseLive() {
  if (!liveOn || livePaused) return;
  setLivePaused(true);
  closeLiveStream();
  if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
  if (liveAbort) { liveAbort.abort(); liveAbort = null; }
  livePollGen++;
  liveMode = 'paused';
  liveHover = null;
  setLiveCrop(null);
  const st = document.getElementById('dLiveStatus');
  st.textContent = 'paused (no input)';
  st.dataset.mode = 'paused';
}
function resumeLive() {
  if (!liveOn || !livePaused) return;
  liveLastInput = Date.now();
  setLivePaused(false);
  liveStreamRetryAt = 0;
  liveChangedAt = Date.now();
  document.getElementById('dLiveStatus').textContent = 'waiting for stream...';
  if (document.hidden) liveMode = 'hidden';   // opened again when the tab is shown
  else openLiveStream();
}
document.getElementById('dLivePaused').addEventListener('click', e => {
  e.stopPropagation();
  resumeLive();
});

// POST /view; a reply with the mode updates the switch.
function postLiveView(id, v) {
  return fetch('/api/live/' + encodeURIComponent(id) + '/view', {
    method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(v), cache: 'no-store'
  }).then(r => r.status === 200 ? r.json() : null).then(j => {
    if (j && j.mode && id === detailId && liveOn) showLiveViewMode(j);
    return j;
  }).catch(() => null);
}
function showLiveViewMode(m) {
  const was = liveViewModeCur ? liveViewModeCur.mode : '';
  liveViewModeCur = m ? { mode: m.mode, by: m.by || '' } : null;
  const box = document.getElementById('dLiveModes'), by = document.getElementById('dLiveModeBy');
  box.hidden = by.hidden = !m;
  if (!m) return;
  for (const b of box.querySelectorAll('button')) b.classList.toggle('on', b.dataset.mode === m.mode);
  by.textContent = m.by ? 'by ' + m.by : 'default';
  by.title = m.by ? m.mode + ' picked by ' + m.by + (m.atMs ? ' at ' + new Date(m.atMs).toLocaleTimeString() : '')
                  : 'nobody picked a mode: balanced';
  // Into detail: no link step-down of w (the venue sends the window at its own size anyway).
  if (m.mode === 'detail' && was !== 'detail') { liveCap = Infinity; liveSlow = liveFast = 0; }
}
for (const b of document.querySelectorAll('#dLiveModes button')) {
  b.addEventListener('click', () => {
    if (!liveOn || !detailId) return;
    // A click: input. While paused it resumes the view too (a click is what
    // resumes), so the idle 0 below is true and the stream comes back.
    liveLastInput = Date.now();
    if (livePaused) resumeLive();
    const v = { w: liveWant(), v: liveViewer, idle: 0, mode: b.dataset.mode };
    if (liveHover) { v.fx = +liveHover.fx.toFixed(4); v.fy = +liveHover.fy.toFixed(4); }
    postLiveView(detailId, v);
  });
}

// DOM MouseEvent.button (0:L, 1:M, 2:R) → sokol/tc convention (0:L, 1:R, 2:M).
function tcButton(domBtn) { return [0, 2, 1][domBtn] ?? 0; }

let liveDown = null;   // in-progress press: { start, sx, sy, pressSent, button }
const liveImg = document.getElementById('dLiveImg');

// Full-resolution crop around the mouse. While the mouse is over the frame
// (watching or in control), each poll sends its place on the frame (fx, fy:
// 0-1); the venue then adds a crop there at the app's native resolution to
// frames it has to scale down and narrower than this browser shows them (fw:
// the frame's drawn width in device px), and the poll's reply carries the
// crop of the very frame it returns. The crop is laid over that spot of the frame; it
// takes no pointer events, so clicks map as before (liveToApp).
let liveHover = null;   // { fx, fy } while the mouse is over the frame
let liveCrop = null;    // the crop shown: { x, y, w, h, sw, sh } (px)
let liveCropUrl = null, liveCropLoading = null;
liveImg.addEventListener('pointermove', e => {
  if (e.pointerType === 'touch') return;
  const r = liveImg.getBoundingClientRect();
  if (!r.width || !r.height) return;
  liveHover = { fx: Math.max(0, Math.min(1, (e.clientX - r.left) / r.width)),
                fy: Math.max(0, Math.min(1, (e.clientY - r.top) / r.height)) };
});
liveImg.addEventListener('pointerleave', () => { liveHover = null; setLiveCrop(null); });

// Show the crop that came with the frame on screen (null = none: hide).
function setLiveCrop(c) {
  const el = document.getElementById('dLiveCrop');
  const loading = liveCropLoading;   // a crop still loading is dropped (revoked after the switch)
  liveCropLoading = null;
  if (!c || !liveHover || !liveOn) {
    liveCrop = null;
    el.hidden = true;
    el.onload = el.onerror = null;
    el.removeAttribute('src');
    if (liveCropUrl) { URL.revokeObjectURL(liveCropUrl); liveCropUrl = null; }
    if (loading) URL.revokeObjectURL(loading);
    return;
  }
  const url = URL.createObjectURL(c.blob);
  liveCropLoading = url;
  el.onload = () => {
    if (liveCropLoading === url) liveCropLoading = null;
    if (liveCropUrl && liveCropUrl !== url) URL.revokeObjectURL(liveCropUrl);
    liveCropUrl = url;
    liveCrop = c;
    placeLiveCrop();
  };
  el.onerror = () => { if (liveCropLoading === url) liveCropLoading = null; URL.revokeObjectURL(url); };
  el.src = url;
  if (loading) URL.revokeObjectURL(loading);
}
// Lay the crop over its rect of the frame as displayed: px × (shown / source).
function placeLiveCrop() {
  const el = document.getElementById('dLiveCrop');
  if (!liveCrop || !liveHover || !liveOn) { el.hidden = true; return; }
  const st = document.getElementById('dLiveStage').getBoundingClientRect();
  const r = liveImg.getBoundingClientRect();
  const kx = r.width / liveCrop.sw, ky = r.height / liveCrop.sh;
  el.style.left = (r.left - st.left + liveCrop.x * kx) + 'px';
  el.style.top = (r.top - st.top + liveCrop.y * ky) + 'px';
  el.style.width = (liveCrop.w * kx) + 'px';
  el.style.height = (liveCrop.h * ky) + 'px';
  el.hidden = false;
}

// Expanded: the live view over the whole browser window, and from there the
// whole screen (browser fullscreen of the expanded view). Everything sized
// from the stage follows: the frame's fit and the crop overlay at once, the
// width asked for (liveShowPx) and click mapping (liveToApp) on their next use.
function liveRefit() {
  const img = document.getElementById('dLiveImg');
  if (liveOn && img.naturalWidth) fitLiveImg(img);
  placeLiveCrop();
}
function setLiveExpanded(on) {
  const wrap = document.getElementById('dLiveWrap');
  if (!on && document.fullscreenElement === wrap) document.exitFullscreen().catch(() => {});
  wrap.classList.toggle('expanded', on);
  const b = document.getElementById('dLiveExpand');
  b.textContent = on ? 'collapse' : 'expand';
  b.title = on ? 'back to the detail view (Esc)' : 'show the live view over the whole window (Esc returns)';
  document.getElementById('dLiveFull').hidden = !on;
  liveFullLabel();
  liveRefit();
}
function liveFullLabel() {
  const full = document.fullscreenElement === document.getElementById('dLiveWrap');
  document.getElementById('dLiveFull').textContent = full ? 'exit fullscreen' : 'fullscreen';
}
document.getElementById('dLiveExpand').addEventListener('click', () => {
  setLiveExpanded(!document.getElementById('dLiveWrap').classList.contains('expanded'));
});
document.getElementById('dLiveFull').addEventListener('click', () => {
  const wrap = document.getElementById('dLiveWrap');
  if (document.fullscreenElement) { document.exitFullscreen().catch(() => {}); return; }
  // Refused (no user gesture, not allowed, not supported): stay expanded.
  try { const p = wrap.requestFullscreen && wrap.requestFullscreen(); if (p) p.catch(() => {}); } catch (e) {}
});
// Leaving browser fullscreen (Esc there is the browser's) returns to expanded.
document.addEventListener('fullscreenchange', () => { liveFullLabel(); liveRefit(); });
window.addEventListener('resize', liveRefit);
// Esc collapses an expanded view before anything else sees it (the detail
// view would close). In control with the frame focused, Esc goes to the app.
window.addEventListener('keydown', e => {
  if (e.key !== 'Escape' || !document.getElementById('dLiveWrap').classList.contains('expanded')) return;
  if (ctlOn() && document.activeElement === liveImg) return;
  e.preventDefault();
  e.stopImmediatePropagation();
  setLiveExpanded(false);
}, true);

// Pointer events (not mouse events) so a touchscreen drag also becomes a drag.
// setPointerCapture on the img keeps pointermove flowing even when the finger
// leaves the frame — so window-level listeners aren't needed for completion.
liveImg.addEventListener('pointerdown', e => {
  if (!ctlOn()) return;
  e.preventDefault();
  const start = liveToApp(e);
  // The app's window size not known yet: a guess would land elsewhere.
  if (!start) { liveWaitHint(); return; }
  liveImg.setPointerCapture(e.pointerId);
  liveDown = { start, last: start, sx: e.clientX, sy: e.clientY,
               pressSent: false, button: tcButton(e.button),
               pointerId: e.pointerId };
});
// Throttled to 50ms. Unthrottled, a fast drag floods the server with one
// HTTP POST per event and stalls the live-view IMG refresh.
let lastDragSent = 0;
liveImg.addEventListener('pointermove', e => {
  if (!liveDown || e.pointerId !== liveDown.pointerId) return;
  if (!liveDown.pressSent) {
    // Click vs drag: only once the pointer travels a few px is it a drag
    // (press at the origin, then move); a still press+release stays a click.
    if (Math.abs(e.clientX - liveDown.sx) < 3 && Math.abs(e.clientY - liveDown.sy) < 3) return;
    liveDown.pressSent = true;
    sendInput(detailId, { tool: 'tc_mouse_press',
                            args: { x: liveDown.start.x, y: liveDown.start.y, button: liveDown.button } });
  }
  const now = Date.now();
  if (now - lastDragSent < 50) return;
  lastDragSent = now;
  const p = liveToApp(e);
  if (!p) return;
  liveDown.last = p;
  // button on tc_mouse_move promotes it to a drag on the app side; without it,
  // the app's mouseDragged handler never fires (only mouseMoved does).
  sendInput(detailId, { tool: 'tc_mouse_move',
                          args: { x: p.x, y: p.y, button: liveDown.button } });
});
// Hover passthrough: mouse/pen movement without a button. Throttled to ~20/s
// — each event is one HTTP POST, so unthrottled hover would flood the server. Touch has no true hover; drags are handled above and
// non-drag touch movement doesn't fire pointermove.
let lastHoverSent = 0;
liveImg.addEventListener('pointermove', e => {
  if (!ctlOn() || liveDown || e.pointerType === 'touch') return;
  const now = Date.now();
  if (now - lastHoverSent < 50) return;
  lastHoverSent = now;
  const p = liveToApp(e);
  if (!p) return;
  sendInput(detailId, { tool: 'tc_mouse_move', args: { x: p.x, y: p.y } });
});

function endPointer(e) {
  if (!liveDown || e.pointerId !== liveDown.pointerId) return;
  const down = liveDown;
  liveDown = null;
  if (down.pressSent) {
    const p = liveToApp(e) || down.last;   // the release always goes (no stuck button)
    sendInput(detailId, { tool: 'tc_mouse_release',
                            args: { x: p.x, y: p.y, button: down.button } });
  } else {
    sendInput(detailId, { tool: 'tc_mouse_click',
                            args: { x: down.start.x, y: down.start.y, button: down.button } });
  }
}
liveImg.addEventListener('pointerup', endPointer);
liveImg.addEventListener('pointercancel', endPointer);

// Keyboard passthrough as sokol keycodes — only while control is on and the
// frame has focus. stopPropagation keeps Escape etc. from leaking to the
// dashboard's own shortcuts.
const SOKOL_KEY = { 'ArrowRight': 262, 'ArrowLeft': 263, 'ArrowDown': 264, 'ArrowUp': 265,
                    ' ': 32, 'Spacebar': 32, 'Enter': 257, 'Escape': 256 };
function sokolKey(e) {
  if (e.key in SOKOL_KEY) return SOKOL_KEY[e.key];
  if (e.key.length === 1) {
    const c = e.key.toUpperCase().charCodeAt(0);
    if ((c >= 65 && c <= 90) || (c >= 48 && c <= 57)) return c;   // A-Z, 0-9
  }
  return null;
}
liveImg.addEventListener('keydown', e => {
  if (!ctlOn()) return;
  const code = sokolKey(e);
  if (code == null) return;
  e.preventDefault();
  e.stopPropagation();
  sendInput(detailId, { tool: 'tc_key_press', args: { key: code } });
});
liveImg.addEventListener('keyup', e => {
  if (!ctlOn()) return;
  const code = sokolKey(e);
  if (code == null) return;
  e.preventDefault();
  e.stopPropagation();
  sendInput(detailId, { tool: 'tc_key_release', args: { key: code } });
});

// ---- event list (supervisor + app alerts) ----

let evCursor = 0;

async function pollEvents(id) {
  let r;
  try {
    r = await (await fetch('/api/alert/' + encodeURIComponent(id) + '?after=' + evCursor)).json();
  } catch { return; }
  if (detailId !== id) return;
  evCursor = r.next;
  if (!r.alerts.length) return;
  document.getElementById('dEvWrap').hidden = false;
  const box = document.getElementById('dEvents');
  for (const a of r.alerts) {
    const el = document.createElement('div');
    el.className = 'ev ev-' + a.event;
    // Asked for by a person, not a crash: not in red.
    if (a.event === 'restart' && a.text.startsWith('remote restart requested')) el.classList.add('asked');
    const t = document.createElement('span');
    t.className = 'lt';
    t.textContent = (a.at || '').replace('T', ' ');
    const tag = document.createElement('span');
    tag.className = 'tag';
    tag.textContent = a.event;
    el.appendChild(t);
    el.appendChild(tag);
    const tx = document.createElement('span');
    tx.className = 'tx';
    if (a.origin === 'cli') {
      const origin = document.createElement('span');
      origin.className = 'ev-origin';
      origin.textContent = 'send-message';
      tx.appendChild(origin);
    }
    tx.append(a.text);
    el.appendChild(tx);
    box.prepend(el);            // newest on top
  }
  while (box.children.length > 100) box.lastChild.remove();
}

document.getElementById('dAckBtn').addEventListener('click', async e => {
  if (!detailId) return;
  const id = detailId;
  if (!await postFrom(e.currentTarget, '/api/alert/' + encodeURIComponent(id) + '/clear', 'clear failed')) return;
  if (detailId !== id) return;   // another app was opened meanwhile
  // Empty the visible list too — the server dropped it, so it won't stream back.
  document.getElementById('dEvents').replaceChildren();
  document.getElementById('dEvWrap').hidden = true;
});

// ---- log panel ----

let logCursor = 0;

function lineClass(l) {
  if (l.cap) return 'll sup cap';     // only the server's own rows have it
  if (/\[ERROR\]|\[FATAL\]/.test(l.text)) return 'll err';
  if (/\[WARNING\]/.test(l.text)) return 'll warn';
  if (l.src === 'sup') return 'll sup';
  return 'll';
}

let logErrOnly = false;

function logLineVisible(el) {
  if (logErrOnly && !el.classList.contains('err')) return false;
  const filter = document.getElementById('dLogFilter').value.toLowerCase();
  return !filter || el.dataset.text.includes(filter);
}

function applyLogFilter() {
  for (const el of document.querySelectorAll('#dLog .ll')) {
    el.style.display = logLineVisible(el) ? '' : 'none';
  }
}

function appendLogLines(lines) {
  const box = document.getElementById('dLog');
  const empty = box.querySelector('.empty');
  if (empty && lines.length) empty.remove();
  const follow = box.scrollTop + box.clientHeight >= box.scrollHeight - 8;
  for (const l of lines) {
    const el = document.createElement('div');
    el.className = lineClass(l);
    const t = document.createElement('span');
    t.className = 'lt';
    t.textContent = l.src === 'sup' ? l.at + ' ⚑' : l.at;
    el.appendChild(t);
    el.appendChild(document.createTextNode(l.text));
    el.dataset.text = (l.at + ' ' + l.text).toLowerCase();
    if (!logLineVisible(el)) el.style.display = 'none';
    box.appendChild(el);
  }
  while (box.children.length > 600) box.firstChild.remove();
  if (follow && lines.length) box.scrollTop = box.scrollHeight;
}

document.getElementById('dLogErr').addEventListener('click', () => {
  logErrOnly = !logErrOnly;
  document.getElementById('dLogErr').classList.toggle('on', logErrOnly);
  applyLogFilter();
});

let logLiveMode = true;   // false while viewing a past day (no live streaming)

async function pollLog(id) {
  if (!logLiveMode) return;   // a historical day is pinned; don't append live lines
  const after = logCursor;
  let r;
  try {
    r = await (await fetch('/api/log/' + encodeURIComponent(id) + '?after=' + after)).json();
  } catch { return; }
  if (detailId !== id || !logLiveMode) return;
  if (logCursor !== after) return;   // another poll answered first: these lines are shown
  logCursor = r.next;
  // Today's log was cleared, by anyone: the lines before that row are gone.
  const clear = r.lines.findLastIndex(l => l.cap && l.cap.kind === 'clear');
  if (clear >= 0) document.getElementById('dLog').replaceChildren();
  appendLogLines(r.lines.slice(Math.max(0, clear)));
}

// Populate the date picker with the days that have stored logs.
async function loadLogDays(id) {
  const sel = document.getElementById('dLogDate');
  sel.replaceChildren(Object.assign(document.createElement('option'), {value: '', textContent: 'live'}));
  let dates = [], today = '';   // today: the server's date
  try { ({ dates = [], today } = await (await fetch('/api/logdays/' + encodeURIComponent(id))).json()); } catch {}
  if (detailId !== id) return;
  for (const d of dates) {
    if (d === today) continue;   // today is the live view
    sel.appendChild(Object.assign(document.createElement('option'), {value: d, textContent: d}));
  }
}

// Switch between the live ring and a static past day.
document.getElementById('dLogDate').addEventListener('change', async e => {
  const date = e.target.value, id = detailId;
  const box = document.getElementById('dLog');
  box.replaceChildren();
  const note = document.getElementById('dLogNote');
  note.hidden = true;
  // The date drives the screenshot scrubber too: pick a past day and both the
  // log and the day's screenshots follow it; 'live' returns to today.
  stopScrubPlay();
  loadThumbTimes(detailId, date);
  if (!date) {                    // back to live
    logLiveMode = true;
    logCursor = 0;
    return;                       // the poll cycle refills from the ring
  }
  logLiveMode = false;
  try {
    const r = await (await fetch('/api/log/' + encodeURIComponent(id) +
                                 '?date=' + encodeURIComponent(date))).json();
    if (detailId !== id || e.target.value !== date) return;   // something else was picked meanwhile
    if (r.notStored) {
      const n = r.notStored;
      note.textContent = fmtLines(n.lines) + ' (' + fmtBytes(n.bytes) + ') of this day ' + (n.lines === 1 ? 'was' : 'were') +
                         ' not stored' + (n.limitBytes ? ': daily log limit ' + fmtLimit(n.limitBytes) : '') + '.';
      note.hidden = false;
    }
    appendLogLines(r.lines);
    if (r.truncated) appendLogLines([{at: '', src: 'sup', text: '(older lines truncated)'}]);
  } catch {}
});

// ---- the daily log limit (serve --max-log-mb-per-day; app.log in /api/apps) ----

const LOG_LIMIT = 'Log limit';
function logFull(app) { return !!(app.log && app.log.full); }
// Sizes and counts as the server writes them in its own rows and events.
const MIB = 1048576;
function fmtBytes(b) { return b < MIB ? (b / 1024).toFixed(1) + ' KB' : (b / MIB).toFixed(1) + ' MB'; }
function fmtLimit(b) { return b % MIB ? fmtBytes(b) : b / MIB + ' MB'; }
function fmtLines(n) { return n.toLocaleString('en-US') + (n === 1 ? ' line' : ' lines'); }

// The confirmation is open for this app and day: { id, day, busy }, or null.
let capAsk = null;
let capWasFull = false;
function capReset() {
  capAsk = null;
  capWasFull = false;
  for (const id of ['dCap', 'dCapAsk', 'dCapDone', 'dLogUse']) byId(id).hidden = true;
  byId('dCapNo').disabled = false;
}
function capSay(text, ok) {
  const e = byId('dCapDone');
  e.textContent = text;
  e.classList.toggle('err', !ok);
  e.hidden = !text;
}
function renderCap(app) {
  const log = app.log || {}, full = logFull(app);
  const use = byId('dLogUse');
  use.hidden = !log.limitBytes;
  if (log.limitBytes) {
    setText(use, 'today ' + (log.bytes / MIB).toFixed(1) + ' / ' +
                 (log.limitBytes % MIB ? (log.limitBytes / MIB).toFixed(1) : log.limitBytes / MIB) + ' MB');
    use.classList.toggle('near', full || log.bytes >= 0.8 * log.limitBytes);
  }
  if (full && !capWasFull) capSay('');        // reached (again): what a clear said before is old
  capWasFull = full;
  if (!full && capAsk && !capAsk.busy) {      // midnight, or someone else cleared it
    capClose();
    capSay("Today's log is no longer at its limit. Nothing was deleted here.", true);
  }
  byId('dCapFull').hidden = !full;
  byId('dCapBtn').hidden = myRole === 'viewer' || !!capAsk;   // the server wants an operator
  if (full) {
    const n = log.notStored;
    let text = 'Daily log limit (' + fmtLimit(log.limitBytes) + ') reached at ' + log.sinceText +
               '. New log lines are not stored until ' + log.resetsText + ", or until today's log is cleared.";
    if (n) text += ' ' + fmtLines(n.lines) + ' (' + fmtBytes(n.bytes) + ') ' + (n.lines === 1 ? 'was' : 'were') + ' not stored today' +
                   (log.venueKeeps === true ? '; only the log files on the venue PC have them.'
                    : log.venueKeeps === false ? ' and are not kept anywhere (the venue runs with --no-disk).' : '.');
    setText(byId('dCapText'), text);
  }
  byId('dCap').hidden = !full && !capAsk && byId('dCapDone').hidden;
}
function capClose() {
  capAsk = null;
  byId('dCapAsk').hidden = true;
  const app = lastApps.find(a => a.id === detailId);
  if (app) renderCap(app);
}
byId('dWhyLog').addEventListener('click', () =>
  byId('dLogWrap').scrollIntoView({ block: 'start' }));
byId('dCapBtn').addEventListener('click', async () => {
  const app = lastApps.find(a => a.id === detailId);
  if (!app) return;
  const ask = capAsk = { id: app.id, day: null, busy: false }, url = '/api/log/' + encodeURIComponent(app.id) + '/clear';
  capSay('');
  byId('dCapTitle').textContent = 'Delete today\'s log of "' + app.id + '"?';
  byId('dCapWhat').textContent = 'Counting what is stored...';
  byId('dCapDlRow').hidden = true;
  byId('dCapDlNote').textContent = 'a zip, with the images of today';
  byId('dCapAfter').textContent = 'Past days, events and images are kept. After this, new lines are stored again, up to ' +
    fmtLimit(app.log.limitBytes) + '. If the app still writes this much, it reaches the limit again.';
  byId('dCapGo').disabled = true;
  byId('dCapAsk').hidden = false;
  renderCap(app);
  byId('dCapNo').focus({ preventScroll: true });
  let r, text = 'no answer from the server';
  try {
    const reply = await fetch(url);
    if (reply.ok) r = await reply.json(); else text = await reply.text() || String(reply.status);
  } catch {}
  if (capAsk !== ask) return;                 // cancelled, or another app
  if (!r) { capSay("Could not read today's log: " + text, false); capClose(); return; }
  ask.day = r.day;
  byId('dCapWhat').textContent = fmtBytes(r.bytes) + ' (' + fmtLines(r.lines) + ') stored on ' + r.day +
    ' will be deleted from this server. This cannot be undone.';
  byId('dCapDl').href = todayZip(app.id);
  byId('dCapDlRow').hidden = !r.download;
  byId('dCapGo').disabled = false;
});
byId('dCapDl').addEventListener('click', () => { byId('dCapDlNote').textContent = 'download started'; });
function capCancel() {
  capClose();
  byId('dCapBtn').focus({ preventScroll: true });
}
byId('dCapNo').addEventListener('click', capCancel);
byId('dCapAsk').addEventListener('keydown', e => {
  if (e.key !== 'Escape' || (capAsk && capAsk.busy)) return;
  e.stopPropagation();                        // closes the question, not the app's view
  capCancel();
});
byId('dCapGo').addEventListener('click', async () => {
  const ask = capAsk;
  if (!ask || !ask.day || ask.busy) return;
  ask.busy = true;
  for (const id of ['dCapGo', 'dCapNo']) byId(id).disabled = true;
  let text = 'No answer from the server: it is not known whether the log was deleted. The log below shows it.', ok = false;
  try {
    const reply = await fetch('/api/log/' + encodeURIComponent(ask.id) + '/clear', { method: 'POST',
      headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ day: ask.day }) });
    if (reply.ok) {
      const r = await reply.json();
      ok = true;
      text = r.cleared ? 'Deleted ' + fmtBytes(r.bytes) + ' (' + fmtLines(r.lines) + '). New lines are stored again.'
                       : 'Nothing was stored today: nothing was deleted.';
    } else if (reply.status === 409) {
      text = 'The day has changed on the server since you opened this. Nothing was deleted.';
    } else {
      text = 'Not deleted: ' + (await reply.text() || reply.status);
    }
  } catch {}
  if (capAsk !== ask) return;                 // another app is open now
  byId('dCapNo').disabled = false;
  capSay(text, ok);
  capClose();
  refresh();
});

// Download logs + images for a range as a zip.
document.getElementById('dLogDl').addEventListener('change', e => {
  const range = e.target.value;
  e.target.value = '';
  if (!range || !detailId) return;
  const a = document.createElement('a');
  a.href = '/api/logdownload/' + encodeURIComponent(detailId) + '?range=' + range;
  a.download = '';
  document.body.appendChild(a);
  a.click();
  a.remove();
});

document.getElementById('dLogFilter').addEventListener('input', applyLogFilter);

function syncImages(app) {
  const cont = document.getElementById('dImages');
  const names = Object.keys(app.images || {});
  for (const el of [...cont.children]) {
    if (!names.includes(el.dataset.name)) el.remove();
  }
  for (const n of names) {
    let fig = [...cont.children].find(el => el.dataset.name === n);
    if (!fig) {
      fig = document.createElement('figure');
      fig.dataset.name = n;
      fig.append(document.createElement('img'), document.createElement('figcaption'));
      fig.querySelector('figcaption').textContent = n;
      cont.appendChild(fig);
    }
    const s = app.images[n];
    const img = fig.querySelector('img');
    if (img.dataset.seq != s) {
      img.dataset.seq = s;
      img.src = '/api/image/' + encodeURIComponent(app.id) + '/' + encodeURIComponent(n) + '?s=' + s;
    }
  }
}

// ---- wall ----

// What the wall says about one app. state: run | hang | off | wait.
// chip: a current problem (lamp and word, also a row in Not ok);
// over: what the picture is (quiet); stat / note: the line under the name.
// also: a second lamp, for the daily log limit when chip says something else.
function appView(app) {
  const v = appState(app);
  if (!logFull(app)) return v;
  const limit = 'daily log limit (' + fmtLimit(app.log.limitBytes) + ') reached at ' + app.log.sinceText +
                ' · new log lines are not stored until ' + app.log.resetsText;
  if (v.state === 'run')
    return Object.assign(v, { chip: LOG_LIMIT, tone: 'warn', still: true,
                              problem: { what: limit, sec: Date.now() / 1000 - app.log.since } });
  v.also = LOG_LIMIT;
  if (v.problem) v.problem.what += ' · ' + limit;
  return v;
}
function appState(app) {
  const h = (app.health || {}).venue || {};
  const v = { state: 'run', chip: '', tone: '', over: '', stat: '', note: skewNote(app), problem: null };
  if (!app.reported) return Object.assign(v, { state: 'wait', over: 'Waiting', stat: 'no report yet' });
  if (app.offline) {
    v.state = 'off';
    v.over = 'Offline';
    const since = app.offlineSince ? Date.now() / 1000 - app.offlineSince : app.ageSec;
    if (app.hours === 'out') {
      const nf = app.nextFrom;
      v.stat = 'offline' + (nf ? ' · scheduled from ' + (nf.today ? nf.time : cap(nf.day) + ' ' + nf.time) : '');
      return v;
    }
    v.chip = app.hours === 'in' ? 'Offline in hours' : 'Offline';
    v.tone = 'warn';
    v.still = app.hours !== 'in';
    v.stat = app.offlineCause === 'stop' ? 'stopped ' + fmtShort(since) + ' ago' : 'last seen ' + fmtShort(since) + ' ago';
    const what = [app.offlineCause === 'stop' ? 'stopped ' + clockOf(Date.now() / 1000 - since) + ' (stop event)'
                : 'last seen ' + lastSeenStamp(app.ageSec) + (app.offlineCause === 'noStop' ? ' · no shutdown report' : '')];
    const hu = app.hoursUntil;
    if (app.hours === 'in' && hu) what.push('scheduled until ' + (hu.today ? hu.time : cap(hu.day) + ' ' + hu.time));
    if (app.hours === 'unset') what.push('no scheduled hours');
    v.problem = { what: what.join(' · '), sec: since };
    return v;
  }
  if (h.responding === false) {
    Object.assign(v, { state: 'hang', chip: 'Not responding', tone: 'bad', stat: 'not responding' });
    v.problem = { what: 'the app does not answer its health check'
                        + (h.silentSec ? ', silent for ' + fmtShort(h.silentSec) : ''), sec: h.silentSec || 0 };
    return v;
  }
  if (((h.caps || {}).screenshots) === false) v.over = 'Sends no images';
  return v;
}
function cap(s) { return s ? s[0].toUpperCase() + s.slice(1) : ''; }
function clockOf(unixSec) {
  const d = new Date(unixSec * 1000), p = n => String(n).padStart(2, '0');
  return p(d.getHours()) + ':' + p(d.getMinutes());
}

// The counters that tick every second between polls: uptime (shown while the
// app runs; offline or not responding, the line says that instead) and the
// late frame age. Uptime only goes back on a real restart: a reading a few
// seconds lower is the venue's sampling, not a restart.
// No report for this long and the uptime stops: nobody knows that the app still runs.
const QUIET_SEC = 12;
const ticks = new Map(); // app id -> { up, upAt, age, ageAt, every }
function setTicks(app, v) {
  const h = (app.health || {}).app || {}, now = Date.now();
  let t = ticks.get(app.id);
  if (!t) ticks.set(app.id, t = { up: null });
  if (v.state === 'run' && typeof h.uptimeSec === 'number') {
    const fresh = h.uptimeSec + (app.ageSec || 0);
    const shown = t.up == null ? null : t.up + (now - t.upAt) / 1000;
    if (shown == null || fresh > shown || shown - fresh > 10) { t.up = fresh; t.upAt = now; }
  } else {
    t.up = null;
  }
  t.quiet = (app.ageSec || 0) > QUIET_SEC;
  t.every = app.thumbEverySec || 0;
  if (typeof app.thumbAgeSec === 'number') { t.age = app.thumbAgeSec; t.ageAt = now; } else t.age = null;
}
function tickCard(card) {
  const t = ticks.get(card.dataset.id);
  if (!t) return;
  const now = Date.now(), run = card.dataset.state === 'run';
  card.querySelector('.up').textContent = run && t.quiet ? 'no report for ' + fmtShort(lastApps.find(a => a.id === card.dataset.id)?.ageSec) : run && t.up != null ? 'up ' + fmtUptime(t.up + (now - t.upAt) / 1000) : '';
  // The frame age appears only once it is late: more than twice the interval.
  const age = card.querySelector('.age');
  const a = t.age == null ? null : t.age + (now - t.ageAt) / 1000;
  const late = run && t.every > 0 && a != null && a > 2 * t.every;
  age.hidden = !late;
  if (late) age.textContent = 'frame ' + Math.floor(a) + ' s';
}
setInterval(() => { for (const c of document.querySelectorAll('#grid .card')) tickCard(c); }, 1000);

function newCard(app) {
  const c = el('div', 'card');
  c.id = 'app-' + app.id;
  c.dataset.id = app.id;
  // The card's markup is the <template id="cardTpl"> in index.html.
  c.append(document.getElementById('cardTpl').content.cloneNode(true));
  c.addEventListener('click', () => openDetail(app.id));
  return c;
}

function fillCard(c, app, v, anyGroup) {
  c.dataset.state = v.state;
  c.dataset.group = app.group || '';
  c.classList.toggle('off', v.state === 'off' || v.state === 'wait');
  c.querySelector('.grp').textContent = app.group || (anyGroup ? 'Ungrouped' : '');
  c.querySelector('.title').textContent = app.id;
  const badge = c.querySelector('.badge');
  badge.hidden = !(app.alerts > 0);
  if (app.alerts > 0) badge.replaceChildren(el('b', '', '⚠'), ' ' + app.alerts);
  const over = c.querySelector('.over');
  over.hidden = !v.over || (!!v.chip && v.chip !== LOG_LIMIT);   // the lamp already says it
  over.textContent = v.over;
  const flag = c.querySelector('.flag');
  flag.hidden = !v.chip;
  if (v.chip) setMark(flag, v.tone, v.chip, v.still);
  const also = c.querySelector('.also');
  also.hidden = !v.also;
  if (v.also) setMark(also, 'warn', v.also, true);
  c.querySelector('.note').textContent = [v.stat, v.note].filter(Boolean).join(' · ');
  setTicks(app, v);
  tickCard(c);
  // The thumbnail: kept while offline (drained by CSS), none from a --no-screenshots venue.
  const img = c.querySelector('img');
  if (v.over === 'Sends no images') {
    img.hidden = true;
    seq.delete(app.id);                 // reload the thumbnail if the mode is lifted
  } else if (app.thumbSeq > 0 && seq.get(app.id) !== app.thumbSeq) {
    seq.set(app.id, app.thumbSeq);
    img.src = '/api/thumb/' + encodeURIComponent(app.id) + '?s=' + app.thumbSeq;
    img.hidden = false;
  }
}

// Group order (ungrouped last), then name: the wall stays a stable map;
// the mark and Not ok carry the alarm.
function wallOrder(a, b) {
  const ka = a.group ? '1 ' + a.group.toLowerCase() : '2', kb = b.group ? '1 ' + b.group.toLowerCase() : '2';
  return ka < kb ? -1 : ka > kb ? 1 : a.id < b.id ? -1 : a.id > b.id ? 1 : 0;
}

let views = new Map();   // app id -> appView(app), from the last poll
async function refresh() {
  let apps;
  try {
    const r = await fetch('/api/apps');
    if (r.status === 401) { signedOut(); return; }
    apps = await r.json();
  } catch { return; }
  if (sharedView) {
    const same = await samePage();     // asked after the list
    if (same === false) signedOut();
    if (!same || leaving) return;      // never another's apps under "Shared view"
  }
  // Signed in again (a poll that raced a session change saw 401 first).
  document.getElementById('login').hidden = true;
  lastApps = apps;

  const grid = document.getElementById('grid');
  // Hidden apps are off the wall (still in settings), and out of every count.
  const shown = apps.filter(a => !a.hidden).sort(wallOrder);
  document.getElementById('empty').hidden = shown.length > 0;
  const anyGroup = shown.some(a => a.group);
  views = new Map();
  const order = [];
  for (const app of shown) {
    const v = appView(app);
    views.set(app.id, v);
    let c = document.getElementById('app-' + app.id);
    if (!c) c = newCard(app);
    fillCard(c, app, v, anyGroup);
    order.push(c);
  }
  // Only move cards when the order changed (a move restarts nothing, but costs a layout).
  const cur = [...grid.children];
  if (cur.length !== order.length || cur.some((c, i) => c !== order[i])) grid.replaceChildren(...order);

  renderSummary(shown);
  renderTabs(shown);
  applyTabFilter();
  renderAttention();
  renderDetail();
  loadTenant(false);
}

function renderSummary(shown) {
  const n = f => shown.filter(f).length;
  const view = a => views.get(a.id) || {};
  const notOk = n(a => view(a).problem);
  const warn = n(a => a.alerts > 0);
  const quietOff = n(a => view(a).state === 'off' && !view(a).problem);
  const waiting = n(a => !a.reported);
  const ok = n(a => view(a).state === 'run' && !view(a).problem);
  const parts = [];
  const has = f => shown.some(a => view(a).problem && f(view(a)));
  if (notOk) parts.push(mark(has(v => v.tone === 'bad') ? 'bad' : 'warn', notOk + ' not ok', !has(v => !v.still)));
  if (warn) parts.push(el('span', 'bad', '⚠ ' + warn));
  if (quietOff) parts.push(el('span', '', quietOff + ' offline'));
  if (waiting) parts.push(el('span', '', waiting + ' waiting'));
  if (shown.length) parts.push(el('span', '', ok + ' ok'));
  const sum = document.getElementById('summary'), key = parts.map(p => p.className + p.textContent).join('|');
  if (sum.dataset.key !== key) { sum.dataset.key = key; sum.replaceChildren(...parts); }
}

// ---- needs attention: pending approvals, current problems, and what
// happened since the last Clear (from each app's event list) ----

// What ended, per app, from /api/alert. Asked when the app's event count changes,
// a few apps at a time. A request that fails is sent once more; after that the
// app is asked again no sooner than PAST_RETRY_MS, and nothing is kept as answered.
const pastCache = new Map();    // app id -> { key: answered for, want, row, asking, failedAt }
const pastQueue = [];           // app ids waiting to be asked
let pastBusy = 0;
const PAST_AT_ONCE = 4, PAST_RETRY_MS = 30000;
const TROUBLE = new Set(['restart', 'down', 'alert']);
function askedRestart(e) { return e.event === 'restart' && /^remote restart requested/.test(e.text); }
function troubleLabel(e) {
  if (e.event === 'restart') return /unresponsive/.test(e.text) ? 'Hang restart' : 'Crash restart';
  return e.event === 'down' ? 'Down' : 'Alert';
}
// The server's local time "2026-12-23T22:45:54": the clock only when it is today.
function evTime(at) {
  if (!at) return '';
  const p = n => String(n).padStart(2, '0'), d = new Date();
  const today = d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate());
  return at.slice(0, 10) === today ? at.slice(11, 16) : at.slice(5, 10) + ' ' + at.slice(11, 16);
}
function loadPast(app) {
  let c = pastCache.get(app.id);
  if (!c) pastCache.set(app.id, c = { key: null, want: null, row: null, asking: false, failedAt: 0 });
  c.want = app.alerts + ':' + (app.reported ? 1 : 0);
  if (c.key === c.want || c.asking || (c.failedAt && Date.now() - c.failedAt < PAST_RETRY_MS)) return;
  c.asking = true;
  pastQueue.push(app.id);
  pumpPast();
}
function pumpPast() {
  while (pastBusy < PAST_AT_ONCE && pastQueue.length) {
    pastBusy++;
    askPast(pastQueue.shift()).finally(() => { pastBusy--; pumpPast(); });
  }
}
// The app's events, or null when the server did not give them.
async function fetchPast(id) {
  try {
    const r = await fetch('/api/alert/' + encodeURIComponent(id));
    if (!r.ok) return null;
    const j = await r.json();
    return Array.isArray(j.alerts) ? j.alerts : null;
  } catch { return null; }
}
async function askPast(id) {
  const c = pastCache.get(id);
  if (!c) return;                             // cleared while waiting
  const key = c.want;
  const evs = await fetchPast(id) || await fetchPast(id);
  if (pastCache.get(id) !== c) return;        // cleared while asking
  c.asking = false;
  if (!evs) { c.failedAt = Date.now(); return; }
  c.failedAt = 0;
  c.key = key;
  let last = -1;
  evs.forEach((e, i) => { if (TROUBLE.has(e.event) && !askedRestart(e)) last = i; });
  if (last < 0) { c.row = null; renderAttention(); return; }
  const e = evs[last], label = troubleLabel(e);
  const same = evs.filter(x => TROUBLE.has(x.event) && !askedRestart(x) && troubleLabel(x) === label).length;
  const upAfter = evs.slice(last + 1).some(x => x.event === 'up');
  c.row = { kind: '⚠ ' + label + (same > 1 ? ' ×' + same : ''),
            what: e.text + (upAfter ? ', up again' : ''), when: evTime(e.at) };
  renderAttention();
}

// One app that is not ok, as a row (for keepRows).
function attnRow({ app }) {
  const row = el('div', 'arow');
  const line = el('span', 'aline');
  const lamp = el('span', 'mark'), what = el('span', 'awhat'), time = el('span', 'atime');
  line.append(el('span', 'aname', app.id), lamp, what);
  row.append(line, time);
  row.addEventListener('click', () => openDetail(app.id));
  return { row, tick: ({ v }) => {
    setMark(lamp, v.tone, v.chip, v.still);
    setText(what, v.problem.what);
    setText(time, fmtShort(v.problem.sec));
  } };
}
// What happened since the last Clear: one short item per app, the text on hover and in the detail.
function pastItem({ app, p }) {
  const b = el('button', 'pitem');
  b.title = p.what;
  b.append(el('span', 'kind k-bad', p.kind), el('span', 'pname', app.id), el('span', 'atime', p.when));
  b.addEventListener('click', () => openDetail(app.id));
  return { row: b, tick: () => {} };
}

const attnRows = { ask: new Map(), now: new Map(), past: new Map() };
function renderAttention() {
  const shown = lastApps.filter(a => !a.hidden).sort(wallOrder);
  const asks = waitingRows();
  const pending = asks.filter(a => a.status === 'pending');
  const now = [], past = [];
  for (const app of shown) {
    const v = views.get(app.id);
    if (v && v.problem) now.push({ id: app.id, sig: '', app, v });
    if (app.alerts > 0) {
      loadPast(app);
      const p = pastCache.get(app.id).row;
      if (p) past.push({ id: app.id, sig: JSON.stringify(p), app, p });
    } else pastCache.delete(app.id);
  }
  const id = x => document.getElementById(x);
  id('attn').hidden = shown.length === 0;
  setText(id('attnAskRule'), (canDecide() ? 'Waiting for you / ' : 'Waiting for approval / ') + pending.length);
  setText(id('attnRule'), 'Not ok / ' + now.length);
  // (A request that stopped waiting under the pointer still has its row: asks, not pending.)
  id('attnAsk').hidden = !asks.length;
  id('attnBad').hidden = !now.length;
  id('attnPair').hidden = !asks.length && !now.length;
  id('attnPair').classList.toggle('one', !asks.length || !now.length);
  keepRows(id('attnApprovals'), attnRows.ask, approvalItems(asks), approvalRow);
  keepRows(id('attnNow'), attnRows.now, now, attnRow);
  id('attnEmpty').hidden = asks.length + now.length > 0;
  id('attnPast').hidden = past.length === 0;
  setText(id('attnPastRule'), 'Since last clear / ' + past.length);
  keepRows(id('attnPastRows'), attnRows.past, past, pastItem);
  holdIfMoved(id('attnApprovals'), attnRows.ask, true);
}

// ---- remote desktop links + descriptions ----
// IDs come checked from the server; they are checked again here before a
// link is made, against the same strict patterns (RemoteDesktop.h). A link
// carries the ID only: no host, key or password.
const RD_NUM = /^[0-9]{6,12}$/;
const RD_RUSTDESK_CUSTOM = /^[A-Za-z][A-Za-z0-9_-]{5,15}$/;
const RD_ANYDESK_ALIAS = /^[A-Za-z0-9][A-Za-z0-9._-]{0,47}@[A-Za-z0-9][A-Za-z0-9-]{0,31}$/;
const RD_NAMES = { 'rustdesk': 'RustDesk', 'anydesk': 'AnyDesk', 'teamviewer': 'TeamViewer',
                   'chrome-remote-desktop': 'Chrome Remote Desktop' };

function rdIdOk(tool, id) {
  if (typeof id !== 'string') return false;
  if (tool === 'rustdesk') return RD_NUM.test(id) || RD_RUSTDESK_CUSTOM.test(id);
  if (tool === 'anydesk' || tool === 'teamviewer') return RD_NUM.test(id);
  return false;
}

// Clipboard: the async API needs https or localhost; a plain-http dashboard
// falls back to a hidden textarea + execCommand.
async function copyText(text, btn) {
  let ok = false;
  try { await navigator.clipboard.writeText(text); ok = true; } catch {}
  if (!ok) {
    const ta = document.createElement('textarea');
    ta.value = text; ta.style.position = 'fixed'; ta.style.opacity = '0';
    document.body.appendChild(ta); ta.select();
    try { ok = document.execCommand('copy'); } catch {}
    ta.remove();
  }
  const label = btn.dataset.label || btn.textContent;
  btn.dataset.label = label;
  btn.textContent = ok ? 'copied' : 'copy failed';
  setTimeout(() => { btn.textContent = label; }, 1500);
}

function rdButton(label, text) {
  const b = document.createElement('button');
  b.className = 'miniBtn'; b.textContent = label;
  b.addEventListener('click', () => copyText(text, b));
  return b;
}

function rdLink(label, href, newTab) {
  const a = document.createElement('a');
  a.className = 'miniBtn rdOpen'; a.textContent = label; a.href = href;
  if (newTab) { a.target = '_blank'; a.rel = 'noopener noreferrer'; }
  return a;
}

function rdSpan(cls, text) {
  const s = document.createElement('span');
  s.className = cls; s.textContent = text;
  return s;
}

function rdRow(t) {
  const row = document.createElement('div');
  row.className = 'rdRow'; row.dataset.tool = t.tool;
  row.append(rdSpan('rdName', named(RD_NAMES, t.tool)));
  if (myRole === 'viewer') {
    row.append(rdSpan('rdNote', 'installed'));
    return row;
  }
  const id = rdIdOk(t.tool, t.id) ? t.id : '';
  const alias = t.tool === 'anydesk' && RD_ANYDESK_ALIAS.test(t.alias || '') ? t.alias : '';
  if (t.tool === 'chrome-remote-desktop') {
    row.append(rdSpan('rdNote', 'installed (no ID). The page lists this PC only if it is registered to the Google account you sign in with.'),
               rdLink('Open Chrome Remote Desktop', 'https://remotedesktop.google.com/access', true));
  } else if (!id && !alias) {
    row.append(rdSpan('rdNote', 'installed, ID unknown'));
  } else {
    if (id) row.append(Object.assign(document.createElement('code'), {className: 'rdId', textContent: id}),
                       rdButton('Copy ID', id));
    if (alias) row.append(Object.assign(document.createElement('code'), {className: 'rdAlias', textContent: alias}),
                          rdButton('Copy alias', alias));
    if (t.tool === 'rustdesk') row.append(rdLink('Open in RustDesk', 'rustdesk://' + id));
    if (t.tool === 'anydesk') row.append(rdLink('Open in AnyDesk', 'anydesk:' + (id || alias)));
  }
  if (t.version) row.append(rdSpan('rdNote', 'version ' + t.version));
  if (t.tool === 'rustdesk' && t.config) {
    const server = t.server || '';
    if (!server || /(^|\.)rustdesk\.com(:\d+)?$/i.test(server)) {
      row.append(rdSpan('rdNote', 'public server (RustDesk describes it as for testing)'));
    } else {
      row.append(rdSpan('rdNote', 'server ' + server));
      const api = t.apiServer || '';
      if (!api) row.append(rdSpan('rdWarn', 'api-server is not set: RustDesk then talks plain http to port 21114 of the server host. Set api-server explicitly at the venue.'));
      else if (/^http:\/\//i.test(api)) row.append(rdSpan('rdWarn', 'api-server uses plain http:// (' + api + ')'));
    }
  }
  return row;
}

let rdShown = null;   // JSON of what the box shows (no rebuild while unchanged)
function renderRd(app) {
  const list = Array.isArray(app.remoteDesktop) ? app.remoteDesktop : [];
  document.getElementById('dRdWrap').hidden = list.length === 0;
  document.getElementById('dRdTip').hidden = myRole === 'viewer';
  const key = JSON.stringify([app.id, myRole, list]);
  if (key === rdShown) return;
  rdShown = key;
  document.getElementById('dRd').replaceChildren(...list.map(rdRow));
}

// One editor for both descriptions: p = element id prefix ('dDesc' / 'tenant').
const descEditing = new Map();   // 'dDesc' / 'tenant' -> its editor is open
function descShow(p, text, canEdit) {
  const t = document.getElementById(p === 'dDesc' ? 'dDescText' : 'tenantText');
  t.textContent = text || (canEdit ? 'No description yet.' : '');
  t.classList.toggle('empty', !text);
  document.getElementById(p === 'dDesc' ? 'dDescEdit' : 'tenantEdit').hidden = !canEdit || !!descEditing.get(p);
}
function descOpen(p, text) {
  descEditing.set(p, true);
  const inp = document.getElementById(p + 'Input');
  inp.value = text || '';
  document.getElementById(p + 'Form').hidden = false;
  document.getElementById(p === 'dDesc' ? 'dDescText' : 'tenantText').hidden = true;
  document.getElementById(p + 'Err').textContent = '';
  document.getElementById(p === 'dDesc' ? 'dDescEdit' : 'tenantEdit').hidden = true;
  descCount(p);
  inp.focus();
}
function descClose(p) {
  descEditing.set(p, false);
  document.getElementById(p + 'Form').hidden = true;
  document.getElementById(p === 'dDesc' ? 'dDescText' : 'tenantText').hidden = false;
}
function descCount(p) {
  const n = [...document.getElementById(p + 'Input').value].length;
  document.getElementById(p + 'Count').textContent = n + ' / 2000';
}
const DESC_PLACEHOLDER = 'Where it is installed, who to call at the venue, which remote desktop tool it uses...';
for (const p of ['dDesc', 'tenant']) {
  const inp = document.getElementById(p + 'Input');
  inp.placeholder = DESC_PLACEHOLDER;
  inp.addEventListener('input', () => descCount(p));
  document.getElementById(p + 'Cancel').addEventListener('click', () => {
    descClose(p);
    if (p === 'dDesc') renderDetail(); else renderTenant();
  });
}

const canEditDesc = () => myRole !== 'viewer';
function renderDesc(app) {
  const canEdit = canEditDesc();
  document.getElementById('dDescWrap').hidden = !app.description && !canEdit;
  if (!descEditing.get('dDesc')) descShow('dDesc', app.description || '', canEdit);
}
document.getElementById('dDescEdit').addEventListener('click', () => {
  const app = lastApps.find(a => a.id === detailId);
  if (app) descOpen('dDesc', app.description);
});
document.getElementById('dDescSave').addEventListener('click', async () => {
  const id = detailId, text = document.getElementById('dDescInput').value;
  const r = await fetch('/api/app/description', { method: 'POST',
    headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ app: id, text }) });
  if (!r.ok) { document.getElementById('dDescErr').textContent = await r.text() || ('HTTP ' + r.status); return; }
  const app = lastApps.find(a => a.id === id);
  if (app) app.description = text.replace(/\r/g, '');
  descClose('dDesc');
  renderDetail();
});

let tenant = { description: '' }, tenantAt = 0;
function renderTenant() {
  const canEdit = canEditDesc();
  document.getElementById('tenantWrap').hidden = !tenant.description && !canEdit;
  if (!descEditing.get('tenant')) descShow('tenant', tenant.description, canEdit);
  document.getElementById('tenantMeta').textContent = tenant.editedBy
    ? 'edited by ' + tenant.editedBy + ' at ' + (tenant.editedAt || '').replace('T', ' ') : '';
}
async function loadTenant(force) {
  if (!force && Date.now() - tenantAt < 30000) return;
  tenantAt = Date.now();
  try {
    const r = await fetch('/api/tenant');
    if (!r.ok) return;
    tenant = await r.json();
  } catch { return; }
  renderTenant();
}
document.getElementById('tenantEdit').addEventListener('click', () => descOpen('tenant', tenant.description));
document.getElementById('tenantSave').addEventListener('click', async () => {
  const text = document.getElementById('tenantInput').value;
  const r = await fetch('/api/tenant/description', { method: 'POST',
    headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ text }) });
  if (!r.ok) { document.getElementById('tenantErr').textContent = await r.text() || ('HTTP ' + r.status); return; }
  descClose('tenant');
  loadTenant(true);
});

// ---- wall tabs (client-side group filter, selection persisted) ----

let activeTab = localStorage.getItem('abTab') || 'all';

function groupsPresent(apps) {
  const set = new Set();
  let ungrouped = false;
  for (const a of apps) { if (a.group) set.add(a.group); else ungrouped = true; }
  return { groups: [...set].sort(), ungrouped };
}

// Tabs appear only when at least one group exists; "Ungrouped" only when the
// wall mixes grouped and ungrouped apps.
function renderTabs(apps) {
  const bar = document.getElementById('tabs');
  const { groups, ungrouped } = groupsPresent(apps);
  document.getElementById('appsRule').textContent = 'Apps / ' + apps.length;
  if (groups.length === 0) { bar.hidden = true; bar.replaceChildren(); return; }
  const count = name => name === 'all' ? apps.length
    : apps.filter(a => name === 'ungrouped' ? !a.group : a.group === name).length;
  const names = ['all', ...groups];
  if (ungrouped) names.push('ungrouped');
  if (!names.includes(activeTab)) activeTab = 'all';
  const key = JSON.stringify(names.map(n => [n, count(n)])) + activeTab;
  bar.hidden = false;
  if (bar.dataset.key === key) return;
  bar.dataset.key = key;
  bar.replaceChildren(...names.map(name => {
    const b = el('button', name === activeTab ? 'on' : '');
    const t = el('span', '', name === 'all' ? 'All' : name === 'ungrouped' ? 'Ungrouped' : name);
    t.append(el('i', '', String(count(name))));
    b.append(t);
    b.addEventListener('click', () => {
      activeTab = name;
      localStorage.setItem('abTab', name);
      renderTabs(lastApps.filter(a => !a.hidden));
      applyTabFilter();
    });
    return b;
  }));
}

function applyTabFilter() {
  for (const c of document.querySelectorAll('#grid .card')) {
    const g = c.dataset.group || '';
    const show = activeTab === 'all'
      || (activeTab === 'ungrouped' ? g === '' : g === activeTab);
    c.hidden = !show;
  }
}

// ---- settings page (admin only except AI clients; the server enforces rank 3
// regardless) ----

function byId(id) { return document.getElementById(id); }
function stCell(text) { const e = document.createElement('td'); e.textContent = text; return e; }
function stMsg(cols, msg) {
  const tr = document.createElement('tr');
  const c = document.createElement('td');
  c.colSpan = cols; c.textContent = msg; c.style.color = cssVar('--subtle');
  tr.appendChild(c);
  return tr;
}
function stReveal(id, text) { const el = byId(id); el.textContent = text; el.hidden = false; }
async function stPost(path, body) {
  return fetch(path, { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body) });
}

byId('gearBtn').addEventListener('click', openSettings);
byId('sClose').addEventListener('click', () => byId('settings').hidden = true);
byId('settings').addEventListener('click', e => {
  if (e.target === byId('settings')) byId('settings').hidden = true;
});
document.addEventListener('keydown', e => {
  if (e.key === 'Escape') byId('settings').hidden = true;
});

function showSettingsPane(pane) {
  for (const t of document.querySelectorAll('.sTab'))
    t.classList.toggle('active', t.dataset.pane === pane);
  for (const id of ['pApps', 'pOps', 'pNotify', 'pAi']) byId(id).hidden = (id !== pane);
}
for (const t of document.querySelectorAll('.sTab'))
  t.addEventListener('click', () => showSettingsPane(t.dataset.pane));

async function openSettings() {
  byId('settings').hidden = false;
  byId('sOpToken').hidden = true;
  byId('sPairOut').hidden = true;
  byId('sShareOut').hidden = true;
  byId('sSinkOut').hidden = true;
  loadSettingsAi();
  showSettingsPane(settingsAdmin ? 'pApps' : 'pAi');
  if (!settingsAdmin) return;
  loadSettingsApps();
  loadSettingsOps();
  loadSettingsShares();
  loadSettingsSinks();
}

// ---- Notify tab: fleet-wide webhook sinks (config/notify.json) --------------------
// Rows are edited in place; Save all posts the whole array and re-arms the
// notifier. Test fires the ROW AS EDITED (not as saved) so a URL can be
// verified before committing.
let sinkRows = [];   // plain config objects backing the table

// The working copy is saved per row: any edit marks the row dirty and reveals
// a Save button beside Test; deletes confirm and persist immediately. "Save
// all" only appears while something is dirty.
function markSinkDirty(cfg) { cfg._dirty = true; renderSinkButtons(); }

function cleanSinkRows() {
  return sinkRows.map(c => { const o = { ...c }; delete o._dirty; return o; });
}

async function saveSinks(note) {
  const out = byId('sSinkOut');
  out.hidden = false;
  try {
    const r = await (await stPost('/api/admin/sinks', cleanSinkRows())).json();
    sinkRows.forEach(c => delete c._dirty);
    out.textContent = (note || 'saved') + ' — ' + r.armed + ' sink(s) armed';
    renderSinkRows();
  } catch {
    out.textContent = 'save failed';
  }
}

function sinkRowEl(cfg, idx) {
  const tr = document.createElement('tr');
  const presets = ['slack', 'discord', 'ntfy', 'uptime-kuma', ''];
  const sel = document.createElement('select');
  sel.style.width = '100%';   // fit the cell: an overflowing select makes the
                              // td paint its text-overflow ellipsis as a stray dot
  sel.replaceChildren(...presets.map(p =>
    new Option(p === '' ? 'generic' : p, p, false, (cfg.preset || '') === p)));
  sel.addEventListener('change', () => {
    cfg.preset = sel.value;
    if (cfg.preset) delete cfg.body;   // a stale body would override the preset
    cfg._dirty = true;
    renderSinkRows();
  });
  const url = Object.assign(document.createElement('input'),
                            {value: cfg.url || '', placeholder: 'https://hooks...'});
  url.style.width = '95%';
  url.addEventListener('input', () => { cfg.url = url.value.trim(); markSinkDirty(cfg); });
  const ev = Object.assign(document.createElement('input'),
                           {value: (cfg.events || []).join(','), placeholder: 'all'});
  ev.style.width = '90%';
  ev.addEventListener('input', () => {
    cfg.events = ev.value.split(',').map(s => s.trim()).filter(Boolean);
    if (!cfg.events.length) delete cfg.events;
    markSinkDirty(cfg);
  });
  const sc = Object.assign(document.createElement('input'),
                           {value: (cfg.scope || []).join(','), placeholder: 'all apps'});
  sc.style.width = '90%';
  sc.addEventListener('input', () => {
    cfg.scope = sc.value.split(',').map(s => s.trim()).filter(Boolean);
    if (!cfg.scope.length) delete cfg.scope;
    markSinkDirty(cfg);
  });
  const save = Object.assign(document.createElement('button'),
                             {className: 'sBtn sinkSave', textContent: 'Save'});
  save.hidden = !cfg._dirty;
  save.addEventListener('click', () => saveSinks());
  const test = Object.assign(document.createElement('button'),
                             {className: 'sBtn', textContent: 'Test'});
  test.addEventListener('click', async () => {
    test.disabled = true; test.textContent = '...';
    let r;
    try { r = await (await stPost('/api/admin/sinks/test', cfg)).json(); }
    catch { r = { ok: false, error: 'request failed' }; }
    test.disabled = false; test.textContent = 'Test';
    const out = byId('sSinkOut');
    out.hidden = false;
    out.textContent = r.ok ? 'test delivered (' + (r.status || '?') + ')'
                           : 'test FAILED: ' + (r.error || 'unknown');
  });
  const del = Object.assign(document.createElement('button'),
                            {className: 'sXBtn', title: 'remove this notification'});
  del.addEventListener('click', () => {
    const what = (cfg.preset || 'generic') + (cfg.url ? ' → ' + cfg.url : '');
    if (!confirm('Remove this notification?\n' + what)) return;
    sinkRows.splice(idx, 1);
    saveSinks('removed');   // deletes persist immediately
  });
  for (const el of [sel, url, ev, sc]) {
    const td = document.createElement('td');
    td.appendChild(el);
    tr.appendChild(td);
  }
  const acts = document.createElement('td');
  acts.className = 'acts';
  acts.append(save, test, del);
  tr.appendChild(acts);
  return tr;
}

// Re-sync only the per-row Save buttons + "Save all" visibility (cheap; the
// full renderSinkRows would drop input focus mid-typing).
function renderSinkButtons() {
  const rows = byId('sSinks').querySelectorAll('tr');
  let i = 0;
  for (const cfg of sinkRows) {
    const btn = rows[i] && rows[i].querySelector('.sinkSave');
    if (btn) btn.hidden = !cfg._dirty;
    i += cfg.preset ? 1 : 2;   // generic rows have a body sub-row
  }
  byId('sSinkSave').hidden = !sinkRows.some(c => c._dirty);
}

// A generic sink gets a second row: the JSON body template with the four
// placeholders. Presets keep their body to themselves (that's the point).
function sinkBodyRowEl(cfg) {
  const tr = document.createElement('tr');
  const td = document.createElement('td');
  td.colSpan = 5;
  const body = Object.assign(document.createElement('input'), {
    value: cfg.body || '',
    placeholder: '{"app":"{{app}}","event":"{{event}}","msg":"{{msg}}","time":"{{time}}"}  (blank = this default)',
  });
  body.style.width = '97%';
  body.style.font = '11px ' + cssVar('--mono');
  body.addEventListener('input', () => {
    cfg.body = body.value.trim();
    if (!cfg.body) delete cfg.body;
    markSinkDirty(cfg);
  });
  td.appendChild(body);
  tr.appendChild(td);
  return tr;
}

function renderSinkRows() {
  const tb = byId('sSinks');
  if (!sinkRows.length) {
    tb.replaceChildren(stMsg(5, 'no notifications yet — Add one and Test it'));
    byId('sSinkSave').hidden = true;
    return;
  }
  tb.replaceChildren(...sinkRows.flatMap((cfg, i) => {
    const rows = [sinkRowEl(cfg, i)];
    if (!cfg.preset) rows.push(sinkBodyRowEl(cfg));
    return rows;
  }));
  byId('sSinkSave').hidden = !sinkRows.some(c => c._dirty);
}

async function loadSettingsSinks() {
  try { sinkRows = await (await fetch('/api/admin/sinks')).json(); } catch { sinkRows = []; }
  if (!Array.isArray(sinkRows)) sinkRows = [];
  renderSinkRows();
}

byId('sSinkAdd').addEventListener('click', () => {
  sinkRows.push({ preset: 'slack', url: '', _dirty: true });
  renderSinkRows();
});

byId('sSinkSave').addEventListener('click', () => saveSinks());


// One "Apps" table over every app-id this server knows: the union of apps
// that have reported and app-ids that hold an agent token (an app can be
// provisioned before it first connects). Each row carries its group and its
// token status — "app" and "agent token" are the same identity, so they live
// together instead of in two mismatched sections.
async function loadSettingsApps() {
  const tb = byId('sApps');
  let apps, agents;
  try {
    const a = await fetch('/api/apps');
    if (!a.ok) throw new Error();
    apps = await a.json();
    const g = await fetch('/api/admin/agents');
    if (!g.ok) throw new Error();
    agents = await g.json();
  } catch {
    tb.replaceChildren(stMsg(4, 'could not load the apps')); return;
  }
  const byIdMap = new Map();
  for (const a of apps) byIdMap.set(a.id, { id: a.id, group: a.group || '', hash: null, hidden: !!a.hidden });
  for (const g of agents) {
    const e = byIdMap.get(g.id) || { id: g.id, group: '', hash: null };
    e.hash = g.hashPrefix || '';
    byIdMap.set(g.id, e);
  }
  const rows = [...byIdMap.values()].sort((x, y) => x.id < y.id ? -1 : 1);
  if (!rows.length) { tb.replaceChildren(stMsg(4, 'no apps yet — mint a pairing code below')); return; }
  tb.replaceChildren(...rows.map(a => {
    const tr = document.createElement('tr');
    // group cell: input + Save
    const inp = document.createElement('input');
    inp.value = a.group; inp.placeholder = 'ungrouped'; inp.style.width = '60%';
    const save = document.createElement('button');
    save.className = 'sBtn'; save.textContent = 'Save'; save.style.marginLeft = '4px';
    save.addEventListener('click', async () => {
      await stPost('/api/admin/group', { app: a.id, group: inp.value.trim() });
      save.textContent = 'Saved'; setTimeout(() => save.textContent = 'Save', 1200);
    });
    const tdG = document.createElement('td'); tdG.append(inp, save);
    // token cell
    const tdT = stCell(a.hash === null ? 'none' : a.hash + '...');
    if (a.hash === null) tdT.style.color = cssVar('--subtle');
    // actions
    const pc = document.createElement('button');
    pc.className = 'sBtn'; pc.textContent = 'Pairing code';
    pc.addEventListener('click', () => mintPairCode(a.id));
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(pc);
    // Hide/Show on the wall (restorable, not a delete).
    const hb = document.createElement('button');
    hb.className = 'sBtn'; hb.textContent = a.hidden ? 'Show' : 'Hide';
    hb.addEventListener('click', async () => {
      await stPost('/api/admin/app/hide', { app: a.id, hidden: !a.hidden });
      loadSettingsApps();
    });
    tdX.append(hb);
    if (a.hash !== null) {
      const rv = document.createElement('button');
      rv.className = 'sXBtn'; rv.title = 'Revoke this token';
      rv.addEventListener('click', async () => {
        if (!confirm('Revoke the token for "' + a.id + '"? It stops authenticating on its next push.')) return;
        if (await postFrom(rv, '/api/admin/agent/revoke', 'revoke failed', { id: a.id }, true)) loadSettingsApps();
      });
      tdX.append(rv);
    }
    if (a.hidden) tr.style.opacity = '.5';   // hidden from the wall
    tr.append(stCell(a.id), tdG, tdT, tdX);
    return tr;
  }));
}

async function loadSettingsOps() {
  const tb = byId('sOps');
  let ops;
  try {
    const r = await fetch('/api/admin/operators');
    if (!r.ok) throw new Error();
    ops = await r.json();
  } catch {
    tb.replaceChildren(stMsg(5, 'could not load the operators')); return;
  }
  if (!ops.length) {
    let open = false;
    try {
      const r = await fetch('/api/me');
      if (r.status === 200) open = (await r.json()).open === true;
      else if (r.status !== 401) throw new Error();
    } catch {
      tb.replaceChildren(stMsg(5, 'could not load the operators')); return;
    }
    tb.replaceChildren(stMsg(5, open ? 'open mode — no operators registered'
      : 'no operator is left: create one on the server with anchorbolt-server token operator new'));
    return;
  }
  tb.replaceChildren(...ops.map(o => {
    const tr = document.createElement('tr');
    const si = document.createElement('input');
    si.value = (o.scope || []).join(','); si.placeholder = o.scopeInvalid ? 'invalid - no apps' : 'all'; si.style.width = '62%';
    const sset = document.createElement('button');
    sset.className = 'sBtn'; sset.textContent = 'Set'; sset.style.marginLeft = '6px';
    sset.addEventListener('click', async () => {
      const r = await stPost('/api/admin/operator/scope', { name: o.name, scope: si.value.trim() });
      if (!r.ok) { alert('error: ' + (await r.text())); return; }
      si.placeholder = 'all';
      sset.textContent = 'Set!'; setTimeout(() => sset.textContent = 'Set', 1200);
    });
    // Plain cell (not .acts): the input starts at the column's left edge, in
    // line with the SCOPE header and the tfoot's new-entry field.
    const tdS = document.createElement('td'); tdS.append(si, sset);
    const lc = document.createElement('button');
    lc.className = 'sBtn'; lc.textContent = 'Login code';
    lc.addEventListener('click', async () => {
      const r = await stPost('/api/admin/login-code', { name: o.name });
      if (r.ok) { const j = await r.json();
        stReveal('sOpToken', 'login code for ' + o.name + ': ' + j.code + '  (valid 10 min)'); }
    });
    const rv = document.createElement('button');
    rv.className = 'sXBtn'; rv.title = 'Revoke this operator';
    rv.addEventListener('click', async () => {
      if (!confirm('Revoke operator "' + o.name + '"? Their sessions die immediately.')) return;
      const r = await stPost('/api/admin/operator/revoke', { name: o.name });
      if (!r.ok) alert('error: ' + (await r.text()));
      loadSettingsOps();
    });
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(lc, rv);
    tr.append(stCell(o.name), stCell(o.role), tdS, stCell(o.created || ''), tdX);
    return tr;
  }));
}

byId('sOpAdd').addEventListener('click', async () => {
  const name = byId('sOpName').value.trim();
  if (!name) return;
  const r = await stPost('/api/admin/operator/new',
    { name, role: byId('sOpRole').value, scope: byId('sOpScope').value.trim() });
  if (r.ok) {
    const j = await r.json();
    stReveal('sOpToken', 'token for ' + j.name + ' (shown ONCE — copy it now):\n' + j.token +
      (j.warning ? '\n\nwarning: ' + j.warning : '') +
      (j.disconnected ? '\nAI clients disconnected: ' + j.disconnected : ''));
    if (j.signedIn) byId('login').hidden = true;   // this browser holds the new session
    byId('sOpName').value = ''; byId('sOpScope').value = '';
    loadSettingsOps();
  } else {
    stReveal('sOpToken', 'error: ' + (await r.text()));
  }
});

function fmtShareExpiry(exp) {
  return exp ? new Date(exp * 1000).toISOString().slice(0, 10) : 'never';
}
async function loadSettingsShares() {
  const tb = byId('sShares');
  let shares;
  try {
    const r = await fetch('/api/admin/shares');
    if (!r.ok) throw new Error();
    shares = await r.json();
  } catch {
    tb.replaceChildren(stMsg(4, 'could not load the share links')); return;
  }
  if (!shares.length) { tb.replaceChildren(stMsg(4, 'no share links yet')); return; }
  tb.replaceChildren(...shares.map(s => {
    const tr = document.createElement('tr');
    const rv = document.createElement('button');
    rv.className = 'sXBtn'; rv.title = 'Revoke this share link';
    rv.addEventListener('click', async () => {
      if (!confirm('Revoke this share link? It stops working immediately.')) return;
      if (await postFrom(rv, '/api/admin/share/revoke', 'revoke failed', { id: s.id }, true)) loadSettingsShares();
    });
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(rv);
    tr.append(stCell(s.scopeInvalid ? 'invalid - no apps' : (s.scope || []).join(', ') || 'all'),
              stCell(fmtShareExpiry(s.expires)), stCell(s.created || ''), tdX);
    return tr;
  }));
}

async function loadSettingsAi() {
  const tb = byId('sAi');
  let j = null;
  try { const r = await fetch('/api/ai-clients'); if (r.ok) j = await r.json(); } catch {}
  if (!j) { tb.replaceChildren(stMsg(7, 'could not read the list')); return; }
  byId('sAiHow').hidden = !j.offered;
  byId('sAiOpen').hidden = j.offered || j.reason !== 'open';
  byId('sAiNo').hidden = j.offered || j.reason === 'open';
  if (j.offered) byId('sAiCmd').textContent = 'claude mcp add --transport http anchorbolt ' + j.mcpUrl;
  if (!j.clients.length) { tb.replaceChildren(stMsg(7, 'no AI clients connected')); return; }
  const ago = t => fmtAgo(Math.max(0, Math.floor(Date.now() / 1000) - t)) + ' ago';
  const cell = (text, label) => {
    const td = stCell(text); td.title = text;
    if (label) td.dataset.label = label;   // shown at phone width only
    return td;
  };
  tb.replaceChildren(...j.clients.map(c => {
    const tr = document.createElement('tr');
    const rv = document.createElement('button');
    rv.className = 'sXBtn'; rv.title = 'Revoke this AI client';
    rv.addEventListener('click', async () => {
      if (!confirm('Revoke "' + c.client + '" of ' + c.operator + '? It stops working immediately.')) return;
      const r = await stPost('/api/ai-clients/revoke', { id: c.id });
      if (!r.ok) alert('error: ' + (await r.text()));
      loadSettingsAi();
    });
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(rv);
    tr.append(cell(c.client), cell(c.redirectHost, 'goes to'), cell(c.operator, 'operator'),
              cell(c.access === 'operate' ? 'read, operate' : 'read only', 'access'),
              cell(ago(c.created), 'added'), cell(ago(c.lastUsed), 'used'), tdX);
    return tr;
  }));
}

byId('sShareAdd').addEventListener('click', async () => {
  const r = await stPost('/api/admin/share/new',
    { scope: byId('sShareScope').value.trim(), days: parseInt(byId('sShareDays').value, 10) || 0 });
  if (r.ok) {
    const j = await r.json();
    stReveal('sShareOut', 'share link (copy & send — grants read-only access to the scope):\n'
             + location.origin + '/?share=' + j.token);
    byId('sShareScope').value = ''; byId('sShareDays').value = '';
    loadSettingsShares();
  } else {
    stReveal('sShareOut', 'error: ' + (await r.text()));
  }
});

async function mintPairCode(app) {
  const r = await stPost('/api/admin/pair-code', { app });
  if (r.ok) {
    const j = await r.json();
    stReveal('sPairOut', 'pairing code for ' + app + ': ' + j.code + '  (valid 10 min)\n'
      + 'on the app machine: anchorbolt start --pair ' + j.code + ' --server <this server url>');
    loadSettingsApps();   // a code provisions the app-id — show it in the table
  } else {
    stReveal('sPairOut', 'error: ' + (await r.text()));
  }
}

byId('sPairBtn').addEventListener('click', () => {
  const app = byId('sPairApp').value.trim();
  if (app) { mintPairCode(app); byId('sPairApp').value = ''; }
});
