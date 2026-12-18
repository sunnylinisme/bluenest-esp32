idf_component_register(
    SRCS "fw_update.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client esp_https_ota app_update esp_app_format mbedtls espressif__cjson freertos
)
