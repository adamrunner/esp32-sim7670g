"""Tests for the WebUI dev server (tools/webui_dev.py) and its fixtures.

The fixtures are only useful while they look like what the firmware really
sends, so besides the server itself these tests check that:

- every scenario resolves, and the shipped WebUI script renders it without
  errors (tests/webui_scenarios_test.js);
- every key the firmware's status/OTA/WiFi JSON builders emit appears in the
  fixtures (nominal or some scenario), so a new firmware field fails here
  until a fixture shows it; and
- every fixture key is one the firmware emits, which catches typos and
  renamed fields.
"""

import json
import re
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from pathlib import Path

REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPOSITORY_ROOT / "tools"))

import webui_dev  # noqa: E402

MAIN = REPOSITORY_ROOT / "main"

# Fixture document key -> (source file, function) pairs whose JSON keys
# make up that endpoint's body.
FIRMWARE_BUILDERS = {
    "status": [
        ("modem.c", "modem_status_json"),
        ("board_battery.c", "board_battery_status_json"),
        ("bms.c", "bms_status_json"),
        ("charger.c", "charger_status_json"),
        ("mqtt.c", "mqtt_status_json"),
        ("datalog.c", "datalog_status_json"),
        ("timesync.c", "timesync_status_json"),
        ("wifi.c", "wifi_status_json"),
        ("webui.c", "webui_status_json"),
        ("event_journal.c", "event_journal_status_json"),
    ],
    "ota": [("webui.c", "ota_get_handler")],
    "wifi": [("webui.c", "wifi_get_handler")],
}
JSON_KEY = re.compile(r'To(?:Object|Array)\(\s*\w+\s*,\s*"(\w+)"')


def function_body(source: str, name: str) -> str:
    match = re.search(r"^[\w \t\*]*\b" + name + r"\s*\([^)]*\)\s*\{", source, re.M)
    if not match:
        raise AssertionError(f"function {name} not found")
    depth, index = 1, match.end()
    while depth:
        depth += {"{": 1, "}": -1}.get(source[index], 0)
        index += 1
    return source[match.end():index]


def firmware_keys(document: str) -> set:
    keys = set()
    for filename, function in FIRMWARE_BUILDERS[document]:
        keys |= set(JSON_KEY.findall(function_body((MAIN / filename).read_text(), function)))
    return keys


def flat_keys(value, out=None) -> set:
    out = set() if out is None else out
    if isinstance(value, dict):
        for key, child in value.items():
            out.add(key)
            flat_keys(child, out)
    elif isinstance(value, list):
        for child in value:
            flat_keys(child, out)
    return out


class MergePatchTests(unittest.TestCase):
    def test_rfc7396_semantics(self):
        target = {"a": {"b": 1, "c": 2}, "d": [1, 2], "e": 3}
        patched = webui_dev.merge_patch(
            target, {"a": {"b": None, "x": 9}, "d": [3], "e": {"f": 1}})
        self.assertEqual(patched, {"a": {"c": 2, "x": 9}, "d": [3], "e": {"f": 1}})
        self.assertEqual(target["a"], {"b": 1, "c": 2}, "input must not be mutated")

    def test_missing_key_delete_is_noop(self):
        self.assertEqual(webui_dev.merge_patch({"a": 1}, {"z": None}), {"a": 1})


class FixtureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base = webui_dev.load_base()
        cls.scenarios = webui_dev.load_scenarios()

    def test_scenarios_are_well_formed(self):
        documents = set(webui_dev.GET_ENDPOINTS.values())
        self.assertIn("nominal", self.scenarios)
        self.assertEqual(set(self.base), documents)
        for name, scenario in self.scenarios.items():
            with self.subTest(scenario=name):
                self.assertTrue(scenario["description"], "needs a description")
                self.assertLessEqual(set(scenario["patch"]), documents)
                self.assertLessEqual(set(scenario["http"]), set(webui_dev.GET_ENDPOINTS))
                for rule in scenario["http"].values():
                    self.assertLessEqual(set(rule), {"status", "body", "delay_ms"})
                self.assertTrue(scenario["patch"] or scenario["http"] or name == "nominal")

    def test_fixtures_contain_no_real_identifiers(self):
        text = (webui_dev.FIXTURE_DIR / "nominal.json").read_text()
        status = self.base["status"]
        self.assertTrue(set(status["imei"]) <= {"8", "6", "0"}, status["imei"])
        self.assertTrue(set(status["iccid"]) <= {"8", "9", "0"}, status["iccid"])
        self.assertNotIn("adamrunner", text)

    def test_every_firmware_key_appears_in_a_fixture(self):
        for document in FIRMWARE_BUILDERS:
            seen = flat_keys(self.base[document])
            for scenario in self.scenarios.values():
                seen |= flat_keys(scenario["patch"].get(document, {}))
            with self.subTest(document=document):
                missing = firmware_keys(document) - seen
                self.assertFalse(
                    missing,
                    f"firmware emits {sorted(missing)} in /api/{document} but no fixture "
                    "shows them; add them to tools/webui_fixtures/nominal.json (or a "
                    "scenario if they are conditional)")

    def test_every_fixture_key_is_emitted_by_firmware(self):
        for document in FIRMWARE_BUILDERS:
            emitted = firmware_keys(document)
            for name, scenario in self.scenarios.items():
                resolved = webui_dev.resolve(self.base, scenario)[document]
                with self.subTest(document=document, scenario=name):
                    unknown = flat_keys(resolved) - emitted
                    self.assertFalse(unknown, f"not emitted by firmware: {sorted(unknown)}")

    def test_shipped_script_renders_every_scenario(self):
        resolved = {
            name: {key: webui_dev.resolve(self.base, scenario)[key]
                   for key in ("status", "wifi", "ota")}
            for name, scenario in self.scenarios.items()
            if not scenario["http"]
        }
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "scenarios.json"
            path.write_text(json.dumps(resolved))
            result = subprocess.run(
                ["node", str(REPOSITORY_ROOT / "tests" / "webui_scenarios_test.js"), str(path)],
                cwd=REPOSITORY_ROOT, check=False, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.count("ok - scenario "), len(resolved))


class ServerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.state = webui_dev.DevState(
            webui_dev.load_base(), webui_dev.load_scenarios(), "nominal",
            webui_dev.INDEX_PATH, proxy=None)
        cls.server = webui_dev.make_server("127.0.0.1", 0, cls.state, quiet=True)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.base_url = f"http://127.0.0.1:{cls.server.server_address[1]}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        self.state.set_scenario("nominal")

    def request(self, path, body=None):
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(self.base_url + path, data=data,
                                         headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=5) as response:
                return response.status, response.read()
        except urllib.error.HTTPError as error:
            with error:
                return error.code, error.read()

    def test_page_is_shipped_file_plus_dev_toolbar(self):
        status, body = self.request("/")
        shipped = webui_dev.INDEX_PATH.read_text()
        self.assertEqual(status, 200)
        self.assertNotIn("__dev", shipped)
        self.assertIn("__dev_sc", body.decode())
        self.assertEqual(body.decode().replace(webui_dev.DEV_SNIPPET, ""), shipped)

    def test_endpoints_follow_selected_scenario(self):
        _, body = self.request("/api/status")
        self.assertEqual(json.loads(body)["charger"]["state"], "not_charging")
        status, body = self.request("/__dev/scenario", {"name": "driving"})
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(body)["scenario"], "driving")
        _, body = self.request("/api/status")
        self.assertEqual(json.loads(body)["charger"]["state"], "boost")

    def test_unknown_scenario_is_rejected(self):
        status, _ = self.request("/__dev/scenario", {"name": "nope"})
        self.assertEqual(status, 400)
        self.assertEqual(self.state.scenario, "nominal")

    def test_http_override_and_unaffected_endpoints(self):
        self.state.set_scenario("status_unreachable")
        self.assertEqual(self.request("/api/status"), (503, b"busy"))
        self.assertEqual(self.request("/api/wifi")[0], 200)

    def test_events_limit(self):
        _, body = self.request("/api/events?limit=3")
        self.assertEqual(len(json.loads(body)["events"]), 3)

    def test_posts_are_simulated(self):
        status, body = self.request("/api/at", {"cmd": "AT"})
        self.assertEqual((status, json.loads(body)["response"]), (200, "OK\r\n"))
        status, body = self.request("/api/charger", {"current_limit_a": 20})
        self.assertEqual(status, 200)
        self.assertIn("simulated", json.loads(body)["message"])


if __name__ == "__main__":
    unittest.main()
