#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "mqtt_client.h"
#include "provision_store.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t mqtt_relay_publish_presence(bool force);
#define MQTT_RELAY_TOPIC_MAX (PROVISION_MQTT_BASE_TOPIC_MAX + 64)
#define MQTT_RELAY_DISCOVERY_TOPIC_MAX (PROVISION_MQTT_CLIENT_ID_MAX + 64)
#define MQTT_RELAY_RETAINED_QOS 0
#define MQTT_RELAY_RETAINED_RETAIN true
#define MQTT_RELAY_DISCOVERY_QOS 0
#define MQTT_RELAY_ENROLL_COMMAND_QOS 1
#define MQTT_RELAY_RESTART_COMMAND_QOS 1

typedef struct {
    char manufacturer[32];
    char model[40];
    char sw_version[32];
    char hw_version[24];
    char mac[18]; /* "aa:bb:cc:dd:ee:ff", optional */
} mqtt_relay_device_info_t;

typedef struct {
    bool connected;
    char ssid[PROVISION_WIFI_SSID_MAX + 1];
    char ip[16];
    int32_t rssi;
} mqtt_relay_wifi_status_t;

typedef struct {
    bool valid;
    uint32_t wifi_retry_attempts;
    uint32_t wifi_retry_in_ms;
    uint32_t wifi_generation;
    int wifi_disconnect_reason;
    int wifi_connect_error;
    bool automatic_recovery_ap;
    bool wifi_retry_paused;
    bool bond_store_known;
    int stored_peer_count;
    int bond_store_error;
    int boot_peer_count;
    bool session_authenticated;
    bool link_encrypted;
    bool enrollment_active;
    uint32_t enrollment_remaining_seconds;
    int auth_error;
    uint32_t ble_generation;
    int mqtt_error_type;
    int mqtt_esp_error;
    int mqtt_tls_error;
    int mqtt_socket_errno;
    int mqtt_connect_return_code;
    int last_mqtt_error_type;
    int last_mqtt_esp_error;
    int last_mqtt_tls_error;
    int last_mqtt_socket_errno;
    int last_mqtt_connect_return_code;
    uint64_t last_mqtt_error_at_ms;
    uint32_t mqtt_retry_in_ms;
    int reset_reason;
    char firmware_elf_sha256[65];
} mqtt_relay_diagnostics_t;


typedef struct {
    bool connected;
    bool connecting;
    int error_type;
    esp_err_t last_esp_error;
    int last_tls_error;
    int last_socket_errno;
    int connect_return_code;
    uint64_t last_error_at_ms;
    int last_mqtt_error_type;
    int last_mqtt_esp_error;
    int last_mqtt_tls_error;
    int last_mqtt_socket_errno;
    int last_mqtt_connect_return_code;
    uint64_t last_mqtt_error_at_ms;

} mqtt_relay_connection_status_t;

typedef enum {
    MQTT_RELAY_EVENT_CONNECTED = 0,
    MQTT_RELAY_EVENT_DISCONNECTED,
    MQTT_RELAY_EVENT_FAILED,
    MQTT_RELAY_EVENT_ENROLL_REQUEST,
    MQTT_RELAY_EVENT_RESTART_REQUEST,
} mqtt_relay_event_t;

typedef void (*mqtt_relay_event_callback_t)(mqtt_relay_event_t event,
                                            void *context);


esp_err_t mqtt_relay_build_client_config(const provision_config_t *config,
                                         const char *availability_topic,
                                         esp_mqtt_client_config_t *out);
esp_err_t mqtt_relay_build_enroll_command_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size);
esp_err_t mqtt_relay_build_enroll_discovery_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size);
esp_err_t mqtt_relay_build_enroll_discovery_payload(
    const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info,
    const char *command_topic,
    const char *availability_topic,
    char *out,
    size_t out_size);
bool mqtt_relay_is_enroll_command(const char *expected_topic,
                                  const char *topic,
                                  size_t topic_len,
                                  const char *payload,
                                  size_t payload_len,
                                  size_t total_payload_len,
                                  size_t current_data_offset,
                                  bool retained);
esp_err_t mqtt_relay_build_restart_command_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size);
esp_err_t mqtt_relay_build_restart_discovery_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size);
esp_err_t mqtt_relay_build_restart_discovery_payload(
    const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info,
    const char *command_topic,
    const char *availability_topic,
    char *out,
    size_t out_size);
bool mqtt_relay_is_restart_command(const char *expected_topic,
                                   const char *topic,
                                   size_t topic_len,
                                   const char *payload,
                                   size_t payload_len,
                                   size_t total_payload_len,
                                   size_t current_data_offset,
                                   bool retained);
esp_err_t mqtt_relay_build_status_discovery_topic(
    const provision_config_t *config,
    char *out,
    size_t out_size);
esp_err_t mqtt_relay_build_status_discovery_payload(
    const provision_config_t *config,
    const mqtt_relay_device_info_t *device_info,
    const char *state_topic,
    const char *availability_topic,
    char *out,
    size_t out_size);

esp_err_t mqtt_relay_init(const provision_config_t *config,
                          const mqtt_relay_device_info_t *device_info);
esp_err_t mqtt_relay_start(void);
esp_err_t mqtt_relay_reconnect(void);
esp_err_t mqtt_relay_stop(void);
/*
 * If reconfigure fails after the old client is torn down, the relay is left
 * explicitly offline, not accepting observers, with no active MQTT client.
 * Call mqtt_relay_deinit()/mqtt_relay_init() to recover from that terminal
 * state.
 */
esp_err_t mqtt_relay_reconfigure(const provision_config_t *config);
esp_err_t mqtt_relay_deinit(void);
esp_err_t mqtt_relay_register_event_callback(mqtt_relay_event_callback_t callback,
                                             void *context);
esp_err_t mqtt_relay_update_wifi_status(const mqtt_relay_wifi_status_t *status);
esp_err_t mqtt_relay_update_ble_status(bool connected, bool bonded);
esp_err_t mqtt_relay_refresh_state(void);

/* Remove every retained HA entity/state of this bridge (used by factory reset). */
esp_err_t mqtt_relay_clear_all_entities(void);
void mqtt_relay_set_wifi_connected(bool connected);
esp_err_t mqtt_relay_update_diagnostics(const mqtt_relay_diagnostics_t *status);
void mqtt_relay_get_connection_status(mqtt_relay_connection_status_t *out);

#ifdef __cplusplus
}
#endif

/* Republish the Home Assistant firmware update state. Safe from any task. */
void mqtt_relay_firmware_changed(void);
