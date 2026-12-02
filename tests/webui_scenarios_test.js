'use strict';

// Renders the shipped WebUI script against every dev-server scenario
// (tools/webui_fixtures, resolved by tools/webui_dev.py and passed in as a
// JSON file of {name: {status, wifi, ota}}) and checks the invariants every
// state must keep: the Glance renderer does not throw, the Details view does
// not fall into its error banner, every Glance tile shows something, and no
// element shows "undefined" or "NaN".
//
//   node tests/webui_scenarios_test.js resolved-scenarios.json

const assert = require('node:assert/strict');
const fs = require('node:fs');
const {BrowserHarness, drainMicrotasks} = require('./webui_browser_test.js');

const GLANCE_TILES = ['g_bat', 'g_chg', 'g_cell', 'g_tel', 'g_gps', 'g_gw'];

async function renderScenario(payloads) {
  const harness = new BrowserHarness();
  await drainMicrotasks();
  await harness.resolve('/api/status', payloads.status);
  await harness.resolve('/api/wifi', payloads.wifi);
  await harness.resolve('/api/ota', payloads.ota);

  // renderGlance() swallows exceptions so a Glance bug cannot break the
  // Details view; call the unguarded version so a throw fails the test.
  harness.evaluate('renderGlanceUnsafe()');
  assert.equal(harness.evaluate('lastGlanceErrors.map(e => e[0] + ": " + e[1].stack).join("\\n")'), '',
    'a glance card threw');

  const banner = harness.element('status_error');
  assert.notEqual(banner.style.display, 'block',
    'Details view hit its error path: ' + banner.textContent);
  for (const id of GLANCE_TILES) {
    assert.ok(harness.element(id + '_big').textContent, id + ' has no headline');
    assert.match(harness.element(id).className, /lvl-(ok|warn|bad)/, id + ' has no level');
  }
  assert.ok(harness.element('g_alerts').innerHTML, 'alert list is empty');
  for (const [id, el] of harness.elements) {
    for (const field of ['textContent', 'innerHTML']) {
      assert.doesNotMatch(String(el[field]), /\bundefined\b|\bNaN\b/,
        `#${id}.${field} = ${JSON.stringify(el[field])}`);
    }
  }
}

(async () => {
  const scenarios = JSON.parse(fs.readFileSync(process.argv[2], 'utf8'));
  let failures = 0;
  for (const [name, payloads] of Object.entries(scenarios)) {
    try {
      await renderScenario(payloads);
      process.stdout.write(`ok - scenario ${name}\n`);
    } catch (error) {
      failures++;
      process.stderr.write(`not ok - scenario ${name}\n${error.stack}\n`);
    }
  }
  if (!Object.keys(scenarios).length) {
    process.stderr.write('no scenarios given\n');
    failures++;
  }
  if (failures) process.exitCode = 1;
})();
