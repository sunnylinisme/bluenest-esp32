#include "fw_update.h"
#include "mqtt_relay.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "presence_client.h"
#include "mqtt_presence_control.h"
#include "cJSON.h"

#define MQTT_RELAY_WORKER_STACK 5120
#define MQTT_RELAY_WORKER_PRIORITY 5
#define MQTT_RELAY_DISCOVERY_PAYLOAD_MAX 1536
#define MQTT_RELAY_MQTT_BUFFER_SIZE 2048
#define MQTT_RELAY_RETAINED_ACK_TIMEOUT_MS 30000U
#define MQTT_RELAY_RETAINED_ACK_POLL_MS 10U
#define MQTT_RELAY_EARLY_PUBACK_CAPACITY 4U
#define MQTT_RELAY_DISCOVERY_DRAIN_TIMEOUT_MS 30000U
#define MQTT_RELAY_DISCOVERY_DRAIN_POLL_MS 10U

static const char MQTT_RELAY_ENROLL_PAYLOAD[] = "ENROLL";
static const char MQTT_RELAY_RESTART_PAYLOAD[] = "RESTART";

typedef struct {
    provision_config_t config;
    mqtt_relay_device_info_t device_info;
    mqtt_relay_wifi_status_t wifi_status;
    mqtt_relay_diagnostics_t diagnostics;
    esp_mqtt_client_handle_t client;
    SemaphoreHandle_t lock;
    SemaphoreHandle_t lifecycle_lock;
    TaskHandle_t worker_task;
    bool worker_running;
    bool worker_busy;
    bool active;
    bool publish_allowed;
    uint32_t publish_in_flight;
    bool retained_refresh_pending;
    bool away_delay_pending;
    uint32_t requested_away_delay;
    bool discovery_attempted_this_boot;
    bool retained_waiting;
    bool retained_ack_received;
    int retained_msg_id;
    int retained_early_ack_ids[MQTT_RELAY_EARLY_PUBACK_CAPACITY];
    size_t retained_early_ack_count;
    bool wifi_connected;
    bool mqtt_connected;
    bool mqtt_connecting;
    uint32_t connection_generation;
    int mqtt_error_type;
    esp_err_t mqtt_last_esp_error;
    int mqtt_last_tls_error;
    int mqtt_last_socket_errno;
    int mqtt_connect_return_code;
    uint64_t mqtt_last_error_at_ms;
    int last_mqtt_error_type;
    int last_mqtt_esp_error;
    int last_mqtt_tls_error;
    int last_mqtt_socket_errno;
    int last_mqtt_connect_return_code;
    uint64_t last_mqtt_error_at_ms;
    bool ble_connected;
    bool ble_bonded;
    mqtt_relay_event_callback_t event_callback;
    void *event_context;
    char availability_topic[MQTT_RELAY_TOPIC_MAX];
    char state_topic[MQTT_RELAY_TOPIC_MAX];
    char enroll_command_topic[MQTT_RELAY_TOPIC_MAX];
    char enroll_discovery_topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX];
    char restart_command_topic[MQTT_RELAY_TOPIC_MAX];
    char restart_discovery_topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX];
} mqtt_relay_context_t;

static mqtt_relay_context_t s_ctx;
static uint32_t s_connection_generation;
static void mqtt_relay_lock(void);
static void mqtt_relay_unlock(void);
static void mqtt_relay_lifecycle_lock(void);
static void mqtt_relay_lifecycle_unlock(void);

static void mqtt_relay_clear_error_locked(void)
{
    s_ctx.mqtt_error_type = MQTT_ERROR_TYPE_NONE;
    s_ctx.mqtt_last_esp_error = ESP_OK;
    s_ctx.mqtt_last_tls_error = 0;
    s_ctx.mqtt_last_socket_errno = 0;
    s_ctx.mqtt_connect_return_code = MQTT_CONNECTION_ACCEPTED;
    s_ctx.mqtt_last_error_at_ms = 0U;
}

static void mqtt_relay_note_local_error_locked(esp_err_t error)
{
    s_ctx.mqtt_error_type = -1;
    s_ctx.mqtt_last_esp_error = error;
    s_ctx.mqtt_last_tls_error = 0;
    s_ctx.mqtt_last_socket_errno = 0;
    s_ctx.mqtt_connect_return_code = MQTT_CONNECTION_ACCEPTED;
    s_ctx.mqtt_last_error_at_ms =
        (uint64_t)(esp_timer_get_time() / 1000);
    s_ctx.last_mqtt_error_type = s_ctx.mqtt_error_type;
    s_ctx.last_mqtt_esp_error = s_ctx.mqtt_last_esp_error;
    s_ctx.last_mqtt_tls_error = s_ctx.mqtt_last_tls_error;
    s_ctx.last_mqtt_socket_errno = s_ctx.mqtt_last_socket_errno;
    s_ctx.last_mqtt_connect_return_code = s_ctx.mqtt_connect_return_code;
    s_ctx.last_mqtt_error_at_ms = s_ctx.mqtt_last_error_at_ms;
}

static void mqtt_relay_capture_error_locked(
    const esp_mqtt_error_codes_t *error)
{
    if (error == NULL) {
        mqtt_relay_note_local_error_locked(ESP_FAIL);
        return;
    }
    s_ctx.mqtt_error_type = (int)error->error_type;
    s_ctx.mqtt_last_esp_error = error->esp_tls_last_esp_err;
    s_ctx.mqtt_last_tls_error = error->esp_tls_stack_err;
    s_ctx.mqtt_last_socket_errno = error->esp_transport_sock_errno;
    s_ctx.mqtt_connect_return_code =
        (int)error->connect_return_code;
    s_ctx.mqtt_last_error_at_ms =
        (uint64_t)(esp_timer_get_time() / 1000);
    s_ctx.last_mqtt_error_type = s_ctx.mqtt_error_type;
    s_ctx.last_mqtt_esp_error = s_ctx.mqtt_last_esp_error;
    s_ctx.last_mqtt_tls_error = s_ctx.mqtt_last_tls_error;
    s_ctx.last_mqtt_socket_errno = s_ctx.mqtt_last_socket_errno;
    s_ctx.last_mqtt_connect_return_code = s_ctx.mqtt_connect_return_code;
    s_ctx.last_mqtt_error_at_ms = s_ctx.mqtt_last_error_at_ms;
}

static void mqtt_relay_emit_event(mqtt_relay_event_t event)
{
    mqtt_relay_event_callback_t callback = NULL;
    void *context = NULL;
    mqtt_relay_lock();
    callback = s_ctx.event_callback;
    context = s_ctx.event_context;
    mqtt_relay_unlock();
    if (callback != NULL) {
        callback(event, context);
    }
}

static bool topic_has_publish_wildcard(const char *topic)
{
    return topic == NULL || strchr(topic, '+') != NULL || strchr(topic, '#') != NULL;
}

static bool discovery_id_is_safe(const char *id)
{
    if (id == NULL || id[0] == '\0') {
        return false;
    }
    for (const unsigned char *cursor = (const unsigned char *)id; *cursor != '\0';
         ++cursor) {
        if (!isalnum(*cursor) && *cursor != '_' && *cursor != '-') {
            return false;
        }
    }
    return true;
}

static esp_err_t json_write_string(char **cursor,
                                   size_t *remaining,
                                   const char *value)
{
    if (cursor == NULL || *cursor == NULL || remaining == NULL || *remaining == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *text = value != NULL ? value : "";
    int written = snprintf(*cursor, *remaining, "\"");
    if (written < 0 || (size_t)written >= *remaining) {
        return ESP_ERR_INVALID_SIZE;
    }
    *cursor += written;
    *remaining -= (size_t)written;

    for (const unsigned char *p = (const unsigned char *)text; *p != '\0'; ++p) {
        const char *escaped = NULL;
        char control[7];
        switch (*p) {
        case '"':
            escaped = "\\\"";
            break;
        case '\\':
            escaped = "\\\\";
            break;
        case '\b':
            escaped = "\\b";
            break;
        case '\f':
            escaped = "\\f";
            break;
        case '\n':
            escaped = "\\n";
            break;
        case '\r':
            escaped = "\\r";
            break;
        case '\t':
            escaped = "\\t";
            break;
        default:
            if (*p < 0x20U) {
                (void)snprintf(control, sizeof(control), "\\u%04x", *p);
                escaped = control;
            }
            break;
        }
        if (escaped != NULL) {
            written = snprintf(*cursor, *remaining, "%s", escaped);
        } else {
            written = snprintf(*cursor, *remaining, "%c", *p);
        }
        if (written < 0 || (size_t)written >= *remaining) {
            return ESP_ERR_INVALID_SIZE;
        }
        *cursor += written;
        *remaining -= (size_t)written;
    }

    written = snprintf(*cursor, *remaining, "\"");
    if (written < 0 || (size_t)written >= *remaining) {
        return ESP_ERR_INVALID_SIZE;
    }
    *cursor += written;
    *remaining -= (size_t)written;
    return ESP_OK;
}

static esp_err_t json_write_literal(char **cursor,
                                    size_t *remaining,
                                    const char *literal)
{
    if (cursor == NULL || *cursor == NULL || remaining == NULL ||
        *remaining == 0U || literal == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const int written = snprintf(*cursor, *remaining, "%s", literal);
    if (written < 0 || (size_t)written >= *remaining) {
        return ESP_ERR_INVALID_SIZE;
    }
    *cursor += written;
    *remaining -= (size_t)written;
    return ESP_OK;
}

static bool bounded_required_text(const char *value, size_t capacity)
{
    return value != NULL && value[0] != '\0' && strnlen(value, capacity) < capacity;
}

static bool device_info_is_valid(const mqtt_relay_device_info_t *device_info)
{
    return device_info != NULL &&
           bounded_required_text(device_info->manufacturer,
                                 sizeof(device_info->manufacturer)) &&
           bounded_required_text(device_info->model, sizeof(device_info->model)) &&
           bounded_required_text(device_info->sw_version,
                                 sizeof(device_info->sw_version)) &&
           bounded_required_text(device_info->hw_version,
                                 sizeof(device_info->hw_version));
}

static bool wifi_status_is_valid(const mqtt_relay_wifi_status_t *status)
{
    if (status == NULL) {
        return false;
    }
    if (!status->connected) {
        return true;
    }
    return bounded_required_text(status->ssid, sizeof(status->ssid)) &&
           bounded_required_text(status->ip, sizeof(status->ip));
}

/* HA device name: "BlueNest" plus the unique suffix of the client id. */
static void bridge_display_name(const char *client_id, char *out, size_t size)
{
    const char *suffix = strrchr(client_id, '_');
    snprintf(out, size, "BlueNest %s", suffix != NULL ? suffix + 1 : client_id);
}

/* Wi-Fi IP used for configuration_url; written only by the MQTT worker. */
static char s_discovery_ip[16];

static esp_err_t append_device_json(char **cursor,
                                    size_t *remaining,
                                    const provision_config_t *config,
                                    const mqtt_relay_device_info_t *device_info)
{
    if (config == NULL || !discovery_id_is_safe(config->mqtt_client_id) ||
        !device_info_is_valid(device_info)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = json_write_literal(
        cursor, remaining, ",\"device\":{\"identifiers\":[");
    if (err == ESP_OK) {
        err = json_write_string(cursor, remaining, config->mqtt_client_id);
    }
    if (err == ESP_OK) {
        err = json_write_literal(cursor, remaining, "],\"name\":");
    }
    if (err == ESP_OK) {
        char display[PROVISION_MQTT_CLIENT_ID_MAX + 16];
        bridge_display_name(config->mqtt_client_id, display, sizeof(display));
        err = json_write_string(cursor, remaining, display);
    }
    if (err == ESP_OK) {
        err = json_write_literal(cursor, remaining, ",\"manufacturer\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(cursor, remaining, device_info->manufacturer);
    }
    if (err == ESP_OK) {
        err = json_write_literal(cursor, remaining, ",\"model\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(cursor, remaining, device_info->model);
    }
    if (err == ESP_OK) {
        err = json_write_literal(cursor, remaining, ",\"sw_version\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(cursor, remaining, device_info->sw_version);
    }
    if (err == ESP_OK) {
        err = json_write_literal(cursor, remaining, ",\"hw_version\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(cursor, remaining, device_info->hw_version);
    }
    if (err == ESP_OK && device_info->mac[0] != '\0') {
        err = json_write_literal(cursor, remaining, ",\"connections\":[[\"mac\",");
        if (err == ESP_OK) err = json_write_string(cursor, remaining, device_info->mac);
        if (err == ESP_OK) err = json_write_literal(cursor, remaining, "]]");
    }
    if (err == ESP_OK) {
        /* Portal also runs on the home LAN; fall back to the setup AP address. */
        char url[32];
        snprintf(url, sizeof(url), "http://%s",
                 s_discovery_ip[0] != '\0' ? s_discovery_ip : "192.168.4.1");
        err = json_write_literal(cursor, remaining, ",\"configuration_url\":");
        if (err == ESP_OK) err = json_write_string(cursor, remaining, url);
    }
    if (err == ESP_OK) {
        err = json_write_literal(cursor, remaining, "}");
    }
    return err;
}

static esp_err_t append_topic(const char *base,
                              const char *suffix,
                              char *out,
                              size_t out_size)
{
    if (base == NULL || suffix == NULL || out == NULL || out_size == 0U ||
        base[0] == '\0' || topic_has_publish_wildcard(base)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int written = snprintf(out, out_size, "%s/%s", base, suffix);
    return (written < 0 || (size_t)written >= out_size) ? ESP_ERR_INVALID_SIZE
                                                        : ESP_OK;
}

static esp_err_t mqtt_relay_build_topics(const provision_config_t *config,
    char *availability, size_t availability_size, char *state, size_t state_size)
{
    if (!config || !discovery_id_is_safe(config->mqtt_client_id)) return ESP_ERR_INVALID_ARG;
    esp_err_t error = append_topic(config->mqtt_base_topic, "availability", availability, availability_size);
    return error == ESP_OK ? append_topic(config->mqtt_base_topic, "state", state, state_size) : error;
}


esp_err_t mqtt_relay_build_enroll_command_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size)
{
    if (config == NULL || out == NULL || out_size == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    return append_topic(config->mqtt_base_topic, "command/enroll", out, out_size);
}

esp_err_t mqtt_relay_build_enroll_discovery_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size)
{
    if (config == NULL || out == NULL || out_size == 0U ||
        !discovery_id_is_safe(config->mqtt_client_id)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int written = snprintf(out,
                                 out_size,
                                 "homeassistant/button/%s/enroll/config",
                                 config->mqtt_client_id);
    return (written < 0 || (size_t)written >= out_size) ? ESP_ERR_INVALID_SIZE
                                                        : ESP_OK;
}

esp_err_t mqtt_relay_build_enroll_discovery_payload(
    const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info,
    const char *command_topic,
    const char *availability_topic,
    char *out,
    size_t out_size)
{
    if (config == NULL || command_topic == NULL || availability_topic == NULL ||
        out == NULL || out_size == 0U ||
        !discovery_id_is_safe(config->mqtt_client_id) ||
        !device_info_is_valid(device_info) ||
        topic_has_publish_wildcard(command_topic) ||
        topic_has_publish_wildcard(availability_topic)) {
        return ESP_ERR_INVALID_ARG;
    }

    char unique_id[PROVISION_MQTT_CLIENT_ID_MAX + 16];
    char default_entity_id[PROVISION_MQTT_CLIENT_ID_MAX + 24];
    int id_written = snprintf(unique_id,
                              sizeof(unique_id),
                              "%s_enroll",
                              config->mqtt_client_id);
    if (id_written < 0 || (size_t)id_written >= sizeof(unique_id)) {
        return ESP_ERR_INVALID_SIZE;
    }
    id_written = snprintf(default_entity_id,
                          sizeof(default_entity_id),
                          "button.%s",
                          unique_id);
    if (id_written < 0 || (size_t)id_written >= sizeof(default_entity_id)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char *cursor = out;
    size_t remaining = out_size;
#define APPEND_ENROLL_LITERAL(text)                                             \
    do {                                                                        \
        const int literal_written = snprintf(cursor, remaining, "%s", (text)); \
        if (literal_written < 0 || (size_t)literal_written >= remaining) {       \
            return ESP_ERR_INVALID_SIZE;                                        \
        }                                                                       \
        cursor += literal_written;                                              \
        remaining -= (size_t)literal_written;                                   \
    } while (0)

    APPEND_ENROLL_LITERAL("{\"name\":");
    esp_err_t err = json_write_string(&cursor, &remaining, "新增手機");
    if (err != ESP_OK) {
        return err;
    }
    APPEND_ENROLL_LITERAL(",\"unique_id\":");
    err = json_write_string(&cursor, &remaining, unique_id);
    if (err != ESP_OK) {
        return err;
    }
    APPEND_ENROLL_LITERAL(",\"default_entity_id\":");
    err = json_write_string(&cursor, &remaining, default_entity_id);
    if (err != ESP_OK) {
        return err;
    }
    APPEND_ENROLL_LITERAL(",\"command_topic\":");
    err = json_write_string(&cursor, &remaining, command_topic);
    if (err != ESP_OK) {
        return err;
    }
    APPEND_ENROLL_LITERAL(",\"payload_press\":\"ENROLL\",\"availability_topic\":");
    err = json_write_string(&cursor, &remaining, availability_topic);
    if (err != ESP_OK) {
        return err;
    }
    APPEND_ENROLL_LITERAL(
        ",\"payload_available\":\"online\",\"payload_not_available\":\"offline\""
        ",\"qos\":1,\"retain\":false,\"entity_category\":\"config\""
        ",\"icon\":\"mdi:bluetooth-connect\"");
    err = append_device_json(&cursor, &remaining, config, device_info);
    if (err != ESP_OK) {
        return err;
    }
    APPEND_ENROLL_LITERAL("}");
#undef APPEND_ENROLL_LITERAL
    return ESP_OK;
}

static bool mqtt_relay_is_exact_command(const char *expected_topic,
                                        const char *expected_payload,
                                        const char *topic,
                                        size_t topic_len,
                                        const char *payload,
                                        size_t payload_len,
                                        size_t total_payload_len,
                                        size_t current_data_offset,
                                        bool retained)
{
    if (expected_topic == NULL || expected_payload == NULL || topic == NULL ||
        payload == NULL || retained ||
        current_data_offset != 0U || payload_len != total_payload_len ||
        payload_len != strlen(expected_payload)) {
        return false;
    }
    const size_t expected_topic_len = strlen(expected_topic);
    return topic_len == expected_topic_len &&
           memcmp(topic, expected_topic, topic_len) == 0 &&
           memcmp(payload, expected_payload, payload_len) == 0;
}

bool mqtt_relay_is_enroll_command(const char *expected_topic,
                                  const char *topic,
                                  size_t topic_len,
                                  const char *payload,
                                  size_t payload_len,
                                  size_t total_payload_len,
                                  size_t current_data_offset,
                                  bool retained)
{
    return mqtt_relay_is_exact_command(expected_topic,
                                       MQTT_RELAY_ENROLL_PAYLOAD,
                                       topic,
                                       topic_len,
                                       payload,
                                       payload_len,
                                       total_payload_len,
                                       current_data_offset,
                                       retained);
}

esp_err_t mqtt_relay_build_restart_command_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size)
{
    if (config == NULL || out == NULL || out_size == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    return append_topic(config->mqtt_base_topic, "command/restart", out, out_size);
}

esp_err_t mqtt_relay_build_restart_discovery_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size)
{
    if (config == NULL || out == NULL || out_size == 0U ||
        !discovery_id_is_safe(config->mqtt_client_id)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int written = snprintf(out,
                                 out_size,
                                 "homeassistant/button/%s/restart/config",
                                 config->mqtt_client_id);
    return (written < 0 || (size_t)written >= out_size) ? ESP_ERR_INVALID_SIZE
                                                        : ESP_OK;
}

esp_err_t mqtt_relay_build_restart_discovery_payload(
    const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info,
    const char *command_topic,
    const char *availability_topic,
    char *out,
    size_t out_size)
{
    if (config == NULL || command_topic == NULL || availability_topic == NULL ||
        out == NULL || out_size == 0U ||
        !discovery_id_is_safe(config->mqtt_client_id) ||
        !device_info_is_valid(device_info) ||
        topic_has_publish_wildcard(command_topic) ||
        topic_has_publish_wildcard(availability_topic)) {
        return ESP_ERR_INVALID_ARG;
    }

    char unique_id[PROVISION_MQTT_CLIENT_ID_MAX + 16];
    char default_entity_id[PROVISION_MQTT_CLIENT_ID_MAX + 24];
    int written = snprintf(unique_id,
                           sizeof(unique_id),
                           "%s_restart",
                           config->mqtt_client_id);
    if (written < 0 || (size_t)written >= sizeof(unique_id)) {
        return ESP_ERR_INVALID_SIZE;
    }
    written = snprintf(default_entity_id,
                       sizeof(default_entity_id),
                       "button.%s",
                       unique_id);
    if (written < 0 || (size_t)written >= sizeof(default_entity_id)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char *cursor = out;
    size_t remaining = out_size;
    esp_err_t err = json_write_literal(&cursor, &remaining, "{\"name\":");
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, "重新啟動裝置");
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, ",\"unique_id\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, unique_id);
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, ",\"default_entity_id\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, default_entity_id);
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, ",\"command_topic\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, command_topic);
    }
    if (err == ESP_OK) {
        err = json_write_literal(
            &cursor,
            &remaining,
            ",\"payload_press\":\"RESTART\",\"availability_topic\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, availability_topic);
    }
    if (err == ESP_OK) {
        err = json_write_literal(
            &cursor,
            &remaining,
            ",\"payload_available\":\"online\",\"payload_not_available\":\"offline\""
            ",\"qos\":1,\"retain\":false,\"entity_category\":\"config\""
            ",\"icon\":\"mdi:restart\"");
    }
    if (err == ESP_OK) {
        err = append_device_json(&cursor, &remaining, config, device_info);
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, "}");
    }
    return err;
}

bool mqtt_relay_is_restart_command(const char *expected_topic,
                                   const char *topic,
                                   size_t topic_len,
                                   const char *payload,
                                   size_t payload_len,
                                   size_t total_payload_len,
                                   size_t current_data_offset,
                                   bool retained)
{
    return mqtt_relay_is_exact_command(expected_topic,
                                       MQTT_RELAY_RESTART_PAYLOAD,
                                       topic,
                                       topic_len,
                                       payload,
                                       payload_len,
                                       total_payload_len,
                                       current_data_offset,
                                       retained);
}

esp_err_t mqtt_relay_build_client_config(const provision_config_t *config,
                                         const char *availability_topic,
                                         esp_mqtt_client_config_t *out)
{
    if (config == NULL || availability_topic == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const provision_config_result_t validation = provision_config_validate(config);
    if (validation == PROVISION_CONFIG_TLS_CA_REQUIRED) {
        return ESP_ERR_INVALID_ARG;
    }
    if (validation != PROVISION_CONFIG_OK || topic_has_publish_wildcard(availability_topic)) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_mqtt_client_config_t mqtt_config = {
        .broker.address.hostname = config->mqtt_host,
        .broker.address.port = config->mqtt_port,
        .broker.address.transport =
            config->mqtt_tls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP,
        .credentials.username = config->mqtt_username,
        .credentials.authentication.password = config->mqtt_password,
        .credentials.client_id = config->mqtt_client_id,
        .broker.verification.certificate = config->mqtt_tls ? config->mqtt_ca : NULL,
        .network.disable_auto_reconnect = true,
        .buffer.size = MQTT_RELAY_MQTT_BUFFER_SIZE,
        .buffer.out_size = MQTT_RELAY_MQTT_BUFFER_SIZE,
        .session.last_will.topic = availability_topic,
        .session.last_will.msg = "offline",
        .session.last_will.qos = 1,
        .session.last_will.retain = true,
    };
    *out = mqtt_config;
    return ESP_OK;
}

esp_err_t mqtt_relay_build_status_discovery_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size)
{
    if (config == NULL || out == NULL || out_size == 0U ||
        !discovery_id_is_safe(config->mqtt_client_id)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int written = snprintf(out,
                                 out_size,
                                 "homeassistant/binary_sensor/%s/device_status/config",
                                 config->mqtt_client_id);
    return (written < 0 || (size_t)written >= out_size) ? ESP_ERR_INVALID_SIZE
                                                        : ESP_OK;
}

esp_err_t mqtt_relay_build_status_discovery_payload(
    const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info,
    const char *state_topic,
    const char *availability_topic,
    char *out,
    size_t out_size)
{
    if (config == NULL || !device_info_is_valid(device_info) ||
        state_topic == NULL || availability_topic == NULL || out == NULL ||
        out_size == 0U ||
        !discovery_id_is_safe(config->mqtt_client_id) ||
        topic_has_publish_wildcard(state_topic) ||
        topic_has_publish_wildcard(availability_topic)) {
        return ESP_ERR_INVALID_ARG;
    }

    char unique_id[PROVISION_MQTT_CLIENT_ID_MAX + 32];
    int written = snprintf(unique_id,
                       sizeof(unique_id),
                       "%s_device_status",
                       config->mqtt_client_id);
    if (written < 0 || (size_t)written >= sizeof(unique_id)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char *cursor = out;
    size_t remaining = out_size;
    esp_err_t err = json_write_literal(&cursor, &remaining, "{\"name\":");
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, "藍牙橋接器");
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, ",\"unique_id\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, unique_id);
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, ",\"object_id\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, unique_id);
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, ",\"state_topic\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, state_topic);
    }
    if (err == ESP_OK) {
        err = json_write_literal(
            &cursor,
            &remaining,
            ",\"value_template\":\"{{ 'ON' if value_json.mqtt_connected else 'OFF' }}\""
            ",\"json_attributes_topic\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, state_topic);
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, ",\"availability_topic\":");
    }
    if (err == ESP_OK) {
        err = json_write_string(&cursor, &remaining, availability_topic);
    }
    if (err == ESP_OK) {
        err = json_write_literal(
            &cursor,
            &remaining,
            ",\"payload_available\":\"online\",\"payload_not_available\":\"offline\""
            ",\"device_class\":\"connectivity\""
            ",\"entity_category\":\"diagnostic\"");
    }
    if (err == ESP_OK) {
        err = append_device_json(&cursor, &remaining, config, device_info);
    }
    if (err == ESP_OK) {
        err = json_write_literal(&cursor, &remaining, "}");
    }
    return err;
}

static void mqtt_relay_lock(void) { if (s_ctx.lock) (void)xSemaphoreTake(s_ctx.lock, portMAX_DELAY); }
static void mqtt_relay_unlock(void) { if (s_ctx.lock) (void)xSemaphoreGive(s_ctx.lock); }
static void mqtt_relay_lifecycle_lock(void) { if (s_ctx.lifecycle_lock) (void)xSemaphoreTake(s_ctx.lifecycle_lock, portMAX_DELAY); }
static void mqtt_relay_lifecycle_unlock(void) { if (s_ctx.lifecycle_lock) (void)xSemaphoreGive(s_ctx.lifecycle_lock); }

static void mqtt_relay_cleanup_runtime_locked(void)
{
    if (s_ctx.lock != NULL) {
        SemaphoreHandle_t lock = s_ctx.lock;
        s_ctx.lock = NULL;
        vSemaphoreDelete(lock);
    }
    if (s_ctx.lifecycle_lock != NULL) {
        SemaphoreHandle_t lifecycle_lock = s_ctx.lifecycle_lock;
        s_ctx.lifecycle_lock = NULL;
        vSemaphoreDelete(lifecycle_lock);
    }
}

static void mqtt_relay_clear_retained_wait_locked(void)
{
    s_ctx.retained_waiting = false;
    s_ctx.retained_ack_received = false;
    s_ctx.retained_msg_id = -1;
    s_ctx.retained_early_ack_count = 0;
}

static void mqtt_relay_handle_published_locked(int msg_id)
{
    if (!s_ctx.retained_waiting) {
        return;
    }
    if (s_ctx.retained_msg_id > 0) {
        if (s_ctx.retained_msg_id == msg_id) {
            s_ctx.retained_ack_received = true;
        }
        return;
    }
    for (size_t index = 0; index < s_ctx.retained_early_ack_count; ++index) {
        if (s_ctx.retained_early_ack_ids[index] == msg_id) {
            return;
        }
    }
    if (s_ctx.retained_early_ack_count < MQTT_RELAY_EARLY_PUBACK_CAPACITY) {
        s_ctx.retained_early_ack_ids[s_ctx.retained_early_ack_count++] = msg_id;
    }
}

static int mqtt_relay_publish_raw(const char *topic,
                                  const char *payload,
                                  int length,
                                  int qos,
                                  int retain)
{

    mqtt_relay_lock();
    esp_mqtt_client_handle_t client = s_ctx.client;
    if (client == NULL || !s_ctx.publish_allowed) {
        mqtt_relay_unlock();
        return -1;
    }
    s_ctx.publish_in_flight++;
    mqtt_relay_unlock();

    const int result = esp_mqtt_client_publish(client, topic, payload, length, qos, retain);

    mqtt_relay_lock();
    if (s_ctx.publish_in_flight > 0U) {
        s_ctx.publish_in_flight--;
    }
    mqtt_relay_unlock();
    return result;
}

static int mqtt_relay_enqueue_raw(const char *topic,
                                  const char *payload,
                                  int qos,
                                  int retain)
{

    mqtt_relay_lock();
    esp_mqtt_client_handle_t client = s_ctx.client;
    if (client == NULL || !s_ctx.publish_allowed || !s_ctx.mqtt_connected) {
        mqtt_relay_unlock();
        return -1;
    }
    s_ctx.publish_in_flight++;
    mqtt_relay_unlock();

    const int result = esp_mqtt_client_enqueue(client,
                                               topic,
                                               payload,
                                               0,
                                               qos,
                                               retain,
                                               true);

    mqtt_relay_lock();
    if (s_ctx.publish_in_flight > 0U) {
        s_ctx.publish_in_flight--;
    }
    mqtt_relay_unlock();
    return result;
}

static void mqtt_relay_wait_publish_idle(void)
{
    for (;;) {
        mqtt_relay_lock();
        const uint32_t in_flight = s_ctx.publish_in_flight;
        mqtt_relay_unlock();
        if (in_flight == 0U) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static bool mqtt_relay_wait_outbox_empty(void)
{
    for (uint32_t elapsed_ms = 0;
         elapsed_ms < MQTT_RELAY_DISCOVERY_DRAIN_TIMEOUT_MS;
         elapsed_ms += MQTT_RELAY_DISCOVERY_DRAIN_POLL_MS) {
        mqtt_relay_lock();
        esp_mqtt_client_handle_t client = s_ctx.client;
        const bool connected = s_ctx.mqtt_connected && s_ctx.publish_allowed;
        mqtt_relay_unlock();
        if (client == NULL || !connected) {
            return false;
        }
        if (esp_mqtt_client_get_outbox_size(client) == 0) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(MQTT_RELAY_DISCOVERY_DRAIN_POLL_MS));
    }
    return false;
}

static bool mqtt_relay_publish_retained_once(const char *topic,
                                              const char *payload)
{
    if (MQTT_RELAY_RETAINED_QOS == 0) {
        const int result = mqtt_relay_enqueue_raw(topic,
                                                  payload,
                                                  MQTT_RELAY_RETAINED_QOS,
                                                  MQTT_RELAY_RETAINED_RETAIN);
        return result >= 0 && mqtt_relay_wait_outbox_empty();
    }

    mqtt_relay_lock();
    mqtt_relay_clear_retained_wait_locked();
    s_ctx.retained_waiting = true;
    mqtt_relay_unlock();

    const int result = mqtt_relay_enqueue_raw(topic,
                                              payload,
                                              MQTT_RELAY_RETAINED_QOS,
                                              MQTT_RELAY_RETAINED_RETAIN);
    mqtt_relay_lock();
    if (result <= 0) {
        mqtt_relay_clear_retained_wait_locked();
        mqtt_relay_unlock();
        return false;
    }
    s_ctx.retained_msg_id = result;
    for (size_t index = 0; index < s_ctx.retained_early_ack_count; ++index) {
        if (s_ctx.retained_early_ack_ids[index] == result) {
            s_ctx.retained_ack_received = true;
            break;
        }
    }
    mqtt_relay_unlock();

    for (uint32_t elapsed_ms = 0;
         elapsed_ms < MQTT_RELAY_RETAINED_ACK_TIMEOUT_MS;
         elapsed_ms += MQTT_RELAY_RETAINED_ACK_POLL_MS) {
        mqtt_relay_lock();
        const bool acknowledged = s_ctx.retained_ack_received;
        const bool connected = s_ctx.mqtt_connected && s_ctx.publish_allowed;
        if (acknowledged || !connected) {
            mqtt_relay_clear_retained_wait_locked();
            mqtt_relay_unlock();
            return acknowledged;
        }
        mqtt_relay_unlock();
        vTaskDelay(pdMS_TO_TICKS(MQTT_RELAY_RETAINED_ACK_POLL_MS));
    }

    mqtt_relay_lock();
    mqtt_relay_clear_retained_wait_locked();
    mqtt_relay_unlock();
    return false;
}

static bool mqtt_relay_publish_discovery_once(const char *topic,
                                              const char *payload)
{
    const int result = mqtt_relay_enqueue_raw(topic,
                                              payload,
                                              MQTT_RELAY_DISCOVERY_QOS,
                                              MQTT_RELAY_RETAINED_RETAIN);
    if (result < 0) {
        return false;
    }
    return mqtt_relay_wait_outbox_empty();
}

typedef struct {
    const char *key;
    const char *name;
    const char *value_template;
    const char *extra; /* raw JSON members, each starting with ',' */
} mqtt_relay_diag_sensor_t;

static const mqtt_relay_diag_sensor_t s_diag_sensors[] = {
    {"wifi_ssid", "Wi-Fi SSID", "{{ value_json.wifi_ssid }}", ",\"icon\":\"mdi:wifi\""},
    {"wifi_ip", "IP 位址", "{{ value_json.wifi_ip }}", ",\"icon\":\"mdi:ip-network\""},
    /* Shown value only moves on a 5 dB change, to keep HA history quiet. */
    {"wifi_rssi", "Wi-Fi 訊號強度",
     "{% set r = value_json.wifi_rssi | int(0) %}"
     "{% set old = this.state | int(0) %}"
     "{{ none if r == 0 else old if old != 0 and (r - old) | abs < 5 else r }}",
     ",\"device_class\":\"signal_strength\",\"state_class\":\"measurement\""
     ",\"unit_of_measurement\":\"dBm\",\"icon\":\"mdi:wifi\""},
    /* HA derives boot time from uptime, so the result wobbles by a second.
       Keep the shown value unless it moved by more than 10 s (a real reboot). */
    {"last_boot", "上次啟動",
     "{% set t = (now() - timedelta(seconds=value_json.uptime_seconds | int(0))).replace(microsecond=0) %}"
     "{{ this.state if (as_timestamp(t) - as_timestamp(this.state, 0)) | abs <= 10 else t.isoformat() }}",
     ",\"device_class\":\"timestamp\""},
};
#define MQTT_RELAY_DIAG_SENSOR_COUNT (sizeof(s_diag_sensors) / sizeof(s_diag_sensors[0]))

static esp_err_t mqtt_relay_build_diag_sensor_discovery(const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info, const mqtt_relay_diag_sensor_t *sensor,
    const char *state_topic, const char *availability_topic,
    char *topic, size_t topic_size, char *out, size_t out_size)
{
    if (config == NULL || sensor == NULL || state_topic == NULL || availability_topic == NULL ||
        !discovery_id_is_safe(config->mqtt_client_id) ||
        topic_has_publish_wildcard(state_topic) || topic_has_publish_wildcard(availability_topic)) {
        return ESP_ERR_INVALID_ARG;
    }
    int written = snprintf(topic, topic_size, "homeassistant/sensor/%s/%s/config",
                           config->mqtt_client_id, sensor->key);
    if (written < 0 || (size_t)written >= topic_size) return ESP_ERR_INVALID_SIZE;
    char unique_id[PROVISION_MQTT_CLIENT_ID_MAX + 32];
    written = snprintf(unique_id, sizeof(unique_id), "%s_%s", config->mqtt_client_id, sensor->key);
    if (written < 0 || (size_t)written >= sizeof(unique_id)) return ESP_ERR_INVALID_SIZE;

    char *cursor = out;
    size_t remaining = out_size;
    esp_err_t err = json_write_literal(&cursor, &remaining, "{\"name\":");
    if (err == ESP_OK) err = json_write_string(&cursor, &remaining, sensor->name);
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining, ",\"unique_id\":");
    if (err == ESP_OK) err = json_write_string(&cursor, &remaining, unique_id);
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining, ",\"object_id\":");
    if (err == ESP_OK) err = json_write_string(&cursor, &remaining, unique_id);
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining, ",\"state_topic\":");
    if (err == ESP_OK) err = json_write_string(&cursor, &remaining, state_topic);
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining, ",\"value_template\":");
    if (err == ESP_OK) err = json_write_string(&cursor, &remaining, sensor->value_template);
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining, ",\"availability_topic\":");
    if (err == ESP_OK) err = json_write_string(&cursor, &remaining, availability_topic);
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining,
        ",\"payload_available\":\"online\",\"payload_not_available\":\"offline\""
        ",\"entity_category\":\"diagnostic\"");
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining, sensor->extra);
    if (err == ESP_OK) err = append_device_json(&cursor, &remaining, config, device_info);
    if (err == ESP_OK) err = json_write_literal(&cursor, &remaining, "}");
    return err;
}

static esp_err_t mqtt_relay_publish_state_snapshot(void)
{
    mqtt_relay_lock();
    bool connected = s_ctx.mqtt_connected;
    mqtt_relay_wifi_status_t wifi = s_ctx.wifi_status;
    mqtt_relay_diagnostics_t d = s_ctx.diagnostics;
    mqtt_relay_device_info_t info = s_ctx.device_info;
    bool ble = s_ctx.ble_connected, bonded = s_ctx.ble_bonded;
    char topic[MQTT_RELAY_TOPIC_MAX]; strlcpy(topic, s_ctx.state_topic, sizeof(topic));
    mqtt_relay_unlock();
    if (!connected) return ESP_OK;
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
#define PUT_B(key, value) do { if (!cJSON_AddBoolToObject(root, key, value)) goto out_of_memory; } while (0)
#define PUT_N(key, value) do { if (!cJSON_AddNumberToObject(root, key, (double)(value))) goto out_of_memory; } while (0)
#define PUT_S(key, value) do { if (!cJSON_AddStringToObject(root, key, value)) goto out_of_memory; } while (0)
    PUT_B("ready", wifi.connected && connected);
    PUT_B("connected", connected); PUT_B("mqtt_connected", connected);
    PUT_B("wifi_connected", wifi.connected); PUT_B("ble_connected", ble); PUT_B("ble_bonded", bonded);
    PUT_N("uptime_seconds", esp_timer_get_time() / 1000000);
    PUT_S("wifi_ssid", wifi.ssid); PUT_S("wifi_ip", wifi.ip); PUT_N("wifi_rssi", wifi.rssi);
    PUT_S("firmware_version", info.sw_version); PUT_S("model", info.model);
    PUT_S("firmware_elf_sha256", d.firmware_elf_sha256);
    PUT_B("valid", d.valid);
    PUT_N("wifi_retry_attempts", d.wifi_retry_attempts);
    PUT_N("wifi_retry_in_ms", d.wifi_retry_in_ms);
    PUT_N("wifi_generation", d.wifi_generation);
    PUT_N("wifi_disconnect_reason", d.wifi_disconnect_reason);
    PUT_N("wifi_connect_error", d.wifi_connect_error);
    PUT_B("automatic_recovery_ap", d.automatic_recovery_ap);
    PUT_B("wifi_retry_paused", d.wifi_retry_paused);
    PUT_B("bond_store_known", d.bond_store_known);
    PUT_N("stored_peer_count", d.stored_peer_count);
    PUT_N("bond_store_error", d.bond_store_error);
    PUT_N("boot_peer_count", d.boot_peer_count);
    PUT_B("session_authenticated", d.session_authenticated);
    PUT_B("link_encrypted", d.link_encrypted);
    PUT_B("enrollment_active", d.enrollment_active);
    PUT_N("enrollment_remaining_seconds", d.enrollment_remaining_seconds);
    PUT_N("auth_error", d.auth_error);
    PUT_N("ble_generation", d.ble_generation);
    PUT_N("mqtt_error_type", d.mqtt_error_type);
    PUT_N("mqtt_esp_error", d.mqtt_esp_error);
    PUT_N("mqtt_tls_error", d.mqtt_tls_error);
    PUT_N("mqtt_socket_errno", d.mqtt_socket_errno);
    PUT_N("mqtt_connect_return_code", d.mqtt_connect_return_code);
    PUT_N("last_mqtt_error_type", d.last_mqtt_error_type);
    PUT_N("last_mqtt_esp_error", d.last_mqtt_esp_error);
    PUT_N("last_mqtt_tls_error", d.last_mqtt_tls_error);
    PUT_N("last_mqtt_socket_errno", d.last_mqtt_socket_errno);
    PUT_N("last_mqtt_connect_return_code", d.last_mqtt_connect_return_code);
    PUT_N("last_mqtt_error_at_ms", d.last_mqtt_error_at_ms);
    PUT_N("mqtt_retry_in_ms", d.mqtt_retry_in_ms);
    PUT_N("reset_reason", d.reset_reason);
#undef PUT_B
#undef PUT_N
#undef PUT_S
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) return ESP_ERR_NO_MEM;
    int result = mqtt_relay_enqueue_raw(topic, payload, 0, true);
    free(payload);
    return result >= 0 ? ESP_OK : ESP_FAIL;
out_of_memory:
    cJSON_Delete(root);
    return ESP_ERR_NO_MEM;
}

static void mqtt_relay_publish_retained_status(void)
{
    mqtt_relay_lock();
    bool connected = s_ctx.mqtt_connected;
    /* Re-announce when the LAN address changes so 造訪 follows it. */
    bool discovery = !s_ctx.discovery_attempted_this_boot ||
                     strcmp(s_discovery_ip, s_ctx.wifi_status.ip) != 0;
    strlcpy(s_discovery_ip, s_ctx.wifi_status.ip, sizeof(s_discovery_ip));
    mqtt_relay_device_info_t info = s_ctx.device_info;
    const provision_config_t *config = &s_ctx.config;
    mqtt_relay_unlock();
    if (!connected) return;
    if (!mqtt_relay_publish_retained_once(s_ctx.availability_topic, "online")) return;
    (void)mqtt_relay_publish_state_snapshot();
    if (!discovery) return;
    char topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX];
    char *payload = malloc(MQTT_RELAY_DISCOVERY_PAYLOAD_MAX);
    if (!payload) return;
    bool complete = true;
    for (int kind = 0; kind < 3 + (int)MQTT_RELAY_DIAG_SENSOR_COUNT && complete; ++kind) {
        esp_err_t error;
        if (kind == 0) {
            error = mqtt_relay_build_status_discovery_topic(config, topic, sizeof(topic));
            if (error == ESP_OK) error = mqtt_relay_build_status_discovery_payload(config, &info,
                s_ctx.state_topic, s_ctx.availability_topic, payload, MQTT_RELAY_DISCOVERY_PAYLOAD_MAX);
        } else if (kind == 1) {
            error = mqtt_relay_build_enroll_discovery_topic(config, topic, sizeof(topic));
            if (error == ESP_OK) error = mqtt_relay_build_enroll_discovery_payload(config, &info,
                s_ctx.enroll_command_topic, s_ctx.availability_topic, payload, MQTT_RELAY_DISCOVERY_PAYLOAD_MAX);
        } else if (kind >= 3) {
            error = mqtt_relay_build_diag_sensor_discovery(config, &info, &s_diag_sensors[kind - 3],
                s_ctx.state_topic, s_ctx.availability_topic, topic, sizeof(topic),
                payload, MQTT_RELAY_DISCOVERY_PAYLOAD_MAX);
        } else {
            error = mqtt_relay_build_restart_discovery_topic(config, topic, sizeof(topic));
            if (error == ESP_OK) error = mqtt_relay_build_restart_discovery_payload(config, &info,
                s_ctx.restart_command_topic, s_ctx.availability_topic, payload, MQTT_RELAY_DISCOVERY_PAYLOAD_MAX);
        }
        complete = error == ESP_OK && mqtt_relay_publish_discovery_once(topic, payload);
    }
    free(payload);
    if (complete) {
        mqtt_relay_lock(); s_ctx.discovery_attempted_this_boot = true; mqtt_relay_unlock();
    }
}

static esp_err_t mqtt_relay_publish_away_delay(const char *client_id, const char *base,
    const char *availability, const mqtt_relay_device_info_t *info, uint32_t seconds)
{
    char command[MQTT_RELAY_TOPIC_MAX], state[MQTT_RELAY_TOPIC_MAX];
    char discovery[MQTT_RELAY_DISCOVERY_TOPIC_MAX];
    char unique[PROVISION_MQTT_CLIENT_ID_MAX + 24], entity[PROVISION_MQTT_CLIENT_ID_MAX + 32];
    snprintf(command, sizeof(command), "%s/command/away_delay", base);
    snprintf(state, sizeof(state), "%s/settings/away_delay", base);
    snprintf(discovery, sizeof(discovery), "homeassistant/number/%s/away_delay/config", client_id);
    snprintf(unique, sizeof(unique), "%s_away_delay", client_id);
    snprintf(entity, sizeof(entity), "number.%s", unique);
    char display[PROVISION_MQTT_CLIENT_ID_MAX + 16];
    bridge_display_name(client_id, display, sizeof(display));
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON *device = cJSON_AddObjectToObject(root, "device");
    cJSON *ids = device ? cJSON_AddArrayToObject(device, "identifiers") : NULL;
    bool valid = ids && cJSON_AddItemToArray(ids, cJSON_CreateString(client_id)) &&
        cJSON_AddStringToObject(device, "name", display) &&
        cJSON_AddStringToObject(device, "manufacturer", info->manufacturer) &&
        cJSON_AddStringToObject(device, "model", info->model) &&
        cJSON_AddStringToObject(device, "sw_version", info->sw_version) &&
        cJSON_AddStringToObject(root, "name", "離家延遲") &&
        cJSON_AddStringToObject(root, "unique_id", unique) &&
        cJSON_AddStringToObject(root, "default_entity_id", entity) &&
        cJSON_AddStringToObject(root, "command_topic", command) &&
        cJSON_AddStringToObject(root, "command_template", "{{ value | int }}") &&
        cJSON_AddStringToObject(root, "state_topic", state) &&
        cJSON_AddStringToObject(root, "availability_topic", availability) &&
        cJSON_AddStringToObject(root, "entity_category", "config") &&
        cJSON_AddStringToObject(root, "mode", "box") &&
        cJSON_AddStringToObject(root, "unit_of_measurement", "s") &&
        cJSON_AddStringToObject(root, "icon", "mdi:timer-outline") &&
        cJSON_AddNumberToObject(root, "min", 1) &&
        cJSON_AddNumberToObject(root, "max", 3600) &&
        cJSON_AddNumberToObject(root, "step", 1) &&
        cJSON_AddNumberToObject(root, "qos", 1) &&
        cJSON_AddBoolToObject(root, "retain", false) &&
        cJSON_AddBoolToObject(root, "optimistic", false);
    char *json = valid ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (!json) return ESP_ERR_NO_MEM;
    int discovery_id = mqtt_relay_enqueue_raw(discovery, json, 1, true);
    free(json);
    char payload[8]; snprintf(payload, sizeof(payload), "%u", (unsigned)seconds);
    int state_id = mqtt_relay_enqueue_raw(state, payload, 1, true);
    return discovery_id >= 0 && state_id >= 0 ? ESP_OK : ESP_FAIL;
}

static volatile bool s_fw_pending;

/* Home Assistant "update" entity for the firmware. */
static esp_err_t mqtt_relay_publish_firmware(const char *client_id, const char *base,
    const char *availability, bool discovery)
{
    char state_topic[MQTT_RELAY_TOPIC_MAX];
    snprintf(state_topic, sizeof(state_topic), "%s/firmware/state", base);
    int discovery_id = 0;
    if (discovery) {
        char topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX], command[MQTT_RELAY_TOPIC_MAX];
        char unique[PROVISION_MQTT_CLIENT_ID_MAX + 16];
        snprintf(topic, sizeof(topic), "homeassistant/update/%s/firmware/config", client_id);
        snprintf(command, sizeof(command), "%s/command/firmware", base);
        snprintf(unique, sizeof(unique), "%s_firmware", client_id);
        cJSON *root = cJSON_CreateObject();
        if (!root) return ESP_ERR_NO_MEM;
        cJSON *device = cJSON_AddObjectToObject(root, "device");
        cJSON *ids = device ? cJSON_AddArrayToObject(device, "identifiers") : NULL;
        bool valid = ids && cJSON_AddItemToArray(ids, cJSON_CreateString(client_id)) &&
            cJSON_AddStringToObject(root, "name", "韌體") &&
            cJSON_AddStringToObject(root, "unique_id", unique) &&
            cJSON_AddStringToObject(root, "device_class", "firmware") &&
            cJSON_AddStringToObject(root, "entity_category", "config") &&
            cJSON_AddStringToObject(root, "state_topic", state_topic) &&
            cJSON_AddStringToObject(root, "command_topic", command) &&
            cJSON_AddStringToObject(root, "payload_install", "install") &&
            cJSON_AddStringToObject(root, "availability_topic", availability) &&
            cJSON_AddStringToObject(root, "title", "BlueNest") &&
            cJSON_AddStringToObject(root, "release_url", "https://github.com/sunnylinisme/bluenest-esp32/releases/latest") &&
            cJSON_AddNumberToObject(root, "qos", 1) && cJSON_AddBoolToObject(root, "retain", false);
        char *json = valid ? cJSON_PrintUnformatted(root) : NULL;
        cJSON_Delete(root);
        if (!json) return ESP_ERR_NO_MEM;
        discovery_id = mqtt_relay_enqueue_raw(topic, json, 1, true);
        free(json);
    }
    fw_update_state_t fw;
    fw_update_get(&fw);
    char payload[160];
    char percent[12] = "null";
    if (fw.in_progress && fw.percent >= 0) snprintf(percent, sizeof(percent), "%d", fw.percent);
    snprintf(payload, sizeof(payload),
             "{\"installed_version\":\"%s\",\"latest_version\":\"%s\",\"in_progress\":%s,\"update_percentage\":%s}",
             fw.installed, fw.latest[0] ? fw.latest : fw.installed, fw.in_progress ? "true" : "false", percent);
    int state_id = mqtt_relay_enqueue_raw(state_topic, payload, 1, true);
    return discovery_id >= 0 && state_id >= 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t mqtt_relay_publish_unpair(const char *client_id, const char *base,
    const char *availability, const char *id)
{
    char topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX], command[MQTT_RELAY_TOPIC_MAX];
    char unique[PROVISION_MQTT_CLIENT_ID_MAX + 40], device_id[PROVISION_MQTT_CLIENT_ID_MAX + 32];
    snprintf(topic, sizeof(topic), "homeassistant/button/%s/phone_%s_unpair/config", client_id, id);
    snprintf(command, sizeof(command), "%s/phones/%s/command/unpair", base, id);
    snprintf(device_id, sizeof(device_id), "%s_phone_%s", client_id, id);
    snprintf(unique, sizeof(unique), "%s_unpair", device_id);
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON *device = cJSON_AddObjectToObject(root, "device");
    cJSON *ids = device ? cJSON_AddArrayToObject(device, "identifiers") : NULL;
    bool valid = ids && cJSON_AddItemToArray(ids, cJSON_CreateString(device_id)) &&
        cJSON_AddStringToObject(root, "name", "解除配對") &&
        cJSON_AddStringToObject(root, "unique_id", unique) &&
        cJSON_AddStringToObject(root, "command_topic", command) &&
        cJSON_AddStringToObject(root, "payload_press", "UNPAIR") &&
        cJSON_AddStringToObject(root, "availability_topic", availability) &&
        cJSON_AddStringToObject(root, "entity_category", "config") &&
        cJSON_AddStringToObject(root, "icon", "mdi:bluetooth-off") &&
        cJSON_AddNumberToObject(root, "qos", 1) && cJSON_AddBoolToObject(root, "retain", false);
    char *payload = valid ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (!payload) return ESP_ERR_NO_MEM;
    int result = mqtt_relay_enqueue_raw(topic, payload, 1, true);
    free(payload);
    return result >= 0 ? ESP_OK : ESP_FAIL;
}

static bool mqtt_relay_outbox_empty_now(void)
{
    mqtt_relay_lock();
    esp_mqtt_client_handle_t client = s_ctx.client;
    if (!client || !s_ctx.mqtt_connected || !s_ctx.publish_allowed) { mqtt_relay_unlock(); return false; }
    ++s_ctx.publish_in_flight;
    mqtt_relay_unlock();
    bool empty = esp_mqtt_client_get_outbox_size(client) == 0;
    mqtt_relay_lock(); --s_ctx.publish_in_flight; mqtt_relay_unlock();
    return empty;
}

static esp_err_t mqtt_relay_cleanup_retired(const presence_config_t *config,
    const char *client_id, const char *base)
{
    static uint32_t pending_generation;
    static struct { bool used; uint8_t address[6]; } pending[PRESENCE_MAX_PHONES];
    mqtt_relay_lock(); uint32_t generation = s_ctx.connection_generation; mqtt_relay_unlock();
    if (generation != pending_generation) {
        memset(pending, 0, sizeof(pending)); pending_generation = generation;
    }
    for (unsigned i = 0; i < config->retired_count; ++i) {
        int slot = -1, free_slot = -1;
        for (int j = 0; j < PRESENCE_MAX_PHONES; ++j) {
            if (!pending[j].used) free_slot = j;
            else if (!memcmp(pending[j].address, config->retired[i], 6)) slot = j;
        }
        if (slot >= 0) {
            /* QoS 1 cleanup is acknowledged before its persisted retry record is removed. */
            if (mqtt_relay_outbox_empty_now() && presence_client_ack_retired(config->retired[i]) == ESP_OK)
                pending[slot].used = false;
            continue;
        }
        if (free_slot < 0) return ESP_ERR_NO_MEM;
        char id[13], topic[MQTT_RELAY_TOPIC_MAX];
        presence_phone_id(config->retired[i], id);
        bool sent = true;
        snprintf(topic, sizeof(topic), "homeassistant/device_tracker/%s/phone_%s/config", client_id, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        snprintf(topic, sizeof(topic), "homeassistant/button/%s/phone_%s_unpair/config", client_id, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/phone_%s_rssi/config", client_id, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        const char *suffixes[] = {"state", "attributes", "command/unpair", "rssi"};
        for (unsigned j = 0; j < 4; ++j) {
            snprintf(topic, sizeof(topic), "%s/phones/%s/%s", base, id, suffixes[j]);
            sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        }
        if (sent) { pending[free_slot].used = true; memcpy(pending[free_slot].address, config->retired[i], 6); }
    }
    return config->retired_count ? ESP_ERR_NOT_FINISHED : ESP_OK;
}

static volatile bool s_rssi_paused;   /* set while all entities are being cleared */

/* Separate sensor per phone, at most once a minute and only on a 5 dB change,
   so signal noise never touches the home/away entity. Caller holds publish_mutex. */
static void mqtt_relay_publish_rssi(const presence_snapshot_t *snapshot, const char *client_id,
    const char *base, const char *availability, bool force)
{
    static struct { bool used; uint8_t address[6]; int8_t rssi; } sent[PRESENCE_MAX_PHONES];
    static int64_t next_at;
    const int64_t now = esp_timer_get_time();
    if (s_rssi_paused || (!force && now < next_at)) return;
    next_at = now + 60 * 1000000LL;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        const presence_identity_t *phone = &snapshot->core.config.phones[i];
        if (!phone->used) { sent[i].used = false; continue; }
        char id[13], topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX], state_topic[MQTT_RELAY_TOPIC_MAX];
        presence_phone_id(phone->address, id);
        snprintf(state_topic, sizeof(state_topic), "%s/phones/%s/rssi", base, id);
        const bool fresh = force || !sent[i].used || memcmp(sent[i].address, phone->address, 6);
        if (fresh) {
            char unique[PROVISION_MQTT_CLIENT_ID_MAX + 40], device_id[PROVISION_MQTT_CLIENT_ID_MAX + 32];
            snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/phone_%s_rssi/config", client_id, id);
            snprintf(device_id, sizeof(device_id), "%s_phone_%s", client_id, id);
            snprintf(unique, sizeof(unique), "%s_rssi", device_id);
            cJSON *root = cJSON_CreateObject();
            cJSON *device = root ? cJSON_AddObjectToObject(root, "device") : NULL;
            cJSON *ids = device ? cJSON_AddArrayToObject(device, "identifiers") : NULL;
            bool valid = ids && cJSON_AddItemToArray(ids, cJSON_CreateString(device_id)) &&
                cJSON_AddStringToObject(root, "name", "藍牙訊號強度") &&
                cJSON_AddStringToObject(root, "icon", "mdi:bluetooth") &&
                cJSON_AddStringToObject(root, "unique_id", unique) &&
                cJSON_AddStringToObject(root, "state_topic", state_topic) &&
                cJSON_AddStringToObject(root, "availability_topic", availability) &&
                cJSON_AddStringToObject(root, "device_class", "signal_strength") &&
                cJSON_AddStringToObject(root, "state_class", "measurement") &&
                cJSON_AddStringToObject(root, "unit_of_measurement", "dBm") &&
                cJSON_AddStringToObject(root, "entity_category", "diagnostic");
            char *json = valid ? cJSON_PrintUnformatted(root) : NULL;
            cJSON_Delete(root);
            const bool ok = json && mqtt_relay_enqueue_raw(topic, json, 1, true) >= 0;
            free(json);
            if (!ok) { sent[i].used = false; continue; }
        }
        const int8_t rssi = snapshot->rssi[i];
        if (!fresh && (rssi == sent[i].rssi || (rssi && sent[i].rssi && abs(rssi - sent[i].rssi) < 5))) continue;
        char payload[8] = "None";   /* HA shows "unknown" while the phone is not connected */
        if (rssi) snprintf(payload, sizeof(payload), "%d", rssi);
        if (mqtt_relay_enqueue_raw(state_topic, payload, 1, true) < 0) { sent[i].used = false; continue; }
        sent[i].used = true; sent[i].rssi = rssi;
        memcpy(sent[i].address, phone->address, 6);
    }
}

esp_err_t mqtt_relay_clear_all_entities(void)
{
    presence_snapshot_t snapshot;
    presence_client_snapshot(&snapshot);
    char client_id[PROVISION_MQTT_CLIENT_ID_MAX + 1], base[PROVISION_MQTT_BASE_TOPIC_MAX + 1];
    char state_topic[MQTT_RELAY_TOPIC_MAX], availability[MQTT_RELAY_TOPIC_MAX];
    mqtt_relay_lock();
    const bool connected = s_ctx.mqtt_connected;
    strlcpy(client_id, s_ctx.config.mqtt_client_id, sizeof(client_id));
    strlcpy(base, s_ctx.config.mqtt_base_topic, sizeof(base));
    strlcpy(state_topic, s_ctx.state_topic, sizeof(state_topic));
    strlcpy(availability, s_ctx.availability_topic, sizeof(availability));
    mqtt_relay_unlock();
    if (!connected) return ESP_ERR_INVALID_STATE;
    s_rssi_paused = true;
    char topic[MQTT_RELAY_TOPIC_MAX];
    bool sent = true;
    for (int i = 0; snapshot.initialized && i < PRESENCE_MAX_PHONES; ++i) {
        if (!snapshot.core.config.phones[i].used) continue;
        char id[13];
        presence_phone_id(snapshot.core.config.phones[i].address, id);
        snprintf(topic, sizeof(topic), "homeassistant/device_tracker/%s/phone_%s/config", client_id, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        snprintf(topic, sizeof(topic), "homeassistant/button/%s/phone_%s_unpair/config", client_id, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/phone_%s_rssi/config", client_id, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        snprintf(topic, sizeof(topic), "%s/phones/%s/state", base, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        snprintf(topic, sizeof(topic), "%s/phones/%s/attributes", base, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
        snprintf(topic, sizeof(topic), "%s/phones/%s/rssi", base, id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
    }
    const char *bridge[] = {"button/%s/enroll/config", "button/%s/restart/config",
        "binary_sensor/%s/device_status/config", "number/%s/away_delay/config"};
    for (unsigned i = 0; i < sizeof(bridge) / sizeof(bridge[0]); ++i) {
        char fmt[64];
        snprintf(fmt, sizeof(fmt), "homeassistant/%s", bridge[i]);
        snprintf(topic, sizeof(topic), fmt, client_id);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
    }
    for (size_t i = 0; i < MQTT_RELAY_DIAG_SENSOR_COUNT; ++i) {
        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s/config", client_id, s_diag_sensors[i].key);
        sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
    }
    snprintf(topic, sizeof(topic), "%s/settings/away_delay", base);
    sent &= mqtt_relay_enqueue_raw(topic, "", 1, true) >= 0;
    sent &= mqtt_relay_enqueue_raw(state_topic, "", 1, true) >= 0;
    sent &= mqtt_relay_enqueue_raw(availability, "", 1, true) >= 0;
    if (sent && mqtt_relay_wait_outbox_empty()) return ESP_OK;
    s_rssi_paused = false;
    return sent ? ESP_ERR_TIMEOUT : ESP_FAIL;
}

esp_err_t mqtt_relay_publish_presence(bool force)
{
    static uint32_t last_revision;
    static SemaphoreHandle_t publish_mutex;
    if (!publish_mutex) {
        /* Coordinator is the sole non-forced caller; initialize before MQTT starts. */
        mqtt_relay_lock();
        if (!publish_mutex) publish_mutex = xSemaphoreCreateMutex();
        mqtt_relay_unlock();
        if (!publish_mutex) return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(publish_mutex, 0) != pdTRUE) return ESP_OK;
    presence_snapshot_t snapshot;
    presence_client_snapshot(&snapshot);
    if (!snapshot.initialized) { xSemaphoreGive(publish_mutex); return ESP_OK; }
    char client_id[PROVISION_MQTT_CLIENT_ID_MAX + 1];
    char base[PROVISION_MQTT_BASE_TOPIC_MAX + 1];
    char availability[MQTT_RELAY_TOPIC_MAX];
    mqtt_relay_device_info_t info;
    mqtt_relay_lock();
    bool connected = s_ctx.mqtt_connected;
    strlcpy(client_id, s_ctx.config.mqtt_client_id, sizeof(client_id));
    strlcpy(base, s_ctx.config.mqtt_base_topic, sizeof(base));
    strlcpy(availability, s_ctx.availability_topic, sizeof(availability));
    info = s_ctx.device_info;
    mqtt_relay_unlock();
    /* Retired-phone cleanup retries on its own. It used to force a full
       republish every poll, which kept the outbox busy so the cleanup could
       never be acknowledged: a self-sustaining flood of ~20 messages/s. */
    esp_err_t cleanup = connected && snapshot.core.config.retired_count
        ? mqtt_relay_cleanup_retired(&snapshot.core.config, client_id, base) : ESP_OK;
    if (connected) mqtt_relay_publish_rssi(&snapshot, client_id, base, availability, force);
    if (!force && snapshot.core.revision == last_revision) {
        xSemaphoreGive(publish_mutex); return cleanup;
    }
    esp_err_t error = connected ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (connected) error = mqtt_relay_publish_away_delay(client_id, base, availability,
        &info, snapshot.core.config.away_delay_seconds);
    if (connected && force) (void)mqtt_relay_publish_firmware(client_id, base, availability, true);
    for (int i = 0; connected && i < PRESENCE_MAX_PHONES; ++i) {
        const presence_identity_t *phone = &snapshot.core.config.phones[i];
        const presence_link_t *link = &snapshot.core.links[i];
        if (!phone->used) continue;
        char id[13], unique[PROVISION_MQTT_CLIENT_ID_MAX + 32];
        char state_topic[PROVISION_MQTT_BASE_TOPIC_MAX + 48];
        char attributes_topic[PROVISION_MQTT_BASE_TOPIC_MAX + 48];
        char discovery_topic[PROVISION_MQTT_CLIENT_ID_MAX + 80];
        presence_phone_id(phone->address, id);
        snprintf(unique, sizeof(unique), "%s_phone_%s", client_id, id);
        snprintf(state_topic, sizeof(state_topic), "%s/phones/%s/state", base, id);
        snprintf(attributes_topic, sizeof(attributes_topic), "%s/phones/%s/attributes", base, id);
        snprintf(discovery_topic, sizeof(discovery_topic), "homeassistant/device_tracker/%s/phone_%s/config", client_id, id);
        cJSON *root = cJSON_CreateObject();
        cJSON *device = cJSON_CreateObject();
        cJSON *ids = cJSON_CreateArray();
        if (!root || !device || !ids) {
            cJSON_Delete(root); cJSON_Delete(device); cJSON_Delete(ids); error = ESP_ERR_NO_MEM; break;
        }
        cJSON_AddStringToObject(root, "name", phone->name);
        cJSON_AddStringToObject(root, "unique_id", unique);
        cJSON_AddStringToObject(root, "state_topic", state_topic);
        cJSON_AddStringToObject(root, "json_attributes_topic", attributes_topic);
        cJSON_AddStringToObject(root, "availability_topic", availability);
        cJSON_AddStringToObject(root, "payload_home", "home");
        cJSON_AddStringToObject(root, "payload_not_home", "not_home");
        cJSON_AddStringToObject(root, "source_type", "bluetooth_le");
        cJSON_AddStringToObject(root, "icon", "mdi:cellphone-wireless");
        cJSON_AddItemToArray(ids, cJSON_CreateString(unique));
        cJSON_AddItemToObject(device, "identifiers", ids);
        cJSON_AddStringToObject(device, "name", phone->name);
        cJSON_AddStringToObject(device, "via_device", client_id);
        cJSON_AddStringToObject(device, "manufacturer", info.manufacturer);
        cJSON_AddStringToObject(device, "model", "BlueNest 手機");
        cJSON_AddStringToObject(device, "sw_version", info.sw_version);
        cJSON_AddItemToObject(root, "device", device);
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!json) { error = ESP_ERR_NO_MEM; break; }
        if (mqtt_relay_enqueue_raw(discovery_topic, json, 1, true) < 0) error = ESP_FAIL;
        free(json);
        if (mqtt_relay_publish_unpair(client_id, base, availability, id) != ESP_OK) error = ESP_FAIL;
        const char *state = !link->known ? "unknown" : link->home ? "home" : "not_home";
        if (mqtt_relay_enqueue_raw(state_topic, state, 1, true) < 0) error = ESP_FAIL;
        bool forgetting = (snapshot.forget_requested & (1U << i)) ||
            (snapshot.core.config.forget_pending && !memcmp(snapshot.core.config.forget_address, phone->address, 6));
        /* No live link flag here: a brief BLE drop would touch the HA entity and
           reset its "x minutes ago" even though the phone never left home. */
        char attributes[256];
        snprintf(attributes, sizeof(attributes), "{\"away_delay_seconds\":%u,\"phone_id\":\"%s\",\"unpair_pending\":%s,\"unpair_error\":%d}",
                 (unsigned)snapshot.core.config.away_delay_seconds, id,
                 forgetting ? "true" : "false", snapshot.forget_error);
        if (mqtt_relay_enqueue_raw(attributes_topic, attributes, 1, true) < 0) error = ESP_FAIL;
    }
    if (error == ESP_OK) last_revision = snapshot.core.revision;
    xSemaphoreGive(publish_mutex);
    return error;
}

static void mqtt_relay_worker(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        mqtt_relay_lock();
        const bool running = s_ctx.worker_running;
        if (!running) {
            s_ctx.worker_task = NULL;
            mqtt_relay_unlock();
            vTaskDelete(NULL);
        }
        const bool publish_retained = s_ctx.retained_refresh_pending &&
                                      s_ctx.mqtt_connected;
        const bool apply_delay = s_ctx.away_delay_pending && s_ctx.mqtt_connected;
        const uint32_t requested_delay = s_ctx.requested_away_delay;
        if (apply_delay) s_ctx.away_delay_pending = false;
        if (publish_retained) s_ctx.retained_refresh_pending = false;
        if (publish_retained || apply_delay) s_ctx.worker_busy = true;
        mqtt_relay_unlock();
        if (apply_delay) {
            esp_err_t error = presence_client_set_away_delay(requested_delay);
            if (error != ESP_OK) ESP_LOGW("MQTT_PRESENCE", "away delay save failed: %s", esp_err_to_name(error));
            /* Report the committed value, including after save failure. */
            if (!publish_retained) (void)mqtt_relay_publish_presence(true);
        }
        if (publish_retained) {
            mqtt_relay_publish_retained_status();
            (void)mqtt_relay_publish_presence(true);
        }
        mqtt_relay_lock();
        const bool fw = s_fw_pending && s_ctx.mqtt_connected;
        char fw_client[PROVISION_MQTT_CLIENT_ID_MAX + 1], fw_base[PROVISION_MQTT_BASE_TOPIC_MAX + 1];
        char fw_avail[MQTT_RELAY_TOPIC_MAX];
        if (fw) {
            s_fw_pending = false;
            strlcpy(fw_client, s_ctx.config.mqtt_client_id, sizeof(fw_client));
            strlcpy(fw_base, s_ctx.config.mqtt_base_topic, sizeof(fw_base));
            strlcpy(fw_avail, s_ctx.availability_topic, sizeof(fw_avail));
        }
        mqtt_relay_unlock();
        if (fw) (void)mqtt_relay_publish_firmware(fw_client, fw_base, fw_avail, false);
        if (publish_retained || apply_delay) {
            mqtt_relay_lock();
            s_ctx.worker_busy = false;
            mqtt_relay_unlock();
        }
    }
}

static void mqtt_relay_notify_worker(void)
{
    mqtt_relay_lock();
    TaskHandle_t worker = s_ctx.worker_task;
    mqtt_relay_unlock();
    if (worker != NULL) {
        xTaskNotifyGive(worker);
    }
}

static void mqtt_relay_wait_worker_idle(void)
{
    for (;;) {
        mqtt_relay_lock();
        const bool busy = s_ctx.worker_busy || s_ctx.publish_in_flight > 0U;
        mqtt_relay_unlock();
        if (!busy) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void mqtt_relay_stop_worker_for_teardown(void)
{
    mqtt_relay_lock();
    s_ctx.worker_running = false;
    TaskHandle_t worker = s_ctx.worker_task;
    mqtt_relay_unlock();
    if (worker != NULL) {
        xTaskNotifyGive(worker);
    }
    for (;;) {
        mqtt_relay_lock();
        const bool stopped = s_ctx.worker_task == NULL && !s_ctx.worker_busy;
        mqtt_relay_unlock();
        if (stopped) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static esp_err_t mqtt_relay_ensure_worker(void)
{
    mqtt_relay_lock();
    if (s_ctx.worker_task != NULL) {
        s_ctx.worker_running = true;
        mqtt_relay_unlock();
        return ESP_OK;
    }
    s_ctx.worker_running = true;
    mqtt_relay_unlock();
    TaskHandle_t worker = NULL;
    if (xTaskCreate(mqtt_relay_worker,
                    "mqtt_relay",
                    MQTT_RELAY_WORKER_STACK,
                    NULL,
                    MQTT_RELAY_WORKER_PRIORITY,
                    &worker) != pdPASS) {
        mqtt_relay_lock();
        s_ctx.worker_running = false;
        mqtt_relay_unlock();
        return ESP_ERR_NO_MEM;
    }
    mqtt_relay_lock();
    s_ctx.worker_task = worker;
    mqtt_relay_unlock();
    return ESP_OK;
}

static void mqtt_relay_handle_disconnect_locked(void)
{
    s_ctx.away_delay_pending = false;
    s_ctx.mqtt_connected = false;
    s_ctx.mqtt_connecting = false;
    s_ctx.retained_refresh_pending = false;
    mqtt_relay_clear_retained_wait_locked();
}

static void mqtt_relay_terminal_reconfigure_failure_cleanup(void)
{
    mqtt_relay_lock();
    s_ctx.client = NULL;
    s_ctx.active = false;
    s_ctx.publish_allowed = false;
    s_ctx.mqtt_connected = false;
    s_ctx.mqtt_connecting = false;
    mqtt_relay_unlock();

    mqtt_relay_wait_publish_idle();
    mqtt_relay_stop_worker_for_teardown();

}

static bool mqtt_relay_event_is_current(esp_mqtt_event_handle_t event,
                                        int32_t event_id)
{
    if (event == NULL) {
        return false;
    }
    mqtt_relay_lock();
    const bool active_client = event->client != NULL && event->client == s_ctx.client;
    const bool accepting = s_ctx.active;
    const bool publish_allowed = s_ctx.publish_allowed;
    mqtt_relay_unlock();

    if (!active_client) {
        return false;
    }
    switch (event_id) {
    case MQTT_EVENT_BEFORE_CONNECT:
    case MQTT_EVENT_CONNECTED:
    case MQTT_EVENT_DATA:
        return accepting && publish_allowed;
    case MQTT_EVENT_PUBLISHED:
        return accepting && publish_allowed;
    case MQTT_EVENT_DISCONNECTED:
    case MQTT_EVENT_ERROR:
        return accepting;
    default:
        return true;
    }
}

static void mqtt_relay_event_handler(void *handler_args,
                                     esp_event_base_t base,
                                     int32_t event_id,
                                     void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    if (!mqtt_relay_event_is_current(event, event_id)) {
        return;
    }

    if (event_id == MQTT_EVENT_BEFORE_CONNECT) {
        mqtt_relay_lock();
        s_ctx.mqtt_connecting = true;
        mqtt_relay_unlock();
        return;
    }

    if (event_id == MQTT_EVENT_CONNECTED) {
        char enroll_command_topic[MQTT_RELAY_TOPIC_MAX];
        char restart_command_topic[MQTT_RELAY_TOPIC_MAX];
        char delay_command_topic[MQTT_RELAY_TOPIC_MAX];
        char unpair_command_topic[MQTT_RELAY_TOPIC_MAX];
        mqtt_relay_lock();
        s_ctx.mqtt_connected = true;
        s_ctx.connection_generation = ++s_connection_generation;
        s_ctx.mqtt_connecting = false;
        mqtt_relay_clear_error_locked();
        s_ctx.retained_refresh_pending = true;
        snprintf(delay_command_topic, sizeof(delay_command_topic), "%s/command/away_delay", s_ctx.config.mqtt_base_topic);
        snprintf(unpair_command_topic, sizeof(unpair_command_topic), "%s/phones/+/command/unpair", s_ctx.config.mqtt_base_topic);
        (void)strlcpy(enroll_command_topic,
                      s_ctx.enroll_command_topic,
                      sizeof(enroll_command_topic));
        (void)strlcpy(restart_command_topic,
                      s_ctx.restart_command_topic,
                      sizeof(restart_command_topic));
        mqtt_relay_unlock();
        int subscription_id = esp_mqtt_client_subscribe(
            event->client,
            enroll_command_topic,
            MQTT_RELAY_ENROLL_COMMAND_QOS);
        if (subscription_id < 0) {
            mqtt_relay_lock();
            s_ctx.mqtt_connected = false;
            mqtt_relay_unlock();
            mqtt_relay_emit_event(MQTT_RELAY_EVENT_FAILED);
            return;
        }
        subscription_id = esp_mqtt_client_subscribe(
            event->client,
            restart_command_topic,
            MQTT_RELAY_RESTART_COMMAND_QOS);
        if (subscription_id < 0) {
            mqtt_relay_lock();
            s_ctx.mqtt_connected = false;
            mqtt_relay_unlock();
            mqtt_relay_emit_event(MQTT_RELAY_EVENT_FAILED);
            return;
        }
        subscription_id = esp_mqtt_client_subscribe(event->client, delay_command_topic, 1);
        if (subscription_id < 0) {
            mqtt_relay_lock(); s_ctx.mqtt_connected = false; mqtt_relay_unlock();
            mqtt_relay_emit_event(MQTT_RELAY_EVENT_FAILED);
            return;
        }
        subscription_id = esp_mqtt_client_subscribe(event->client, unpair_command_topic, 1);
        if (subscription_id < 0) {
            mqtt_relay_lock(); s_ctx.mqtt_connected = false; mqtt_relay_unlock();
            mqtt_relay_emit_event(MQTT_RELAY_EVENT_FAILED); return;
        }
        char firmware_command_topic[MQTT_RELAY_TOPIC_MAX];
        mqtt_relay_lock();
        snprintf(firmware_command_topic, sizeof(firmware_command_topic), "%s/command/firmware", s_ctx.config.mqtt_base_topic);
        mqtt_relay_unlock();
        (void)esp_mqtt_client_subscribe(event->client, firmware_command_topic, 1);
        mqtt_relay_notify_worker();
        mqtt_relay_emit_event(MQTT_RELAY_EVENT_CONNECTED);
        return;
    }

    if (event_id == MQTT_EVENT_DATA) {
        if (event->topic_len < 0 || event->data_len < 0 ||
            event->total_data_len < 0 || event->current_data_offset < 0) {
            return;
        }
        char enroll_command_topic[MQTT_RELAY_TOPIC_MAX];
        char restart_command_topic[MQTT_RELAY_TOPIC_MAX];
        char delay_command_topic[MQTT_RELAY_TOPIC_MAX];
        uint32_t requested_delay;
        char base_topic[PROVISION_MQTT_BASE_TOPIC_MAX + 1], phone_id[13];
        mqtt_relay_lock();
        strlcpy(base_topic, s_ctx.config.mqtt_base_topic, sizeof(base_topic));
        snprintf(delay_command_topic, sizeof(delay_command_topic), "%s/command/away_delay", s_ctx.config.mqtt_base_topic);
        (void)strlcpy(enroll_command_topic,
                      s_ctx.enroll_command_topic,
                      sizeof(enroll_command_topic));
        (void)strlcpy(restart_command_topic,
                      s_ctx.restart_command_topic,
                      sizeof(restart_command_topic));
        mqtt_relay_unlock();
        if (mqtt_relay_is_enroll_command(
                enroll_command_topic,
                event->topic,
                (size_t)event->topic_len,
                event->data,
                (size_t)event->data_len,
                (size_t)event->total_data_len,
                (size_t)event->current_data_offset,
                event->retain != 0)) {
            mqtt_relay_emit_event(MQTT_RELAY_EVENT_ENROLL_REQUEST);
        } else if (mqtt_relay_is_restart_command(
                       restart_command_topic,
                       event->topic,
                       (size_t)event->topic_len,
                       event->data,
                       (size_t)event->data_len,
                       (size_t)event->total_data_len,
                       (size_t)event->current_data_offset,
                       event->retain != 0)) {
            mqtt_relay_emit_event(MQTT_RELAY_EVENT_RESTART_REQUEST);
        } else if (mqtt_presence_parse_delay_command(delay_command_topic,
                       event->topic, (size_t)event->topic_len,
                       event->data, (size_t)event->data_len,
                       (size_t)event->total_data_len, (size_t)event->current_data_offset,
                       event->retain != 0, &requested_delay)) {
            mqtt_relay_lock();
            s_ctx.requested_away_delay = requested_delay;
            s_ctx.away_delay_pending = true;
            mqtt_relay_unlock();
            mqtt_relay_notify_worker();
        } else if (mqtt_presence_parse_unpair_command(base_topic, event->topic, (size_t)event->topic_len,
                       event->data, (size_t)event->data_len, (size_t)event->total_data_len,
                       (size_t)event->current_data_offset, event->retain != 0, phone_id)) {
            esp_err_t error = presence_client_forget(phone_id);
            if (error != ESP_OK) ESP_LOGW("MQTT_PRESENCE", "unpair request rejected: %s", esp_err_to_name(error));
        } else {
            char firmware_topic[MQTT_RELAY_TOPIC_MAX];
            snprintf(firmware_topic, sizeof(firmware_topic), "%s/command/firmware", base_topic);
            if (!event->retain && event->current_data_offset == 0 &&
                (size_t)event->topic_len == strlen(firmware_topic) &&
                memcmp(event->topic, firmware_topic, event->topic_len) == 0 &&
                event->data_len == 7 && event->total_data_len == 7 && memcmp(event->data, "install", 7) == 0) {
                esp_err_t error = fw_update_install();
                if (error != ESP_OK) ESP_LOGW("MQTT_PRESENCE", "firmware install rejected: %s", esp_err_to_name(error));
            }
        }
        return;
    }

    bool emit_disconnected = false;
    bool emit_failed = false;
    mqtt_relay_lock();
    switch (event_id) {
    case MQTT_EVENT_PUBLISHED:
        if (event != NULL) {
            mqtt_relay_handle_published_locked(event->msg_id);
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        mqtt_relay_handle_disconnect_locked();
        emit_disconnected = true;
        break;
    case MQTT_EVENT_ERROR:
        mqtt_relay_capture_error_locked(
            event != NULL ? event->error_handle : NULL);
        mqtt_relay_handle_disconnect_locked();
        emit_failed = true;
        break;
    default:
        break;
    }
    mqtt_relay_unlock();
    if (emit_failed) {
        mqtt_relay_emit_event(MQTT_RELAY_EVENT_FAILED);
    }
    if (emit_disconnected) {
        mqtt_relay_emit_event(MQTT_RELAY_EVENT_DISCONNECTED);
    }
}

static esp_err_t mqtt_relay_prepare_context(
    const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info)
{
    if (config == NULL || !device_info_is_valid(device_info)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = mqtt_relay_build_topics(config,
        s_ctx.availability_topic, sizeof(s_ctx.availability_topic),
        s_ctx.state_topic, sizeof(s_ctx.state_topic));
    if (err != ESP_OK) {
        return err;
    }
    err = mqtt_relay_build_enroll_command_topic(
        config,
        s_ctx.enroll_command_topic,
        sizeof(s_ctx.enroll_command_topic));
    if (err != ESP_OK) {
        return err;
    }
    err = mqtt_relay_build_enroll_discovery_topic(
        config,
        s_ctx.enroll_discovery_topic,
        sizeof(s_ctx.enroll_discovery_topic));
    if (err != ESP_OK) {
        return err;
    }
    err = mqtt_relay_build_restart_command_topic(
        config,
        s_ctx.restart_command_topic,
        sizeof(s_ctx.restart_command_topic));
    if (err != ESP_OK) {
        return err;
    }
    err = mqtt_relay_build_restart_discovery_topic(
        config,
        s_ctx.restart_discovery_topic,
        sizeof(s_ctx.restart_discovery_topic));
    if (err != ESP_OK) {
        return err;
    }
    s_ctx.config = *config;
    s_ctx.device_info = *device_info;
    s_ctx.lock = xSemaphoreCreateMutex();
    s_ctx.lifecycle_lock = xSemaphoreCreateMutex();
    if (s_ctx.lock == NULL || s_ctx.lifecycle_lock == NULL) {
        mqtt_relay_cleanup_runtime_locked();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t mqtt_relay_init(const provision_config_t *config,
                          const mqtt_relay_device_info_t *device_info)
{
    if (s_ctx.client != NULL || s_ctx.lock != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = mqtt_relay_prepare_context(config, device_info);
    if (err != ESP_OK) {
        return err;
    }
    esp_mqtt_client_config_t mqtt_config = {0};
    err = mqtt_relay_build_client_config(config, s_ctx.availability_topic, &mqtt_config);
    if (err != ESP_OK) {
        mqtt_relay_cleanup_runtime_locked();
        return err;
    }
    s_ctx.client = esp_mqtt_client_init(&mqtt_config);
    if (s_ctx.client == NULL) {
        mqtt_relay_cleanup_runtime_locked();
        return ESP_ERR_NO_MEM;
    }
    err = esp_mqtt_client_register_event(s_ctx.client,
                                         ESP_EVENT_ANY_ID,
                                         mqtt_relay_event_handler,
                                         NULL);
    if (err != ESP_OK) {
        (void)esp_mqtt_client_destroy(s_ctx.client);
        s_ctx.client = NULL;
        mqtt_relay_cleanup_runtime_locked();
        return err;
    }
    mqtt_relay_lock();
    s_ctx.active = true;
    s_ctx.publish_allowed = true;
    mqtt_relay_unlock();
    return ESP_OK;
}

static esp_err_t mqtt_relay_start_unlocked(void)
{
    if (s_ctx.client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = mqtt_relay_ensure_worker();
    if (err != ESP_OK) {
        return err;
    }
    mqtt_relay_lock();
    s_ctx.publish_allowed = true;
    s_ctx.mqtt_connecting = true;
    mqtt_relay_unlock();
    err = esp_mqtt_client_start(s_ctx.client);
    if (err != ESP_OK) {
        mqtt_relay_lock();
        s_ctx.mqtt_connecting = false;
        mqtt_relay_note_local_error_locked(err);
        mqtt_relay_unlock();
    }
    return err;
}

esp_err_t mqtt_relay_start(void)
{
    mqtt_relay_lifecycle_lock();
    esp_err_t err = mqtt_relay_start_unlocked();
    mqtt_relay_lifecycle_unlock();
    return err;
}

esp_err_t mqtt_relay_reconnect(void)
{
    mqtt_relay_lifecycle_lock();
    if (s_ctx.client == NULL) {
        mqtt_relay_lifecycle_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = mqtt_relay_ensure_worker();
    if (err != ESP_OK) {
        mqtt_relay_lifecycle_unlock();
        return err;
    }
    mqtt_relay_lock();
    s_ctx.publish_allowed = true;
    s_ctx.mqtt_connecting = true;
    mqtt_relay_unlock();
    err = esp_mqtt_client_reconnect(s_ctx.client);
    if (err != ESP_OK) {
        mqtt_relay_lock();
        s_ctx.mqtt_connecting = false;
        mqtt_relay_note_local_error_locked(err);
        mqtt_relay_unlock();
    }
    mqtt_relay_lifecycle_unlock();
    return err;
}

static esp_err_t mqtt_relay_stop_unlocked(void)
{
    char availability_topic[MQTT_RELAY_TOPIC_MAX];
    bool publish_offline = false;

    mqtt_relay_lock();
    if (s_ctx.mqtt_connected) {
        publish_offline = true;
        (void)strlcpy(availability_topic,
                      s_ctx.availability_topic,
                      sizeof(availability_topic));
    }
    mqtt_relay_handle_disconnect_locked();
    mqtt_relay_unlock();
    mqtt_relay_wait_worker_idle();

    if (publish_offline) {
        (void)mqtt_relay_publish_raw(availability_topic,
                                     "offline",
                                     0,
                                     MQTT_RELAY_RETAINED_QOS,
                                     MQTT_RELAY_RETAINED_RETAIN);
    }
    mqtt_relay_lock();
    s_ctx.publish_allowed = false;
    mqtt_relay_unlock();
    mqtt_relay_wait_publish_idle();

    if (s_ctx.client != NULL) {
        return esp_mqtt_client_stop(s_ctx.client);
    }
    return ESP_OK;
}

esp_err_t mqtt_relay_stop(void)
{
    mqtt_relay_lifecycle_lock();
    esp_err_t err = mqtt_relay_stop_unlocked();
    mqtt_relay_lifecycle_unlock();
    return err;
}

esp_err_t mqtt_relay_deinit(void)
{
    mqtt_relay_lifecycle_lock();
    esp_mqtt_client_handle_t client = s_ctx.client;
    if (client != NULL) {
        (void)mqtt_relay_stop_unlocked();
        mqtt_relay_wait_publish_idle();
        (void)esp_mqtt_client_destroy(client);
    }
    mqtt_relay_stop_worker_for_teardown();

    if (s_ctx.lock != NULL) {
        (void)xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    }
    s_ctx.client = NULL;
    s_ctx.worker_running = false;
    s_ctx.worker_task = NULL;
    s_ctx.active = false;
    s_ctx.publish_allowed = false;
    SemaphoreHandle_t lock = s_ctx.lock;
    SemaphoreHandle_t lifecycle_lock = s_ctx.lifecycle_lock;
    s_ctx.lock = NULL;
    s_ctx.lifecycle_lock = NULL;
    if (lock != NULL) {
        (void)xSemaphoreGive(lock);
    }
    if (lock != NULL) {
        vSemaphoreDelete(lock);
    }
    if (lifecycle_lock != NULL) {
        (void)xSemaphoreGive(lifecycle_lock);
        vSemaphoreDelete(lifecycle_lock);
    }
    memset(&s_ctx, 0, sizeof(s_ctx));
    return ESP_OK;
}

esp_err_t mqtt_relay_reconfigure(const provision_config_t *config)
{
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    mqtt_relay_lifecycle_lock();

    char next_availability_topic[MQTT_RELAY_TOPIC_MAX];
    char next_state_topic[MQTT_RELAY_TOPIC_MAX];
    char next_enroll_command_topic[MQTT_RELAY_TOPIC_MAX];
    char next_enroll_discovery_topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX];
    char next_restart_command_topic[MQTT_RELAY_TOPIC_MAX];
    char next_restart_discovery_topic[MQTT_RELAY_DISCOVERY_TOPIC_MAX];
    esp_err_t err = mqtt_relay_build_topics(config,
        next_availability_topic, sizeof(next_availability_topic),
        next_state_topic, sizeof(next_state_topic));
    if (err != ESP_OK) {
        mqtt_relay_lifecycle_unlock();
        return err;
    }
    err = mqtt_relay_build_enroll_command_topic(
        config,
        next_enroll_command_topic,
        sizeof(next_enroll_command_topic));
    if (err != ESP_OK) {
        mqtt_relay_lifecycle_unlock();
        return err;
    }
    err = mqtt_relay_build_enroll_discovery_topic(
        config,
        next_enroll_discovery_topic,
        sizeof(next_enroll_discovery_topic));
    if (err != ESP_OK) {
        mqtt_relay_lifecycle_unlock();
        return err;
    }
    err = mqtt_relay_build_restart_command_topic(
        config,
        next_restart_command_topic,
        sizeof(next_restart_command_topic));
    if (err != ESP_OK) {
        mqtt_relay_lifecycle_unlock();
        return err;
    }
    err = mqtt_relay_build_restart_discovery_topic(
        config,
        next_restart_discovery_topic,
        sizeof(next_restart_discovery_topic));
    if (err != ESP_OK) {
        mqtt_relay_lifecycle_unlock();
        return err;
    }
    esp_mqtt_client_config_t mqtt_config = {0};
    err = mqtt_relay_build_client_config(config,
                                         next_availability_topic,
                                         &mqtt_config);
    if (err != ESP_OK) {
        mqtt_relay_lifecycle_unlock();
        return err;
    }

    mqtt_relay_lock();
    s_ctx.active = false;
    s_ctx.publish_allowed = false;
    const bool should_start = s_ctx.wifi_connected;
    mqtt_relay_unlock();

    esp_mqtt_client_handle_t old_client = s_ctx.client;
    if (old_client != NULL) {
        (void)mqtt_relay_stop_unlocked();
        mqtt_relay_wait_publish_idle();
        (void)esp_mqtt_client_destroy(old_client);
    }

    mqtt_relay_lock();
    s_ctx.client = NULL;
    s_ctx.mqtt_connected = false;
    (void)strlcpy(s_ctx.availability_topic,
                  next_availability_topic,
                  sizeof(s_ctx.availability_topic));
    (void)strlcpy(s_ctx.state_topic, next_state_topic, sizeof(s_ctx.state_topic));
    (void)strlcpy(s_ctx.enroll_command_topic,
                  next_enroll_command_topic,
                  sizeof(s_ctx.enroll_command_topic));
    (void)strlcpy(s_ctx.enroll_discovery_topic,
                  next_enroll_discovery_topic,
                  sizeof(s_ctx.enroll_discovery_topic));
    (void)strlcpy(s_ctx.restart_command_topic,
                  next_restart_command_topic,
                  sizeof(s_ctx.restart_command_topic));
    (void)strlcpy(s_ctx.restart_discovery_topic,
                  next_restart_discovery_topic,
                  sizeof(s_ctx.restart_discovery_topic));
    s_ctx.config = *config;
    s_ctx.discovery_attempted_this_boot = false;
    s_ctx.mqtt_connecting = false;
    mqtt_relay_clear_error_locked();
    mqtt_relay_unlock();

    memset(&mqtt_config, 0, sizeof(mqtt_config));
    err = mqtt_relay_build_client_config(&s_ctx.config,
                                         s_ctx.availability_topic,
                                         &mqtt_config);
    if (err != ESP_OK) {
        mqtt_relay_terminal_reconfigure_failure_cleanup();
        mqtt_relay_lifecycle_unlock();
        return err;
    }
    esp_mqtt_client_handle_t new_client = esp_mqtt_client_init(&mqtt_config);
    if (new_client == NULL) {
        mqtt_relay_terminal_reconfigure_failure_cleanup();
        mqtt_relay_lifecycle_unlock();
        return ESP_ERR_NO_MEM;
    }
    err = esp_mqtt_client_register_event(new_client,
                                         ESP_EVENT_ANY_ID,
                                         mqtt_relay_event_handler,
                                         NULL);
    if (err != ESP_OK) {
        (void)esp_mqtt_client_destroy(new_client);
        mqtt_relay_terminal_reconfigure_failure_cleanup();
        mqtt_relay_lifecycle_unlock();
        return err;
    }

    mqtt_relay_lock();
    s_ctx.client = new_client;
    s_ctx.active = true;
    s_ctx.publish_allowed = true;
    mqtt_relay_unlock();

    if (should_start) {
        err = mqtt_relay_start_unlocked();
        if (err != ESP_OK) {
            (void)mqtt_relay_stop_unlocked();
            mqtt_relay_wait_publish_idle();
            (void)esp_mqtt_client_destroy(new_client);
            mqtt_relay_terminal_reconfigure_failure_cleanup();
            mqtt_relay_lifecycle_unlock();
            return err;
        }
    }
    mqtt_relay_lifecycle_unlock();
    return ESP_OK;
}

esp_err_t mqtt_relay_register_event_callback(mqtt_relay_event_callback_t callback,
                                             void *context)
{
    mqtt_relay_lock();
    s_ctx.event_callback = callback;
    s_ctx.event_context = context;
    mqtt_relay_unlock();
    return ESP_OK;
}

esp_err_t mqtt_relay_update_wifi_status(const mqtt_relay_wifi_status_t *status)
{
    if (!wifi_status_is_valid(status)) {
        return ESP_ERR_INVALID_ARG;
    }

    mqtt_relay_lock();
    s_ctx.wifi_status = *status;
    mqtt_relay_unlock();
    return mqtt_relay_publish_state_snapshot();
}

esp_err_t mqtt_relay_update_ble_status(bool connected, bool bonded)
{
    mqtt_relay_lock();
    const bool changed = s_ctx.ble_connected != connected ||
                         s_ctx.ble_bonded != bonded;
    s_ctx.ble_connected = connected;
    s_ctx.ble_bonded = bonded;
    mqtt_relay_unlock();

    if (!changed) {
        return ESP_OK;
    }
    return mqtt_relay_publish_state_snapshot();
}

esp_err_t mqtt_relay_update_diagnostics(const mqtt_relay_diagnostics_t *status)
{
    if (status == NULL ||
        memchr(status->firmware_elf_sha256, '\0', sizeof(status->firmware_elf_sha256)) == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    mqtt_relay_lock();
    const bool changed = memcmp(&s_ctx.diagnostics, status, sizeof(*status)) != 0;
    s_ctx.diagnostics = *status;
    mqtt_relay_unlock();
    return changed ? mqtt_relay_publish_state_snapshot() : ESP_OK;
}

esp_err_t mqtt_relay_refresh_state(void)
{
    return mqtt_relay_publish_state_snapshot();
}

void mqtt_relay_set_wifi_connected(bool connected)
{
    mqtt_relay_lock();
    s_ctx.wifi_connected = connected;
    mqtt_relay_unlock();
}

void mqtt_relay_get_connection_status(mqtt_relay_connection_status_t *out)
{
    if (out == NULL) {
        return;
    }
    mqtt_relay_lock();
    *out = (mqtt_relay_connection_status_t) {
        .connected = s_ctx.mqtt_connected,
        .connecting = s_ctx.mqtt_connecting,
        .error_type = s_ctx.mqtt_error_type,
        .last_esp_error = s_ctx.mqtt_last_esp_error,
        .last_tls_error = s_ctx.mqtt_last_tls_error,
        .last_socket_errno = s_ctx.mqtt_last_socket_errno,
        .connect_return_code = s_ctx.mqtt_connect_return_code,
        .last_error_at_ms = s_ctx.mqtt_last_error_at_ms,
        .last_mqtt_error_type = s_ctx.last_mqtt_error_type,
        .last_mqtt_esp_error = s_ctx.last_mqtt_esp_error,
        .last_mqtt_tls_error = s_ctx.last_mqtt_tls_error,
        .last_mqtt_socket_errno = s_ctx.last_mqtt_socket_errno,
        .last_mqtt_connect_return_code = s_ctx.last_mqtt_connect_return_code,
        .last_mqtt_error_at_ms = s_ctx.last_mqtt_error_at_ms,

    };
    mqtt_relay_unlock();
}

void mqtt_relay_firmware_changed(void)
{
    s_fw_pending = true;
    mqtt_relay_notify_worker();
}
