// The E2E Worker: served and started only with serve --e2e-preview, a
// preview (docs/ARCHITECTURE.md "E2E preview: the Worker"). For now it holds
// no key; it answers one message, 'selftest', with the known-answer test of
// the E2E core run here: {selftest: 'pass' | 'fail', checks, failed, modes}.
//
// A classic worker, not a module: noble-pqc.js, e2e.js and tests.js are
// classic scripts that leave their API in a global (E2E_PQC, E2E, T), which
// a module import would keep to itself. They come from this server by the
// paths the build wrote here (server/embed-dashboard.cmake).
//
// This file's own response carries the Worker's CSP (Serve.cpp,
// kE2eWorkerCsp), not the page's: scripts and fetch() from this server only,
// nothing else, and Trusted Types, so importScripts() takes only what the
// one allowed policy below makes.
'use strict';
(function () {
  const SCRIPTS = ['{{asset:noble-pqc.js}}', '{{asset:e2e.js}}', '{{asset:tests.js}}'];
  // The vectors scripts/dev/e2e-smoke.sh runs too: the suite as a whole, and
  // HPKE with KEM 0x647a.
  const SUITE = '{{asset:e2e-vectors.json}}';
  const HPKE_PQ = '{{asset:hpke-pq-vectors.json}}';

  // The name is the one the Worker's CSP allows (trusted-types).
  const policy = self.trustedTypes && trustedTypes.createPolicy('anchorbolt-e2e-import', {
    createScriptURL: (u) => {
      if (SCRIPTS.includes(u)) return u;
      throw new TypeError('not a script of the E2E Worker: ' + u);
    },
  });
  importScripts(...SCRIPTS.map((u) => (policy ? policy.createScriptURL(u) : u)));

  const json = async (url) => {
    const r = await fetch(url);
    if (!r.ok) throw new Error(url + ': HTTP ' + r.status);
    return r.json();
  };

  // Both implementations of the post-quantum halves the browser has
  // ('native' WebCrypto, 'js' noble-pqc.js), as the smoke runs them.
  async function selftest() {
    const [suite, hpkePq] = await Promise.all([json(SUITE), json(HPKE_PQ)]);
    let checks = 0, failed = 0;
    const modes = [];
    try {
      for (const mode of ['native', 'js']) {
        if (!await T.use(mode)) continue;
        modes.push(mode);
        for (const r of [await T.runSuiteVectors(suite), await T.runVectors(hpkePq)]) {
          checks += r.checks;
          failed += r.failures.length;
        }
      }
    } finally {
      E2E.pqc.use(null);
    }
    return { selftest: checks > 0 && failed === 0 ? 'pass' : 'fail', checks, failed, modes };
  }

  self.onmessage = (e) => {
    if (e.data !== 'selftest') return;
    selftest().then((r) => postMessage(r),
      (err) => postMessage({ selftest: 'fail', checks: 0, failed: 1, modes: [], error: String((err && err.message) || err) }));
  };
})();
