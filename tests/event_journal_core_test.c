#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "event_journal_core.h"


static void read_file(const char *path, char *output, size_t output_len)
{
    FILE *file = fopen(path, "r");
    assert(file);
    size_t count = fread(output, 1, output_len - 1, file);
    output[count] = '\0';
    fclose(file);
}

static void test_redaction(void)
{
    const char *input =
        "{\"ssid\":\"field-net\",\"password\":\"wifi-secret\","
        "\"username\":\"broker-user\",\"token\":\"abc\",\"count\":4}";
    char output[256];
    assert(event_core_redact_json(input, output, sizeof(output)));
    assert(strstr(output, "field-net"));
    assert(!strstr(output, "wifi-secret"));
    assert(!strstr(output, "broker-user"));
    assert(!strstr(output, "\"abc\""));
    assert(strstr(output, "\"password\":\"[redacted]\""));
    assert(strstr(output, "\"count\":4"));
}

static void test_rate_limit(void)
{
    assert(!event_core_rate_limited(false, 0, 0, 1000));
    assert(event_core_rate_limited(true, 1000, 1500, 1000));
    assert(!event_core_rate_limited(true, 1000, 2000, 1000));
    assert(!event_core_rate_limited(true, 1000, 1001, 0));
}

static void test_rotation_repair_ordering_and_failure(void)
{
    char template[] = "/tmp/event-journal-test.XXXXXX";
    char *root = mkdtemp(template);
    assert(root);

    char events_dir[256];
    snprintf(events_dir, sizeof(events_dir), "%s/events", root);
    const char *event_one =
        "{\"boot_id\":\"boot-a\",\"event_sequence\":1,\"wall_time\":null}";
    const char *event_two =
        "{\"boot_id\":\"boot-a\",\"event_sequence\":2,\"wall_time\":0}";
    assert(event_core_append(
        events_dir, event_one, strlen(event_one), false, 100, 3
    ) == 0);
    assert(event_core_append(
        events_dir, event_two, strlen(event_two), true, 100, 3
    ) == 0);

    char active[256];
    char rotated[256];
    snprintf(active, sizeof(active), "%s/events.jsonl", events_dir);
    snprintf(rotated, sizeof(rotated), "%s/events.1.jsonl", events_dir);
    char contents[512];
    read_file(rotated, contents, sizeof(contents));
    assert(strstr(contents, "\"event_sequence\":1"));
    read_file(active, contents, sizeof(contents));
    assert(strstr(contents, "\"event_sequence\":2"));

    FILE *file = fopen(active, "a");
    assert(file);
    fputs("{\"partial\":", file);
    fclose(file);
    assert(event_core_repair_tail(active) == 1);
    read_file(active, contents, sizeof(contents));
    assert(strcmp(contents, "{\"boot_id\":\"boot-a\",\"event_sequence\":2,"
                            "\"wall_time\":0}\n") == 0);

    char blocked[256];
    snprintf(blocked, sizeof(blocked), "%s/not-a-directory", root);
    file = fopen(blocked, "w");
    assert(file);
    fputs("x", file);
    fclose(file);
    assert(event_core_append(
        blocked, event_one, strlen(event_one), false, 100, 3
    ) == -1);
}

static char *make_events_dir(char *buffer, size_t buffer_len)
{
    char template[] = "/tmp/event-upload-test.XXXXXX";
    char *root = mkdtemp(template);
    assert(root);
    snprintf(buffer, buffer_len, "%s/events", root);
    assert(mkdir(buffer, 0775) == 0);
    return buffer;
}

static void write_generation(
    const char *directory, unsigned generation, const char *contents
)
{
    char path[256];
    if (generation == 0) {
        snprintf(path, sizeof(path), "%s/events.jsonl", directory);
    } else {
        snprintf(path, sizeof(path), "%s/events.%u.jsonl", directory,
                 generation);
    }
    FILE *file = fopen(path, "w");
    assert(file);
    fputs(contents, file);
    fclose(file);
}

static void test_upload_reads_oldest_first_across_generations(void)
{
    char directory[256];
    make_events_dir(directory, sizeof(directory));
    write_generation(directory, 2, "{\"s\":1}\n{\"s\":2}\n");
    write_generation(directory, 1, "{\"s\":3}\n");
    write_generation(directory, 0, "{\"s\":4}\n{\"partial\":");

    event_core_cursor_t cursor;
    event_core_cursor_oldest(directory, 4, &cursor);
    assert(cursor.file == 2 && cursor.offset == 0);

    char batch[256];
    event_core_cursor_t next;
    unsigned skipped = 0;
    int lines = event_core_read_batch(
        directory, 4, &cursor, batch, sizeof(batch), 200, &next, &skipped
    );
    assert(lines == 4);
    assert(strcmp(batch, "{\"s\":1}\n{\"s\":2}\n{\"s\":3}\n{\"s\":4}\n") == 0);
    // Stops before the incomplete tail in the active file.
    assert(next.file == 0 && next.offset == 8);
    assert(skipped == 0);

    // Nothing new until the tail is finished.
    assert(event_core_read_batch(
        directory, 4, &next, batch, sizeof(batch), 200, &cursor, NULL
    ) == 0);
    write_generation(directory, 0, "{\"s\":4}\n{\"partial\":true}\n");
    assert(event_core_read_batch(
        directory, 4, &next, batch, sizeof(batch), 200, &cursor, NULL
    ) == 1);
    assert(strcmp(batch, "{\"partial\":true}\n") == 0);
}

static void test_upload_soft_limit_and_long_lines(void)
{
    char directory[256];
    make_events_dir(directory, sizeof(directory));
    write_generation(directory, 0, "{\"a\":1}\n\n{\"b\":2}\n{\"c\":3}\n");

    event_core_cursor_t cursor = {0, 0};
    event_core_cursor_t next;
    char batch[64];
    // Soft limit of 12 bytes: first line (8 bytes) fits, second would not.
    assert(event_core_read_batch(
        directory, 4, &cursor, batch, sizeof(batch), 12, &next, NULL
    ) == 1);
    assert(strcmp(batch, "{\"a\":1}\n") == 0);
    // The blank line is stepped over on the next read, not sent.
    assert(event_core_read_batch(
        directory, 4, &next, batch, sizeof(batch), 12, &cursor, NULL
    ) == 1);
    assert(strcmp(batch, "{\"b\":2}\n") == 0);

    // A line longer than the whole buffer is skipped and counted.
    write_generation(
        directory, 0,
        "{\"long\":\"0123456789012345678901234567890123456789\"}\n{\"d\":4}\n"
    );
    event_core_cursor_t start = {0, 0};
    unsigned skipped = 0;
    char small[24];
    assert(event_core_read_batch(
        directory, 4, &start, small, sizeof(small), 20, &next, &skipped
    ) == 1);
    assert(skipped == 1);
    assert(strcmp(small, "{\"d\":4}\n") == 0);
}

static void test_upload_cursor_rotation_validity_and_persistence(void)
{
    event_core_cursor_t cursor = {0, 40};
    assert(!event_core_cursor_rotated(&cursor, 4));
    assert(cursor.file == 1 && cursor.offset == 40);
    cursor.file = 3;
    assert(event_core_cursor_rotated(&cursor, 4));  // oldest file deleted
    assert(cursor.file == 3 && cursor.offset == 0);

    char directory[256];
    make_events_dir(directory, sizeof(directory));
    event_core_cursor_t empty = {0, 0};
    assert(event_core_cursor_valid(directory, 4, &empty));  // no file yet
    event_core_cursor_oldest(directory, 4, &cursor);
    assert(cursor.file == 0 && cursor.offset == 0);

    write_generation(directory, 0, "{\"a\":1}\n{\"b\":2}\n");
    event_core_cursor_t boundary = {0, 8};
    event_core_cursor_t middle = {0, 5};
    event_core_cursor_t past_end = {0, 100};
    event_core_cursor_t missing = {2, 0};
    event_core_cursor_t out_of_range = {9, 0};
    assert(event_core_cursor_valid(directory, 4, &boundary));
    assert(!event_core_cursor_valid(directory, 4, &middle));
    assert(!event_core_cursor_valid(directory, 4, &past_end));
    assert(!event_core_cursor_valid(directory, 4, &missing));
    assert(!event_core_cursor_valid(directory, 4, &out_of_range));

    // Appending with rotation reports it.
    bool rotated = false;
    const char *event = "{\"c\":3}";
    assert(event_core_append_ex(
        directory, event, strlen(event), false, 20, 4, &rotated
    ) == 0);
    assert(rotated);
    assert(event_core_append_ex(
        directory, event, strlen(event), false, 100, 4, &rotated
    ) == 0);
    assert(!rotated);

    char path[300];
    snprintf(path, sizeof(path), "%s/upload.cursor", directory);
    event_core_cursor_t loaded;
    assert(!event_core_cursor_load(path, &loaded));
    assert(event_core_cursor_save(path, &boundary));
    assert(event_core_cursor_load(path, &loaded));
    assert(loaded.file == 0 && loaded.offset == 8);
    FILE *file = fopen(path, "w");
    assert(file);
    fputs("garbage", file);
    fclose(file);
    assert(!event_core_cursor_load(path, &loaded));
}

int main(void)
{
    test_redaction();
    test_rate_limit();
    test_rotation_repair_ordering_and_failure();
    test_upload_reads_oldest_first_across_generations();
    test_upload_soft_limit_and_long_lines();
    test_upload_cursor_rotation_validity_and_persistence();
    puts("event journal core tests: ok");
    return 0;
}
