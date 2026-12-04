#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Portable journal primitives shared by firmware and host-side fault tests.
// All functions return quickly except event_core_append(), which is called only
// by the dedicated journal worker task in firmware.

bool event_core_redact_json(const char *input, char *output, size_t output_len);

bool event_core_rate_limited(
    bool previously_emitted,
    uint64_t last_emitted_ms,
    uint64_t now_ms,
    uint32_t interval_ms
);

// Remove an incomplete final line left by an interrupted append. Returns 1
// when a tail was repaired, 0 when no repair was necessary, and -1 on error.
int event_core_repair_tail(const char *path);

// Append exactly one JSONL record. Rotation is deterministic: events.jsonl is
// active, then events.1.jsonl through events.(file_count-1).jsonl. `critical`
// adds fsync after fflush. Returns 0 on success and -1 on any failure.
int event_core_append(
    const char *directory,
    const char *json,
    size_t json_len,
    bool critical,
    size_t max_file_bytes,
    unsigned file_count
);

// Same as event_core_append(), and reports whether this append rotated the
// files first (*rotated may be NULL).
int event_core_append_ex(
    const char *directory,
    const char *json,
    size_t json_len,
    bool critical,
    size_t max_file_bytes,
    unsigned file_count,
    bool *rotated
);

// --- Upload cursor --------------------------------------------------------
// A position in the journal: generation `file` (0 = events.jsonl, higher =
// older archive) and a byte offset that is always at a line boundary. Reading
// walks from the oldest generation towards the active file.

typedef struct {
    unsigned file;
    long offset;
} event_core_cursor_t;

// Start of the oldest generation that exists (or the active file when none
// do).
void event_core_cursor_oldest(
    const char *directory,
    unsigned file_count,
    event_core_cursor_t *cursor
);

// True when the cursor names an existing generation and sits at a line
// boundary inside it (offset 0, or just after a newline). A cursor left stale
// by an unrecorded rotation usually fails this check.
bool event_core_cursor_valid(
    const char *directory,
    unsigned file_count,
    const event_core_cursor_t *cursor
);

// Shift the cursor after one rotation. If its generation was deleted, move it
// to the start of the new oldest generation and return true (events lost).
bool event_core_cursor_rotated(event_core_cursor_t *cursor, unsigned file_count);

// Copy complete lines from `cursor` into `output`, each ending in '\n', and
// set *next to the position after the last copied line. Lines are added while
// the batch stays within soft_limit bytes; the first line is always taken if
// it fits output_len, so one long line cannot stall the reader. Incomplete
// final lines (no newline yet) and blank lines are not sent; a line too long
// for output_len is skipped and counted in *skipped (may be NULL). Returns the
// number of lines copied (0 = nothing new) or -1 on a read error.
int event_core_read_batch(
    const char *directory,
    unsigned file_count,
    const event_core_cursor_t *cursor,
    char *output,
    size_t output_len,
    size_t soft_limit,
    event_core_cursor_t *next,
    unsigned *skipped
);

// Persist / restore a cursor as "<file> <offset>". load returns false when
// the file is missing or malformed.
bool event_core_cursor_save(const char *path, const event_core_cursor_t *cursor);
bool event_core_cursor_load(const char *path, event_core_cursor_t *cursor);
