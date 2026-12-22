// serve --e2e-preview only (docs/ARCHITECTURE.md "E2E preview: the Worker"):
// serve adds this script to the dashboard after dashboard.js. It starts the
// E2E Worker (e2e-worker.js), asks for its known-answer test and puts the
// answer on the page's root element, nothing on screen:
//   <html data-e2e-selftest="pass 364/364 native,js">
// ("running" while it runs; "fail ..." with what failed.)
//
// Trusted Types: new Worker() takes a TrustedScriptURL. The page's CSP allows
// one policy, this one (trusted-types anchorbolt-e2e-worker), and it makes
// one URL: the Worker's path, as the build wrote it here. Any other throws.
(function () {
  'use strict';
  const WORKER = '{{asset:e2e-worker.js}}';
  const root = document.documentElement;
  const say = (text) => { root.dataset.e2eSelftest = text; };
  try {
    const policy = self.trustedTypes && trustedTypes.createPolicy('anchorbolt-e2e-worker', {
      createScriptURL: (u) => {
        if (u === WORKER) return u;
        throw new TypeError('not the E2E Worker: ' + u);
      },
    });
    const worker = new Worker(policy ? policy.createScriptURL(WORKER) : WORKER, { name: 'anchorbolt-e2e' });
    say('running');
    worker.onmessage = (e) => {
      const r = e.data;
      if (!r || typeof r.selftest !== 'string') return;
      say(`${r.selftest} ${r.checks - r.failed}/${r.checks} ${r.modes.join(',')}` + (r.error ? ' ' + r.error : ''));
    };
    worker.onerror = (e) => say('fail worker: ' + (e.message || 'did not start'));
    worker.postMessage('selftest');
  } catch (e) {
    say('fail ' + e.message);
  }
})();
