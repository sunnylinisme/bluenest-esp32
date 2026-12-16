idf_component_register(
    SRCS "presence_client.c" "presence_core.c"
    INCLUDE_DIRS "include"
    REQUIRES platform_identity ble_presence_service bt nvs_flash esp_timer esp_hw_support esp_driver_gpio
)
