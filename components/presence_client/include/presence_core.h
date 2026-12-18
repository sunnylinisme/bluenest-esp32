#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Storage slots: fixed by the NVS schema-2 blob layout, do not change. */
#define PRESENCE_MAX_PHONES 5
/* Phones that may actually be enrolled/connected (heap-bound on ESP32). */
#define PRESENCE_PHONE_LIMIT 5
#define PRESENCE_NAME_BYTES 64
#define PRESENCE_CONFIG_SCHEMA 2

typedef struct {
    bool used;
    uint8_t address[6];
    char name[PRESENCE_NAME_BYTES + 1];
} presence_identity_t;

typedef struct {
    uint32_t schema;
    uint32_t away_delay_seconds;
    uint8_t custom_names;
    bool forget_pending;
    uint8_t forget_address[6];
    presence_identity_t phones[PRESENCE_MAX_PHONES];
    uint8_t retired[PRESENCE_MAX_PHONES][6];
    uint8_t retired_count;
} presence_config_t;

typedef struct {
    bool connected;
    bool home;
    bool known;
    uint16_t conn_id;
    uint64_t away_deadline_ms;
} presence_link_t;

typedef struct {
    presence_config_t config;
    presence_link_t links[PRESENCE_MAX_PHONES];
    uint32_t revision;
} presence_core_t;

void presence_core_init(presence_core_t *core, const presence_config_t *config, uint64_t now);
bool presence_config_valid(const presence_config_t *config);
bool presence_config_decode(const void *data, size_t size, uint8_t legacy_custom,
                            bool legacy_custom_known, presence_config_t *out);
bool presence_core_begin_forget(presence_core_t *core, const uint8_t address[6]);
bool presence_core_finish_forget(presence_core_t *core);
void presence_core_cancel_forget(presence_core_t *core);
bool presence_core_ack_retired(presence_core_t *core, const uint8_t address[6]);
int presence_core_find(const presence_core_t *core, const uint8_t address[6]);
int presence_core_add(presence_core_t *core, const uint8_t address[6], uint64_t now);
bool presence_core_rename(presence_core_t *core, int slot, const char *name);
bool presence_core_apply_peer_name(presence_core_t *core, int slot,
                                   const uint8_t *name, size_t length, bool custom_name);
bool presence_core_set_delay(presence_core_t *core, uint32_t seconds, uint64_t now);
bool presence_core_connect(presence_core_t *core, const uint8_t address[6], uint16_t conn_id);
bool presence_core_disconnect(presence_core_t *core, const uint8_t address[6], uint16_t conn_id, uint64_t now);
bool presence_core_tick(presence_core_t *core, uint64_t now);
void presence_phone_id(const uint8_t address[6], char out[13]);
