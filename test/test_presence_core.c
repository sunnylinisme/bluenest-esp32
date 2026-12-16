#include "presence_core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    const uint8_t a[6] = {1,2,3,4,5,6}, b[6] = {6,5,4,3,2,1};
    presence_core_t core;
    presence_core_init(&core, NULL, 0);
    assert(presence_core_add(&core, a, 0) == 0);
    assert(presence_core_add(&core, a, 0) == 0);
    assert(presence_core_add(&core, b, 0) == 1);
    const char *peer_name = "原始 iPhone 名稱";
    assert(presence_core_apply_peer_name(&core, 0, (const uint8_t *)peer_name, strlen(peer_name), false));
    assert(!strcmp(core.config.phones[0].name, peer_name));
    assert(!presence_core_apply_peer_name(&core, 0, (const uint8_t *)"overwrite", 9, true));
    assert(!strcmp(core.config.phones[0].name, peer_name));
    const uint8_t malformed[] = {0xf0, 0x80, 0x80, 0x80};
    assert(!presence_core_apply_peer_name(&core, 0, malformed, sizeof(malformed), false));
    const uint8_t embedded_nul[] = {'a', 0, 'b'};
    assert(!presence_core_apply_peer_name(&core, 0, embedded_nul, sizeof(embedded_nul), false));
    uint8_t long_name[68];
    memset(long_name, 'a', 63);
    memcpy(long_name + 63, "手機", 5);
    assert(presence_core_apply_peer_name(&core, 0, long_name, sizeof(long_name), false));
    assert(strlen(core.config.phones[0].name) == 63);
    assert(presence_core_rename(&core, 0, "我的 iPhone"));
    assert(presence_core_rename(&core, 1, "家人的手機"));
    assert(!presence_core_rename(&core, 0, ""));
    assert(!presence_core_rename(&core, 0, "bad\nname"));
    assert(presence_core_connect(&core, a, 10));
    assert(presence_core_connect(&core, b, 11));
    assert(core.links[0].home && core.links[1].home);
    assert(!presence_core_disconnect(&core, a, 9, 1000));
    assert(presence_core_disconnect(&core, a, 10, 1000));
    assert(!core.links[0].connected && core.links[0].home);
    presence_core_tick(&core, 120999);
    assert(core.links[0].home && core.links[1].connected);
    assert(presence_core_tick(&core, 121000));
    assert(!core.links[0].home && core.links[1].home);
    assert(presence_core_connect(&core, a, 12));
    assert(core.links[0].home);
    assert(presence_core_disconnect(&core, a, 12, 200000));
    assert(presence_core_connect(&core, a, 13));
    presence_core_tick(&core, 400000);
    assert(core.links[0].home && core.links[0].connected);
    char id_before[13], id_after[13];
    presence_phone_id(a, id_before);
    assert(presence_core_rename(&core, 0, "新的名稱"));
    presence_phone_id(a, id_after);
    assert(strcmp(id_before, id_after) == 0);
    presence_config_t saved = core.config;
    presence_core_init(&core, &saved, 0);
    assert(strcmp(core.config.phones[0].name, "新的名稱") == 0);
    assert(!core.links[0].known && !core.links[1].known);
    presence_core_tick(&core, 119999);
    assert(!core.links[0].known);
    presence_core_tick(&core, 120000);
    assert(core.links[0].known && !core.links[0].home);
    assert(presence_core_connect(&core, b, 20));
    assert(presence_core_set_delay(&core, 30, 130000));
    assert(!presence_core_set_delay(&core, 0, 130000));
    assert(!presence_core_set_delay(&core, 3601, 130000));
    uint8_t c[6] = {3,3,3,3,3,3}, d[6] = {4,4,4,4,4,4};
    assert(presence_core_add(&core, c, 0) == 2);
    assert(presence_core_add(&core, d, 0) == 3);
    uint8_t e[6] = {5,5,5,5,5,5}, f[6] = {7,7,7,7,7,7};
    assert(presence_core_add(&core, e, 0) == 4);
    assert(presence_core_add(&core, f, 0) == -1);
    assert(core.links[1].connected);
    saved = core.config;
    saved.phones[2] = saved.phones[0];
    assert(!presence_config_valid(&saved));
    puts("PASS: independent phones, delayed departure, reconnect, stale disconnect, stable names, reboot, capacity, peer names, custom override and UTF-8 limits");
    return 0;
}
