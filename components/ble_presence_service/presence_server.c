#include "presence_server.h"
#include "hid_server.h"

/* Restore the original composite HID connection profile without notification processing. */
void presence_server_set_link_callback(presence_server_link_callback_t callback) { hid_server_set_link_callback(callback); }
bool presence_server_is_ready(void) { return hid_server_is_ready(); }
void presence_server_invalidate_cache(const uint8_t address[6]) { hid_server_invalidate_cache(address); }
esp_err_t presence_server_init(void) { return hid_server_init(); }
