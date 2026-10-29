#include "renogy_core.h"

#include <ctype.h>
#include <string.h>

uint16_t renogy_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
        }
    }
    return crc;
}

// CRC is sent low byte first, unlike the big-endian register data.
static bool crc_ok(const uint8_t *frame, size_t len)
{
    if (len < 4) {
        return false;
    }
    uint16_t crc = renogy_crc16(frame, len - 2);
    return frame[len - 2] == (crc & 0xFF) && frame[len - 1] == (crc >> 8);
}

static size_t build_frame(uint8_t addr, uint8_t function, uint16_t a,
                          uint16_t b, uint8_t *out)
{
    out[0] = addr;
    out[1] = function;
    out[2] = a >> 8;
    out[3] = a & 0xFF;
    out[4] = b >> 8;
    out[5] = b & 0xFF;
    uint16_t crc = renogy_crc16(out, 6);
    out[6] = crc & 0xFF;
    out[7] = crc >> 8;
    return RENOGY_FRAME_REQUEST_LEN;
}

size_t renogy_build_read(uint8_t addr, uint16_t reg, uint16_t words,
                         uint8_t *out)
{
    return build_frame(addr, 0x03, reg, words, out);
}

size_t renogy_build_write_single(uint8_t addr, uint16_t reg, uint16_t value,
                                 uint8_t *out)
{
    return build_frame(addr, 0x06, reg, value, out);
}

static bool reply_address_ok(uint8_t requested, uint8_t replied)
{
    if (requested == RENOGY_ADDR_UNIVERSAL) {
        return replied >= 1 && replied <= 247;
    }
    return replied == requested;
}

// Handles a function|0x80 exception reply at f. Returns OK when f is not an
// exception, so the caller carries on with normal validation.
static renogy_resp_t check_exception(const uint8_t *req, const uint8_t *f,
                                     uint8_t *exception)
{
    if (!(f[1] & 0x80)) {
        return RENOGY_RESP_OK;
    }
    if (!crc_ok(f, 5)) {
        return RENOGY_RESP_BAD_CRC;
    }
    if (!reply_address_ok(req[0], f[0])) {
        return RENOGY_RESP_WRONG_ADDRESS;
    }
    if ((f[1] & 0x7F) != req[1]) {
        return RENOGY_RESP_WRONG_FUNCTION;
    }
    if (exception) {
        *exception = f[2];
    }
    return RENOGY_RESP_EXCEPTION;
}

renogy_resp_t renogy_check_read_response(const uint8_t *req,
                                         const uint8_t *rx, size_t rx_len,
                                         const uint8_t **payload,
                                         size_t *payload_len,
                                         uint8_t *reply_addr,
                                         uint8_t *exception)
{
    // An echo of the request alone (no reply behind it) is a timeout.
    size_t off = 0;
    if (rx_len >= RENOGY_FRAME_REQUEST_LEN &&
        memcmp(rx, req, RENOGY_FRAME_REQUEST_LEN) == 0) {
        off = RENOGY_FRAME_REQUEST_LEN;
    }
    const uint8_t *f = rx + off;
    size_t n = rx_len - off;
    if (n == 0) {
        return RENOGY_RESP_TIMEOUT;
    }
    if (n < 5) {
        return RENOGY_RESP_SHORT;
    }

    renogy_resp_t exc = check_exception(req, f, exception);
    if (exc != RENOGY_RESP_OK) {
        return exc;
    }

    size_t frame_len = (size_t)f[2] + 5;
    if (n < frame_len) {
        return RENOGY_RESP_SHORT;
    }
    if (!crc_ok(f, frame_len)) {
        return RENOGY_RESP_BAD_CRC;
    }
    if (!reply_address_ok(req[0], f[0])) {
        return RENOGY_RESP_WRONG_ADDRESS;
    }
    if (f[1] != req[1]) {
        return RENOGY_RESP_WRONG_FUNCTION;
    }
    uint16_t words = (uint16_t)(req[4] << 8 | req[5]);
    if (f[2] != words * 2) {
        return RENOGY_RESP_WRONG_LENGTH;
    }

    if (payload) {
        *payload = f + 3;
    }
    if (payload_len) {
        *payload_len = f[2];
    }
    if (reply_addr) {
        *reply_addr = f[0];
    }
    return RENOGY_RESP_OK;
}

renogy_resp_t renogy_check_write_response(const uint8_t *req,
                                          const uint8_t *rx, size_t rx_len,
                                          uint8_t *exception)
{
    // The correct reply is identical to the request, so only an exact
    // request+reply pair can be told apart from a bare echo.
    size_t off = 0;
    if (rx_len >= 2 * RENOGY_FRAME_REQUEST_LEN &&
        memcmp(rx, req, RENOGY_FRAME_REQUEST_LEN) == 0) {
        off = RENOGY_FRAME_REQUEST_LEN;
    }
    const uint8_t *f = rx + off;
    size_t n = rx_len - off;
    if (n == 0) {
        return RENOGY_RESP_TIMEOUT;
    }
    if (n < 5) {
        return RENOGY_RESP_SHORT;
    }

    renogy_resp_t exc = check_exception(req, f, exception);
    if (exc != RENOGY_RESP_OK) {
        return exc;
    }

    if (n < RENOGY_FRAME_REQUEST_LEN) {
        return RENOGY_RESP_SHORT;
    }
    if (!crc_ok(f, RENOGY_FRAME_REQUEST_LEN)) {
        return RENOGY_RESP_BAD_CRC;
    }
    if (f[0] != req[0]) {
        return RENOGY_RESP_WRONG_ADDRESS;
    }
    if (f[1] != req[1]) {
        return RENOGY_RESP_WRONG_FUNCTION;
    }
    if (memcmp(f, req, RENOGY_FRAME_REQUEST_LEN) != 0) {
        return RENOGY_RESP_MISMATCH;
    }
    return RENOGY_RESP_OK;
}

// ---------------------------------------------------------------------------
// Register decoding

static uint16_t word_at(const uint8_t *payload, size_t index)
{
    return (uint16_t)(payload[index * 2] << 8 | payload[index * 2 + 1]);
}

static uint32_t dword_at(const uint8_t *payload, size_t index)
{
    return (uint32_t)word_at(payload, index) << 16 | word_at(payload, index + 1);
}

// Renogy temperatures are sign-magnitude bytes: bit 7 is the sign.
static int temperature_byte(uint8_t raw)
{
    return (raw & 0x80) ? -(int)(raw & 0x7F) : (int)raw;
}

bool renogy_decode_telemetry(const uint8_t *payload, size_t len,
                             renogy_telemetry_t *out)
{
    if (len < RENOGY_TELEMETRY_WORDS * 2) {
        return false;
    }
    // Word index = register - 0x0100. Gaps (0x010A, 0x010E, ...) are
    // undocumented and ignored.
    memset(out, 0, sizeof(*out));
    out->soc_pct = word_at(payload, 0x00);
    out->aux_battery_v = word_at(payload, 0x01) * 0.1f;
    out->charge_current_a = word_at(payload, 0x02) * 0.01f;
    uint16_t temps = word_at(payload, 0x03);
    out->controller_temp_c = temperature_byte(temps >> 8);
    out->battery_temp_c = temperature_byte(temps & 0xFF);
    out->alternator_v = word_at(payload, 0x04) * 0.1f;
    out->alternator_current_a = word_at(payload, 0x05) * 0.01f;
    out->alternator_w = word_at(payload, 0x06);
    out->pv_v = word_at(payload, 0x07) * 0.1f;
    out->pv_current_a = word_at(payload, 0x08) * 0.01f;
    out->pv_w = word_at(payload, 0x09);
    out->daily_min_battery_v = word_at(payload, 0x0B) * 0.1f;
    out->daily_max_battery_v = word_at(payload, 0x0C) * 0.1f;
    out->daily_max_current_a = word_at(payload, 0x0D) * 0.01f;
    out->daily_max_w = word_at(payload, 0x0F);
    out->daily_ah = word_at(payload, 0x11);
    out->daily_kwh = word_at(payload, 0x13) * 0.001f;
    out->operation_days = word_at(payload, 0x15);
    out->overdischarge_count = word_at(payload, 0x16);
    out->full_charge_count = word_at(payload, 0x17);
    out->total_ah = dword_at(payload, 0x18);
    out->total_kwh = dword_at(payload, 0x1C) * 0.001f;
    return true;
}

bool renogy_decode_status(const uint8_t *payload, size_t len,
                          renogy_status_t *out)
{
    if (len < RENOGY_STATUS_WORDS * 2) {
        return false;
    }
    out->charging_state = word_at(payload, 0) & 0xFF;
    out->faults_hi = word_at(payload, 1);
    out->faults_lo = word_at(payload, 2);
    return true;
}

bool renogy_decode_monitor(const uint8_t *payload, size_t len,
                           renogy_monitor_t *out)
{
    if (len < RENOGY_MONITOR_WORDS * 2) {
        return false;
    }
    out->output_w = word_at(payload, 0);
    out->mode = word_at(payload, 1);
    out->ign = word_at(payload, 2) != 0;
    return true;
}

bool renogy_decode_model(const uint8_t *payload, size_t len,
                         char *out, size_t out_len)
{
    if (out_len == 0) {
        return false;
    }
    size_t n = len < out_len - 1 ? len : out_len - 1;
    for (size_t i = 0; i < n; i++) {
        out[i] = isprint(payload[i]) ? (char)payload[i] : ' ';
    }
    out[n] = '\0';
    while (n > 0 && out[n - 1] == ' ') {
        out[--n] = '\0';
    }
    return n > 0;
}

uint8_t renogy_decode_address(const uint8_t *payload, size_t len)
{
    if (len < 2) {
        return 0;
    }
    uint8_t addr = word_at(payload, 0) & 0xFF;
    return (addr >= 1 && addr <= 247) ? addr : 0;
}

int renogy_decode_current_limit_a(const uint8_t *payload, size_t len)
{
    if (len < 2) {
        return -1;
    }
    return (word_at(payload, 0) + 50) / 100;
}

bool renogy_current_limit_allowed(int amps)
{
    return amps >= RENOGY_CURRENT_LIMIT_MIN_A &&
           amps <= RENOGY_CURRENT_LIMIT_MAX_A &&
           amps % RENOGY_CURRENT_LIMIT_STEP_A == 0;
}

uint16_t renogy_current_limit_raw(int amps)
{
    return (uint16_t)(amps * 100);
}

const char *renogy_resp_name(renogy_resp_t resp)
{
    switch (resp) {
    case RENOGY_RESP_OK:             return "ok";
    case RENOGY_RESP_TIMEOUT:        return "timeout";
    case RENOGY_RESP_SHORT:          return "short_response";
    case RENOGY_RESP_BAD_CRC:        return "bad_crc";
    case RENOGY_RESP_EXCEPTION:      return "exception";
    case RENOGY_RESP_WRONG_ADDRESS:  return "wrong_address";
    case RENOGY_RESP_WRONG_FUNCTION: return "wrong_function";
    case RENOGY_RESP_WRONG_LENGTH:   return "wrong_length";
    case RENOGY_RESP_MISMATCH:       return "mismatch";
    }
    return "unknown";
}

const char *renogy_charging_state_name(uint8_t state)
{
    switch (state) {
    case 0: return "not_charging";
    case 2: return "mppt";
    case 3: return "equalization";
    case 4: return "boost";
    case 5: return "float";
    case 6: return "current_limit";
    case 8: return "dc_input";
    default: return "unknown";
    }
}

const char *renogy_monitor_mode_name(uint16_t mode)
{
    switch (mode) {
    case 0: return "standby";
    case 1: return "starter_to_aux";
    case 2: return "aux_to_starter";
    case 3: return "solar_to_aux";
    case 4: return "solar_and_starter_to_aux";
    case 5: return "solar_to_starter";
    default: return "unknown";
    }
}

static const renogy_fault_def_t s_faults[] = {
    {true, 11, "aux_low_temp_charge_stop"},
    {true, 10, "bms_overcharge"},
    {true,  9, "starter_reverse"},
    {true,  8, "alternator_overvoltage"},
    {true,  5, "alternator_overcurrent"},
    {true,  4, "controller_overheat_2"},
    {true,  2, "starter_current_limit"},
    {true,  1, "starter_low_voltage"},
    {false, 12, "pv_reverse"},
    {false, 11, "load_short_circuit"},
    {false, 10, "load_overcurrent"},
    {false,  9, "pv_overvoltage"},
    {false,  8, "fan_alarm"},
    {false,  7, "pv_overpower"},
    {false,  6, "aux_overtemp"},
    {false,  5, "controller_overheat_1"},
    {false,  3, "aux_reverse"},
    {false,  2, "aux_undervoltage_warning"},
    {false,  1, "aux_overvoltage"},
    {false,  0, "aux_overdischarge"},
};

const renogy_fault_def_t *renogy_fault_defs(size_t *count)
{
    *count = sizeof(s_faults) / sizeof(s_faults[0]);
    return s_faults;
}
