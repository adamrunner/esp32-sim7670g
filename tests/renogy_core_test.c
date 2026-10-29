#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "renogy_core.h"

// Frames below were captured from this truck's RBC40D1U (via the BT-2 and
// esp32-renogy, ~/Code/Renogy/README.md and dcc-register-map.md), so the
// encoder is checked against the real charger rather than against itself.

static void append_crc(uint8_t *frame, size_t len_without_crc)
{
    uint16_t crc = renogy_crc16(frame, len_without_crc);
    frame[len_without_crc] = crc & 0xFF;
    frame[len_without_crc + 1] = crc >> 8;
}

static void test_read_requests_match_captured_frames(void)
{
    uint8_t f[8];
    const uint8_t model_universal[] = {0xFF, 0x03, 0x00, 0x0C, 0x00, 0x08, 0x91, 0xD1};
    const uint8_t address_universal[] = {0xFF, 0x03, 0x00, 0x1A, 0x00, 0x01, 0xB0, 0x13};
    const uint8_t telemetry_universal[] = {0xFF, 0x03, 0x01, 0x00, 0x00, 0x1E, 0xD1, 0xE0};
    const uint8_t model_bt2[] = {0x60, 0x03, 0x00, 0x0C, 0x00, 0x08, 0x8C, 0x7E};
    const uint8_t limit_bt2[] = {0x60, 0x03, 0xE0, 0x01, 0x00, 0x01, 0xEA, 0x7B};

    assert(renogy_build_read(0xFF, RENOGY_REG_MODEL, 8, f) == 8);
    assert(memcmp(f, model_universal, 8) == 0);
    renogy_build_read(0xFF, RENOGY_REG_ADDRESS, 1, f);
    assert(memcmp(f, address_universal, 8) == 0);
    renogy_build_read(0xFF, RENOGY_REG_TELEMETRY, RENOGY_TELEMETRY_WORDS, f);
    assert(memcmp(f, telemetry_universal, 8) == 0);
    renogy_build_read(0x60, RENOGY_REG_MODEL, 8, f);
    assert(memcmp(f, model_bt2, 8) == 0);
    renogy_build_read(0x60, RENOGY_REG_CURRENT_LIMIT, 1, f);
    assert(memcmp(f, limit_bt2, 8) == 0);
}

static void test_current_limit_write_matches_app_frame(void)
{
    uint8_t f[8];
    const uint8_t app_40a[] = {0x60, 0x06, 0xE0, 0x01, 0x0F, 0xA0, 0xE2, 0x33};
    const uint8_t app_10a[] = {0x60, 0x06, 0xE0, 0x01, 0x03, 0xE8, 0xE7, 0x05};
    renogy_build_write_single(0x60, RENOGY_REG_CURRENT_LIMIT,
                              renogy_current_limit_raw(40), f);
    assert(memcmp(f, app_40a, 8) == 0);
    renogy_build_write_single(0x60, RENOGY_REG_CURRENT_LIMIT,
                              renogy_current_limit_raw(10), f);
    assert(memcmp(f, app_10a, 8) == 0);

    // The correct reply echoes the request.
    assert(renogy_check_write_response(app_40a, app_40a, 8, NULL) == RENOGY_RESP_OK);
    // Transceiver echo followed by the charger's reply.
    uint8_t both[16];
    memcpy(both, app_40a, 8);
    memcpy(both + 8, app_40a, 8);
    assert(renogy_check_write_response(app_40a, both, 16, NULL) == RENOGY_RESP_OK);
    // A reply carrying a different value means the charger clamped it.
    uint8_t clamped[8] = {0x60, 0x06, 0xE0, 0x01, 0x07, 0xD0};
    append_crc(clamped, 6);
    assert(renogy_check_write_response(app_40a, clamped, 8, NULL) == RENOGY_RESP_MISMATCH);
    assert(renogy_check_write_response(app_40a, both, 0, NULL) == RENOGY_RESP_TIMEOUT);
}

static void test_current_limit_readback(void)
{
    const uint8_t req[] = {0x60, 0x03, 0xE0, 0x01, 0x00, 0x01, 0xEA, 0x7B};
    const uint8_t reply[] = {0x60, 0x03, 0x02, 0x07, 0xD0, 0x06, 0x20};
    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    uint8_t addr = 0;
    assert(renogy_check_read_response(req, reply, sizeof(reply), &payload,
                                      &payload_len, &addr, NULL) == RENOGY_RESP_OK);
    assert(addr == 0x60 && payload_len == 2);
    assert(renogy_decode_current_limit_a(payload, payload_len) == 20);

    // Same reply behind an echo of the request.
    uint8_t echoed[15];
    memcpy(echoed, req, 8);
    memcpy(echoed + 8, reply, sizeof(reply));
    assert(renogy_check_read_response(req, echoed, sizeof(echoed), &payload,
                                      &payload_len, NULL, NULL) == RENOGY_RESP_OK);
    assert(renogy_decode_current_limit_a(payload, payload_len) == 20);
    // An echo alone is no reply.
    assert(renogy_check_read_response(req, echoed, 8, NULL, NULL, NULL, NULL) ==
           RENOGY_RESP_TIMEOUT);

    uint8_t corrupt[sizeof(reply)];
    memcpy(corrupt, reply, sizeof(reply));
    corrupt[4] ^= 0x01;
    assert(renogy_check_read_response(req, corrupt, sizeof(corrupt), NULL, NULL,
                                      NULL, NULL) == RENOGY_RESP_BAD_CRC);
    assert(renogy_check_read_response(req, reply, 4, NULL, NULL, NULL, NULL) ==
           RENOGY_RESP_SHORT);
}

static void test_reply_address_rules(void)
{
    uint8_t req[8];
    uint8_t reply[7] = {0x60, 0x03, 0x02, 0x00, 0x60};
    append_crc(reply, 5);

    // The universal address accepts the charger's real ID in the reply.
    renogy_build_read(RENOGY_ADDR_UNIVERSAL, RENOGY_REG_ADDRESS, 1, req);
    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    uint8_t addr = 0;
    assert(renogy_check_read_response(req, reply, sizeof(reply), &payload,
                                      &payload_len, &addr, NULL) == RENOGY_RESP_OK);
    assert(addr == 0x60);
    assert(renogy_decode_address(payload, payload_len) == 0x60);

    // A specific address must match exactly (e.g. the bms-bridge at 0x20).
    renogy_build_read(0x20, RENOGY_REG_ADDRESS, 1, req);
    assert(renogy_check_read_response(req, reply, sizeof(reply), NULL, NULL,
                                      NULL, NULL) == RENOGY_RESP_WRONG_ADDRESS);

    // Asked for 2 words, got 1.
    renogy_build_read(0x60, RENOGY_REG_ADDRESS, 2, req);
    assert(renogy_check_read_response(req, reply, sizeof(reply), NULL, NULL,
                                      NULL, NULL) == RENOGY_RESP_WRONG_LENGTH);
}

static void test_exception_reply(void)
{
    uint8_t req[8];
    renogy_build_read(0x60, 0xE038, 1, req);
    uint8_t reply[5] = {0x60, 0x83, 0x02};
    append_crc(reply, 3);
    uint8_t code = 0;
    assert(renogy_check_read_response(req, reply, sizeof(reply), NULL, NULL,
                                      NULL, &code) == RENOGY_RESP_EXCEPTION);
    assert(code == 0x02);
}

static void put_word(uint8_t *payload, size_t index, uint16_t value)
{
    payload[index * 2] = value >> 8;
    payload[index * 2 + 1] = value & 0xFF;
}

static void test_telemetry_decode(void)
{
    uint8_t p[RENOGY_TELEMETRY_WORDS * 2] = {0};
    put_word(p, 0x00, 87);          // SOC %
    put_word(p, 0x01, 136);         // 13.6 V
    put_word(p, 0x02, 2534);        // 25.34 A
    put_word(p, 0x03, 0x2385);      // controller 35 C, battery -5 C
    put_word(p, 0x04, 142);         // 14.2 V alternator
    put_word(p, 0x05, 2610);
    put_word(p, 0x06, 371);
    put_word(p, 0x0B, 128);
    put_word(p, 0x0C, 144);
    put_word(p, 0x0D, 3999);
    put_word(p, 0x0F, 512);
    put_word(p, 0x11, 41);
    put_word(p, 0x13, 523);         // 0.523 kWh
    put_word(p, 0x15, 211);
    put_word(p, 0x16, 3);
    put_word(p, 0x17, 120);
    put_word(p, 0x18, 0x0001);      // total Ah 0x00010002 = 65538
    put_word(p, 0x19, 0x0002);
    put_word(p, 0x1C, 0x0000);
    put_word(p, 0x1D, 12345);       // 12.345 kWh

    renogy_telemetry_t t;
    assert(renogy_decode_telemetry(p, sizeof(p), &t));
    assert(t.soc_pct == 87);
    assert(fabsf(t.aux_battery_v - 13.6f) < 0.001f);
    assert(fabsf(t.charge_current_a - 25.34f) < 0.001f);
    assert(t.controller_temp_c == 35);
    assert(t.battery_temp_c == -5);
    assert(fabsf(t.alternator_v - 14.2f) < 0.001f);
    assert(fabsf(t.alternator_current_a - 26.10f) < 0.001f);
    assert(t.alternator_w == 371);
    assert(fabsf(t.daily_min_battery_v - 12.8f) < 0.001f);
    assert(fabsf(t.daily_max_battery_v - 14.4f) < 0.001f);
    assert(fabsf(t.daily_max_current_a - 39.99f) < 0.001f);
    assert(t.daily_max_w == 512);
    assert(t.daily_ah == 41);
    assert(fabsf(t.daily_kwh - 0.523f) < 0.0001f);
    assert(t.operation_days == 211);
    assert(t.overdischarge_count == 3);
    assert(t.full_charge_count == 120);
    assert(t.total_ah == 65538);
    assert(fabsf(t.total_kwh - 12.345f) < 0.001f);

    assert(!renogy_decode_telemetry(p, sizeof(p) - 2, &t));
}

static void test_status_monitor_and_model_decode(void)
{
    uint8_t s[6] = {0x00, 0x08, 0x04, 0x00, 0x00, 0x05};
    renogy_status_t st;
    assert(renogy_decode_status(s, sizeof(s), &st));
    assert(st.charging_state == 8);
    assert(strcmp(renogy_charging_state_name(st.charging_state), "dc_input") == 0);
    assert(st.faults_hi == 0x0400 && st.faults_lo == 0x0005);

    uint8_t m[6] = {0x01, 0x72, 0x00, 0x01, 0x00, 0x01};
    renogy_monitor_t mon;
    assert(renogy_decode_monitor(m, sizeof(m), &mon));
    assert(mon.output_w == 370 && mon.mode == 1 && mon.ign);
    assert(strcmp(renogy_monitor_mode_name(mon.mode), "starter_to_aux") == 0);

    const char sku[] = "RBC40D1U-G3     ";  // 16 bytes on the wire
    char model[17];
    assert(renogy_decode_model((const uint8_t *)sku, sizeof(sku) - 1, model, sizeof(model)));
    assert(strcmp(model, "RBC40D1U-G3") == 0);
}

static void test_fault_table_bits_are_unique(void)
{
    size_t count = 0;
    const renogy_fault_def_t *defs = renogy_fault_defs(&count);
    assert(count == 20);
    for (size_t i = 0; i < count; i++) {
        assert(defs[i].bit < 16);
        for (size_t j = i + 1; j < count; j++) {
            assert(!(defs[i].high_word == defs[j].high_word &&
                     defs[i].bit == defs[j].bit));
            assert(strcmp(defs[i].name, defs[j].name) != 0);
        }
    }
}

static void test_current_limit_allowlist(void)
{
    assert(renogy_current_limit_allowed(10));
    assert(renogy_current_limit_allowed(40));
    assert(renogy_current_limit_allowed(60));
    assert(!renogy_current_limit_allowed(0));
    assert(!renogy_current_limit_allowed(5));
    assert(!renogy_current_limit_allowed(25));
    assert(!renogy_current_limit_allowed(70));
    assert(renogy_current_limit_raw(60) == 0x1770);
}

int main(void)
{
    test_read_requests_match_captured_frames();
    test_current_limit_write_matches_app_frame();
    test_current_limit_readback();
    test_reply_address_rules();
    test_exception_reply();
    test_telemetry_decode();
    test_status_monitor_and_model_decode();
    test_fault_table_bits_are_unique();
    test_current_limit_allowlist();
    puts("Renogy core tests: ok");
    return 0;
}
