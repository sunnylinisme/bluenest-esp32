#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef void (*presence_server_link_callback_t)(bool connected, uint16_t conn_id,
                                               const uint8_t address[6]);
void presence_server_set_link_callback(presence_server_link_callback_t callback);
esp_err_t presence_server_init(void);
bool presence_server_is_ready(void);
void presence_server_invalidate_cache(const uint8_t address[6]);
