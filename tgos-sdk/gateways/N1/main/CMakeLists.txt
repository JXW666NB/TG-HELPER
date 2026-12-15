idf_component_register(
    SRCS "n1_main.c" "n1_ui.c" "ssd1306.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_netif esp_event esp_http_server nvs_flash driver mbedtls esp_timer
    PRIV_REQUIRES json
)
