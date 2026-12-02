#!/usr/bin/env python3
"""Local dev server for the gateway WebUI: no device needed.

Serves main/www/index.html straight from disk (edit, save, and the page
reloads itself) and answers the /api/* endpoints from fixtures, so the Glance
and Details views can be developed against realistic data, including failure
states that are hard to produce on the real truck.

    python3 tools/webui_dev.py                      # http://127.0.0.1:8070
    python3 tools/webui_dev.py --scenario driving
    python3 tools/webui_dev.py --host 0.0.0.0       # view from a phone on the LAN
    python3 tools/webui_dev.py --device http://192.168.4.1   # proxy a real gateway
    python3 tools/webui_dev.py --capture captures/20260818T021208Z
    python3 tools/webui_dev.py --list

Fixtures live in tools/webui_fixtures/: nominal.json holds every endpoint's
body; each scenarios/<name>.json is a JSON Merge Patch (RFC 7396) applied on
top, where null deletes a field. A scenario may also force an HTTP status
or a delay on an endpoint:

    {"description": "...",
     "patch": {"status": {"bms": {"soc_pct": 8}}},
     "http": {"/api/status": {"status": 503, "body": "busy", "delay_ms": 0}}}

The dev toolbar and live-reload script are injected into the served page
only; the shipped index.html is never modified. Standard library only.
"""

from __future__ import annotations

import argparse
import copy
import json
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
INDEX_PATH = REPOSITORY_ROOT / "main" / "www" / "index.html"
FIXTURE_DIR = Path(__file__).resolve().parent / "webui_fixtures"
NOMINAL = "nominal"

# Endpoint path -> key in the resolved fixture document.
GET_ENDPOINTS = {
    "/api/status": "status",
    "/api/wifi": "wifi",
    "/api/ota": "ota",
    "/api/events": "events",
    "/api/mqtt": "mqtt",
}


def merge_patch(target: Any, patch: Any) -> Any:
    """RFC 7396 JSON Merge Patch. Returns a new value; inputs are not mutated."""
    if not isinstance(patch, dict):
        return copy.deepcopy(patch)
    result = copy.deepcopy(target) if isinstance(target, dict) else {}
    for key, value in patch.items():
        if value is None:
            result.pop(key, None)
        else:
            result[key] = merge_patch(result.get(key), value)
    return result


def load_scenarios(fixture_dir: Path = FIXTURE_DIR) -> dict[str, dict]:
    """Name -> {"description", "patch", "http"}; "nominal" is the empty patch."""
    scenarios = {NOMINAL: {"description": "Parked, everything healthy",
                           "patch": {}, "http": {}}}
    for path in sorted((fixture_dir / "scenarios").glob("*.json")):
        doc = json.loads(path.read_text())
        unknown = set(doc) - {"description", "patch", "http"}
        if unknown:
            raise ValueError(f"{path.name}: unknown keys {sorted(unknown)}")
        scenarios[path.stem] = {
            "description": doc.get("description", ""),
            "patch": doc.get("patch", {}),
            "http": doc.get("http", {}),
        }
    return scenarios


def load_base(fixture_dir: Path = FIXTURE_DIR, capture_dir: Path | None = None) -> dict:
    """The nominal fixture, optionally overlaid with a webui_capture.py capture."""
    base = json.loads((fixture_dir / "nominal.json").read_text())
    if capture_dir is not None:
        for key in ("status", "wifi", "ota", "events"):
            path = capture_dir / f"{key}.json"
            if path.exists():
                base[key] = json.loads(path.read_text())
    return base


def resolve(base: dict, scenario: dict) -> dict:
    return merge_patch(base, scenario["patch"])


DEV_SNIPPET = """
<div id="__dev" style="position:fixed;right:8px;bottom:8px;z-index:9999;
  font:12px/1.3 system-ui,sans-serif;background:#111c;color:#eee;padding:6px 8px;
  border-radius:6px;max-width:min(360px,calc(100vw - 16px));box-shadow:0 2px 8px #0006">
  <b>dev</b>
  <select id="__dev_sc" style="font:inherit;max-width:200px"></select>
  <button id="__dev_hide" style="font:inherit" title="hide toolbar">×</button>
  <div id="__dev_desc" style="opacity:.8;margin-top:3px"></div>
</div>
<script>
(() => {
  const box = document.getElementById('__dev');
  const sel = document.getElementById('__dev_sc');
  const desc = document.getElementById('__dev_desc');
  let token = null, current = null;
  document.getElementById('__dev_hide').onclick = () => { box.style.display = 'none'; };
  async function kick() {
    // Re-poll right away instead of waiting for the page's next cycle.
    // The page's own guards stop these from overlapping its loop.
    try {
      if (typeof refresh === 'function') await refresh();
      if (typeof refreshWifi === 'function') await refreshWifi();
      if (typeof refreshOta === 'function') await refreshOta();
    } catch (e) { console.warn('dev refresh failed', e); }
  }
  function show(st) {
    const info = st.scenarios.find(s => s.name === st.scenario);
    desc.textContent = st.proxy ? 'proxying /api/* to ' + st.proxy
                                : (info ? info.description : '');
    sel.disabled = !!st.proxy;
  }
  sel.onchange = async () => {
    const r = await fetch('/__dev/scenario', {method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({name: sel.value})});
    const st = await r.json();
    current = st.scenario;
    show(st);
    kick();
  };
  async function poll() {
    try {
      const st = await (await fetch('/__dev/state', {cache: 'no-store'})).json();
      if (token !== null && st.reload !== token) return location.reload();
      token = st.reload;
      if (!sel.options.length) {
        for (const s of st.scenarios) sel.add(new Option(s.name, s.name));
      }
      if (st.scenario !== current) {
        const first = current === null;
        current = st.scenario;
        sel.value = current;
        show(st);
        if (!first) kick();
      }
    } catch (e) { /* server restarting; keep trying */ }
    setTimeout(poll, 1000);
  }
  poll();
})();
</script>
"""


class DevState:
    def __init__(self, base: dict, scenarios: dict, scenario: str,
                 index_path: Path, proxy: str | None):
        self.base = base
        self.scenarios = scenarios
        self.index_path = index_path
        self.proxy = proxy.rstrip("/") if proxy else None
        self._lock = threading.Lock()
        self._scenario = scenario
        self._resolved = resolve(base, scenarios[scenario])

    @property
    def scenario(self) -> str:
        with self._lock:
            return self._scenario

    def set_scenario(self, name: str) -> None:
        if name not in self.scenarios:
            raise KeyError(name)
        resolved = resolve(self.base, self.scenarios[name])
        with self._lock:
            self._scenario, self._resolved = name, resolved

    def snapshot(self) -> tuple[str, dict]:
        with self._lock:
            return self._scenario, self._resolved

    def reload_token(self) -> str:
        try:
            return str(self.index_path.stat().st_mtime_ns)
        except OSError:
            return "missing"

    def page(self) -> bytes:
        html = self.index_path.read_text()
        marker = "</body>"
        at = html.rfind(marker)
        if at < 0:
            return (html + DEV_SNIPPET).encode()
        return (html[:at] + DEV_SNIPPET + html[at:]).encode()


# Plausible responses for the device's POST endpoints. Bodies only need to
# satisfy what index.html reads: r.ok, plus a few JSON fields for AT, ping
# and the charger current-limit message. Nothing is persisted.
POST_RESPONSES: dict[str, Any] = {
    "/api/at": {"response": "OK\r\n", "timeout": False},
    "/api/ping": {"dns_ok": True, "dns_err": 0, "ips": ["93.184.215.14"],
                  "ping_ok": True, "sent": 4, "received": 4, "lost": 0,
                  "min_ms": 61, "avg_ms": 74, "max_ms": 98,
                  "raw": "(dev server: simulated ping)"},
}
DEFAULT_POST_RESPONSE = {"message": "applied (dev server: simulated, nothing changed)"}


class Handler(BaseHTTPRequestHandler):
    server_version = "webui-dev/1"
    state: DevState  # set on the subclass created by make_server()
    quiet = False

    def log_message(self, fmt: str, *args: Any) -> None:
        if not self.path.startswith("/__dev/state"):
            self._note(fmt % args)

    def _note(self, text: str) -> None:
        if not self.quiet:
            sys.stderr.write("%s %s\n" % (self.log_date_time_string(), text))

    # ---- helpers ----
    def _send(self, code: int, body: bytes, content_type: str) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _json(self, code: int, value: Any) -> None:
        self._send(code, json.dumps(value).encode(), "application/json")

    def _text(self, code: int, text: str) -> None:
        self._send(code, text.encode(), "text/plain; charset=utf-8")

    def _body(self) -> bytes:
        length = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(length) if length else b""

    def _proxy(self, body: bytes | None) -> None:
        url = self.state.proxy + self.path
        headers = {}
        if self.headers.get("Content-Type"):
            headers["Content-Type"] = self.headers["Content-Type"]
        request = urllib.request.Request(url, data=body, method=self.command, headers=headers)
        try:
            with urllib.request.urlopen(request, timeout=15) as response:
                self._send(response.status, response.read(),
                           response.headers.get("Content-Type", "application/octet-stream"))
        except urllib.error.HTTPError as error:
            self._send(error.code, error.read(),
                       error.headers.get("Content-Type", "text/plain"))
        except (urllib.error.URLError, OSError) as error:
            self._text(HTTPStatus.BAD_GATEWAY, f"dev proxy: {error}")

    def _http_override(self, scenario: str, path: str) -> bool:
        """Apply a scenario's forced delay/status. True if a response was sent."""
        rule = self.state.scenarios[scenario]["http"].get(path)
        if not rule:
            return False
        if rule.get("delay_ms"):
            time.sleep(rule["delay_ms"] / 1000)
        if rule.get("status"):
            self._text(rule["status"], rule.get("body", ""))
            return True
        return False

    # ---- verbs ----
    def do_HEAD(self) -> None:
        self.do_GET()

    def do_GET(self) -> None:
        parsed = urllib.parse.urlsplit(self.path)
        path = parsed.path
        if path in ("/", "/index.html", "/builtin"):
            try:
                return self._send(HTTPStatus.OK, self.state.page(), "text/html; charset=utf-8")
            except OSError as error:
                return self._text(HTTPStatus.INTERNAL_SERVER_ERROR, str(error))
        if path == "/__dev/state":
            return self._json(HTTPStatus.OK, self._dev_state())
        if path.startswith("/api/") and self.state.proxy:
            return self._proxy(None)
        if path in GET_ENDPOINTS:
            scenario, resolved = self.state.snapshot()
            if self._http_override(scenario, path):
                return None
            body = resolved.get(GET_ENDPOINTS[path], {})
            if path == "/api/events":
                body = self._limit_events(body, parsed.query)
            return self._json(HTTPStatus.OK, body)
        if path == "/favicon.ico":
            return self._send(HTTPStatus.NO_CONTENT, b"", "image/x-icon")
        return self._text(HTTPStatus.NOT_FOUND, "not found")

    def do_POST(self) -> None:
        path = urllib.parse.urlsplit(self.path).path
        body = self._body()
        if path == "/__dev/scenario":
            try:
                self.state.set_scenario(json.loads(body or b"{}").get("name", ""))
            except (KeyError, ValueError, AttributeError):
                return self._text(HTTPStatus.BAD_REQUEST, "unknown scenario")
            self._note(f"scenario -> {self.state.scenario}")
            return self._json(HTTPStatus.OK, self._dev_state())
        if path.startswith("/api/") and self.state.proxy:
            return self._proxy(body)
        if path.startswith("/api/"):
            scenario, _ = self.state.snapshot()
            if self._http_override(scenario, path):
                return None
            self._note(f"POST {path} body: {body.decode(errors='replace')[:300]}")
            return self._json(HTTPStatus.OK, POST_RESPONSES.get(path, DEFAULT_POST_RESPONSE))
        return self._text(HTTPStatus.NOT_FOUND, "not found")

    def _dev_state(self) -> dict:
        return {
            "scenario": self.state.scenario,
            "scenarios": [{"name": name, "description": s["description"]}
                          for name, s in self.state.scenarios.items()],
            "reload": self.state.reload_token(),
            "proxy": self.state.proxy,
        }

    @staticmethod
    def _limit_events(body: dict, query: str) -> dict:
        limit = urllib.parse.parse_qs(query).get("limit", [None])[0]
        if not limit or not isinstance(body.get("events"), list):
            return body
        try:
            count = max(1, int(limit))
        except ValueError:
            return body
        return {**body, "events": body["events"][-count:]}


def make_server(host: str, port: int, state: DevState, quiet: bool = False) -> ThreadingHTTPServer:
    handler = type("BoundHandler", (Handler,), {"state": state, "quiet": quiet})
    server = ThreadingHTTPServer((host, port), handler)
    server.daemon_threads = True
    return server


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--host", default="127.0.0.1",
                        help="bind address; 0.0.0.0 to reach it from a phone (default %(default)s)")
    parser.add_argument("--port", type=int, default=8070)
    parser.add_argument("--scenario", default=NOMINAL, help="starting scenario (see --list)")
    parser.add_argument("--list", action="store_true", help="list scenarios and exit")
    parser.add_argument("--device", metavar="URL",
                        help="proxy /api/* to a real gateway instead of fixtures")
    parser.add_argument("--capture", type=Path, metavar="DIR",
                        help="use a tools/webui_capture.py capture as the base fixture")
    parser.add_argument("--index", type=Path, default=INDEX_PATH, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)

    scenarios = load_scenarios()
    if args.list:
        width = max(map(len, scenarios))
        for name, scenario in scenarios.items():
            print(f"{name:<{width}}  {scenario['description']}")
        return 0
    if args.scenario not in scenarios:
        parser.error(f"unknown scenario {args.scenario!r}; try --list")

    state = DevState(load_base(capture_dir=args.capture), scenarios, args.scenario,
                     args.index, args.device)
    server = make_server(args.host, args.port, state)
    shown_host = "127.0.0.1" if args.host in ("0.0.0.0", "") else args.host
    print(f"WebUI dev server on http://{shown_host}:{server.server_address[1]}/ "
          f"(scenario: {args.scenario}{', proxy: ' + args.device if args.device else ''})")
    print(f"editing {args.index.relative_to(REPOSITORY_ROOT) if args.index.is_relative_to(REPOSITORY_ROOT) else args.index}"
          " reloads the page; Ctrl-C to stop")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
