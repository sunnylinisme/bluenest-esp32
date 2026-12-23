#pragma once
#include "presence_core.h"
#include "esp_err.h"

typedef struct {
    presence_core_t core;
    bool initialized;
    bool advertising;
    uint32_t enrollment_remaining_seconds;
    uint32_t event_overflows;
    int last_auth_error;
    int bond_count;
    esp_err_t store_error;
    uint8_t forget_requested;
    esp_err_t forget_error;
    int8_t rssi[PRESENCE_MAX_PHONES]; /* dBm per phone slot; 0 = not connected / unknown */
} presence_snapshot_t;

void presence_client_snapshot(presence_snapshot_t *out);
esp_err_t presence_client_rename(const char *id, const char *name);
esp_err_t presence_client_set_away_delay(uint32_t seconds);

typedef void (*presence_client_boot_held_callback_t)(void *context);
typedef struct {
    bool has_bond, connected, session_authenticated, link_encrypted, bond_store_known;
    bool enroll_active, advertising;
    int bond_count, boot_bond_count, auth_error;
    esp_err_t bond_store_error;
    uint32_t enrollment_remaining_seconds, generation;
} presence_client_status_t;
esp_err_t presence_client_init(void);
esp_err_t presence_client_register_boot_held_callback(presence_client_boot_held_callback_t callback, void *context);
/* Called on a short press (under 1.5 s) of the setup button. */
esp_err_t presence_client_register_button_press_callback(presence_client_boot_held_callback_t callback, void *context);
esp_err_t presence_client_request_enroll(void);
uint32_t presence_client_ble_passkey(void);
presence_client_status_t presence_client_get_status(void);
bool presence_client_enroll_active(void);
int presence_client_bond_count(void);
bool presence_client_has_bond(void);
bool presence_client_is_connected(void);
esp_err_t presence_client_forget(const char *id);
esp_err_t presence_client_ack_retired(const uint8_t address[6]);
