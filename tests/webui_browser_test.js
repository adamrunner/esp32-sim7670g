'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const repositoryRoot = path.resolve(__dirname, '..');
const htmlPath = path.join(repositoryRoot, 'main', 'www', 'index.html');

function shippedScript() {
  const html = fs.readFileSync(htmlPath, 'utf8');
  const match = html.match(/<script>([\s\S]*?)<\/script>/);
  assert.ok(match, 'embedded WebUI script not found');
  let script = match[1];

  switch (process.env.WEBUI_TEST_MUTATION) {
    case undefined:
      break;
    case 'missing-startup':
      script = script.replace(/\npollDashboard\(\);\s*$/, '\n');
      break;
    case 'parallel-polling':
      script = script.replace(
        '    await refresh();\n    await refreshWifi();\n    await refreshOta();',
        '    refresh();\n    refreshWifi();\n    refreshOta();'
      );
      break;
    case 'missing-timeout':
      script = script.replace(
        '  const timer = setTimeout(() => controller.abort(), POLL_REQUEST_TIMEOUT_MS);',
        '  const timer = 0;'
      );
      break;
    case 'missing-softap-guard':
      script = script.replace(
        "$('otaform').addEventListener('submit', async ev => {\n  ev.preventDefault();\n  if (softApControlPlaneActive) {",
        "$('otaform').addEventListener('submit', async ev => {\n  ev.preventDefault();\n  if (false) {"
      );
      break;
    default:
      throw new Error(`unknown mutation: ${process.env.WEBUI_TEST_MUTATION}`);
  }
  return script;
}

class FakeElement {
  constructor() {
    this.checked = false;
    this.disabled = false;
    this.innerHTML = '';
    this.placeholder = '';
    this.scrollHeight = 0;
    this.scrollTop = 0;
    this.style = {};
    this.textContent = '';
    this.title = '';
    this.value = '';
    this.listeners = new Map();
  }

  addEventListener(type, listener) {
    this.listeners.set(type, listener);
  }

  async dispatch(type) {
    const listener = this.listeners.get(type);
    assert.ok(listener, `missing ${type} listener`);
    await listener({preventDefault() {}});
  }
}

class FakeClock {
  constructor() {
    this.now = 0;
    this.nextId = 1;
    this.timers = new Map();
  }

  setTimeout(callback, delay) {
    const id = this.nextId++;
    this.timers.set(id, {callback, due: this.now + Number(delay), delay: Number(delay)});
    return id;
  }

  clearTimeout(id) {
    this.timers.delete(id);
  }

  delays() {
    return [...this.timers.values()].map(timer => timer.delay).sort((a, b) => a - b);
  }

  async advance(milliseconds) {
    const target = this.now + milliseconds;
    while (true) {
      const due = [...this.timers.entries()]
        .filter(([, timer]) => timer.due <= target)
        .sort((left, right) => left[1].due - right[1].due || left[0] - right[0])[0];
      if (!due) break;
      const [id, timer] = due;
      this.timers.delete(id);
      this.now = timer.due;
      timer.callback();
      await drainMicrotasks();
    }
    this.now = target;
    await drainMicrotasks();
  }
}

class DeferredFetch {
  constructor(url, options) {
    this.url = url;
    this.options = options;
    this.settled = false;
    this.promise = new Promise((resolve, reject) => {
      this.resolvePromise = resolve;
      this.rejectPromise = reject;
    });
    if (options.signal) {
      options.signal.addEventListener('abort', () => {
        const error = new Error('aborted');
        error.name = 'AbortError';
        this.reject(error);
      }, {once: true});
    }
  }

  resolve(payload, overrides = {}) {
    if (this.settled) return;
    this.settled = true;
    this.resolvePromise({
      ok: overrides.ok === undefined ? true : overrides.ok,
      status: overrides.status === undefined ? 200 : overrides.status,
      async json() { return payload; },
      async text() { return overrides.text || ''; },
    });
  }

  reject(error) {
    if (this.settled) return;
    this.settled = true;
    this.rejectPromise(error);
  }
}

class FakeStorage {
  constructor(initial = {}) { this.items = new Map(Object.entries(initial)); }
  getItem(key) { return this.items.has(key) ? this.items.get(key) : null; }
  setItem(key, value) { this.items.set(key, String(value)); }
  removeItem(key) { this.items.delete(key); }
}

class BrowserHarness {
  constructor(options = {}) {
    this.clock = new FakeClock();
    this.elements = new Map();
    this.calls = [];
    const document = {
      activeElement: null,
      addEventListener() {},
      getElementById: id => {
        if (!this.elements.has(id)) this.elements.set(id, new FakeElement());
        return this.elements.get(id);
      },
    };
    const fetch = (url, options = {}) => {
      const call = new DeferredFetch(url, options);
      this.calls.push(call);
      if (url === '/api/mqtt') {
        call.resolve({});
      } else if (url === '/api/ota/check' && options.method === 'POST') {
        call.resolve({});
      }
      return call.promise;
    };
    this.context = vm.createContext({
      AbortController,
      console: Object.create(console),
      confirm: () => true,
      document,
      fetch,
      setTimeout: this.clock.setTimeout.bind(this.clock),
      clearTimeout: this.clock.clearTimeout.bind(this.clock),
      ...(options.localStorage ? {localStorage: options.localStorage} : {}),
    });
    vm.runInContext(shippedScript(), this.context, {filename: htmlPath});
  }

  callsFor(url, method = undefined) {
    return this.calls.filter(call =>
      call.url === url && (method === undefined || call.options.method === method)
    );
  }

  pending(url) {
    return this.callsFor(url).find(call => !call.settled);
  }

  async resolve(url, payload = payloadFor(url)) {
    const call = this.pending(url);
    assert.ok(call, `no pending fetch for ${url}`);
    call.resolve(payload);
    await drainMicrotasks();
  }

  async reject(url, message = 'network failed') {
    const call = this.pending(url);
    assert.ok(call, `no pending fetch for ${url}`);
    call.reject(new Error(message));
    await drainMicrotasks();
  }

  evaluate(expression) {
    return vm.runInContext(expression, this.context);
  }

  element(id) {
    return this.elements.get(id) || this.context.document.getElementById(id);
  }
}

function payloadFor(url) {
  if (url === '/api/status') return {};
  if (url === '/api/wifi') {
    return {state: 'connected', connected: true, ssid: 'test', ip: '192.0.2.1'};
  }
  if (url === '/api/ota') return {state: 'idle'};
  throw new Error(`no default payload for ${url}`);
}

async function drainMicrotasks() {
  for (let index = 0; index < 12; index++) await Promise.resolve();
}

async function finishCycle(harness, wifi = payloadFor('/api/wifi')) {
  await harness.resolve('/api/status');
  await harness.resolve('/api/wifi', wifi);
  await harness.resolve('/api/ota');
}

const tests = [
  ['script load starts dashboard polling', async () => {
    const harness = new BrowserHarness();
    await drainMicrotasks();
    assert.equal(harness.callsFor('/api/status').length, 1);
    assert.equal(harness.callsFor('/api/mqtt').length, 1);
  }],

  ['dashboard requests are sequential and MQTT config is separate', async () => {
    const harness = new BrowserHarness();
    assert.equal(harness.callsFor('/api/status').length, 1);
    assert.equal(harness.callsFor('/api/wifi').length, 0);
    assert.equal(harness.callsFor('/api/ota').length, 0);
    await harness.resolve('/api/status');
    assert.equal(harness.callsFor('/api/wifi').length, 1);
    assert.equal(harness.callsFor('/api/ota').length, 0);
    await harness.resolve('/api/wifi');
    assert.equal(harness.callsFor('/api/ota').length, 1);
    await harness.resolve('/api/ota');
    assert.equal(harness.callsFor('/api/mqtt').length, 1);
  }],

  ['slow request does not overlap dashboard cycles', async () => {
    const harness = new BrowserHarness();
    await harness.clock.advance(2000);
    assert.equal(harness.callsFor('/api/status').length, 1);
    assert.equal(harness.callsFor('/api/wifi').length, 0);
    assert.equal(harness.callsFor('/api/ota').length, 0);
  }],

  ['deadline abort clears state and later polling recovers', async () => {
    const harness = new BrowserHarness();
    await harness.clock.advance(2500);
    assert.equal(harness.evaluate('statusRefreshActive'), false);
    assert.equal(harness.callsFor('/api/wifi').length, 1);
    await harness.resolve('/api/wifi');
    await harness.resolve('/api/ota');
    await harness.clock.advance(2000);
    assert.equal(harness.callsFor('/api/status').length, 2);
    await harness.resolve('/api/status');
    assert.equal(harness.callsFor('/api/wifi').length, 2);
  }],

  ['rejected fetch allows the next dashboard cycle', async () => {
    const harness = new BrowserHarness();
    await harness.reject('/api/status');
    assert.equal(harness.evaluate('statusRefreshActive'), false);
    await harness.resolve('/api/wifi');
    await harness.resolve('/api/ota');
    await harness.clock.advance(2000);
    assert.equal(harness.callsFor('/api/status').length, 2);
  }],

  ['next cycle is delayed until after completion', async () => {
    const harness = new BrowserHarness();
    await finishCycle(harness);
    assert.deepEqual(harness.clock.delays(), [2000]);
    await harness.clock.advance(1999);
    assert.equal(harness.callsFor('/api/status').length, 1);
    await harness.clock.advance(1);
    assert.equal(harness.callsFor('/api/status').length, 2);
  }],

  ['SoftAP blocks manual OTA while STA permits it and restores submit state', async () => {
    const softApHarness = new BrowserHarness();
    await finishCycle(softApHarness, {state: 'softap', ap_ssid: 'test-ap'});
    await softApHarness.element('otaform').dispatch('submit');
    assert.equal(softApHarness.callsFor('/api/ota/check', 'POST').length, 0);

    const staHarness = new BrowserHarness();
    await finishCycle(staHarness);
    await staHarness.element('otaform').dispatch('submit');
    await drainMicrotasks();
    assert.equal(staHarness.callsFor('/api/ota/check', 'POST').length, 1);
    assert.equal(staHarness.evaluate('otaSubmitActive'), false);
    assert.equal(staHarness.element('otabtn').disabled, false);
  }],

  ['glance view defaults on and summarizes status with prioritized alerts', async () => {
    const harness = new BrowserHarness();
    assert.equal(harness.element('glance').style.display, '');
    assert.equal(harness.element('details').style.display, 'none');
    await harness.resolve('/api/status', {
      modem_ok: true, sim_ready: true, reg_status: 1, pdp_active: true,
      operator: 'T-Mobile', rat: 'LTE', rssi_dbm: -81,
      bms: {
        enabled: true, comm_ok: true, ever_ok: true, pack_v: 13.21, current_a: -4,
        power_w: -52.8, soc_pct: 18, capacity_ah: 18, full_capacity_ah: 100,
        charge_fet: true, discharge_fet: true, protection: [],
      },
      mqtt: {state: 'connected'},
      datalog: {sd_ok: true, spool_pending: 0},
      time: {valid: true},
      gnss: {powered: true, fix: true, lat: 1, lon: 2, speed_kmh: 0, course_deg: 0, sats_used: 7},
      internal_battery: {power_source: 'external_rail', voltage_v: 4.2},
      // Field values: 0x0124 reads 0 W while the charger is clearly charging.
      charger: {
        enabled: true, comm_ok: true, ever_ok: true, aux_v: 14.4, charge_a: 29.5,
        output_w: 0, state: 'dc_input', ign: true, daily_ah: 12, faults: ['bms_overcharge'],
      },
    });
    assert.equal(harness.element('g_chg_big').textContent, '425 W');
    assert.match(harness.element('g_chg_sub').innerHTML, /14\.4 V · 29\.5 A · dc input · IGN on · 12 Ah today/);
    assert.equal(harness.element('g_chg').className, 'card tile lvl-bad');
    assert.match(harness.element('g_alerts').innerHTML, /Charger fault: bms overcharge/);
    assert.equal(harness.element('g_bat_big').textContent, '18%');
    assert.match(harness.element('g_bat_sub').innerHTML, /~4\.5 h left/);
    assert.equal(harness.element('g_bat').className, 'card tile lvl-warn');
    assert.equal(harness.element('g_cell_big').textContent, 'Online');
    assert.equal(harness.element('g_gps_big').textContent, 'Stopped');
    assert.match(harness.element('g_alerts').innerHTML, /House battery low: 18%/);
    await harness.resolve('/api/wifi');
    await harness.resolve('/api/ota', {state: 'idle', update_available: true, available_version: '<b>'});
    const alerts = harness.element('g_alerts').innerHTML;
    assert.ok(alerts.indexOf('warn') < alerts.indexOf('info'), 'warnings sort before info');
    assert.match(alerts, /&lt;b&gt;/);
  }],

  ['stored glance layout is sanitized and new cards are appended', async () => {
    const harness = new BrowserHarness();
    const layout = harness.evaluate(`JSON.stringify(normalizeLayout({
      order: ['gps', 'nope', 'gps', 'bat'], hidden: ['cell', 'cell', 'ghost']}))`);
    assert.deepEqual(JSON.parse(layout), {
      order: ['gps', 'bat', 'chg', 'cell', 'tel', 'gw'], hidden: ['cell']});
    assert.equal(harness.evaluate('JSON.stringify(normalizeLayout("garbage"))'),
      JSON.stringify({order: ['bat', 'chg', 'cell', 'tel', 'gps', 'gw'], hidden: []}));
  }],

  ['glance grid follows the stored order and hidden cards keep their alerts', async () => {
    const storage = new FakeStorage({
      'sim7670g.glance.layout': JSON.stringify({order: ['gps', 'bat'], hidden: ['bat']}),
    });
    const harness = new BrowserHarness({localStorage: storage});
    const grid = harness.element('g_tiles').innerHTML;
    const ids = [...grid.matchAll(/data-card="(\w+)"/g)].map(m => m[1]);
    assert.deepEqual(ids, ['gps', 'bat', 'chg', 'cell', 'tel', 'gw']);
    assert.match(grid, /class="card tile is-hidden" id="g_bat"/);
    await harness.resolve('/api/status', {
      bms: {enabled: true, comm_ok: true, ever_ok: true, pack_v: 12.6, current_a: -3, power_w: -38,
            soc_pct: 6, capacity_ah: 9, full_capacity_ah: 150, charge_fet: true,
            discharge_fet: true, protection: []},
    });
    assert.equal(harness.element('g_bat').className, 'card tile lvl-bad is-hidden');
    assert.match(harness.element('g_alerts').innerHTML, /House battery low: 6%/);
    assert.match(harness.element('g_foot').innerHTML, /1 card hidden/);

    harness.evaluate("toggleCardHidden('bat'); toggleCardHidden('gw')");
    assert.deepEqual(JSON.parse(storage.getItem('sim7670g.glance.layout')).hidden, ['gw']);
    assert.equal(harness.element('g_bat').className, 'card tile lvl-bad');
    assert.equal(harness.element('g_gw').className, 'card tile lvl-warn is-hidden');
    harness.evaluate('resetGlanceLayout()');
    assert.equal(storage.getItem('sim7670g.glance.layout'), null);
    assert.equal(harness.element('g_gw').className, 'card tile lvl-warn');
  }],

  ['a failing glance card is contained', async () => {
    const harness = new BrowserHarness();
    harness.evaluate(`GLANCE_CARDS.splice(1, 0, {id: 'boom', title: 'Boom',
      render: () => { throw new Error('bad card'); }}); glanceLayout = normalizeLayout(null);
      console.error = () => {}; buildGlanceGrid();`);
    await harness.resolve('/api/status', {bms: {enabled: false}});
    assert.equal(harness.element('g_boom_big').textContent, '—');
    assert.equal(harness.element('g_bat_sub').innerHTML, 'BMS disabled');
    assert.equal(harness.evaluate('lastGlanceErrors.map(e => e[0]).join()'), 'boom');
  }],

  ['drop index follows reading order in one or several columns', async () => {
    const harness = new BrowserHarness();
    const index = (x, y, boxes) =>
      harness.evaluate(`glanceDropIndex(${x}, ${y}, ${JSON.stringify(boxes)})`);
    const column = [0, 150, 300].map(top => ({left: 0, top, width: 300, height: 140}));
    assert.equal(index(10, 10, column), 0);
    assert.equal(index(290, 80, column), 1, 'past the first centre, x ignored');
    assert.equal(index(10, 400, column), 3);
    // Two columns: [0 1] / [2 3]
    const grid = [[0, 0], [250, 0], [0, 150], [250, 150]]
      .map(([left, top]) => ({left, top, width: 230, height: 140}));
    assert.equal(index(50, 70, grid), 0);
    assert.equal(index(200, 70, grid), 1);
    assert.equal(index(400, 70, grid), 2);
    assert.equal(index(200, 200, grid), 3);
    assert.equal(index(20, 145, grid), 2, 'gap between rows counts the whole row above');
  }],

  ['view toggle switches panels without browser storage', async () => {
    const harness = new BrowserHarness();
    await harness.element('view_details').dispatch('click');
    assert.equal(harness.element('glance').style.display, 'none');
    assert.equal(harness.element('details').style.display, '');
    await harness.element('view_glance').dispatch('click');
    assert.equal(harness.element('glance').style.display, '');
  }],

];

module.exports = {BrowserHarness, FakeStorage, drainMicrotasks};

if (require.main === module) (async () => {
  let failures = 0;
  for (const [name, test] of tests) {
    try {
      await test();
      process.stdout.write(`ok - ${name}\n`);
    } catch (error) {
      failures++;
      process.stderr.write(`not ok - ${name}\n${error.stack}\n`);
    }
  }
  if (failures) process.exitCode = 1;
})();
