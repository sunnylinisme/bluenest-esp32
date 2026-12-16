#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t hid_server_init(void);
bool hid_server_is_ready(void);
typedef void (*hid_server_link_callback_t)(bool connected, uint16_t conn_id, const uint8_t address[6]);
void hid_server_set_link_callback(hid_server_link_callback_t callback);

void hid_server_invalidate_cache(const uint8_t address[6]);
