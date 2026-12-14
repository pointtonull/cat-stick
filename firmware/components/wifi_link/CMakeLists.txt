idf_component_register(
    SRCS "wifi_link.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_event esp_netif esp_timer esp_wifi nvs_flash
)
