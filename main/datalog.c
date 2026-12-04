#include "datalog.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "nvs.h"

#include "mqtt.h"
#include "event_journal.h"
#include "sdcard.h"
#include "timesync.h"

static const char *TAG = "datalog";

#define NVS_NS             "logcfg"   // matches the NVS_NS convention in bms.c/mqtt.c
#define QUEUE_DEPTH        8
#define DL_LINE_MAX           640   // 23 cols + 16 cells + 8 temps fits well under this
#define SD_DIR             SDCARD_MOUNT_POINT "/bms"
#define SD_BUF_SIZE        8192
#define SD_FLUSH_MS        30000  // vehicle power can drop anytime; don't sit on data
#define SD_MIN_FREE_BYTES  (16ULL * 1024 * 1024)
#define SPOOL_DIR          SDCARD_MOUNT_POINT "/spool"
#define SPOOL_FILE         SPOOL_DIR "/bms.csv"
#define SPOOL_CURSOR_FILE  SPOOL_DIR "/bms.cursor"
#define SPOOL_MAX_BYTES    (50ULL * 1024 * 1024)
#define SPOOL_REPLAY_PER_TICK 2   // ticks are ~500 ms => ~4 msg/s ceiling
#define CHARGER_QUEUE_DEPTH   4
#define CHARGER_LINE_MAX      256
#define CHARGER_SD_DIR        SDCARD_MOUNT_POINT "/charger"
#define CHARGER_SD_BUF_SIZE   2048

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_mutex;
static datalog_status_t s_status;

static QueueHandle_t s_charger_queue;

// One daily-rotated CSV stream on the SD card. BMS and charger rows each get
// their own directory, header and RAM buffer; card-level state (mounted,
// nearly full) is shared. Touched from the datalog task only, except the
// status fields it points into, which are written under s_mutex.
typedef struct {
    const char *dir;
    void (*write_header)(FILE *f);
    char *buf;
    size_t buf_size;
    size_t len;
    int64_t first_us;
    bool dir_ready;
    char *status_file;        // s_status field naming the current file
    uint32_t *status_rows;    // s_status counter of rows appended
} sd_sink_t;

static bool s_sd_full;

// Spool state (datalog task only)
static long s_spool_size = -1;    // -1 = not yet loaded from disk
static long s_spool_cursor;
static bool s_spool_replay_active;

static void note_storage_failure(
    const char *event_name,
    const char *reason,
    int error_number
)
{
    char details[64];
    snprintf(details, sizeof(details), "{\"errno\":%d}", error_number);
    event_journal_emit(
        "storage", event_name, EVENT_SEVERITY_ERROR, reason, details,
        true, 30000
    );
}

void datalog_device_id(char *out, size_t out_len)
{
    static char cached[48];
    if (!cached[0]) {
        nvs_handle_t nvs;
        if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
            size_t len = sizeof(cached);
            nvs_get_str(nvs, "device_id", cached, &len);
            nvs_close(nvs);
        }
        if (!cached[0]) {
            uint8_t mac[6] = {0};
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            snprintf(cached, sizeof(cached), "gw-%02x%02x%02x", mac[3], mac[4], mac[5]);
        }
    }
    strlcpy(out, cached, out_len);
}

// ---------------------------------------------------------------------------
// CSV serialization — byte-compatible with esp32-bms-monitor / bms-dashboard.

// The fixed CSV columns, defined once so the header and every data row are
// generated from this single list and can never drift out of column alignment.
// Each entry is (header label, printf spec, value expression); the value
// expressions read `s` (the snapshot) plus the `device_id`/`hms` locals that
// serialize_csv sets up. write_csv_header expands the same list but uses only
// the label. The variable-width cell/temp columns follow, handled separately.
// This layout is byte-compatible with esp32-bms-monitor / bms-dashboard: only
// append new columns (with their value here), never reorder or insert.
#define BMS_CSV_FIXED_COLUMNS(X) \
    X("device_id",             "%s",   device_id) \
    X("timestamp",             "%lld", (long long)s->real_timestamp) \
    X("elapsed_sec",           "%u",   (unsigned)s->elapsed_sec) \
    X("hours:minutes:seconds", "%s",   hms) \
    X("total_energy_wh",       "%.3f", s->total_energy_wh) \
    X("pack_voltage_v",        "%.2f", s->pack_voltage_v) \
    X("pack_current_a",        "%.2f", s->pack_current_a) \
    X("soc_pct",               "%.1f", s->soc_pct) \
    X("power_w",               "%.2f", s->power_w) \
    X("full_capacity_ah",      "%.2f", s->full_capacity_ah) \
    X("peak_current_a",        "%.2f", s->peak_current_a) \
    X("peak_power_w",          "%.2f", s->peak_power_w) \
    X("cell_count",            "%d",   s->cell_count) \
    X("min_cell_voltage_v",    "%.3f", s->min_cell_voltage_v) \
    X("min_cell_num",          "%d",   s->min_cell_num) \
    X("max_cell_voltage_v",    "%.3f", s->max_cell_voltage_v) \
    X("max_cell_num",          "%d",   s->max_cell_num) \
    X("cell_voltage_delta_v",  "%.3f", s->cell_voltage_delta_v) \
    X("temp_count",            "%d",   s->temp_count) \
    X("min_temp_c",            "%.1f", s->min_temp_c) \
    X("max_temp_c",            "%.1f", s->max_temp_c) \
    X("charging_enabled",      "%d",   s->charging_enabled ? 1 : 0) \
    X("discharging_enabled",   "%d",   s->discharging_enabled ? 1 : 0)

static int serialize_csv(const bms_snapshot_t *s, char *out, size_t out_len)
{
    char device_id[48];
    datalog_device_id(device_id, sizeof(device_id));

    char hms[16];
    snprintf(hms, sizeof(hms), "%02u:%02u:%02u",
             (unsigned)(s->elapsed_sec / 3600),
             (unsigned)(s->elapsed_sec % 3600 / 60),
             (unsigned)(s->elapsed_sec % 60));

    // Accumulate the would-be length like a single snprintf would, so an
    // overflow still returns >= out_len and the caller drops the row; never
    // write past the buffer (dst=NULL / rem=0 once full).
    int n = 0, col = 0;
    #define X(label, spec, val) do { \
        if (col++ && (size_t)n < out_len) out[n] = ','; \
        if (col > 1) n++; \
        size_t rem = (size_t)n < out_len ? out_len - (size_t)n : 0; \
        char *dst = (size_t)n < out_len ? out + n : NULL; \
        n += snprintf(dst, rem, spec, val); \
    } while (0);
    BMS_CSV_FIXED_COLUMNS(X)
    #undef X

    int cells = s->cell_count < DATALOG_MAX_CELLS ? s->cell_count : DATALOG_MAX_CELLS;
    for (int i = 0; i < cells && n < (int)out_len; i++) {
        n += snprintf(out + n, out_len - n, ",%.3f", s->cell_v[i]);
    }
    int temps = s->temp_count < DATALOG_MAX_TEMPS ? s->temp_count : DATALOG_MAX_TEMPS;
    for (int i = 0; i < temps && n < (int)out_len; i++) {
        n += snprintf(out + n, out_len - n, ",%.1f", s->temp_c[i]);
    }
    return n;
}

// Header always advertises the full 16-cell/8-temp width (like the
// reference); data rows carry only cell_count/temp_count value columns.
static void write_csv_header(FILE *f)
{
    int col = 0;
    #define X(label, spec, val) fputs(col++ ? "," label : label, f);
    BMS_CSV_FIXED_COLUMNS(X)
    #undef X
    for (int i = 1; i <= DATALOG_MAX_CELLS; i++) {
        fprintf(f, ",cell_v_%d", i);
    }
    for (int i = 1; i <= DATALOG_MAX_TEMPS; i++) {
        fprintf(f, ",temp_c_%d", i);
    }
    fputc('\n', f);
}

// Charger schema v1. Same rule as the BMS columns: append only. Enumerations
// and fault words are raw register values so consumers decode them with the
// register map rather than firmware-chosen strings.
#define CHARGER_CSV_COLUMNS(X) \
    X("device_id",            "%s",   device_id) \
    X("timestamp",            "%lld", (long long)s->real_timestamp) \
    X("elapsed_sec",          "%u",   (unsigned)s->elapsed_sec) \
    X("aux_battery_v",        "%.1f", s->aux_battery_v) \
    X("charge_current_a",     "%.2f", s->charge_current_a) \
    X("output_w",             "%u",   (unsigned)s->output_w) \
    X("alternator_v",         "%.1f", s->alternator_v) \
    X("alternator_current_a", "%.2f", s->alternator_current_a) \
    X("alternator_w",         "%u",   (unsigned)s->alternator_w) \
    X("soc_pct",              "%.0f", s->soc_pct) \
    X("controller_temp_c",    "%d",   s->controller_temp_c) \
    X("battery_temp_c",       "%d",   s->battery_temp_c) \
    X("charging_state",       "%u",   (unsigned)s->charging_state) \
    X("monitor_mode",         "%u",   (unsigned)s->monitor_mode) \
    X("ign",                  "%d",   s->ign ? 1 : 0) \
    X("faults_hi",            "%u",   (unsigned)s->faults_hi) \
    X("faults_lo",            "%u",   (unsigned)s->faults_lo) \
    X("current_limit_a",      "%d",   s->current_limit_a) \
    X("daily_ah",             "%u",   (unsigned)s->daily_ah) \
    X("daily_kwh",            "%.3f", s->daily_kwh) \
    X("total_ah",             "%lu",  (unsigned long)s->total_ah) \
    X("total_kwh",            "%.3f", s->total_kwh)

static int serialize_charger_csv(const charger_snapshot_t *s, char *out,
                                 size_t out_len)
{
    char device_id[48];
    datalog_device_id(device_id, sizeof(device_id));

    // Same bounded accumulation as serialize_csv.
    int n = 0, col = 0;
    #define X(label, spec, val) do { \
        if (col++ && (size_t)n < out_len) out[n] = ','; \
        if (col > 1) n++; \
        size_t rem = (size_t)n < out_len ? out_len - (size_t)n : 0; \
        char *dst = (size_t)n < out_len ? out + n : NULL; \
        n += snprintf(dst, rem, spec, val); \
    } while (0);
    CHARGER_CSV_COLUMNS(X)
    #undef X
    return n;
}

static void write_charger_csv_header(FILE *f)
{
    int col = 0;
    #define X(label, spec, val) fputs(col++ ? "," label : label, f);
    CHARGER_CSV_COLUMNS(X)
    #undef X
    fputc('\n', f);
}

static char s_bms_sd_buf[SD_BUF_SIZE];
static char s_charger_sd_buf[CHARGER_SD_BUF_SIZE];

static sd_sink_t s_bms_sink = {
    .dir = SD_DIR,
    .write_header = write_csv_header,
    .buf = s_bms_sd_buf,
    .buf_size = sizeof(s_bms_sd_buf),
    .status_file = s_status.sd_file,
    .status_rows = &s_status.sd_rows,
};

static sd_sink_t s_charger_sink = {
    .dir = CHARGER_SD_DIR,
    .write_header = write_charger_csv_header,
    .buf = s_charger_sd_buf,
    .buf_size = sizeof(s_charger_sd_buf),
    .status_file = s_status.charger_sd_file,
    .status_rows = &s_status.charger_sd_rows,
};

// ---------------------------------------------------------------------------
// SD sink: RAM-buffered append, one fopen/fclose per flush so a power cut
// can only lose the current buffer, never corrupt an open file.

static void pick_sd_filename(const char *dir, char *out, size_t out_len)
{
    if (!timesync_valid()) {
        snprintf(out, out_len, "%s/unsynced.csv", dir);
        return;
    }
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    snprintf(out, out_len, "%s/%04d-%02d-%02d.csv", dir,
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static bool sd_check_space(void)
{
    static int64_t last_check_us;
    static bool last_ok = true;
    if (esp_timer_get_time() - last_check_us > 600LL * 1000000 || !last_check_us) {
        last_check_us = esp_timer_get_time();
        sdcard_info_t info;
        if (sdcard_info(&info) == ESP_OK) {
            last_ok = info.free_bytes > SD_MIN_FREE_BYTES;
            if (!last_ok && !s_sd_full) {
                ESP_LOGE(TAG, "SD card nearly full (%llu MB free) — SD logging stopped",
                         info.free_bytes / (1024 * 1024));
            }
        }
    }
    return last_ok;
}

static void sd_flush(sd_sink_t *k)
{
    if (k->len == 0) {
        return;
    }
    s_sd_full = sdcard_mounted() && !sd_check_space();
    if (!sdcard_mounted() || s_sd_full) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.sd_write_failures++;
        s_status.last_sd_write_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        note_storage_failure(
            "sd_flush_failed",
            !sdcard_mounted() ? "sd_unmounted" : "sd_full",
            !sdcard_mounted() ? ENODEV : ENOSPC
        );
        k->len = 0;  // nowhere to put it; MQTT/spool still has the data
        return;
    }

    if (!k->dir_ready) {
        mkdir(k->dir, 0775);
        k->dir_ready = true;
    }

    char path[40];
    pick_sd_filename(k->dir, path, sizeof(path));

    struct stat st;
    bool fresh = stat(path, &st) != 0;
    FILE *f = fopen(path, "a");
    if (!f) {
        // EINVAL on a date-stamped name usually means FATFS long filenames
        // are off (stale sdkconfig missing CONFIG_FATFS_LFN_HEAP=y).
        ESP_LOGW(TAG, "fopen(%s) failed: %d%s", path, errno,
                 errno == EINVAL ? " (FATFS LFN disabled?)" : "");
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.sd_write_failures++;
        s_status.last_sd_write_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        note_storage_failure("sd_flush_failed", "open_failed", errno);
        k->len = 0;
        return;
    }
    if (fresh) {
        k->write_header(f);
    }
    size_t written = fwrite(k->buf, 1, k->len, f);
    bool closed = fclose(f) == 0;

    if (written == k->len && closed) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        strlcpy(k->status_file, path, sizeof(s_status.sd_file));
        s_status.sd_flush_count++;
        s_status.last_sd_flush_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
    } else {
        ESP_LOGW(TAG, "short write to %s (%u/%u)", path,
                 (unsigned)written, (unsigned)k->len);
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.sd_write_failures++;
        s_status.last_sd_write_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        note_storage_failure("sd_flush_failed", "short_write", EIO);
    }
    k->len = 0;
}

static void sd_append(sd_sink_t *k, const char *line, int len)
{
    if (!sdcard_mounted() || s_sd_full) {
        return;
    }
    if (k->len + len + 1 > k->buf_size) {
        sd_flush(k);
    }
    if (k->len == 0) {
        k->first_us = esp_timer_get_time();
    }
    memcpy(k->buf + k->len, line, len);
    k->len += len;
    k->buf[k->len++] = '\n';

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    (*k->status_rows)++;
    xSemaphoreGive(s_mutex);
}

static void sd_flush_if_due(sd_sink_t *k)
{
    if (k->len && esp_timer_get_time() - k->first_us > SD_FLUSH_MS * 1000LL) {
        sd_flush(k);
    }
}

// ---------------------------------------------------------------------------
// Store-and-forward spool. Lines that failed to publish are appended to a
// file; a byte-offset cursor in a sidecar marks how far replay has been
// acked. Both files are only ever touched from the datalog task.

static void spool_load_state(void)
{
    if (s_spool_size >= 0 || !sdcard_mounted()) {
        return;
    }
    mkdir(SPOOL_DIR, 0775);

    struct stat st;
    s_spool_size = stat(SPOOL_FILE, &st) == 0 ? st.st_size : 0;
    s_spool_cursor = 0;

    FILE *f = fopen(SPOOL_CURSOR_FILE, "r");
    if (f) {
        if (fscanf(f, "%ld", &s_spool_cursor) != 1) {
            s_spool_cursor = 0;
        }
        fclose(f);
    }
    if (s_spool_cursor > s_spool_size) {
        s_spool_cursor = s_spool_size;
    }
    if (s_spool_size > s_spool_cursor) {
        ESP_LOGI(TAG, "spool has %ld bytes pending from before boot",
                 s_spool_size - s_spool_cursor);
    }
}

static void spool_save_cursor(void)
{
    FILE *f = fopen(SPOOL_CURSOR_FILE, "w");
    if (f) {
        bool ok = fprintf(f, "%ld", s_spool_cursor) > 0 &&
                  fflush(f) == 0;
        if (fclose(f) != 0) {
            ok = false;
        }
        if (!ok) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_status.spool_cursor_failures++;
            s_status.last_spool_failure_uptime_ms =
                (uint64_t)esp_timer_get_time() / 1000U;
            xSemaphoreGive(s_mutex);
            note_storage_failure(
                "spool_cursor_failed", "cursor_write_failed", EIO
            );
        }
    } else {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.spool_cursor_failures++;
        s_status.last_spool_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        note_storage_failure("spool_cursor_failed", "cursor_open_failed",
                             errno);
    }
}

static void spool_reset(void)
{
    unlink(SPOOL_FILE);
    s_spool_size = 0;
    s_spool_cursor = 0;
    spool_save_cursor();
}

static void spool_append(const char *line)
{
    spool_load_state();
    if (s_spool_size < 0) {
        return;  // no SD card: offline rows survive only in the daily CSV
    }
    // Past the cap the oldest data would have to be trimmed from the front of
    // a FAT file, which isn't worth it: everything is already in the daily
    // CSVs, so sacrifice the backlog and keep spooling fresh data.
    if (s_spool_size - s_spool_cursor > (long)SPOOL_MAX_BYTES) {
        ESP_LOGE(TAG, "spool exceeded %llu MB — dropping backlog (data remains in daily CSVs)",
                 SPOOL_MAX_BYTES / (1024 * 1024));
        spool_reset();
    }

    FILE *f = fopen(SPOOL_FILE, "a");
    if (!f) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.spool_append_failures++;
        s_status.last_spool_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        note_storage_failure("spool_append_failed", "open_failed", errno);
        return;
    }
    int n = fprintf(f, "%s\n", line);
    bool closed = fclose(f) == 0;
    if (n > 0 && closed) {
        s_spool_size += n;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.spool_appended++;
        s_status.last_spool_append_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        event_journal_emit(
            "spool", "appended", EVENT_SEVERITY_INFO, "mqtt_delivery_failed",
            "{\"durable\":true}", false, 60000
        );
    } else {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.spool_append_failures++;
        s_status.last_spool_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        note_storage_failure("spool_append_failed", "write_failed", EIO);
    }
}

// Replay a few spooled lines per tick while the broker is reachable. Cursor
// progress is checkpointed after each partial tick; a drained spool resets
// both files. Returns once the budget is used, the spool is drained, or a
// publish fails.
static void spool_replay_tick(void)
{
    spool_load_state();
    if (s_spool_size <= 0 || s_spool_cursor >= s_spool_size || !mqtt_connected()) {
        if (!mqtt_connected()) {
            s_spool_replay_active = false;
        }
        return;
    }
    if (!s_spool_replay_active) {
        s_spool_replay_active = true;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.spool_replay_starts++;
        s_status.last_spool_replay_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        event_journal_emit(
            "spool", "replay_started", EVENT_SEVERITY_INFO,
            "broker_available", "{\"active\":true}", true, 0
        );
    }

    FILE *f = fopen(SPOOL_FILE, "r");
    if (!f) {
        s_spool_replay_active = false;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.last_spool_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        note_storage_failure("spool_replay_failed", "open_failed", errno);
        return;
    }
    fseek(f, s_spool_cursor, SEEK_SET);

    char line[DL_LINE_MAX];
    bool cursor_advanced = false;
    for (int i = 0; i < SPOOL_REPLAY_PER_TICK; i++) {
        long line_start = ftell(f);
        if (!fgets(line, sizeof(line), f)) {
            break;
        }
        size_t len = strlen(line);
        if (len && line[len - 1] == '\n') {
            line[len - 1] = '\0';
        }
        if (line[0] && mqtt_publish_telemetry(line) != ESP_OK) {
            s_spool_replay_active = false;
            break;  // broker went away again; cursor stays at this line
        }
        s_spool_cursor = line_start + len;
        cursor_advanced = true;
        if (line[0]) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_status.spool_replayed++;
            s_status.last_spool_replay_uptime_ms =
                (uint64_t)esp_timer_get_time() / 1000U;
            xSemaphoreGive(s_mutex);
            event_journal_emit(
                "spool", "replay_progress", EVENT_SEVERITY_INFO,
                "row_acknowledged", "{\"progress\":true}", false, 60000
            );
        }
    }
    fclose(f);

    if (s_spool_cursor >= s_spool_size) {
        ESP_LOGI(TAG, "spool drained (%lu rows replayed since boot)",
                 (unsigned long)s_status.spool_replayed);
        spool_reset();
        s_spool_replay_active = false;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.last_spool_drain_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        event_journal_emit(
            "spool", "drained", EVENT_SEVERITY_INFO, "replay_complete",
            "{\"pending_bytes\":0}", true, 0
        );
    } else if (cursor_advanced) {
        spool_save_cursor();
    }
}

// ---------------------------------------------------------------------------

static void handle_snapshot(const bms_snapshot_t *snap)
{
    static char line[DL_LINE_MAX];
    int len = serialize_csv(snap, line, sizeof(line));
    if (len <= 0 || len >= (int)sizeof(line)) {
        return;
    }

    sd_append(&s_bms_sink, line, len);

    if (mqtt_publish_telemetry(line) == ESP_OK) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.mqtt_rows++;
        xSemaphoreGive(s_mutex);
    } else {
        spool_append(line);
    }
}

// Charger rows are live-only on MQTT: a missed publish is counted and the
// row survives in the daily CSV, but it is never spooled (that pipeline and
// its replay identity are BMS-specific).
static void handle_charger_snapshot(const charger_snapshot_t *snap)
{
    static char line[CHARGER_LINE_MAX];
    int len = serialize_charger_csv(snap, line, sizeof(line));
    if (len <= 0 || len >= (int)sizeof(line)) {
        return;
    }

    sd_append(&s_charger_sink, line, len);

    bool delivered = mqtt_publish_charger_telemetry(line) == ESP_OK;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (delivered) {
        s_status.charger_mqtt_rows++;
    } else {
        s_status.charger_mqtt_missed++;
    }
    xSemaphoreGive(s_mutex);
}

static void datalog_task(void *arg)
{
    bms_snapshot_t snap;
    charger_snapshot_t charger;
    while (true) {
        if (xQueueReceive(s_queue, &snap, pdMS_TO_TICKS(500))) {
            handle_snapshot(&snap);
        }
        while (xQueueReceive(s_charger_queue, &charger, 0)) {
            handle_charger_snapshot(&charger);
        }
        sd_flush_if_due(&s_bms_sink);
        sd_flush_if_due(&s_charger_sink);
        spool_replay_tick();
        if (mqtt_connected()) {
            event_journal_upload_tick(mqtt_publish_events);
        }
        mqtt_maintenance_tick();
    }
}

void datalog_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(QUEUE_DEPTH, sizeof(bms_snapshot_t));
    s_charger_queue = xQueueCreate(CHARGER_QUEUE_DEPTH, sizeof(charger_snapshot_t));
    xTaskCreate(datalog_task, "datalog", 6144, NULL, 4, NULL);
}

void datalog_submit(const bms_snapshot_t *snap)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_status.rows++;
    xSemaphoreGive(s_mutex);

    if (xQueueSend(s_queue, snap, 0) != pdTRUE) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.dropped++;
        xSemaphoreGive(s_mutex);
    }
}

void datalog_submit_charger(const charger_snapshot_t *snap)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_status.charger_rows++;
    xSemaphoreGive(s_mutex);

    if (xQueueSend(s_charger_queue, snap, 0) != pdTRUE) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.charger_dropped++;
        xSemaphoreGive(s_mutex);
    }
}

void datalog_get_status(datalog_status_t *out)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_mutex);
    out->sd_ok = sdcard_mounted() && !s_sd_full;
    out->spool_pending = s_spool_size > s_spool_cursor
                       ? (uint32_t)(s_spool_size - s_spool_cursor) : 0;
}

// Append the "datalog" object (plus the node's device_id) to /api/status.
void datalog_status_json(cJSON *root)
{
    datalog_status_t d;
    datalog_get_status(&d);
    char device_id[48];
    datalog_device_id(device_id, sizeof(device_id));

    cJSON *dl = cJSON_AddObjectToObject(root, "datalog");
    cJSON_AddStringToObject(dl, "device_id", device_id);
    cJSON_AddNumberToObject(dl, "rows", d.rows);
    cJSON_AddNumberToObject(dl, "dropped", d.dropped);
    cJSON_AddBoolToObject(dl, "sd_ok", d.sd_ok);
    cJSON_AddStringToObject(dl, "sd_file", d.sd_file);
    cJSON_AddNumberToObject(dl, "sd_rows", d.sd_rows);
    cJSON_AddNumberToObject(dl, "mqtt_rows", d.mqtt_rows);
    cJSON_AddNumberToObject(dl, "spool_pending", d.spool_pending);
    cJSON_AddNumberToObject(dl, "spool_replayed", d.spool_replayed);
    cJSON_AddNumberToObject(dl, "sd_flush_count", d.sd_flush_count);
    cJSON_AddNumberToObject(dl, "sd_write_failures", d.sd_write_failures);
    cJSON_AddNumberToObject(dl, "spool_appended", d.spool_appended);
    cJSON_AddNumberToObject(dl, "spool_append_failures",
                            d.spool_append_failures);
    cJSON_AddNumberToObject(dl, "spool_replay_starts",
                            d.spool_replay_starts);
    cJSON_AddNumberToObject(dl, "spool_cursor_failures",
                            d.spool_cursor_failures);
    cJSON_AddNumberToObject(dl, "last_sd_flush_uptime_ms",
                            (double)d.last_sd_flush_uptime_ms);
    cJSON_AddNumberToObject(dl, "last_sd_write_failure_uptime_ms",
                            (double)d.last_sd_write_failure_uptime_ms);
    cJSON_AddNumberToObject(dl, "last_spool_append_uptime_ms",
                            (double)d.last_spool_append_uptime_ms);
    cJSON_AddNumberToObject(dl, "last_spool_replay_uptime_ms",
                            (double)d.last_spool_replay_uptime_ms);
    cJSON_AddNumberToObject(dl, "last_spool_drain_uptime_ms",
                            (double)d.last_spool_drain_uptime_ms);
    cJSON_AddNumberToObject(dl, "last_spool_failure_uptime_ms",
                            (double)d.last_spool_failure_uptime_ms);
    cJSON_AddNumberToObject(dl, "charger_rows", d.charger_rows);
    cJSON_AddNumberToObject(dl, "charger_dropped", d.charger_dropped);
    cJSON_AddStringToObject(dl, "charger_sd_file", d.charger_sd_file);
    cJSON_AddNumberToObject(dl, "charger_sd_rows", d.charger_sd_rows);
    cJSON_AddNumberToObject(dl, "charger_mqtt_rows", d.charger_mqtt_rows);
    cJSON_AddNumberToObject(dl, "charger_mqtt_missed", d.charger_mqtt_missed);
}
