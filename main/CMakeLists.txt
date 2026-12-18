idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES
        presence_client
        efuse
        esp_app_format
        esp_system
        mqtt_relay
        fw_update
        nvs_flash
        portal_http
        platform_identity
        provision_store
        provisioning
)
