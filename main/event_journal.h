#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"


#define EVENT_JOURNAL_RING_CAPACITY 48
#define EVENT_JOURNAL_FILE_BYTES (128U * 1024U)
#define EVENT_JOURNAL_FILE_COUNT 4U

typedef enum {
    EVENT_SEVERITY_DEBUG = 0,
    EVENT_SEVERITY_INFO,
    EVENT_SEVERITY_WARN,
    EVENT_SEVERITY_ERROR,
    EVENT_SEVERITY_CRITICAL,
} event_severity_t;

typedef struct {
    uint32_t emitted;
    uint32_t queued;
    uint32_t queue_dropped;
    uint32_t rate_limited;
    uint32_t journal_written;
    uint32_t journal_failures;
    uint32_t repaired_tails;
    int last_errno;
    uint32_t last_write_uptime_ms;
    char boot_id[17];
} event_journal_status_t;

typedef bool (*event_journal_json_visitor_t)(
    const cJSON *event,
    size_t index,
    void *context
);

// Start the non-blocking RAM ring and the dedicated SD writer. Call after
// sdcard_init(). Failure to mount or write the SD journal is non-fatal.
void event_journal_init(void);

// Add an event to the RAM ring and queue it for the SD worker without waiting.
// details_json must be a small JSON object; sensitive keys are redacted before
// either sink sees it. interval_ms=0 disables rate limiting for this event.
void event_journal_emit(
    const char *component,
    const char *event_name,
    event_severity_t severity,
    const char *reason,
    const char *details_json,
    bool critical,
    uint32_t interval_ms
);

// Record that wall time became valid and name the source ("sntp" or "gnss").
void event_journal_note_time_sync(const char *source);

void event_journal_get_status(event_journal_status_t *out);
void event_journal_status_json(cJSON *root);

// Visit up to `limit` chronological RAM-ring events. Each cJSON event remains
// valid only for the duration of the callback and is freed before the next
// event is built, bounding peak heap independently of the requested limit.
// Returns false if an event allocation or the visitor fails.
bool event_journal_visit_events_json(
    size_t limit,
    event_journal_json_visitor_t visitor,
    void *context
);

typedef struct {
    uint32_t uploaded;          // journal lines acknowledged by the broker
    uint32_t batches;           // acknowledged MQTT messages
    uint32_t publish_failures;  // batches not acknowledged (retried later)
    uint32_t read_failures;
    uint32_t cursor_failures;   // cursor file could not be written
    uint32_t cursor_resets;     // saved cursor was stale; restarted at oldest
    uint32_t lost_generations;  // a file rotated away before it was uploaded
    uint32_t skipped_lines;     // lines too long to send
    bool caught_up;             // last read found nothing new
    uint32_t cursor_file;
    uint32_t cursor_offset;
    uint64_t last_upload_uptime_ms;
} event_journal_upload_status_t;

// Publishes one batch of newline-delimited schema-v1 events and returns
// ESP_OK only once the broker has acknowledged it.
typedef esp_err_t (*event_journal_publish_fn)(const char *payload);

// Upload the SD journal, oldest unsent line first, one batch per call. Call
// from a single task (the datalog task) while MQTT is connected. The cursor
// is kept in <events>/upload.cursor and advances only after `publish`
// succeeds, so an outage or reboot resumes where it stopped; events from
// before this feature existed are uploaded too. File I/O never overlaps the
// publish, so the SD writer is not held up by a slow broker.
void event_journal_upload_tick(event_journal_publish_fn publish);
void event_journal_get_upload_status(event_journal_upload_status_t *out);

// Boot-scoped identity shared by journal and MQTT payloads. It is available
// after event_journal_init() even when journal resource allocation failed.
const char *event_journal_boot_id(void);
