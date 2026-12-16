#include "mqtt_presence_control.h"
#include <string.h>

bool mqtt_presence_parse_unpair_command(const char *base_topic,
    const char *topic, size_t topic_len, const char *payload, size_t payload_len,
    size_t total_payload_len, size_t offset, bool retained, char phone_id[13])
{
    static const char prefix[] = "/phones/", suffix[] = "/command/unpair";
    if (!base_topic || !topic || !payload || !phone_id || retained || offset ||
        payload_len != 6 || total_payload_len != 6 || memcmp(payload, "UNPAIR", 6)) return false;
    size_t base = strlen(base_topic), head = base + sizeof(prefix) - 1;
    if (topic_len != head + 12 + sizeof(suffix) - 1 || memcmp(topic, base_topic, base) ||
        memcmp(topic + base, prefix, sizeof(prefix) - 1) ||
        memcmp(topic + head + 12, suffix, sizeof(suffix) - 1)) return false;
    for (size_t i = 0; i < 12; ++i) {
        char c = topic[head + i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    memcpy(phone_id, topic + head, 12); phone_id[12] = '\0';
    return true;
}

bool mqtt_presence_parse_delay_command(const char *expected_topic,
    const char *topic, size_t topic_len, const char *payload, size_t payload_len,
    size_t total_payload_len, size_t offset, bool retained, uint32_t *seconds)
{
    if (!expected_topic || !topic || !payload || !seconds || retained || offset ||
        !payload_len || payload_len > 4 || total_payload_len != payload_len ||
        strlen(expected_topic) != topic_len || memcmp(expected_topic, topic, topic_len)) return false;
    uint32_t value = 0;
    for (size_t i = 0; i < payload_len; ++i) {
        if (payload[i] < '0' || payload[i] > '9') return false;
        value = value * 10 + (uint32_t)(payload[i] - '0');
    }
    if (value < 1 || value > 3600) return false;
    *seconds = value;
    return true;
}
