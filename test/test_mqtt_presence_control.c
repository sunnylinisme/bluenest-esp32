#include "mqtt_presence_control.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    const char *topic = "test/command/away_delay";
    uint32_t value = 99;
#define PARSE(text) mqtt_presence_parse_delay_command(topic, topic, strlen(topic), text, sizeof(text)-1, sizeof(text)-1, 0, false, &value)
    assert(PARSE("1") && value == 1);
    assert(PARSE("120") && value == 120);
    assert(PARSE("3600") && value == 3600);
    assert(!PARSE("0") && value == 3600);
    assert(!PARSE("3601"));
    assert(!PARSE("99999"));
    assert(!PARSE("-1"));
    assert(!PARSE("1.5"));
    assert(!PARSE("120.0"));
    assert(!PARSE(" 120"));
    assert(!PARSE("120\n"));
    assert(!PARSE("1\0x"));
    assert(!PARSE(""));
    assert(!mqtt_presence_parse_delay_command(topic, topic, strlen(topic), "60", 2, 2, 0, true, &value));
    assert(!mqtt_presence_parse_delay_command(topic, topic, strlen(topic), "60", 2, 3, 0, false, &value));
    assert(!mqtt_presence_parse_delay_command(topic, topic, strlen(topic), "60", 2, 2, 1, false, &value));
    assert(!mqtt_presence_parse_delay_command(topic, "other", 5, "60", 2, 2, 0, false, &value));
    assert(!mqtt_presence_parse_delay_command(topic, topic, strlen(topic)-1, "60", 2, 2, 0, false, &value));
    assert(!mqtt_presence_parse_delay_command(NULL, topic, strlen(topic), "60", 2, 2, 0, false, &value));
    assert(!mqtt_presence_parse_delay_command(topic, topic, strlen(topic), NULL, 2, 2, 0, false, &value));
    assert(!mqtt_presence_parse_delay_command(topic, topic, strlen(topic), "60", 2, 2, 0, false, NULL));
    puts("PASS: delay boundaries, malformed commands, exact topics, retained and fragmented rejection");
    const char *base = "test", *remove = "test/phones/001122aabbcc/command/unpair";
    char phone[13];
    assert(mqtt_presence_parse_unpair_command(base, remove, strlen(remove), "UNPAIR", 6, 6, 0, false, phone));
    assert(!strcmp(phone, "001122aabbcc"));
    assert(!mqtt_presence_parse_unpair_command(base, remove, strlen(remove), "UNPAIR", 6, 6, 0, true, phone));
    assert(!mqtt_presence_parse_unpair_command(base, remove, strlen(remove), "UNPAIR", 6, 7, 0, false, phone));
    assert(!mqtt_presence_parse_unpair_command(base, remove, strlen(remove), "UNPAIR", 6, 6, 1, false, phone));
    assert(!mqtt_presence_parse_unpair_command(base, remove, strlen(remove), "unpair", 6, 6, 0, false, phone));
    assert(!mqtt_presence_parse_unpair_command("other", remove, strlen(remove), "UNPAIR", 6, 6, 0, false, phone));
    assert(!mqtt_presence_parse_unpair_command(base, "test/phones/001122aabbcg/command/unpair", strlen(remove), "UNPAIR", 6, 6, 0, false, phone));
    assert(!mqtt_presence_parse_unpair_command(base, remove, strlen(remove)-1, "UNPAIR", 6, 6, 0, false, phone));
    puts("PASS: per-phone unpair exact ID/topic/payload, retained and fragmented rejection");
    return 0;
}
