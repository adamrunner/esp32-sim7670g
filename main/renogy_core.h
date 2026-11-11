#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Renogy DCC (RBC40D1U) Modbus RTU protocol: frame building, response
// validation and register decoding, with no ESP-IDF dependencies so the host
// tests can exercise it. Register map and field evidence live in
// ~/Code/Renogy/dcc-register-map.md; this is a C port of the decode in
// ~/Code/Renogy/esp32-renogy/main/renogy_protocol.cpp.

// 0xFF is Renogy's "universal" address: the charger answers it as if it were
// its configured ID, which is how the real address is discovered. The BT-2
// capture on this truck's charger showed 0x60.
#define RENOGY_ADDR_UNIVERSAL  0xFF
#define RENOGY_ADDR_DEFAULT    0x60

#define RENOGY_REG_MODEL          0x000C  // 8 words, ASCII SKU
#define RENOGY_REG_ADDRESS        0x001A  // 1 word, low byte = Modbus ID
#define RENOGY_REG_TELEMETRY      0x0100  // 30 words, 0x0100..0x011D
#define RENOGY_REG_STATUS         0x0120  // 3 words: state, faults hi, lo
#define RENOGY_REG_MONITOR        0x0124  // 3 words: output W, mode, IGN
#define RENOGY_REG_CURRENT_LIMIT  0xE001  // 1 word, hundredths of an amp

#define RENOGY_MODEL_WORDS      8
#define RENOGY_TELEMETRY_WORDS  30
#define RENOGY_STATUS_WORDS     3
#define RENOGY_MONITOR_WORDS    3

#define RENOGY_FRAME_REQUEST_LEN 8
// Largest response we ask for: 30-word telemetry = 5 + 60 bytes, plus room
// for a transceiver that echoes the 8-byte request ahead of it.
#define RENOGY_FRAME_MAX         (RENOGY_FRAME_REQUEST_LEN + 5 + 2 * 30)

// Current-limit choices the Renogy app offers for the RBC40D1U-G3. Only
// these values were observed on the bus, so writes are restricted to them.
#define RENOGY_CURRENT_LIMIT_MIN_A   10
#define RENOGY_CURRENT_LIMIT_MAX_A   60
#define RENOGY_CURRENT_LIMIT_STEP_A  10

typedef enum {
    RENOGY_RESP_OK = 0,
    RENOGY_RESP_TIMEOUT,        // nothing received
    RENOGY_RESP_SHORT,          // fewer bytes than the smallest valid frame
    RENOGY_RESP_BAD_CRC,
    RENOGY_RESP_EXCEPTION,      // well-formed Modbus exception reply
    RENOGY_RESP_WRONG_ADDRESS,
    RENOGY_RESP_WRONG_FUNCTION,
    RENOGY_RESP_WRONG_LENGTH,
    RENOGY_RESP_MISMATCH,       // write reply did not echo the request
} renogy_resp_t;

typedef struct {
    float soc_pct;              // charger's own estimate; the JBD is authoritative
    float aux_battery_v;
    float charge_current_a;     // total into the aux (house) battery
    int controller_temp_c;
    int battery_temp_c;
    float alternator_v;         // starter-battery / alternator input
    float alternator_current_a;
    uint16_t alternator_w;
    float pv_v;                 // zero on the non-solar RBC40D1U
    float pv_current_a;
    uint16_t pv_w;
    float daily_min_battery_v;
    float daily_max_battery_v;
    float daily_max_current_a;
    uint16_t daily_max_w;
    uint16_t daily_ah;
    float daily_kwh;
    uint16_t operation_days;
    uint16_t overdischarge_count;
    uint16_t full_charge_count;
    uint32_t total_ah;
    float total_kwh;
} renogy_telemetry_t;

typedef struct {
    uint8_t charging_state;     // 0x0120 low byte, see renogy_charging_state_name
    uint16_t faults_hi;         // 0x0121
    uint16_t faults_lo;         // 0x0122
} renogy_status_t;

typedef struct {
    uint16_t output_w;          // 0x0124 "actual output power"; reads 0 on the
                                // truck's RBC40D1U while charging, so the UI
                                // uses aux_battery_v * charge_current_a
    uint16_t mode;              // 0x0125, see renogy_monitor_mode_name
    bool ign;                   // 0x0126 IGN sense line connected
} renogy_monitor_t;

typedef struct {
    bool high_word;             // bit lives in faults_hi (0x0121) vs faults_lo
    uint8_t bit;
    const char *name;
} renogy_fault_def_t;

uint16_t renogy_crc16(const uint8_t *data, size_t len);

// Build an 8-byte request into out (must hold RENOGY_FRAME_REQUEST_LEN).
size_t renogy_build_read(uint8_t addr, uint16_t reg, uint16_t words,
                         uint8_t *out);
size_t renogy_build_write_single(uint8_t addr, uint16_t reg, uint16_t value,
                                 uint8_t *out);

// Validate a reply to the 8-byte read request `req`. A leading echo of the
// request (half-duplex transceivers that don't blank RX while sending) is
// skipped. When the request used the universal address, any 1..247 reply
// address is accepted. On OK, *payload / *payload_len point at the data bytes
// inside rx. On EXCEPTION, *exception holds the Modbus exception code.
renogy_resp_t renogy_check_read_response(const uint8_t *req,
                                         const uint8_t *rx, size_t rx_len,
                                         const uint8_t **payload,
                                         size_t *payload_len,
                                         uint8_t *reply_addr,
                                         uint8_t *exception);

// Validate the reply to an 0x06 write-single request. A correct reply is a
// byte-for-byte echo of the request, which a local transceiver echo can also
// produce, so callers must confirm a write by reading the register back.
renogy_resp_t renogy_check_write_response(const uint8_t *req,
                                          const uint8_t *rx, size_t rx_len,
                                          uint8_t *exception);

// Decoders take the payload from renogy_check_read_response and return false
// if it is shorter than the block they expect.
bool renogy_decode_telemetry(const uint8_t *payload, size_t len,
                             renogy_telemetry_t *out);
bool renogy_decode_status(const uint8_t *payload, size_t len,
                          renogy_status_t *out);
bool renogy_decode_monitor(const uint8_t *payload, size_t len,
                           renogy_monitor_t *out);
// Copies the printable SKU, trailing spaces/NULs trimmed. out_len >= 17.
bool renogy_decode_model(const uint8_t *payload, size_t len,
                         char *out, size_t out_len);
// Low byte of 0x001A; 0 if not a valid 1..247 Modbus ID.
uint8_t renogy_decode_address(const uint8_t *payload, size_t len);
// Charging current limit in whole amps from the raw 0xE001 value.
int renogy_decode_current_limit_a(const uint8_t *payload, size_t len);

bool renogy_current_limit_allowed(int amps);
uint16_t renogy_current_limit_raw(int amps);

const char *renogy_resp_name(renogy_resp_t resp);
const char *renogy_charging_state_name(uint8_t state);
const char *renogy_monitor_mode_name(uint16_t mode);
const renogy_fault_def_t *renogy_fault_defs(size_t *count);
