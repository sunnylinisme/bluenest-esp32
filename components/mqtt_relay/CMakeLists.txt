idf_component_register(
    SRCS "mqtt_relay.c" "mqtt_presence_control.c"
    INCLUDE_DIRS "include"
    REQUIRES fw_update presence_client platform_identity provision_store espressif__mqtt espressif__cjson freertos esp_timer
)
