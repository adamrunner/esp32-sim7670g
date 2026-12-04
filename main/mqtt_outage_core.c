#include "mqtt_outage_core.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void mqtt_outage_init(mqtt_outage_t *t)
{
    memset(t, 0, sizeof(*t));
    t->run_error_type = -1;
    t->last_error_type = -1;
}

static uint32_t type_bit(int error_type)
{
    // Types outside 0..30 share the top bit; esp-mqtt defines four today.
    return error_type >= 0 && error_type < 31 ? 1U << error_type : 1U << 31;
}

static unsigned summary_if_due(mqtt_outage_t *t, uint64_t now_ms,
                               mqtt_outage_summary_t *summary)
{
    if (!t->in_outage || now_ms - t->window_start_ms <
                             MQTT_OUTAGE_SUMMARY_INTERVAL_MS) {
        return 0;
    }
    summary->outage_ms = now_ms - t->outage_start_ms;
    summary->attempts = t->window_attempts;
    summary->errors = t->window_errors;
    summary->last_error_type = t->last_error_type;
    t->window_start_ms = now_ms;
    t->window_attempts = 0;
    t->window_errors = 0;
    t->window_type_change_logged = false;
    return MQTT_OUTAGE_LOG_SUMMARY;
}

unsigned mqtt_outage_on_disconnect(mqtt_outage_t *t, uint64_t now_ms,
                                   mqtt_outage_summary_t *summary)
{
    unsigned flags = 0;
    t->connected = false;
    if (!t->in_outage) {
        t->in_outage = true;
        t->outage_start_ms = now_ms;
        t->window_start_ms = now_ms;
        t->total_attempts = 0;
        t->window_attempts = 0;
        t->window_errors = 0;
        t->window_type_change_logged = false;
        flags |= MQTT_OUTAGE_LOG_EVENT;
    }
    t->total_attempts++;
    t->window_attempts++;
    return flags | summary_if_due(t, now_ms, summary);
}

unsigned mqtt_outage_on_error(mqtt_outage_t *t, uint64_t now_ms,
                              int error_type,
                              mqtt_outage_summary_t *summary)
{
    unsigned flags = 0;
    uint32_t bit = type_bit(error_type);
    bool new_run = t->run_error_type != error_type;
    if (t->connected || t->run_error_type < 0 || !(t->seen_types & bit)) {
        // Session still up, first error of the run, or a failure mode not
        // seen yet in this outage: all promptly diagnostic.
        flags |= MQTT_OUTAGE_LOG_EVENT;
    } else if (new_run && !t->window_type_change_logged) {
        // Back to a known type: one such line per summary window at most.
        t->window_type_change_logged = true;
        flags |= MQTT_OUTAGE_LOG_EVENT;
    }
    t->seen_types |= bit;
    t->run_error_type = error_type;
    t->last_error_type = error_type;
    t->total_errors++;
    if (t->in_outage) {
        t->window_errors++;
    }
    return flags | summary_if_due(t, now_ms, summary);
}

unsigned mqtt_outage_poll(mqtt_outage_t *t, uint64_t now_ms,
                          mqtt_outage_summary_t *summary)
{
    return summary_if_due(t, now_ms, summary);
}

bool mqtt_outage_on_connect(mqtt_outage_t *t, uint64_t now_ms,
                            mqtt_outage_recovery_t *recovery)
{
    bool recovered = t->in_outage;
    if (recovered) {
        recovery->outage_ms = now_ms - t->outage_start_ms;
        recovery->attempts = t->total_attempts;
        recovery->errors = t->total_errors;
    }
    mqtt_outage_init(t);
    t->connected = true;
    return recovered;
}

bool mqtt_outage_summary_json(const mqtt_outage_summary_t *summary,
                              char *out, size_t out_len)
{
    int n = snprintf(out, out_len,
                     "{\"outage_ms\":%" PRIu64 ",\"attempts\":%" PRIu32
                     ",\"errors\":%" PRIu32 ",\"last_error_type\":%d}",
                     summary->outage_ms, summary->attempts, summary->errors,
                     summary->last_error_type);
    return n > 0 && (size_t)n < out_len;
}

bool mqtt_outage_connected_json(bool recovered,
                                const mqtt_outage_recovery_t *recovery,
                                char *out, size_t out_len)
{
    int n = recovered
          ? snprintf(out, out_len,
                     "{\"session_up\":true,\"outage_ms\":%" PRIu64
                     ",\"attempts\":%" PRIu32 ",\"errors\":%" PRIu32 "}",
                     recovery->outage_ms, recovery->attempts,
                     recovery->errors)
          : snprintf(out, out_len, "{\"session_up\":true}");
    return n > 0 && (size_t)n < out_len;
}
