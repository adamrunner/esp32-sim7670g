#include "charger.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "nvs.h"

#include "datalog.h"
#include "event_journal.h"
#include "timesync.h"

static const char *TAG = "charger";

#define NVS_NS "chgcfg"

#define POLL_MS             10000  // same cadence as the BMS
#define POLL_PROBE_MS       30000  // charger has never answered
#define RESPONSE_TIMEOUT_MS 500    // what esp32-renogy uses against this unit
#define TURNAROUND_MS       50     // bus idle between transactions
#define LISTEN_MS           3000   // quiet-bus check after (re)opening the UART
// After this many failed cycles in a row, forget the address and rediscover
// (the charger may have been swapped or re-addressed).
#define FAILS_BEFORE_REDISCOVER 6
#define WRITE_WAIT_MS       4000

static SemaphoreHandle_t s_mutex;
static charger_status_t s_status;
// Set by charger_set_options() when the pins change; the task rebuilds the
// UART so all UART calls stay on the polling thread.
static bool s_reconfig;
static bool s_uart_open;
static int s_open_tx = -1, s_open_rx = -1;

// Current-limit write handoff: the HTTP task posts s_write_amps and wakes the
// charger task, which performs the write and signals s_write_done. A pending
// request (s_write_amps > 0) blocks new ones even if its caller gave up
// waiting, so a late completion can never be mistaken for a newer request's.
static SemaphoreHandle_t s_wake;
static SemaphoreHandle_t s_write_done;
static int s_write_amps;
static esp_err_t s_write_result;
static char s_write_msg[96];

static void load_options(charger_status_t *st)
{
    uint8_t en = 1;
    int32_t tx = CHARGER_TX_PIN, rx = CHARGER_RX_PIN;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "enabled", &en);
        nvs_get_i32(nvs, "tx", &tx);
        nvs_get_i32(nvs, "rx", &rx);
        nvs_close(nvs);
    }
    st->enabled = en != 0;
    st->tx_pin = tx;
    st->rx_pin = rx;
}

esp_err_t charger_set_options(bool enabled, int tx_pin, int rx_pin)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_u8(nvs, "enabled", enabled ? 1 : 0);
    nvs_set_i32(nvs, "tx", tx_pin);
    nvs_set_i32(nvs, "rx", rx_pin);
    err = nvs_commit(nvs);
    nvs_close(nvs);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool pins_changed = tx_pin != s_status.tx_pin || rx_pin != s_status.rx_pin;
    s_status.enabled = enabled;
    s_status.tx_pin = tx_pin;
    s_status.rx_pin = rx_pin;
    if (pins_changed) {
        s_reconfig = true;
        s_status.comm_ok = false;
        s_status.ever_ok = false;
        s_status.last_ok_us = 0;
        s_status.address = 0;
        s_status.foreign_master = false;
    }
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_wake);
    return err;
}

void charger_get_status(charger_status_t *out)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_mutex);
}

void charger_status_json(cJSON *root)
{
    charger_status_t c;
    charger_get_status(&c);

    cJSON *chg = cJSON_AddObjectToObject(root, "charger");
    cJSON_AddBoolToObject(chg, "enabled", c.enabled);
    cJSON_AddNumberToObject(chg, "tx_pin", c.tx_pin);
    cJSON_AddNumberToObject(chg, "rx_pin", c.rx_pin);
    cJSON_AddBoolToObject(chg, "comm_ok", c.comm_ok);
    cJSON_AddBoolToObject(chg, "ever_ok", c.ever_ok);
    cJSON_AddBoolToObject(chg, "foreign_master", c.foreign_master);
    cJSON_AddNumberToObject(chg, "polls", c.poll_count);
    cJSON_AddNumberToObject(chg, "fails", c.fail_count);
    cJSON_AddStringToObject(chg, "last_error", c.last_error);
    if (c.address) {
        cJSON_AddNumberToObject(chg, "address", c.address);
    }
    if (c.model[0]) {
        cJSON_AddStringToObject(chg, "model", c.model);
    }
    if (c.last_ok_us) {
        cJSON_AddNumberToObject(chg, "age_s",
                                (double)((esp_timer_get_time() - c.last_ok_us) / 1000000));
    }
    if (c.telemetry_valid) {
        const renogy_telemetry_t *t = &c.telemetry;
        cJSON_AddNumberToObject(chg, "aux_v", t->aux_battery_v);
        cJSON_AddNumberToObject(chg, "charge_a", t->charge_current_a);
        cJSON_AddNumberToObject(chg, "soc_pct", t->soc_pct);
        cJSON_AddNumberToObject(chg, "controller_temp_c", t->controller_temp_c);
        cJSON_AddNumberToObject(chg, "battery_temp_c", t->battery_temp_c);
        cJSON_AddNumberToObject(chg, "alternator_v", t->alternator_v);
        cJSON_AddNumberToObject(chg, "alternator_a", t->alternator_current_a);
        cJSON_AddNumberToObject(chg, "alternator_w", t->alternator_w);
        cJSON_AddNumberToObject(chg, "daily_min_v", t->daily_min_battery_v);
        cJSON_AddNumberToObject(chg, "daily_max_v", t->daily_max_battery_v);
        cJSON_AddNumberToObject(chg, "daily_max_a", t->daily_max_current_a);
        cJSON_AddNumberToObject(chg, "daily_max_w", t->daily_max_w);
        cJSON_AddNumberToObject(chg, "daily_ah", t->daily_ah);
        cJSON_AddNumberToObject(chg, "daily_kwh", t->daily_kwh);
        cJSON_AddNumberToObject(chg, "operation_days", t->operation_days);
        cJSON_AddNumberToObject(chg, "overdischarge_count", t->overdischarge_count);
        cJSON_AddNumberToObject(chg, "full_charge_count", t->full_charge_count);
        cJSON_AddNumberToObject(chg, "total_ah", t->total_ah);
        cJSON_AddNumberToObject(chg, "total_kwh", t->total_kwh);
    }
    if (c.status_valid) {
        cJSON_AddStringToObject(chg, "state",
                                renogy_charging_state_name(c.status.charging_state));
        cJSON_AddNumberToObject(chg, "state_raw", c.status.charging_state);
        cJSON_AddNumberToObject(chg, "faults_hi", c.status.faults_hi);
        cJSON_AddNumberToObject(chg, "faults_lo", c.status.faults_lo);
        // Active fault names only; an empty array means all clear.
        cJSON *faults = cJSON_AddArrayToObject(chg, "faults");
        size_t count = 0;
        const renogy_fault_def_t *defs = renogy_fault_defs(&count);
        for (size_t i = 0; i < count; i++) {
            uint16_t word = defs[i].high_word ? c.status.faults_hi : c.status.faults_lo;
            if (word & (1u << defs[i].bit)) {
                cJSON_AddItemToArray(faults, cJSON_CreateString(defs[i].name));
            }
        }
    }
    if (c.monitor_valid) {
        cJSON_AddNumberToObject(chg, "output_w", c.monitor.output_w);
        cJSON_AddStringToObject(chg, "mode", renogy_monitor_mode_name(c.monitor.mode));
        cJSON_AddBoolToObject(chg, "ign", c.monitor.ign);
    }
    if (c.current_limit_a >= 0) {
        cJSON_AddNumberToObject(chg, "current_limit_a", c.current_limit_a);
    }
    cJSON_AddNumberToObject(chg, "writes", c.write_count);
    cJSON_AddNumberToObject(chg, "write_fails", c.write_fail_count);
    cJSON_AddStringToObject(chg, "last_write", c.last_write);
}

// ---------------------------------------------------------------------------
// UART / Modbus transport (charger task only)

static void uart_close(void)
{
    if (!s_uart_open) {
        return;
    }
    uart_driver_delete(CHARGER_UART_PORT);
    // Detach the old pads from the UART matrix so a pin move doesn't leave
    // the previous TX still driving the transceiver.
    gpio_reset_pin(s_open_tx);
    gpio_reset_pin(s_open_rx);
    s_uart_open = false;
}

static bool uart_open(int tx_pin, int rx_pin)
{
    const uart_config_t cfg = {
        .baud_rate = CHARGER_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_driver_install(CHARGER_UART_PORT, 512, 0, 0, NULL, 0) != ESP_OK) {
        return false;
    }
    if (uart_param_config(CHARGER_UART_PORT, &cfg) != ESP_OK ||
        uart_set_pin(CHARGER_UART_PORT, tx_pin, rx_pin,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        uart_driver_delete(CHARGER_UART_PORT);
        return false;
    }
    // Idle-high RX with nothing wired, so noise on a floating pad isn't
    // mistaken for another bus master.
    gpio_pullup_en(rx_pin);
    s_uart_open = true;
    s_open_tx = tx_pin;
    s_open_rx = rx_pin;
    return true;
}

// A complete reply to req sits in rx, allowing for a leading echo of req.
static bool frame_complete(const uint8_t *req, const uint8_t *rx, size_t n)
{
    size_t off = 0;
    if (n >= RENOGY_FRAME_REQUEST_LEN &&
        memcmp(rx, req, RENOGY_FRAME_REQUEST_LEN) == 0) {
        if (req[1] == 0x06) {
            // A write reply is identical to its echo, so 8 matching bytes
            // can't end the wait early; only a second copy can.
            return n >= 2 * RENOGY_FRAME_REQUEST_LEN;
        }
        off = RENOGY_FRAME_REQUEST_LEN;
    }
    const uint8_t *f = rx + off;
    n -= off;
    if (n < 5) {
        return false;
    }
    if (f[1] & 0x80) {
        return true;  // 5-byte exception reply
    }
    if (req[1] == 0x03) {
        return n >= (size_t)f[2] + 5;
    }
    return n >= RENOGY_FRAME_REQUEST_LEN;
}

static size_t transact(const uint8_t *req, uint8_t *rx, size_t rx_size)
{
    uart_flush_input(CHARGER_UART_PORT);
    uart_write_bytes(CHARGER_UART_PORT, req, RENOGY_FRAME_REQUEST_LEN);
    uart_wait_tx_done(CHARGER_UART_PORT, pdMS_TO_TICKS(100));

    int64_t deadline = esp_timer_get_time() + RESPONSE_TIMEOUT_MS * 1000LL;
    size_t total = 0;
    while (total < rx_size && esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(CHARGER_UART_PORT, rx + total, rx_size - total,
                                pdMS_TO_TICKS(20));
        if (n > 0) {
            total += n;
            if (frame_complete(req, rx, total)) {
                break;
            }
        }
    }
    vTaskDelay(pdMS_TO_TICKS(TURNAROUND_MS));
    return total;
}

static void note_error(uint16_t reg, renogy_resp_t r, uint8_t exception)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (r == RENOGY_RESP_EXCEPTION) {
        snprintf(s_status.last_error, sizeof(s_status.last_error),
                 "0x%04X: exception 0x%02X", reg, exception);
    } else {
        snprintf(s_status.last_error, sizeof(s_status.last_error),
                 "0x%04X: %s", reg, renogy_resp_name(r));
    }
    xSemaphoreGive(s_mutex);
}

// Read `words` registers at `reg`. rx must hold RENOGY_FRAME_MAX bytes; on OK
// *payload points into it.
static renogy_resp_t read_regs(uint8_t addr, uint16_t reg, uint16_t words,
                               uint8_t *rx, const uint8_t **payload,
                               size_t *payload_len, uint8_t *reply_addr)
{
    uint8_t req[RENOGY_FRAME_REQUEST_LEN];
    renogy_build_read(addr, reg, words, req);
    size_t n = transact(req, rx, RENOGY_FRAME_MAX);
    uint8_t exception = 0;
    renogy_resp_t r = renogy_check_read_response(req, rx, n, payload,
                                                 payload_len, reply_addr,
                                                 &exception);
    if (r != RENOGY_RESP_OK) {
        note_error(reg, r, exception);
    }
    return r;
}

// Bytes that arrived while we weren't transacting can only come from another
// master (or its slave replies). Consumes them.
static bool bus_had_foreign_traffic(void)
{
    size_t buffered = 0;
    uart_get_buffered_data_len(CHARGER_UART_PORT, &buffered);
    uart_flush_input(CHARGER_UART_PORT);
    return buffered > 0;
}

// ---------------------------------------------------------------------------
// Polling

// Ask the universal address who is there, then fall back to the address the
// BT-2 capture showed. Returns the Modbus ID, or 0.
static uint8_t discover(uint8_t *rx)
{
    const uint8_t *payload;
    size_t len;
    uint8_t reply_addr = 0;
    if (read_regs(RENOGY_ADDR_UNIVERSAL, RENOGY_REG_ADDRESS, 1, rx,
                  &payload, &len, &reply_addr) == RENOGY_RESP_OK) {
        uint8_t addr = renogy_decode_address(payload, len);
        return addr ? addr : reply_addr;
    }
    if (read_regs(RENOGY_ADDR_DEFAULT, RENOGY_REG_ADDRESS, 1, rx,
                  &payload, &len, NULL) == RENOGY_RESP_OK) {
        return RENOGY_ADDR_DEFAULT;
    }
    return 0;
}

static void note_fault_change(uint16_t hi, uint16_t lo)
{
    char details[48];
    snprintf(details, sizeof(details), "{\"faults_hi\":%u,\"faults_lo\":%u}",
             (unsigned)hi, (unsigned)lo);
    bool active = hi || lo;
    event_journal_emit(
        "charger", active ? "faults_active" : "faults_cleared",
        active ? EVENT_SEVERITY_WARN : EVENT_SEVERITY_INFO,
        "fault_bits_changed", details, true, 0
    );
}

// One full read cycle. Returns true if the core telemetry block was read.
static bool poll_cycle(void)
{
    static uint8_t rx[RENOGY_FRAME_MAX];
    const uint8_t *payload;
    size_t len;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint8_t addr = s_status.address;
    bool have_model = s_status.model[0] != '\0';
    xSemaphoreGive(s_mutex);

    if (!addr) {
        addr = discover(rx);
        if (!addr) {
            return false;
        }
        ESP_LOGI(TAG, "charger found at Modbus address 0x%02X", addr);
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.address = addr;
        xSemaphoreGive(s_mutex);
        have_model = false;
    }

    if (!have_model &&
        read_regs(addr, RENOGY_REG_MODEL, RENOGY_MODEL_WORDS, rx,
                  &payload, &len, NULL) == RENOGY_RESP_OK) {
        char model[17];
        if (renogy_decode_model(payload, len, model, sizeof(model))) {
            ESP_LOGI(TAG, "model %s", model);
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            strlcpy(s_status.model, model, sizeof(s_status.model));
            xSemaphoreGive(s_mutex);
        }
    }

    renogy_telemetry_t t;
    bool telemetry_ok =
        read_regs(addr, RENOGY_REG_TELEMETRY, RENOGY_TELEMETRY_WORDS, rx,
                  &payload, &len, NULL) == RENOGY_RESP_OK &&
        renogy_decode_telemetry(payload, len, &t);

    renogy_status_t st;
    bool status_ok =
        read_regs(addr, RENOGY_REG_STATUS, RENOGY_STATUS_WORDS, rx,
                  &payload, &len, NULL) == RENOGY_RESP_OK &&
        renogy_decode_status(payload, len, &st);

    renogy_monitor_t mon;
    bool monitor_ok =
        read_regs(addr, RENOGY_REG_MONITOR, RENOGY_MONITOR_WORDS, rx,
                  &payload, &len, NULL) == RENOGY_RESP_OK &&
        renogy_decode_monitor(payload, len, &mon);

    int limit = -1;
    if (read_regs(addr, RENOGY_REG_CURRENT_LIMIT, 1, rx, &payload, &len,
                  NULL) == RENOGY_RESP_OK) {
        limit = renogy_decode_current_limit_a(payload, len);
    }

    bool faults_changed = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (telemetry_ok) {
        s_status.telemetry = t;
        s_status.telemetry_valid = true;
    }
    if (status_ok) {
        faults_changed = !s_status.status_valid
            ? (st.faults_hi || st.faults_lo)
            : (st.faults_hi != s_status.status.faults_hi ||
               st.faults_lo != s_status.status.faults_lo);
        s_status.status = st;
        s_status.status_valid = true;
    }
    if (monitor_ok) {
        s_status.monitor = mon;
        s_status.monitor_valid = true;
    }
    if (limit >= 0) {
        s_status.current_limit_a = limit;
    }
    if (telemetry_ok && status_ok && monitor_ok && limit >= 0) {
        s_status.last_error[0] = '\0';
    }

    charger_snapshot_t snap = {0};
    if (telemetry_ok) {
        int64_t now = esp_timer_get_time();
        const renogy_status_t *ss = &s_status.status;
        const renogy_monitor_t *sm = &s_status.monitor;
        snap = (charger_snapshot_t){
            .real_timestamp = timesync_valid() ? time(NULL) : 0,
            .elapsed_sec = (uint32_t)(now / 1000000),
            .aux_battery_v = t.aux_battery_v,
            .charge_current_a = t.charge_current_a,
            .output_w = s_status.monitor_valid ? sm->output_w : 0,
            .alternator_v = t.alternator_v,
            .alternator_current_a = t.alternator_current_a,
            .alternator_w = t.alternator_w,
            .soc_pct = t.soc_pct,
            .controller_temp_c = t.controller_temp_c,
            .battery_temp_c = t.battery_temp_c,
            .charging_state = s_status.status_valid ? ss->charging_state : 0,
            .monitor_mode = s_status.monitor_valid ? sm->mode : 0,
            .ign = s_status.monitor_valid && sm->ign,
            .faults_hi = s_status.status_valid ? ss->faults_hi : 0,
            .faults_lo = s_status.status_valid ? ss->faults_lo : 0,
            .current_limit_a = s_status.current_limit_a,
            .daily_ah = t.daily_ah,
            .daily_kwh = t.daily_kwh,
            .total_ah = t.total_ah,
            .total_kwh = t.total_kwh,
        };
    }
    xSemaphoreGive(s_mutex);

    if (faults_changed) {
        note_fault_change(st.faults_hi, st.faults_lo);
    }
    if (telemetry_ok) {
        datalog_submit_charger(&snap);
    }
    return telemetry_ok;
}

// ---------------------------------------------------------------------------
// Current-limit write (charger task side)

static esp_err_t perform_current_limit_write(int amps, char *msg, size_t msg_len)
{
    static uint8_t rx[RENOGY_FRAME_MAX];

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint8_t addr = s_status.address;
    bool ready = s_status.enabled && s_status.comm_ok && addr &&
                 !s_status.foreign_master;
    int before = s_status.current_limit_a;
    xSemaphoreGive(s_mutex);
    if (!ready) {
        snprintf(msg, msg_len, "charger not online");
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t req[RENOGY_FRAME_REQUEST_LEN];
    renogy_build_write_single(addr, RENOGY_REG_CURRENT_LIMIT,
                              renogy_current_limit_raw(amps), req);
    size_t n = transact(req, rx, sizeof(rx));
    uint8_t exception = 0;
    renogy_resp_t wr = renogy_check_write_response(req, rx, n, &exception);

    // The write reply can be indistinguishable from a transceiver echo, so
    // the register's readback is what decides success.
    const uint8_t *payload;
    size_t len;
    int readback = -1;
    if (read_regs(addr, RENOGY_REG_CURRENT_LIMIT, 1, rx, &payload, &len,
                  NULL) == RENOGY_RESP_OK) {
        readback = renogy_decode_current_limit_a(payload, len);
    }

    esp_err_t result;
    if (readback == amps) {
        result = ESP_OK;
        snprintf(msg, msg_len, "current limit set to %d A (was %d A)", amps, before);
    } else if (wr == RENOGY_RESP_EXCEPTION) {
        result = ESP_FAIL;
        snprintf(msg, msg_len, "charger rejected %d A (exception 0x%02X); reads %d A",
                 amps, exception, readback);
    } else if (readback < 0) {
        result = ESP_ERR_TIMEOUT;
        snprintf(msg, msg_len, "write %s; readback failed, limit unknown",
                 renogy_resp_name(wr));
    } else {
        result = ESP_FAIL;
        snprintf(msg, msg_len, "write %s; charger still reads %d A",
                 renogy_resp_name(wr), readback);
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (readback >= 0) {
        s_status.current_limit_a = readback;
    }
    if (result == ESP_OK) {
        s_status.write_count++;
    } else {
        s_status.write_fail_count++;
    }
    strlcpy(s_status.last_write, msg, sizeof(s_status.last_write));
    xSemaphoreGive(s_mutex);

    // Every setting change is an audit record, successful or not.
    char details[96];
    snprintf(details, sizeof(details),
             "{\"from_a\":%d,\"to_a\":%d,\"readback_a\":%d,\"write\":\"%s\"}",
             before, amps, readback, renogy_resp_name(wr));
    event_journal_emit(
        "charger", "current_limit_write",
        result == ESP_OK ? EVENT_SEVERITY_INFO : EVENT_SEVERITY_ERROR,
        result == ESP_OK ? "confirmed" : "not_confirmed", details, true, 0
    );
    ESP_LOGI(TAG, "%s", msg);
    return result;
}

static void service_pending_write(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int amps = s_write_amps;
    xSemaphoreGive(s_mutex);
    if (amps <= 0) {
        return;
    }

    char msg[sizeof(s_write_msg)];
    esp_err_t result = perform_current_limit_write(amps, msg, sizeof(msg));

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_write_result = result;
    strlcpy(s_write_msg, msg, sizeof(s_write_msg));
    s_write_amps = 0;
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_write_done);
}

esp_err_t charger_set_current_limit(int amps, char *msg, size_t msg_len)
{
    if (!renogy_current_limit_allowed(amps)) {
        snprintf(msg, msg_len, "current limit must be %d-%d A in %d A steps",
                 RENOGY_CURRENT_LIMIT_MIN_A, RENOGY_CURRENT_LIMIT_MAX_A,
                 RENOGY_CURRENT_LIMIT_STEP_A);
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const char *refusal = NULL;
    if (s_write_amps > 0) {
        refusal = "a current-limit write is already in progress";
    } else if (!s_status.enabled) {
        refusal = "charger polling is disabled";
    } else if (s_status.foreign_master) {
        refusal = "another Modbus master is on the bus; unplug the BT-2";
    } else if (!s_status.comm_ok || !s_status.address) {
        refusal = "charger not online";
    } else {
        xSemaphoreTake(s_write_done, 0);  // discard a stale completion
        s_write_amps = amps;
    }
    xSemaphoreGive(s_mutex);
    if (refusal) {
        snprintf(msg, msg_len, "%s", refusal);
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreGive(s_wake);
    if (xSemaphoreTake(s_write_done, pdMS_TO_TICKS(WRITE_WAIT_MS)) != pdTRUE) {
        snprintf(msg, msg_len, "write still pending; check last_write shortly");
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t result = s_write_result;
    snprintf(msg, msg_len, "%s", s_write_msg);
    xSemaphoreGive(s_mutex);
    return result;
}

// ---------------------------------------------------------------------------

static void set_foreign_master(bool present)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool changed = s_status.foreign_master != present;
    s_status.foreign_master = present;
    if (present) {
        s_status.comm_ok = false;
    }
    xSemaphoreGive(s_mutex);
    if (!changed) {
        return;
    }
    if (present) {
        ESP_LOGW(TAG, "unsolicited RS485 traffic: another master (BT-2?) is on "
                      "the bus; not transmitting until it goes quiet");
    } else {
        ESP_LOGI(TAG, "RS485 bus quiet again; resuming polls");
    }
    event_journal_emit(
        "charger", present ? "foreign_master" : "bus_quiet",
        present ? EVENT_SEVERITY_WARN : EVENT_SEVERITY_INFO,
        present ? "unsolicited_traffic" : "quiet_interval", "{}", true, 0
    );
}

// Sleep until the next poll, waking early for a write request or reconfig.
static void wait_for_next(int delay_ms)
{
    xSemaphoreTake(s_wake, pdMS_TO_TICKS(delay_ms));
}

static void charger_task(void *arg)
{
    int64_t last_fail_log_us = 0;
    int consecutive_fails = 0;
    int64_t next_poll_us = 0;

    while (true) {
        bool enabled, reconfig;
        int tx_pin, rx_pin;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        enabled = s_status.enabled;
        tx_pin = s_status.tx_pin;
        rx_pin = s_status.rx_pin;
        reconfig = s_reconfig;
        s_reconfig = false;
        xSemaphoreGive(s_mutex);

        if (reconfig || !enabled) {
            uart_close();
            consecutive_fails = 0;
            last_fail_log_us = 0;
            next_poll_us = 0;
        }
        if (!enabled) {
            service_pending_write();  // refuses: polling disabled
            wait_for_next(5000);
            continue;
        }

        if (!s_uart_open) {
            if (!uart_open(tx_pin, rx_pin)) {
                ESP_LOGE(TAG, "UART%d setup failed (TX=%d RX=%d); retrying in 30 s",
                         CHARGER_UART_PORT, tx_pin, rx_pin);
                wait_for_next(POLL_PROBE_MS);
                continue;
            }
            // Listen before ever transmitting, so a forgotten BT-2 shows up
            // as a warning instead of as collisions.
            vTaskDelay(pdMS_TO_TICKS(LISTEN_MS));
            set_foreign_master(bus_had_foreign_traffic());
        }

        // Anything received since the last transaction was not ours.
        if (bus_had_foreign_traffic()) {
            set_foreign_master(true);
        }

        service_pending_write();

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        bool foreign = s_status.foreign_master;
        bool ever_ok = s_status.ever_ok;
        xSemaphoreGive(s_mutex);

        if (foreign) {
            // Stay silent for a full interval; if nothing arrives meanwhile
            // the check above clears it next time round.
            uart_flush_input(CHARGER_UART_PORT);
            vTaskDelay(pdMS_TO_TICKS(POLL_MS));
            if (!bus_had_foreign_traffic()) {
                set_foreign_master(false);
            }
            continue;
        }

        if (esp_timer_get_time() < next_poll_us) {
            // Woken early (write request) — go back to sleep for the rest.
            wait_for_next((int)((next_poll_us - esp_timer_get_time()) / 1000));
            continue;
        }

        bool ok = poll_cycle();
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.poll_count++;
        bool was_ok = s_status.comm_ok;
        if (ok) {
            s_status.comm_ok = true;
            s_status.ever_ok = true;
            s_status.last_ok_us = now;
        } else {
            s_status.fail_count++;
            s_status.comm_ok = false;
        }
        xSemaphoreGive(s_mutex);

        int delay_ms;
        if (ok) {
            consecutive_fails = 0;
            last_fail_log_us = 0;
            if (!was_ok) {
                event_journal_emit("charger", "online", EVENT_SEVERITY_INFO,
                                   "poll_ok", "{}", true, 0);
            }
            delay_ms = POLL_MS;
        } else {
            if (was_ok) {
                event_journal_emit("charger", "offline", EVENT_SEVERITY_WARN,
                                   "poll_failed", "{}", true, 0);
            }
            if (++consecutive_fails >= FAILS_BEFORE_REDISCOVER) {
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                s_status.address = 0;
                s_status.model[0] = '\0';
                xSemaphoreGive(s_mutex);
                consecutive_fails = 0;
            }
            if (ever_ok) {
                if (!last_fail_log_us || now - last_fail_log_us > 60LL * 1000000) {
                    ESP_LOGW(TAG, "charger not responding");
                    last_fail_log_us = now;
                }
                delay_ms = POLL_MS;
            } else {
                if (!last_fail_log_us || now - last_fail_log_us > 300LL * 1000000) {
                    ESP_LOGI(TAG, "no charger detected on UART%d (TX=%d RX=%d); "
                                  "probing every %d s",
                             CHARGER_UART_PORT, tx_pin, rx_pin, POLL_PROBE_MS / 1000);
                    last_fail_log_us = now;
                }
                delay_ms = POLL_PROBE_MS;
            }
        }
        next_poll_us = now + delay_ms * 1000LL;
        wait_for_next(delay_ms);
    }
}

void charger_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    s_write_done = xSemaphoreCreateBinary();
    s_status.current_limit_a = -1;
    load_options(&s_status);
    xTaskCreate(charger_task, "charger", 4096, NULL, 4, NULL);
}
