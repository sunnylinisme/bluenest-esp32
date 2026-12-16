#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool mqtt_presence_parse_delay_command(const char *expected_topic,
    const char *topic, size_t topic_len, const char *payload, size_t payload_len,
    size_t total_payload_len, size_t offset, bool retained, uint32_t *seconds);
bool mqtt_presence_parse_unpair_command(const char *base_topic,
    const char *topic, size_t topic_len, const char *payload, size_t payload_len,
    size_t total_payload_len, size_t offset, bool retained, char phone_id[13]);
