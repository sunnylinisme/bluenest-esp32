#include "presence_core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t schema, away_delay_seconds;
    presence_identity_t phones[3];
} legacy_config_t;
_Static_assert(sizeof(legacy_config_t) == 224, "Original three-phone format must stay readable");

int main(void)
{
    legacy_config_t old = {.schema = 1, .away_delay_seconds = 75};
    for (unsigned i = 0; i < 3; ++i) {
        old.phones[i].used = true;
        memset(old.phones[i].address, (int)i + 1, 6);
        snprintf(old.phones[i].name, sizeof(old.phones[i].name), "手機 %u", i + 1);
    }
    strcpy(old.phones[0].name, "我的手機");
    strcpy(old.phones[2].name, "家人的手機");
    presence_config_t migrated;
    assert(presence_config_decode(&old, sizeof(old), 1, true, &migrated));
    assert(migrated.schema == 2 && migrated.away_delay_seconds == 75);
    assert(migrated.custom_names == 1);
    assert(!memcmp(migrated.phones, old.phones, sizeof(old.phones)));
    assert(!migrated.phones[3].used && !migrated.phones[4].used);
    assert(presence_config_decode(&old, sizeof(old), 0, false, &migrated));
    assert(migrated.custom_names == 5);
    assert(!presence_config_decode(&old, sizeof(old)-1, 1, true, &migrated));
    old.schema = 99;
    assert(!presence_config_decode(&old, sizeof(old), 1, true, &migrated));
    old.schema = 1;
    assert(presence_config_decode(&old, sizeof(old), 5, true, &migrated));
    presence_core_t core;
    presence_core_init(&core, &migrated, 1000);
    const uint8_t d[6] = {4,4,4,4,4,4}, e[6] = {5,5,5,5,5,5}, unknown[6] = {9,9,9,9,9,9};
    assert(presence_core_add(&core, d, 1000) == 3);
    assert(presence_core_add(&core, e, 1000) == 4);
    assert(presence_core_add(&core, unknown, 1000) == -1);
    assert(!presence_core_begin_forget(&core, unknown));
    assert(presence_core_connect(&core, old.phones[1].address, 22));
    assert(presence_core_begin_forget(&core, old.phones[0].address));
    assert(!presence_core_begin_forget(&core, old.phones[1].address));
    assert(core.links[1].connected);
    presence_config_t intent = core.config;
    assert(presence_config_valid(&intent));
    presence_config_t restored;
    assert(presence_config_decode(&intent, sizeof(intent), 0, false, &restored));
    /* Resume a persisted removal after power loss, with only that phone removed. */
    presence_core_init(&core, &restored, 0);
    assert(core.config.forget_pending);
    assert(presence_core_finish_forget(&core));
    assert(!core.config.phones[0].used && core.config.custom_names == 4);
    assert(!memcmp(core.config.phones + 1, migrated.phones + 1, 2 * sizeof(presence_identity_t)));
    assert(!memcmp(core.config.phones[3].address, d, 6));
    assert(!memcmp(core.config.phones[4].address, e, 6));
    assert(core.config.retired_count == 1 && !core.config.forget_pending);
    restored = core.config;
    presence_core_init(&core, &restored, 0);
    assert(core.config.retired_count == 1);
    assert(!presence_core_ack_retired(&core, unknown));
    assert(presence_core_ack_retired(&core, old.phones[0].address));
    assert(core.config.retired_count == 0);
    assert(presence_core_add(&core, unknown, 0) == 0);
    assert(presence_core_begin_forget(&core, d));
    presence_core_cancel_forget(&core);
    assert(!core.config.forget_pending && core.config.phones[3].used);
    assert(!presence_core_finish_forget(&core));
    core.config.retired_count = 5;
    assert(!presence_core_begin_forget(&core, d));
    core.config.retired_count = 6;
    assert(!presence_config_valid(&core.config));
    puts("PASS: three-to-five migration, names/flags/delay, five slots, single-phone removal, crash intent and cleanup retry");
    return 0;
}
