"""Source checks for rules the README states in prose.

Each test names the README section it enforces. These read source text; they
do not prove runtime behavior on hardware.
"""

import re
import unittest
from pathlib import Path


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
MAIN = REPOSITORY_ROOT / "main"


def _code(source):
    """Source with // and /* */ comment bodies stripped."""
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.DOTALL)
    return "\n".join(line.split("//", 1)[0] for line in source.splitlines())


def _firmware_code():
    """{filename: comment-stripped source} for every C file in main/."""
    return {
        path.name: _code(path.read_text())
        for path in sorted(MAIN.glob("*.[ch]"))
    }


def _csv_labels(macro_name):
    source = (MAIN / "datalog.c").read_text()
    match = re.search(
        rf"#define {macro_name}\(X\)((?:.*\\\n)*.*\n)", source
    )
    if match is None:
        raise AssertionError(f"{macro_name} not found in main/datalog.c")
    return re.findall(r'X\("([^"]+)"', match.group(1))


class ModemUartContracts(unittest.TestCase):
    def test_gnss_is_polled_never_streamed(self):
        # README "GPS: poll, never stream": NMEA on the shared UART corrupts PPP.
        for name, code in _firmware_code().items():
            self.assertNotRegex(
                code, r"CGNSSTST\s*=\s*1", f"NMEA streaming enabled in {name}"
            )
        modem = _firmware_code()["modem.c"]
        self.assertIn('"AT+CGNSSTST=0"', modem)
        self.assertIn("AT+CGNSSINFO", modem)

    def test_cmux_is_never_used(self):
        # README "CMUX: don't": esp_modem's CMUX wedges this modem.
        for name, code in _firmware_code().items():
            self.assertNotIn("CMUX", code, f"CMUX referenced in {name}")

    def test_default_apn_is_blank_and_denied_attach_self_heals(self):
        # README APN note: a named APN in PDP context 1 makes Verizon reject
        # the LTE attach. Default must stay blank, and the self-heal must stay.
        modem = _firmware_code()["modem.c"]
        self.assertRegex(modem, r'#define\s+DEFAULT_APN\s+""\s')
        self.assertIn(r'AT+CGDCONT=1,\"IPV4V6\",\"\"', modem)


class SecretExposureContracts(unittest.TestCase):
    def test_json_never_carries_a_password_value(self):
        # README API: broker config "password never echoed, only" password_set.
        call = re.compile(r"cJSON_Add(\w+)ToObject\s*\(([^;]*)\)\s*;")
        for name, code in _firmware_code().items():
            for kind, args in call.findall(code):
                if not re.search(r"passw|passwd|\bpass\b|secret", args,
                                 re.IGNORECASE):
                    continue
                self.assertEqual(
                    kind, "Bool",
                    f"{name}: password-related JSON field must be a bool "
                    f"presence flag, got cJSON_Add{kind}ToObject({args})",
                )
                self.assertIn('"password_set"', args, f"{name}: {args}")


class CsvSchemaContracts(unittest.TestCase):
    # Columns are append-only: bms-dashboard and existing SD files depend on
    # the order. New columns go on the end and get added here.
    BMS_FIXED_COLUMNS = [
        "device_id", "timestamp", "elapsed_sec", "hours:minutes:seconds",
        "total_energy_wh", "pack_voltage_v", "pack_current_a", "soc_pct",
        "power_w", "full_capacity_ah", "peak_current_a", "peak_power_w",
        "cell_count", "min_cell_voltage_v", "min_cell_num",
        "max_cell_voltage_v", "max_cell_num", "cell_voltage_delta_v",
        "temp_count", "min_temp_c", "max_temp_c", "charging_enabled",
        "discharging_enabled",
    ]
    CHARGER_COLUMNS = [
        "device_id", "timestamp", "elapsed_sec", "aux_battery_v",
        "charge_current_a", "output_w", "alternator_v",
        "alternator_current_a", "alternator_w", "soc_pct",
        "controller_temp_c", "battery_temp_c", "charging_state",
        "monitor_mode", "ign", "faults_hi", "faults_lo", "current_limit_a",
        "daily_ah", "daily_kwh", "total_ah", "total_kwh",
    ]

    def test_bms_csv_matches_bms_dashboard_schema(self):
        # README "Telemetry pipeline": byte-compatible with bms-dashboard,
        # 23 fixed columns.
        labels = _csv_labels("BMS_CSV_FIXED_COLUMNS")
        self.assertEqual(len(self.BMS_FIXED_COLUMNS), 23)
        self.assertEqual(labels[:23], self.BMS_FIXED_COLUMNS)

    def test_charger_csv_columns_are_append_only(self):
        labels = _csv_labels("CHARGER_CSV_COLUMNS")
        self.assertEqual(
            labels[:len(self.CHARGER_COLUMNS)], self.CHARGER_COLUMNS
        )


if __name__ == "__main__":
    unittest.main()
