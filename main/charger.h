#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"
#include "renogy_core.h"

// Renogy RBC40D1U DC-DC charger on its RJ45 RS485 port (pin 2 = A, 3 = B,
// 4 = GND), Modbus RTU 9600 8N1, through a 3.3 V auto-direction transceiver
// (TX/RX only, no DE pin). UART0 is available because the console is
// USB-Serial-JTAG only (sdkconfig.defaults).
//
// The gateway must be the only Modbus master on this bus: unplug the BT-2
// dongle and the esp32-renogy display. If unsolicited traffic shows up anyway
// the driver stops transmitting until the bus has been quiet for a full poll
// interval, rather than colliding with another master.
//
// Default pins avoid the modem (17/18), BMS (1/2), SD (4/5/6, CD 46), I2C
// (15/16), LED (38), modem power/DTR/RI (21/45/40), octal PSRAM (33-37) and
// UART0's ROM-console pads (43/44, which carry boot output). Confirm against
// the physical header; they are reconfigurable from the web UI.
#define CHARGER_UART_PORT  UART_NUM_0
#define CHARGER_TX_PIN     41
#define CHARGER_RX_PIN     42
#define CHARGER_BAUD       9600

typedef struct {
    bool enabled;             // polling enabled (NVS chgcfg/enabled)
    int tx_pin;               // NVS chgcfg/tx, default CHARGER_TX_PIN
    int rx_pin;               // NVS chgcfg/rx, default CHARGER_RX_PIN
    bool comm_ok;             // most recent poll cycle succeeded
    bool ever_ok;
    bool foreign_master;      // another master heard; transmitting paused
    uint8_t address;          // discovered Modbus ID, 0 = not yet
    char model[17];
    uint32_t poll_count;
    uint32_t fail_count;
    char last_error[40];      // most recent failed transaction, "" if none
    int64_t last_ok_us;

    bool telemetry_valid;
    renogy_telemetry_t telemetry;
    bool status_valid;
    renogy_status_t status;
    bool monitor_valid;
    renogy_monitor_t monitor;
    int current_limit_a;      // read back from 0xE001, -1 = unknown

    uint32_t write_count;     // confirmed writes since boot
    uint32_t write_fail_count;
    char last_write[96];      // outcome of the most recent write attempt
} charger_status_t;

// Start the polling task. Call after datalog_init(). With nothing wired the
// task probes quietly every 30 s; once the charger answers it polls every
// 10 s.
void charger_init(void);

void charger_get_status(charger_status_t *out);

// Append the "charger" object to the shared /api/status response.
void charger_status_json(cJSON *root);

// Persist the enable flag and UART TX/RX GPIOs to NVS; takes effect within
// one poll cycle. Changing the pins rebuilds the UART and re-discovers the
// charger from a clean "not detected" state.
esp_err_t charger_set_options(bool enabled, int tx_pin, int rx_pin);

// Set the charging current limit (0xE001) to one of the app's 10-60 A
// choices and confirm it by reading the register back. Runs on the charger
// task (all UART traffic stays on one thread); blocks the caller for at most
// a few seconds. ESP_ERR_INVALID_ARG: value not allowed. ESP_ERR_INVALID_STATE:
// charger offline, not discovered, another master on the bus, or a write
// already in flight. ESP_ERR_TIMEOUT / ESP_FAIL: write not confirmed. msg
// always describes the outcome.
esp_err_t charger_set_current_limit(int amps, char *msg, size_t msg_len);
