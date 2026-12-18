#pragma once
#include <stdbool.h>
#include "esp_err.h"

/* Checks the published BlueNest manifest for a newer release and installs it
   over HTTPS on request (Home Assistant update entity). */

typedef struct {
    char installed[32];
    char latest[32];      /* empty until the first successful check */
    bool in_progress;
    int percent;          /* -1 when unknown */
} fw_update_state_t;

typedef void (*fw_update_changed_cb_t)(void);

esp_err_t fw_update_start(fw_update_changed_cb_t on_change);
void fw_update_get(fw_update_state_t *out);
esp_err_t fw_update_install(void);
