#pragma once

#include <stdbool.h>

// What an AT+CPIN? exchange says about the SIM. Host-testable: no ESP-IDF.
typedef enum {
    MODEM_SIM_UNKNOWN = 0,   // no usable answer (timeout, bare ERROR)
    MODEM_SIM_READY,         // +CPIN: READY
    MODEM_SIM_LOCKED,        // +CPIN: SIM PIN / SIM PUK / other lock
    MODEM_SIM_NOT_INSERTED,  // +CME ERROR: 10 / SIM not inserted
    MODEM_SIM_FAILURE,       // +CME ERROR: 13 / SIM failure
    MODEM_SIM_BUSY,          // +CME ERROR: 14 / SIM busy (transient after reset)
} modem_sim_state_t;

// Classify one AT+CPIN? exchange. command_ok is true when the modem answered
// OK; resp is the raw response text (may be NULL or empty).
modem_sim_state_t modem_sim_classify(bool command_ok, const char *resp);

// True when the state is a definite answer about the SIM. UNKNOWN and BUSY
// are not: callers keep the last known sim_ready value for those.
bool modem_sim_state_is_definite(modem_sim_state_t state);

// Short stable name for logs and journal details ("ready", "not_inserted"...).
const char *modem_sim_state_name(modem_sim_state_t state);
