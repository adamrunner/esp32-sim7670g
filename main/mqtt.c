#include "mqtt.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "cJSON.h"
#include "nvs.h"

#include "datalog.h"
#include "event_journal.h"
#include "mqtt_outage_core.h"
#include "ota.h"
#include "timesync.h"

static const char *TAG = "mqtt";

#define NVS_NS "mqttcfg"
#define PUBACK_TIMEOUT_MS 8000
#define STATUS_TOPIC_PREFIX "bms/status"
#define AVAILABILITY_TOPIC_PREFIX "bms/availability"
#define AVAILABILITY_PAYLOAD_MAX 160
#define STATUS_TIME_POLL_MS 1000
// The SD spool is the durability layer, so a failed/slow session shouldn't
// hoard RAM: keep esp-mqtt's own outbox small and let publishes fail fast.
#define OUTBOX_LIMIT_BYTES 4096

static SemaphoreHandle_t s_mutex;       // guards config/status/client swaps
static SemaphoreHandle_t s_pub_mutex;   // serializes publish+ack round-trips
static EventGroupHandle_t s_events;
#define EV_PUBACK BIT0

static esp_mqtt_client_handle_t s_client;
static mqtt_config_t s_cfg;
static mqtt_status_t s_status;
static volatile bool s_connected;
static volatile int s_pending_msg_id = -1;
static volatile int s_rollback_msg_id = -1;
static uint32_t s_status_seq;
static bool s_ever_connected;
static bool s_time_status_published;
static bool s_availability_requested;
static TickType_t s_availability_last_attempt;
// Guarded by s_mutex. Decides which outage events are journaled (see
// mqtt_outage_core.h); the emits themselves happen outside the mutex.
static mqtt_outage_t s_outage = {.run_error_type = -1, .last_error_type = -1};

typedef enum {
    STATUS_REASON_BOOT = 0,
    STATUS_REASON_TIME_SYNCHRONIZED,
    STATUS_REASON_MQTT_RECONNECTED,
    STATUS_REASON_OTA_PENDING_VERIFY,
    STATUS_REASON_OTA_VERIFIED,
    STATUS_REASON_ROLLBACK_DETECTED,
} status_reason_t;

static const char *status_reason_str(status_reason_t reason)
{
    switch (reason) {
    case STATUS_REASON_BOOT:              return "boot";
    case STATUS_REASON_TIME_SYNCHRONIZED: return "time_synchronized";
    case STATUS_REASON_MQTT_RECONNECTED:  return "mqtt_reconnected";
    case STATUS_REASON_OTA_PENDING_VERIFY: return "ota_pending_verify";
    case STATUS_REASON_OTA_VERIFIED:      return "ota_verified";
    case STATUS_REASON_ROLLBACK_DETECTED: return "rollback_detected";
    default:                              return "unknown";
    }
}

static const char *time_source_str(timesync_source_t source)
{
    switch (source) {
    case TIMESYNC_GNSS: return "gnss";
    case TIMESYNC_SNTP: return "sntp";
    default:            return NULL;
    }
}

static esp_err_t publish_status_event(status_reason_t reason);
static esp_err_t publish_availability(bool online);
static void status_task(void *arg);

static void availability_document(bool online,
                                  char *topic, size_t topic_len,
                                  char *payload, size_t payload_len)
{
    char device_id[48];
    datalog_device_id(device_id, sizeof(device_id));
    snprintf(topic, topic_len, "%s/%s", AVAILABILITY_TOPIC_PREFIX, device_id);
    snprintf(payload, payload_len,
             "{\"schema_version\":1,\"device_id\":\"%s\","
             "\"online\":%s,\"boot_id\":\"%s\"}",
             device_id, online ? "true" : "false",
             event_journal_boot_id());
}

static const char *reset_reason_str(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:    return "power_on";
    case ESP_RST_EXT:        return "external";
    case ESP_RST_SW:         return "software";
    case ESP_RST_PANIC:      return "panic";
    case ESP_RST_INT_WDT:    return "interrupt_watchdog";
    case ESP_RST_TASK_WDT:   return "task_watchdog";
    case ESP_RST_WDT:        return "watchdog";
    case ESP_RST_DEEPSLEEP:  return "deep_sleep";
    case ESP_RST_BROWNOUT:   return "brownout";
    case ESP_RST_SDIO:       return "sdio";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_EFUSE:      return "efuse";
    case ESP_RST_PWR_GLITCH: return "power_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    default:                 return "unknown";
    }
}

static void load_config(void)
{
    strlcpy(s_cfg.base_topic, "bms/telemetry", sizeof(s_cfg.base_topic));

    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    size_t len;
    len = sizeof(s_cfg.uri);        nvs_get_str(nvs, "uri", s_cfg.uri, &len);
    len = sizeof(s_cfg.username);   nvs_get_str(nvs, "user", s_cfg.username, &len);
    len = sizeof(s_cfg.password);   nvs_get_str(nvs, "pass", s_cfg.password, &len);
    len = sizeof(s_cfg.base_topic); nvs_get_str(nvs, "base", s_cfg.base_topic, &len);
    uint8_t enabled = 0;
    nvs_get_u8(nvs, "enabled", &enabled);
    s_cfg.enabled = enabled != 0;
    nvs_close(nvs);
}

static esp_err_t save_config(const mqtt_config_t *cfg)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_str(nvs, "uri", cfg->uri);
    nvs_set_str(nvs, "user", cfg->username);
    nvs_set_str(nvs, "pass", cfg->password);
    nvs_set_str(nvs, "base", cfg->base_topic);
    nvs_set_u8(nvs, "enabled", cfg->enabled ? 1 : 0);
    err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static uint64_t uptime_ms(void)
{
    return (uint64_t)esp_timer_get_time() / 1000U;
}

static void emit_outage_summary(const mqtt_outage_summary_t *summary)
{
    char details[128];
    if (!mqtt_outage_summary_json(summary, details, sizeof(details))) {
        strlcpy(details, "{}", sizeof(details));
    }
    event_journal_emit(
        "mqtt", "still_disconnected", EVENT_SEVERITY_WARN, "outage_summary",
        details, false, 0
    );
}

static void set_last_error(const char *msg)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strlcpy(s_status.last_error, msg, sizeof(s_status.last_error));
    xSemaphoreGive(s_mutex);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        set_last_error("");
        ESP_LOGI(TAG, "connected to broker");
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.connect_count++;
        s_status.last_connect_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        s_status.availability_confirmed = false;
        s_status.availability_last_error[0] = '\0';
        s_availability_requested = true;
        s_status.availability_requested_count++;
        s_status.availability_last_requested_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        mqtt_outage_recovery_t recovery;
        bool recovered = mqtt_outage_on_connect(&s_outage, uptime_ms(),
                                                &recovery);
        xSemaphoreGive(s_mutex);
        char connected_details[128];
        if (!mqtt_outage_connected_json(recovered, &recovery,
                                        connected_details,
                                        sizeof(connected_details))) {
            strlcpy(connected_details, "{\"session_up\":true}",
                    sizeof(connected_details));
        }
        event_journal_emit(
            "mqtt", "connected", EVENT_SEVERITY_INFO, "broker_session",
            connected_details, true, 0
        );
        bool time_already_valid = timesync_valid();
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        bool first_connection = !s_ever_connected;
        s_ever_connected = true;
        if (first_connection && time_already_valid) {
            // Reserve the first-sync notification while the boot event is
            // being queued so the status task cannot manufacture a duplicate.
            s_time_status_published = true;
        }
        xSemaphoreGive(s_mutex);

        ota_status_t ota;
        ota_get_status(&ota);
        status_reason_t reason = ota.rollback_detected
                               ? STATUS_REASON_ROLLBACK_DETECTED
                               : first_connection
                                     ? (ota.pending_verify
                                            ? STATUS_REASON_OTA_PENDING_VERIFY
                                            : STATUS_REASON_BOOT)
                                     : STATUS_REASON_MQTT_RECONNECTED;
        esp_err_t status_err = publish_status_event(reason);
        if (status_err != ESP_OK && first_connection && time_already_valid) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_time_status_published = false;
            xSemaphoreGive(s_mutex);
        }
        break;
    case MQTT_EVENT_DISCONNECTED: {
        s_connected = false;
        s_rollback_msg_id = -1;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.disconnect_count++;
        s_status.last_disconnect_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        s_status.availability_confirmed = false;
        mqtt_outage_summary_t summary;
        unsigned log = mqtt_outage_on_disconnect(&s_outage, uptime_ms(),
                                                 &summary);
        xSemaphoreGive(s_mutex);
        if (log & MQTT_OUTAGE_LOG_EVENT) {
            ESP_LOGW(TAG, "disconnected from broker");
            event_journal_emit(
                "mqtt", "disconnected", EVENT_SEVERITY_WARN, "broker_session",
                "{\"session_up\":false}", true, 0
            );
        } else {
            ESP_LOGD(TAG, "reconnect attempt failed");
        }
        if (log & MQTT_OUTAGE_LOG_SUMMARY) {
            emit_outage_summary(&summary);
        }
        break;
    }
    case MQTT_EVENT_PUBLISHED:
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.puback_count++;
        s_status.last_puback_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        event_journal_emit(
            "mqtt", "puback", EVENT_SEVERITY_DEBUG, "qos1_acknowledged",
            "{\"acknowledged\":true}", false, 60000
        );
        if (event->msg_id == s_pending_msg_id) {
            xEventGroupSetBits(s_events, EV_PUBACK);
        }
        if (event->msg_id == s_rollback_msg_id) {
            s_rollback_msg_id = -1;
            esp_err_t err = ota_acknowledge_rollback_evidence();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "could not acknowledge rollback evidence: %s",
                         esp_err_to_name(err));
            } else {
                ESP_LOGI(TAG, "broker acknowledged rollback status evidence");
            }
        }
        break;
    case MQTT_EVENT_ERROR: {
        int error_type = (int)event->error_handle->error_type;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.error_count++;
        s_status.last_error_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        // Errors on a live session keep the plain 30 s limit; during an
        // outage the tracker already bounds them, so a new error_type is
        // never swallowed by that limiter.
        uint32_t interval_ms = s_outage.connected ? 30000 : 0;
        mqtt_outage_summary_t summary;
        unsigned log = mqtt_outage_on_error(&s_outage, uptime_ms(),
                                            error_type, &summary);
        xSemaphoreGive(s_mutex);
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            set_last_error("transport error (broker unreachable?)");
        } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            set_last_error("connection refused (bad credentials?)");
        }
        if (log & MQTT_OUTAGE_LOG_EVENT) {
            char details[64];
            snprintf(details, sizeof(details), "{\"error_type\":%d}",
                     error_type);
            event_journal_emit(
                "mqtt", "error", EVENT_SEVERITY_ERROR, "client_error",
                details, true, interval_ms
            );
        }
        if (log & MQTT_OUTAGE_LOG_SUMMARY) {
            emit_outage_summary(&summary);
        }
        break;
    }
    default:
        break;
    }
}

// Stop any running client and start a fresh one from s_cfg. Caller holds
// s_mutex. With no route yet, esp-mqtt keeps retrying on its own (~10 s
// backoff), so there is nothing to coordinate with the modem/WiFi modules.
static void restart_client_locked(void)
{
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        s_connected = false;
    }

    if (!s_cfg.enabled || s_cfg.uri[0] == '\0') {
        return;
    }

    char client_id[48];
    char will_topic[sizeof(AVAILABILITY_TOPIC_PREFIX) + sizeof(client_id)];
    char will_payload[AVAILABILITY_PAYLOAD_MAX];
    datalog_device_id(client_id, sizeof(client_id));
    availability_document(false, will_topic, sizeof(will_topic),
                          will_payload, sizeof(will_payload));

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = s_cfg.uri,
        .credentials.client_id = client_id,
        .session.last_will.topic = will_topic,
        .session.last_will.msg = will_payload,
        .session.last_will.qos = 1,
        .session.last_will.retain = true,
        .outbox.limit = OUTBOX_LIMIT_BYTES,
        .network.disable_auto_reconnect = false,
    };
    if (s_cfg.username[0]) {
        cfg.credentials.username = s_cfg.username;
        cfg.credentials.authentication.password = s_cfg.password;
    }
    if (strncmp(s_cfg.uri, "mqtts://", 8) == 0) {
        cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    }

    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) {
        // restart_client_locked() owns s_mutex for the whole client swap.
        // Calling the public/event-callback helper here would reacquire the
        // nonrecursive mutex and deadlock both boot and reconfiguration.
        strlcpy(s_status.last_error, "client init failed (bad URI?)",
                sizeof(s_status.last_error));
        ESP_LOGE(TAG, "esp_mqtt_client_init failed for %s", s_cfg.uri);
        return;
    }
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_client);
    ESP_LOGI(TAG, "client started, broker %s", s_cfg.uri);
}

void mqtt_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    s_pub_mutex = xSemaphoreCreateMutex();
    s_events = xEventGroupCreate();
    load_config();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    restart_client_locked();
    xSemaphoreGive(s_mutex);
    xTaskCreate(status_task, "mqtt_status", 3072, NULL, 3, NULL);
}

esp_err_t mqtt_set_config(const mqtt_config_t *cfg)
{
    esp_err_t err = save_config(cfg);
    if (err != ESP_OK) {
        return err;
    }
    if (publish_availability(false) != ESP_OK && s_connected) {
        ESP_LOGW(TAG, "could not publish offline state before MQTT reconfiguration");
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg = *cfg;
    restart_client_locked();
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

void mqtt_get_config(mqtt_config_t *out)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mutex);
}

bool mqtt_connected(void)
{
    return s_connected;
}

void mqtt_get_status(mqtt_status_t *out)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_status;
    strlcpy(out->uri, s_cfg.uri, sizeof(out->uri));
    strlcpy(out->base_topic, s_cfg.base_topic, sizeof(out->base_topic));
    out->state = !s_cfg.enabled || s_cfg.uri[0] == '\0' ? MQTT_UI_DISABLED
               : s_connected                            ? MQTT_UI_CONNECTED
                                                        : MQTT_UI_CONNECTING;
    out->availability_requested = s_availability_requested;
    out->availability_queued =
        s_availability_requested &&
        s_status.availability_last_queued_uptime_ms >=
            s_status.availability_last_requested_uptime_ms;
    xSemaphoreGive(s_mutex);
}

// Append the "mqtt" runtime-status object to the shared /api/status response.
void mqtt_status_json(cJSON *root)
{
    mqtt_status_t m;
    mqtt_get_status(&m);
    cJSON *mq = cJSON_AddObjectToObject(root, "mqtt");
    cJSON_AddStringToObject(mq, "state", m.state == MQTT_UI_CONNECTED  ? "connected"
                                       : m.state == MQTT_UI_CONNECTING ? "connecting"
                                                                       : "disabled");
    cJSON_AddStringToObject(mq, "uri", m.uri);
    cJSON_AddStringToObject(mq, "base_topic", m.base_topic);
    cJSON_AddNumberToObject(mq, "published", m.published);
    cJSON_AddNumberToObject(mq, "publish_fails", m.publish_fails);
    cJSON_AddNumberToObject(mq, "connect_count", m.connect_count);
    cJSON_AddNumberToObject(mq, "disconnect_count", m.disconnect_count);
    cJSON_AddNumberToObject(mq, "error_count", m.error_count);
    cJSON_AddNumberToObject(mq, "puback_count", m.puback_count);
    cJSON_AddNumberToObject(mq, "puback_timeouts", m.puback_timeouts);
    cJSON_AddNumberToObject(mq, "last_connect_uptime_ms",
                            (double)m.last_connect_uptime_ms);
    cJSON_AddNumberToObject(mq, "last_disconnect_uptime_ms",
                            (double)m.last_disconnect_uptime_ms);
    cJSON_AddNumberToObject(mq, "last_error_uptime_ms",
                            (double)m.last_error_uptime_ms);
    cJSON_AddNumberToObject(mq, "last_puback_uptime_ms",
                            (double)m.last_puback_uptime_ms);
    cJSON_AddNumberToObject(mq, "last_puback_timeout_uptime_ms",
                            (double)m.last_puback_timeout_uptime_ms);
    cJSON_AddNumberToObject(mq, "last_publish_attempt_uptime_ms",
                            (double)m.last_publish_attempt_uptime_ms);
    cJSON_AddStringToObject(mq, "last_error", m.last_error);
    cJSON *availability = cJSON_AddObjectToObject(mq, "availability");
    cJSON_AddBoolToObject(
        availability, "requested", m.availability_requested);
    cJSON_AddBoolToObject(
        availability, "queued", m.availability_queued);
    cJSON_AddBoolToObject(
        availability, "acknowledged", m.availability_confirmed);
    cJSON_AddStringToObject(
        availability, "state",
        !s_connected ? "disconnected"
                     : m.availability_confirmed ? "online_confirmed"
                                                : "online_pending");
    cJSON_AddNumberToObject(
        availability, "publish_attempts", m.availability_attempts);
    cJSON_AddNumberToObject(
        availability, "publish_failures", m.availability_failures);
    cJSON_AddNumberToObject(
        availability, "requested_count", m.availability_requested_count);
    cJSON_AddNumberToObject(
        availability, "last_requested_uptime_ms",
        (double)m.availability_last_requested_uptime_ms);
    cJSON_AddNumberToObject(
        availability, "last_queued_uptime_ms",
        (double)m.availability_last_queued_uptime_ms);
    cJSON_AddNumberToObject(
        availability, "last_ack_uptime_ms",
        (double)m.availability_last_ack_uptime_ms);
    cJSON_AddNumberToObject(
        availability, "last_failure_uptime_ms",
        (double)m.availability_last_failure_uptime_ms);
    cJSON_AddStringToObject(
        availability, "last_error", m.availability_last_error);
}

static esp_err_t publish_availability(bool online)
{
    char topic[sizeof(AVAILABILITY_TOPIC_PREFIX) + 48];
    char payload[AVAILABILITY_PAYLOAD_MAX];
    availability_document(online, topic, sizeof(topic),
                          payload, sizeof(payload));

    xSemaphoreTake(s_pub_mutex, portMAX_DELAY);
    xEventGroupClearBits(s_events, EV_PUBACK);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int msg_id = (!s_client || !s_connected)
               ? -1
               : esp_mqtt_client_publish(s_client, topic, payload, 0, 1, 1);
    s_pending_msg_id = msg_id;
    xSemaphoreGive(s_mutex);

    if (msg_id < 0) {
        s_pending_msg_id = -1;
        xSemaphoreGive(s_pub_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_status.availability_last_queued_uptime_ms =
        (uint64_t)esp_timer_get_time() / 1000U;
    xSemaphoreGive(s_mutex);
    event_journal_emit(
        "availability", "queued", EVENT_SEVERITY_INFO,
        online ? "online_publish" : "offline_publish",
        online ? "{\"online\":true}" : "{\"online\":false}",
        false, 30000
    );

    EventBits_t bits = xEventGroupWaitBits(
        s_events, EV_PUBACK, pdTRUE, pdTRUE,
        pdMS_TO_TICKS(PUBACK_TIMEOUT_MS)
    );
    s_pending_msg_id = -1;
    xSemaphoreGive(s_pub_mutex);
    if (!(bits & EV_PUBACK)) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.puback_timeouts++;
        s_status.last_puback_timeout_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        xSemaphoreGive(s_mutex);
        event_journal_emit(
            "mqtt", "puback_timeout", EVENT_SEVERITY_ERROR,
            "availability_ack_timeout", "{\"message\":\"availability\"}",
            true, 30000
        );
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "broker acknowledged retained %s state on %s (message id %d)",
             online ? "online" : "offline", topic, msg_id);
    return ESP_OK;
}

static esp_err_t publish_status_event(status_reason_t reason)
{
    char device_id[48];
    char topic[sizeof(STATUS_TOPIC_PREFIX) + sizeof(device_id)];
    datalog_device_id(device_id, sizeof(device_id));
    snprintf(topic, sizeof(topic), "%s/%s", STATUS_TOPIC_PREFIX, device_id);

    ota_status_t ota;
    ota_get_status(&ota);
    const esp_app_desc_t *app = esp_app_get_description();
    timesync_status_t time_status;
    timesync_get_status(&time_status);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddNumberToObject(root, "schema_version", 2);
    cJSON_AddStringToObject(root, "device_id", device_id);
    cJSON_AddBoolToObject(root, "online", true);
    cJSON_AddStringToObject(root, "firmware_version", ota.running_version);
    cJSON_AddStringToObject(root, "ota_slot", ota.running_slot);
    cJSON_AddBoolToObject(root, "pending_verify", ota.pending_verify);
    cJSON_AddStringToObject(root, "boot_id", event_journal_boot_id());
    cJSON_AddStringToObject(root, "reset_reason", reset_reason_str(esp_reset_reason()));
    cJSON_AddStringToObject(root, "idf_version", app->idf_ver);
    cJSON_AddStringToObject(root, "build_date", app->date);
    cJSON_AddStringToObject(root, "build_time", app->time);
    cJSON_AddStringToObject(root, "status_reason", status_reason_str(reason));
    if (time_status.source == TIMESYNC_NONE) {
        cJSON_AddNullToObject(root, "reported_at");
        cJSON_AddNullToObject(root, "time_source");
    } else {
        cJSON_AddNumberToObject(root, "reported_at", (double)time(NULL));
        cJSON_AddStringToObject(root, "time_source",
                               time_source_str(time_status.source));
    }
    if (ota.rollback_detected) {
        cJSON_AddStringToObject(root, "rollback_from_version",
                                ota.rollback_from_version);
        cJSON_AddStringToObject(root, "rollback_target_version",
                                ota.rollback_target_version);
    } else {
        cJSON_AddNullToObject(root, "rollback_from_version");
        cJSON_AddNullToObject(root, "rollback_target_version");
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t status_seq = s_status_seq + 1;
    cJSON_AddNumberToObject(root, "status_seq", status_seq);

    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NO_MEM;
    }

    int msg_id = (!s_client || !s_connected)
               ? -1
               : esp_mqtt_client_enqueue(s_client, topic, payload, 0, 1, 1, true);
    if (msg_id >= 0) {
        s_status_seq = status_seq;
        if (reason == STATUS_REASON_ROLLBACK_DETECTED) {
            s_rollback_msg_id = msg_id;
        }
    }
    xSemaphoreGive(s_mutex);
    cJSON_free(payload);

    if (msg_id < 0) {
        ESP_LOGW(TAG, "could not queue retained status for %s", device_id);
        return msg_id == -2 ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "queued retained status #%" PRIu32 " (%s) on %s "
                  "(message id %d)", status_seq, status_reason_str(reason),
                  topic, msg_id);
    return ESP_OK;
}

static void status_task(void *arg)
{
    while (true) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        bool should_publish = s_ever_connected && !s_time_status_published;
        xSemaphoreGive(s_mutex);

        if (should_publish && timesync_valid() &&
            publish_status_event(STATUS_REASON_TIME_SYNCHRONIZED) == ESP_OK) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_time_status_published = true;
            xSemaphoreGive(s_mutex);
            vTaskDelete(NULL);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(STATUS_TIME_POLL_MS));
    }
}

void mqtt_maintenance_tick(void)
{
    TickType_t now = xTaskGetTickCount();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    // Keeps the outage summary coming even if esp-mqtt stops reporting
    // attempts (e.g. a stuck client); normally the attempts drive it.
    mqtt_outage_summary_t summary;
    unsigned outage_log = mqtt_outage_poll(&s_outage, uptime_ms(), &summary);
    bool should_publish =
        s_connected && s_availability_requested &&
        (s_availability_last_attempt == 0 ||
         now - s_availability_last_attempt >= pdMS_TO_TICKS(2000));
    if (should_publish) {
        s_availability_last_attempt = now;
        s_status.availability_attempts++;
    }
    xSemaphoreGive(s_mutex);

    if (outage_log & MQTT_OUTAGE_LOG_SUMMARY) {
        emit_outage_summary(&summary);
    }
    if (!should_publish) {
        return;
    }

    esp_err_t err = publish_availability(true);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (err == ESP_OK) {
        s_status.availability_confirmed = true;
        s_status.availability_last_ack_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        s_status.availability_last_error[0] = '\0';
        s_availability_requested = false;
    } else {
        s_status.availability_failures++;
        s_status.availability_last_failure_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
        strlcpy(s_status.availability_last_error,
                esp_err_to_name(err),
                sizeof(s_status.availability_last_error));
    }
    xSemaphoreGive(s_mutex);

    event_journal_emit(
        "availability",
        err == ESP_OK ? "online_acknowledged" : "online_failed",
        err == ESP_OK ? EVENT_SEVERITY_INFO : EVENT_SEVERITY_WARN,
        err == ESP_OK ? "puback" : esp_err_to_name(err),
        err == ESP_OK ? "{\"online\":true}" : "{\"online\":true,\"retry\":true}",
        err == ESP_OK, err == ESP_OK ? 0 : 30000
    );

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "retained online publish failed: %s; retrying",
                 esp_err_to_name(err));
    }
}

esp_err_t mqtt_publish_status(void)
{
    return publish_status_event(STATUS_REASON_OTA_VERIFIED);
}

// QoS 1 publish of one telemetry payload to `topic`, blocking for its PUBACK.
static esp_err_t publish_telemetry_to(const char *topic, const char *payload)
{
    xSemaphoreTake(s_pub_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_status.last_publish_attempt_uptime_ms =
        (uint64_t)esp_timer_get_time() / 1000U;
    xSemaphoreGive(s_mutex);
    xEventGroupClearBits(s_events, EV_PUBACK);

    int msg_id = esp_mqtt_client_publish(s_client, topic, payload, 0, 1, 0);
    if (msg_id < 0) {
        xSemaphoreGive(s_pub_mutex);
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.publish_fails++;
        xSemaphoreGive(s_mutex);
        return ESP_FAIL;
    }

    s_pending_msg_id = msg_id;
    EventBits_t bits = xEventGroupWaitBits(s_events, EV_PUBACK, pdTRUE, pdTRUE,
                                           pdMS_TO_TICKS(PUBACK_TIMEOUT_MS));
    s_pending_msg_id = -1;
    xSemaphoreGive(s_pub_mutex);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (bits & EV_PUBACK) {
        s_status.published++;
    } else {
        s_status.publish_fails++;
        s_status.puback_timeouts++;
        s_status.last_puback_timeout_uptime_ms =
            (uint64_t)esp_timer_get_time() / 1000U;
    }
    xSemaphoreGive(s_mutex);

    if (!(bits & EV_PUBACK)) {
        event_journal_emit(
            "mqtt", "puback_timeout", EVENT_SEVERITY_ERROR,
            "telemetry_ack_timeout", "{\"message\":\"telemetry\"}",
            true, 30000
        );
    }
    return (bits & EV_PUBACK) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t mqtt_publish_telemetry(const char *payload)
{
    if (!s_client || !s_connected) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[MQTT_TOPIC_MAX + 48];
    char device_id[48];
    datalog_device_id(device_id, sizeof(device_id));
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    snprintf(topic, sizeof(topic), "%s/%s", s_cfg.base_topic, device_id);
    xSemaphoreGive(s_mutex);
    return publish_telemetry_to(topic, payload);
}

esp_err_t mqtt_publish_charger_telemetry(const char *payload)
{
    if (!s_client || !s_connected) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[MQTT_TOPIC_MAX + 48];
    char device_id[48];
    datalog_device_id(device_id, sizeof(device_id));
    snprintf(topic, sizeof(topic), MQTT_CHARGER_TOPIC "/%s", device_id);
    return publish_telemetry_to(topic, payload);
}

esp_err_t mqtt_publish_events(const char *payload)
{
    if (!s_client || !s_connected) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[sizeof(MQTT_EVENTS_TOPIC) + 48];
    char device_id[48];
    datalog_device_id(device_id, sizeof(device_id));
    snprintf(topic, sizeof(topic), MQTT_EVENTS_TOPIC "/%s", device_id);
    return publish_telemetry_to(topic, payload);
}
