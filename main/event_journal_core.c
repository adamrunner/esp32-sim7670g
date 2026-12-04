#include "event_journal_core.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>


static bool sensitive_key(const char *key, size_t key_len)
{
    static const char *const keys[] = {
        "password", "passwd", "passphrase", "psk", "secret", "token",
        "authorization", "username", "mqtt_uri", "broker_uri",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (strlen(keys[i]) == key_len &&
            strncasecmp(key, keys[i], key_len) == 0) {
            return true;
        }
    }
    return false;
}

static const char *skip_json_string(const char *cursor)
{
    if (*cursor != '"') {
        return cursor;
    }
    cursor++;
    while (*cursor) {
        if (*cursor == '\\' && cursor[1]) {
            cursor += 2;
        } else if (*cursor == '"') {
            return cursor + 1;
        } else {
            cursor++;
        }
    }
    return cursor;
}

static const char *skip_json_value(const char *cursor)
{
    while (isspace((unsigned char)*cursor)) {
        cursor++;
    }
    if (*cursor == '"') {
        return skip_json_string(cursor);
    }
    if (*cursor == '{' || *cursor == '[') {
        char opening = *cursor;
        char closing = opening == '{' ? '}' : ']';
        int depth = 0;
        do {
            if (*cursor == '"') {
                cursor = skip_json_string(cursor);
                continue;
            }
            if (*cursor == opening) {
                depth++;
            } else if (*cursor == closing) {
                depth--;
            }
            cursor++;
        } while (*cursor && depth > 0);
        return cursor;
    }
    while (*cursor && *cursor != ',' && *cursor != '}') {
        cursor++;
    }
    return cursor;
}

static bool append_bytes(
    char *output,
    size_t output_len,
    size_t *used,
    const char *source,
    size_t source_len
)
{
    if (*used + source_len >= output_len) {
        return false;
    }
    memcpy(output + *used, source, source_len);
    *used += source_len;
    output[*used] = '\0';
    return true;
}

bool event_core_redact_json(const char *input, char *output, size_t output_len)
{
    if (!input || !output || output_len == 0) {
        return false;
    }
    size_t used = 0;
    output[0] = '\0';
    const char *cursor = input;

    while (*cursor) {
        if (*cursor != '"') {
            if (!append_bytes(output, output_len, &used, cursor, 1)) {
                return false;
            }
            cursor++;
            continue;
        }

        const char *token_end = skip_json_string(cursor);
        if (token_end <= cursor + 1 || token_end[-1] != '"') {
            return false;
        }
        const char *after = token_end;
        while (isspace((unsigned char)*after)) {
            after++;
        }
        bool is_key = *after == ':';
        size_t key_len = (size_t)(token_end - cursor - 2);
        if (!is_key || !sensitive_key(cursor + 1, key_len)) {
            if (!append_bytes(
                    output, output_len, &used, cursor,
                    (size_t)(token_end - cursor))) {
                return false;
            }
            cursor = token_end;
            continue;
        }

        if (!append_bytes(
                output, output_len, &used, cursor,
                (size_t)(after - cursor + 1))) {
            return false;
        }
        cursor = after + 1;
        while (isspace((unsigned char)*cursor)) {
            if (!append_bytes(output, output_len, &used, cursor, 1)) {
                return false;
            }
            cursor++;
        }
        static const char replacement[] = "\"[redacted]\"";
        if (!append_bytes(
                output, output_len, &used, replacement,
                sizeof(replacement) - 1)) {
            return false;
        }
        cursor = skip_json_value(cursor);
    }
    return true;
}

bool event_core_rate_limited(
    bool previously_emitted,
    uint64_t last_emitted_ms,
    uint64_t now_ms,
    uint32_t interval_ms
)
{
    return interval_ms > 0 && previously_emitted &&
           now_ms >= last_emitted_ms &&
           now_ms - last_emitted_ms < interval_ms;
}

int event_core_repair_tail(const char *path)
{
    FILE *file = fopen(path, "r+");
    if (!file) {
        return errno == ENOENT ? 0 : -1;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return -1;
    }
    long size = ftell(file);
    if (size <= 0) {
        fclose(file);
        return 0;
    }
    if (fseek(file, -1, SEEK_END) != 0) {
        fclose(file);
        return -1;
    }
    if (fgetc(file) == '\n') {
        fclose(file);
        return 0;
    }

    long last_newline = -1;
    if (fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return -1;
    }
    for (long position = 0; position < size; position++) {
        if (fgetc(file) == '\n') {
            last_newline = position;
        }
    }
    int fd = fileno(file);
    int result = ftruncate(fd, last_newline + 1);
    if (result == 0) {
        fflush(file);
        fsync(fd);
    }
    fclose(file);
    return result == 0 ? 1 : -1;
}

static void journal_path(
    char *output,
    size_t output_len,
    const char *directory,
    unsigned generation
)
{
    if (generation == 0) {
        snprintf(output, output_len, "%s/events.jsonl", directory);
    } else {
        snprintf(
            output, output_len, "%s/events.%u.jsonl", directory, generation
        );
    }
}

static int rotate_files(const char *directory, unsigned file_count)
{
    char source[192];
    char destination[192];
    for (unsigned generation = file_count - 1; generation > 0; generation--) {
        journal_path(source, sizeof(source), directory, generation - 1);
        journal_path(destination, sizeof(destination), directory, generation);
        if (unlink(destination) != 0 && errno != ENOENT) {
            return -1;
        }
        if (rename(source, destination) != 0 && errno != ENOENT) {
            return -1;
        }
    }
    return 0;
}

int event_core_append(
    const char *directory,
    const char *json,
    size_t json_len,
    bool critical,
    size_t max_file_bytes,
    unsigned file_count
)
{
    return event_core_append_ex(
        directory, json, json_len, critical, max_file_bytes, file_count, NULL
    );
}

int event_core_append_ex(
    const char *directory,
    const char *json,
    size_t json_len,
    bool critical,
    size_t max_file_bytes,
    unsigned file_count,
    bool *rotated
)
{
    if (rotated) {
        *rotated = false;
    }
    if (!directory || !json || json_len == 0 || max_file_bytes == 0 ||
        file_count < 2) {
        errno = EINVAL;
        return -1;
    }
    if (mkdir(directory, 0775) != 0 && errno != EEXIST) {
        return -1;
    }

    char active_path[192];
    journal_path(active_path, sizeof(active_path), directory, 0);
    struct stat info;
    if (stat(active_path, &info) == 0 &&
        (size_t)info.st_size + json_len + 1 > max_file_bytes) {
        int rotate_result = rotate_files(directory, file_count);
        if (rotated) {
            // Even a partial rotation may have moved files under a cursor.
            *rotated = true;
        }
        if (rotate_result != 0) {
            return -1;
        }
    }

    FILE *file = fopen(active_path, "a");
    if (!file) {
        return -1;
    }
    bool ok = fwrite(json, 1, json_len, file) == json_len &&
              fputc('\n', file) != EOF &&
              fflush(file) == 0;
    if (ok && critical) {
        ok = fsync(fileno(file)) == 0;
    }
    if (fclose(file) != 0) {
        ok = false;
    }
    return ok ? 0 : -1;
}


// --- Upload cursor --------------------------------------------------------

static long file_size(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        return -1;
    }
    return (long)info.st_size;
}

void event_core_cursor_oldest(
    const char *directory,
    unsigned file_count,
    event_core_cursor_t *cursor
)
{
    char path[192];
    cursor->file = 0;
    cursor->offset = 0;
    for (unsigned generation = file_count; generation-- > 1;) {
        journal_path(path, sizeof(path), directory, generation);
        if (file_size(path) >= 0) {
            cursor->file = generation;
            return;
        }
    }
}

bool event_core_cursor_valid(
    const char *directory,
    unsigned file_count,
    const event_core_cursor_t *cursor
)
{
    if (!cursor || cursor->file >= file_count || cursor->offset < 0) {
        return false;
    }
    char path[192];
    journal_path(path, sizeof(path), directory, cursor->file);
    long size = file_size(path);
    if (size < 0) {
        // A missing active file is fine before the first event is written.
        return cursor->file == 0 && cursor->offset == 0;
    }
    if (cursor->offset > size) {
        return false;
    }
    if (cursor->offset == 0) {
        return true;
    }
    FILE *file = fopen(path, "r");
    if (!file) {
        return false;
    }
    bool ok = fseek(file, cursor->offset - 1, SEEK_SET) == 0 &&
              fgetc(file) == '\n';
    fclose(file);
    return ok;
}

bool event_core_cursor_rotated(event_core_cursor_t *cursor, unsigned file_count)
{
    if (cursor->file + 1 < file_count) {
        cursor->file++;
        return false;
    }
    // The generation under the cursor was deleted; the oldest survivor is the
    // one that was just behind it.
    cursor->file = file_count - 1;
    cursor->offset = 0;
    return true;
}

int event_core_read_batch(
    const char *directory,
    unsigned file_count,
    const event_core_cursor_t *cursor,
    char *output,
    size_t output_len,
    size_t soft_limit,
    event_core_cursor_t *next,
    unsigned *skipped
)
{
    if (!directory || !cursor || !output || output_len < 2 || !next ||
        file_count == 0) {
        errno = EINVAL;
        return -1;
    }
    *next = *cursor;
    if (next->file >= file_count) {
        next->file = file_count - 1;
        next->offset = 0;
    }
    output[0] = '\0';
    size_t used = 0;
    int lines = 0;

    while (true) {
        char path[192];
        journal_path(path, sizeof(path), directory, next->file);
        FILE *file = fopen(path, "r");
        if (!file) {
            if (errno != ENOENT) {
                return lines ? lines : -1;
            }
            if (next->file == 0) {
                return lines;
            }
            next->file--;
            next->offset = 0;
            continue;
        }
        if (fseek(file, next->offset, SEEK_SET) != 0) {
            fclose(file);
            return lines ? lines : -1;
        }

        bool batch_full = false;
        while (true) {
            size_t space = output_len - used;
            if (!fgets(output + used, (int)space, file)) {
                output[used] = '\0';
                break;  // end of this generation
            }
            size_t len = strlen(output + used);
            bool complete = len > 0 && output[used + len - 1] == '\n';
            if (!complete) {
                if (feof(file)) {
                    // Incomplete tail still being written: stop before it.
                    output[used] = '\0';
                    break;
                }
                if (lines > 0) {
                    // Might fit an empty buffer next time; send what we have.
                    output[used] = '\0';
                    batch_full = true;
                    break;
                }
                // Longer than the whole buffer: skip to the next newline.
                int ch;
                long extra = (long)len;
                while ((ch = fgetc(file)) != EOF && ch != '\n') {
                    extra++;
                }
                if (ch == EOF) {
                    output[used] = '\0';
                    break;  // the long line is not finished yet
                }
                next->offset += extra + 1;
                if (skipped) {
                    (*skipped)++;
                }
                output[used] = '\0';
                continue;
            }
            if (len == 1) {
                next->offset += 1;  // blank line
                output[used] = '\0';
                continue;
            }
            if (lines > 0 && used + len > soft_limit) {
                output[used] = '\0';
                batch_full = true;
                break;
            }
            used += len;
            next->offset += (long)len;
            lines++;
        }
        fclose(file);

        if (batch_full || next->file == 0) {
            return lines;
        }
        // Finished an archive generation; continue with the next newer one.
        next->file--;
        next->offset = 0;
    }
}

bool event_core_cursor_save(const char *path, const event_core_cursor_t *cursor)
{
    FILE *file = fopen(path, "w");
    if (!file) {
        return false;
    }
    bool ok = fprintf(file, "%u %ld\n", cursor->file, cursor->offset) > 0;
    if (fclose(file) != 0) {
        ok = false;
    }
    return ok;
}

bool event_core_cursor_load(const char *path, event_core_cursor_t *cursor)
{
    FILE *file = fopen(path, "r");
    if (!file) {
        return false;
    }
    unsigned generation;
    long offset;
    bool ok = fscanf(file, "%u %ld", &generation, &offset) == 2 && offset >= 0;
    fclose(file);
    if (ok) {
        cursor->file = generation;
        cursor->offset = offset;
    }
    return ok;
}
