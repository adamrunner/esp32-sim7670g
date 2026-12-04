#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mqtt_outage_core.h"

#define TRANSPORT 1  // MQTT_ERROR_TYPE_TCP_TRANSPORT
#define REFUSED 2    // MQTT_ERROR_TYPE_CONNECTION_REFUSED
#define HOUR_MS (60ULL * 60ULL * 1000ULL)

typedef struct {
    unsigned disconnect_lines;
    unsigned error_lines;
    unsigned summary_lines;
    uint64_t summary_attempts;
    uint64_t summary_errors;
    uint64_t last_summary_ms;
    uint64_t min_summary_gap_ms;
    int last_summary_error_type;
} journal_t;

static void note_summary(journal_t *j, uint64_t now_ms,
                         const mqtt_outage_summary_t *summary)
{
    if (j->summary_lines > 0 &&
        now_ms - j->last_summary_ms < j->min_summary_gap_ms) {
        j->min_summary_gap_ms = now_ms - j->last_summary_ms;
    }
    j->summary_lines++;
    j->last_summary_ms = now_ms;
    j->summary_attempts += summary->attempts;
    j->summary_errors += summary->errors;
    j->last_summary_error_type = summary->last_error_type;
    char details[192];
    assert(mqtt_outage_summary_json(summary, details, sizeof(details)));
}

// One esp-mqtt reconnect attempt: MQTT_EVENT_ERROR, then DISCONNECTED.
static void failed_attempt(mqtt_outage_t *t, journal_t *j, uint64_t now_ms,
                           int error_type)
{
    mqtt_outage_summary_t summary;
    unsigned log = mqtt_outage_on_error(t, now_ms, error_type, &summary);
    j->error_lines += (log & MQTT_OUTAGE_LOG_EVENT) != 0;
    if (log & MQTT_OUTAGE_LOG_SUMMARY) {
        note_summary(j, now_ms, &summary);
    }
    log = mqtt_outage_on_disconnect(t, now_ms, &summary);
    j->disconnect_lines += (log & MQTT_OUTAGE_LOG_EVENT) != 0;
    if (log & MQTT_OUTAGE_LOG_SUMMARY) {
        note_summary(j, now_ms, &summary);
    }
}

static void connect_once(mqtt_outage_t *t, uint64_t now_ms)
{
    mqtt_outage_recovery_t recovery;
    assert(!mqtt_outage_on_connect(t, now_ms, &recovery));
}

static void test_three_hour_outage_is_bounded_with_counts(void)
{
    mqtt_outage_t t;
    mqtt_outage_init(&t);
    journal_t j = {.min_summary_gap_ms = UINT64_MAX};
    connect_once(&t, 1000);

    const uint64_t start = 60000;
    const unsigned attempts = 700;
    const uint64_t spacing = 3 * HOUR_MS / attempts;  // ~15.4 s
    for (unsigned i = 0; i < attempts; i++) {
        failed_attempt(&t, &j, start + i * spacing, TRANSPORT);
    }
    uint64_t end = start + attempts * spacing;

    assert(j.disconnect_lines == 1);  // the transition only
    assert(j.error_lines == 1);       // first error of the run only
    // One summary per full 10 minutes of a ~3 h outage.
    assert(j.summary_lines == 17);
    assert(j.min_summary_gap_ms >= MQTT_OUTAGE_SUMMARY_INTERVAL_MS);
    assert(j.last_summary_error_type == TRANSPORT);
    // The pre-disconnect error of attempt 1 is not in an outage window yet.
    assert(j.summary_attempts <= attempts);
    assert(j.summary_attempts >= attempts - 45);

    mqtt_outage_recovery_t recovery;
    assert(mqtt_outage_on_connect(&t, end, &recovery));
    assert(recovery.attempts == attempts);
    assert(recovery.errors == attempts);
    assert(recovery.outage_ms == end - start);

    unsigned lines = j.disconnect_lines + j.error_lines + j.summary_lines + 1;
    assert(lines == 20);  // was ~1,060 before
    printf("3 h / %u attempts -> %u journal lines\n", attempts, lines);

    char details[192];
    assert(mqtt_outage_connected_json(true, &recovery, details,
                                      sizeof(details)));
    assert(strstr(details, "\"session_up\":true"));
    assert(strstr(details, "\"attempts\":700"));
    assert(strstr(details, "\"errors\":700"));
}

static void test_summary_counts_are_per_window(void)
{
    mqtt_outage_t t;
    mqtt_outage_init(&t);
    connect_once(&t, 0);
    mqtt_outage_summary_t summary;
    assert(mqtt_outage_on_disconnect(&t, 1000, &summary) ==
           MQTT_OUTAGE_LOG_EVENT);
    for (int i = 1; i <= 39; i++) {
        uint64_t now = 1000 + (uint64_t)i * 15000;
        assert(mqtt_outage_on_error(&t, now, TRANSPORT, &summary) ==
               (i == 1 ? MQTT_OUTAGE_LOG_EVENT : 0));
        assert(mqtt_outage_on_disconnect(&t, now, &summary) == 0);
    }
    // The 40th error lands exactly 10 minutes in.
    uint64_t due = 1000 + MQTT_OUTAGE_SUMMARY_INTERVAL_MS;
    assert(mqtt_outage_on_error(&t, due, TRANSPORT, &summary) ==
           MQTT_OUTAGE_LOG_SUMMARY);
    assert(summary.outage_ms == MQTT_OUTAGE_SUMMARY_INTERVAL_MS);
    assert(summary.attempts == 40);  // first disconnect + 39
    assert(summary.errors == 40);
    assert(summary.last_error_type == TRANSPORT);
    // Next window starts from zero.
    assert(mqtt_outage_on_disconnect(&t, due, &summary) == 0);
    assert(mqtt_outage_poll(&t, due + MQTT_OUTAGE_SUMMARY_INTERVAL_MS - 1,
                            &summary) == 0);
    assert(mqtt_outage_poll(&t, due + MQTT_OUTAGE_SUMMARY_INTERVAL_MS,
                            &summary) == MQTT_OUTAGE_LOG_SUMMARY);
    assert(summary.attempts == 1);
    assert(summary.errors == 0);

    char details[192];
    assert(mqtt_outage_summary_json(&summary, details, sizeof(details)));
    assert(strcmp(details, "{\"outage_ms\":1200000,\"attempts\":1,"
                           "\"errors\":0,\"last_error_type\":1}") == 0);
}

static void test_poll_reports_a_silent_client(void)
{
    mqtt_outage_t t;
    mqtt_outage_init(&t);
    mqtt_outage_summary_t summary;
    // Not in an outage: never a summary.
    assert(mqtt_outage_poll(&t, 10 * HOUR_MS, &summary) == 0);
    mqtt_outage_on_disconnect(&t, 0, &summary);
    assert(mqtt_outage_poll(&t, HOUR_MS, &summary) ==
           MQTT_OUTAGE_LOG_SUMMARY);
    assert(summary.attempts == 1);
    assert(summary.errors == 0);
    assert(summary.last_error_type == -1);
    assert(summary.outage_ms == HOUR_MS);
}

static void test_new_error_type_is_journaled_promptly(void)
{
    mqtt_outage_t t;
    mqtt_outage_init(&t);
    connect_once(&t, 0);
    journal_t j = {.min_summary_gap_ms = UINT64_MAX};
    for (int i = 0; i < 10; i++) {
        failed_attempt(&t, &j, 1000 + (uint64_t)i * 15000, TRANSPORT);
    }
    assert(j.error_lines == 1);
    mqtt_outage_summary_t summary;
    // A broker now answering with a refusal is new diagnostic information.
    assert(mqtt_outage_on_error(&t, 200000, REFUSED, &summary) ==
           MQTT_OUTAGE_LOG_EVENT);
    assert(mqtt_outage_on_error(&t, 215000, REFUSED, &summary) == 0);
    // Back to the known transport failure: journaled once this window.
    assert(mqtt_outage_on_error(&t, 230000, TRANSPORT, &summary) ==
           MQTT_OUTAGE_LOG_EVENT);
    assert(mqtt_outage_on_error(&t, 245000, REFUSED, &summary) == 0);
    assert(mqtt_outage_on_error(&t, 260000, TRANSPORT, &summary) == 0);
}

static void test_alternating_types_stay_bounded(void)
{
    mqtt_outage_t t;
    mqtt_outage_init(&t);
    connect_once(&t, 0);
    journal_t j = {.min_summary_gap_ms = UINT64_MAX};
    const unsigned attempts = 3 * 3600 / 5;  // every 5 s, alternating
    for (unsigned i = 0; i < attempts; i++) {
        failed_attempt(&t, &j, 1000 + (uint64_t)i * 5000,
                       i % 2 ? REFUSED : TRANSPORT);
    }
    // Two first-seen types, plus at most one re-change per 10-min window.
    assert(j.summary_lines == 17);
    assert(j.error_lines <= 2 + j.summary_lines + 1);
    assert(j.error_lines >= 2 + j.summary_lines);
    assert(j.disconnect_lines == 1);
}

static void test_errors_on_a_live_session_are_always_reported(void)
{
    mqtt_outage_t t;
    mqtt_outage_init(&t);
    connect_once(&t, 0);
    mqtt_outage_summary_t summary;
    // While connected the caller's own rate limit applies, not the run rule.
    assert(mqtt_outage_on_error(&t, 1000, 3, &summary) ==
           MQTT_OUTAGE_LOG_EVENT);
    assert(mqtt_outage_on_error(&t, 2000, 3, &summary) ==
           MQTT_OUTAGE_LOG_EVENT);
    // A drop: transport error on the live session, then the disconnect.
    assert(mqtt_outage_on_error(&t, 3000, TRANSPORT, &summary) ==
           MQTT_OUTAGE_LOG_EVENT);
    assert(mqtt_outage_on_disconnect(&t, 3000, &summary) ==
           MQTT_OUTAGE_LOG_EVENT);
    // The retries continue the same run.
    assert(mqtt_outage_on_error(&t, 18000, TRANSPORT, &summary) == 0);
    assert(mqtt_outage_on_disconnect(&t, 18000, &summary) == 0);
    mqtt_outage_recovery_t recovery;
    assert(mqtt_outage_on_connect(&t, 33000, &recovery));
    assert(recovery.outage_ms == 30000);
    assert(recovery.attempts == 2);
    assert(recovery.errors == 4);  // every error since the last connect
}

static void test_boot_without_broker_and_clean_connect(void)
{
    mqtt_outage_t t;
    mqtt_outage_init(&t);
    journal_t j = {.min_summary_gap_ms = UINT64_MAX};
    for (int i = 0; i < 20; i++) {
        failed_attempt(&t, &j, 5000 + (uint64_t)i * 15000, TRANSPORT);
    }
    assert(j.error_lines == 1 && j.disconnect_lines == 1);
    mqtt_outage_recovery_t recovery;
    assert(mqtt_outage_on_connect(&t, 305000, &recovery));
    assert(recovery.attempts == 20 && recovery.errors == 20);
    assert(recovery.outage_ms == 300000);

    // A second connect with no failure in between reports no outage.
    assert(!mqtt_outage_on_connect(&t, 400000, &recovery));
    char details[192];
    assert(mqtt_outage_connected_json(false, &recovery, details,
                                      sizeof(details)));
    assert(strcmp(details, "{\"session_up\":true}") == 0);
}

static void test_details_fit_the_journal_at_extremes(void)
{
    mqtt_outage_summary_t summary = {
        .outage_ms = UINT64_MAX,
        .attempts = UINT32_MAX,
        .errors = UINT32_MAX,
        .last_error_type = INT32_MIN,
    };
    mqtt_outage_recovery_t recovery = {
        .outage_ms = UINT64_MAX,
        .attempts = UINT32_MAX,
        .errors = UINT32_MAX,
    };
    char details[128];  // mqtt.c's buffer; EVENT_DETAILS_MAX is 192
    assert(mqtt_outage_summary_json(&summary, details, sizeof(details)));
    assert(mqtt_outage_connected_json(true, &recovery, details,
                                      sizeof(details)));
    char tiny[8];
    assert(!mqtt_outage_summary_json(&summary, tiny, sizeof(tiny)));
}

int main(void)
{
    test_three_hour_outage_is_bounded_with_counts();
    test_summary_counts_are_per_window();
    test_poll_reports_a_silent_client();
    test_new_error_type_is_journaled_promptly();
    test_alternating_types_stay_bounded();
    test_errors_on_a_live_session_are_always_reported();
    test_boot_without_broker_and_clean_connect();
    test_details_fit_the_journal_at_extremes();
    puts("MQTT outage core tests: ok");
    return 0;
}
