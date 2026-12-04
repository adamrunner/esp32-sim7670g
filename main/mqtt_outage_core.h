#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Decides which MQTT session events reach the diagnostic journal while the
// broker is unreachable. Host-testable: no ESP-IDF, the caller supplies the
// uptime clock and does all locking and journaling.
//
// esp-mqtt retries every ~15 s and reports each failed attempt as an
// MQTT_EVENT_ERROR followed by MQTT_EVENT_DISCONNECTED. Journaling both per
// attempt filled the 512 KiB journal in ~4 h of outage, so instead:
//   - the first disconnect of an outage is journaled (the transition);
//   - the first error of a run is journaled, and so is a change to an
//     error_type not yet seen in this outage; a change back to an
//     already-seen type is journaled at most once per summary window, so
//     rapidly alternating types cannot defeat the bound;
//   - an error while the session is still up is always journaled (the caller
//     keeps its usual rate limit for those) and starts the run;
//   - everything else is only counted, and a summary is due at most once per
//     MQTT_OUTAGE_SUMMARY_INTERVAL_MS while the outage lasts;
//   - the next connect reports the outage duration and its totals.

#define MQTT_OUTAGE_SUMMARY_INTERVAL_MS (10U * 60U * 1000U)

// Return flags of the mqtt_outage_on_* / poll calls.
#define MQTT_OUTAGE_LOG_EVENT   0x1U  // journal this disconnect/error itself
#define MQTT_OUTAGE_LOG_SUMMARY 0x2U  // journal *summary (fill details from it)

typedef struct {
    bool connected;            // session currently up
    bool in_outage;            // a disconnect was seen since the last connect
    uint64_t outage_start_ms;  // uptime of the outage's first disconnect
    uint64_t window_start_ms;  // outage start or last summary
    uint32_t total_attempts;   // disconnects in this outage
    uint32_t total_errors;     // errors since the last connect
    uint32_t window_attempts;  // ... since window_start_ms
    uint32_t window_errors;
    int run_error_type;        // type of the current error run, -1 = none
    int last_error_type;       // -1 = none yet
    uint32_t seen_types;       // bit per error_type seen since last connect
    bool window_type_change_logged;
} mqtt_outage_t;

typedef struct {
    uint64_t outage_ms;        // time since the outage began
    uint32_t attempts;         // failed attempts since the last summary
    uint32_t errors;           // errors since the last summary
    int last_error_type;       // -1 = none yet
} mqtt_outage_summary_t;

typedef struct {
    uint64_t outage_ms;        // outage duration, first disconnect to connect
    uint32_t attempts;         // failed attempts during the outage
    uint32_t errors;           // errors during the outage
} mqtt_outage_recovery_t;

void mqtt_outage_init(mqtt_outage_t *t);

unsigned mqtt_outage_on_disconnect(mqtt_outage_t *t, uint64_t now_ms,
                                   mqtt_outage_summary_t *summary);

unsigned mqtt_outage_on_error(mqtt_outage_t *t, uint64_t now_ms,
                              int error_type,
                              mqtt_outage_summary_t *summary);

// Periodic check so a summary still appears if the client stops reporting
// attempts altogether. Returns 0 or MQTT_OUTAGE_LOG_SUMMARY.
unsigned mqtt_outage_poll(mqtt_outage_t *t, uint64_t now_ms,
                          mqtt_outage_summary_t *summary);

// Returns true (and fills *recovery) when this connect ends an outage.
bool mqtt_outage_on_connect(mqtt_outage_t *t, uint64_t now_ms,
                            mqtt_outage_recovery_t *recovery);

// Journal details for the summary event, e.g.
// {"outage_ms":600000,"attempts":40,"errors":40,"last_error_type":1}.
// Returns false if it did not fit.
bool mqtt_outage_summary_json(const mqtt_outage_summary_t *summary,
                              char *out, size_t out_len);

// Journal details for the connected event: {"session_up":true} after no
// outage, else {"session_up":true,"outage_ms":...,"attempts":...,"errors":...}.
bool mqtt_outage_connected_json(bool recovered,
                                const mqtt_outage_recovery_t *recovery,
                                char *out, size_t out_len);
