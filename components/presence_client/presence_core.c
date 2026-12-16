#include "presence_core.h"
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(presence_identity_t) == 72, "Keep the legacy phone-record layout readable");

static bool valid_name(const char *name)
{
    if (!name) return false;
    size_t n = 0;
    bool visible = false;
    while (n <= PRESENCE_NAME_BYTES && name[n]) {
        unsigned char c = (unsigned char)name[n];
        if (c < 32 || c == 127) return false;
        if (c != ' ') visible = true;
        n++;
    }
    return n > 0 && n <= PRESENCE_NAME_BYTES && visible;
}

bool presence_config_valid(const presence_config_t *config)
{
    if (!config || config->schema != PRESENCE_CONFIG_SCHEMA ||
        config->away_delay_seconds < 1 || config->away_delay_seconds > 3600 ||
        config->retired_count > PRESENCE_MAX_PHONES ||
        (config->custom_names & ~((1U << PRESENCE_MAX_PHONES) - 1))) return false;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        if (!config->phones[i].used) continue;
        if (!valid_name(config->phones[i].name)) return false;
        for (int j = 0; j < i; ++j)
            if (config->phones[j].used && !memcmp(config->phones[i].address,
                                                 config->phones[j].address, 6)) return false;
    }
    if (config->forget_pending) {
        bool found = false;
        for (int i = 0; i < PRESENCE_MAX_PHONES; ++i)
            found |= config->phones[i].used && !memcmp(config->phones[i].address, config->forget_address, 6);
        if (!found) return false;
    }
    return true;
}

bool presence_config_decode(const void *data, size_t size, uint8_t legacy_custom,
                            bool legacy_custom_known, presence_config_t *out)
{
    if (!data || !out || size < sizeof(uint32_t)) return false;
    uint32_t schema; memcpy(&schema, data, sizeof(schema));
    presence_config_t candidate = {0};
    if (schema == PRESENCE_CONFIG_SCHEMA && size == sizeof(candidate)) {
        memcpy(&candidate, data, size);
    } else if (schema == 1 && size == 8 + 3 * sizeof(presence_identity_t)) {
        candidate.schema = PRESENCE_CONFIG_SCHEMA;
        memcpy(&candidate.away_delay_seconds, (const uint8_t *)data + 4, 4);
        memcpy(candidate.phones, (const uint8_t *)data + 8, 3 * sizeof(presence_identity_t));
        candidate.custom_names = legacy_custom_known ? legacy_custom & 7 : 0;
        if (!legacy_custom_known) for (int i = 0; i < 3; ++i) {
            char fallback[24]; snprintf(fallback, sizeof(fallback), "手機 %d", i + 1);
            if (candidate.phones[i].used && !valid_name(candidate.phones[i].name)) return false;
            if (candidate.phones[i].used && strcmp(candidate.phones[i].name, fallback))
                candidate.custom_names |= 1U << i;
        }
    } else return false;
    if (!presence_config_valid(&candidate)) return false;
    *out = candidate;
    return true;
}

bool presence_core_begin_forget(presence_core_t *core, const uint8_t address[6])
{
    if (core->config.forget_pending || core->config.retired_count >= PRESENCE_MAX_PHONES ||
        presence_core_find(core, address) < 0) return false;
    core->config.forget_pending = true;
    memcpy(core->config.forget_address, address, 6);
    core->revision++;
    return true;
}

bool presence_core_finish_forget(presence_core_t *core)
{
    if (!core->config.forget_pending) return false;
    int slot = presence_core_find(core, core->config.forget_address);
    if (slot < 0 || core->config.retired_count >= PRESENCE_MAX_PHONES) return false;
    memcpy(core->config.retired[core->config.retired_count++], core->config.forget_address, 6);
    memset(&core->config.phones[slot], 0, sizeof(core->config.phones[slot]));
    memset(&core->links[slot], 0, sizeof(core->links[slot]));
    core->config.custom_names &= ~(1U << slot);
    presence_core_cancel_forget(core);
    return true;
}

void presence_core_cancel_forget(presence_core_t *core)
{
    core->config.forget_pending = false;
    memset(core->config.forget_address, 0, 6);
    core->revision++;
}

bool presence_core_ack_retired(presence_core_t *core, const uint8_t address[6])
{
    for (unsigned i = 0; i < core->config.retired_count; ++i) {
        if (memcmp(core->config.retired[i], address, 6)) continue;
        if (i + 1 < core->config.retired_count)
            memmove(core->config.retired[i], core->config.retired[i + 1],
                    (core->config.retired_count - i - 1) * 6);
        memset(core->config.retired[--core->config.retired_count], 0, 6);
        core->revision++;
        return true;
    }
    return false;
}

void presence_core_init(presence_core_t *core, const presence_config_t *config, uint64_t now)
{
    memset(core, 0, sizeof(*core));
    if (presence_config_valid(config)) core->config = *config;
    else {
        core->config.schema = PRESENCE_CONFIG_SCHEMA;
        core->config.away_delay_seconds = 120;
    }
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i)
        core->links[i].away_deadline_ms = now + core->config.away_delay_seconds * 1000ULL;
    core->revision = 1;
}

int presence_core_find(const presence_core_t *core, const uint8_t address[6])
{
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i)
        if (core->config.phones[i].used && !memcmp(core->config.phones[i].address, address, 6)) return i;
    return -1;
}

int presence_core_add(presence_core_t *core, const uint8_t address[6], uint64_t now)
{
    int slot = presence_core_find(core, address);
    if (slot >= 0) return slot;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        if (core->config.phones[i].used) continue;
        presence_identity_t *phone = &core->config.phones[i];
        memset(phone, 0, sizeof(*phone));
        phone->used = true;
        memcpy(phone->address, address, 6);
        snprintf(phone->name, sizeof(phone->name), "手機 %d", i + 1);
        core->links[i] = (presence_link_t){.away_deadline_ms = now + core->config.away_delay_seconds * 1000ULL};
        core->revision++;
        return i;
    }
    return -1;
}

bool presence_core_rename(presence_core_t *core, int slot, const char *name)
{
    if (slot < 0 || slot >= PRESENCE_MAX_PHONES || !core->config.phones[slot].used || !valid_name(name)) return false;
    if (!strcmp(core->config.phones[slot].name, name)) return true;
    strcpy(core->config.phones[slot].name, name);
    core->revision++;
    return true;
}

bool presence_core_apply_peer_name(presence_core_t *core, int slot,
                                   const uint8_t *name, size_t length, bool custom_name)
{
    if (custom_name || !name || !length) return false;
    size_t n = 0;
    while (n < length && n < PRESENCE_NAME_BYTES) {
        uint8_t c = name[n];
        size_t width = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 :
                       c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (!width || c < 32 || c == 127 || n + width > length) return false;
        if (n + width > PRESENCE_NAME_BYTES) break;
        for (size_t j = 1; j < width; ++j)
            if ((name[n + j] & 0xc0) != 0x80) return false;
        if ((c == 0xe0 && name[n + 1] < 0xa0) ||
            (c == 0xed && name[n + 1] >= 0xa0) ||
            (c == 0xf0 && name[n + 1] < 0x90) ||
            (c == 0xf4 && name[n + 1] >= 0x90)) return false;
        n += width;
    }
    char text[PRESENCE_NAME_BYTES + 1];
    memcpy(text, name, n);
    text[n] = '\0';
    return presence_core_rename(core, slot, text);
}

bool presence_core_set_delay(presence_core_t *core, uint32_t seconds, uint64_t now)
{
    if (seconds < 1 || seconds > 3600) return false;
    core->config.away_delay_seconds = seconds;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i)
        if (!core->links[i].connected) core->links[i].away_deadline_ms = now + seconds * 1000ULL;
    core->revision++;
    return true;
}

bool presence_core_connect(presence_core_t *core, const uint8_t address[6], uint16_t conn_id)
{
    int i = presence_core_find(core, address);
    if (i < 0) return false;
    core->links[i] = (presence_link_t){.connected = true, .home = true, .known = true, .conn_id = conn_id};
    core->revision++;
    return true;
}

bool presence_core_disconnect(presence_core_t *core, const uint8_t address[6], uint16_t conn_id, uint64_t now)
{
    int i = presence_core_find(core, address);
    if (i < 0 || !core->links[i].connected || core->links[i].conn_id != conn_id) return false;
    core->links[i].connected = false;
    core->links[i].away_deadline_ms = now + core->config.away_delay_seconds * 1000ULL;
    core->revision++;
    return true;
}

bool presence_core_tick(presence_core_t *core, uint64_t now)
{
    bool changed = false;
    for (int i = 0; i < PRESENCE_MAX_PHONES; ++i) {
        presence_link_t *link = &core->links[i];
        if (core->config.phones[i].used && !link->connected &&
            link->away_deadline_ms && now >= link->away_deadline_ms && (!link->known || link->home)) {
            link->known = true;
            link->home = false;
            changed = true;
        }
    }
    if (changed) core->revision++;
    return changed;
}

void presence_phone_id(const uint8_t address[6], char out[13])
{
    snprintf(out, 13, "%02x%02x%02x%02x%02x%02x", address[0], address[1],
             address[2], address[3], address[4], address[5]);
}
