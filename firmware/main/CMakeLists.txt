idf_component_register(
    SRCS "main.c" "settings.c"
    INCLUDE_DIRS "."
    REQUIRES app_update board voice_ble audio_pipeline button esp_driver_gpio esp_pm esp_timer cjson nvs_flash sound store wifi_link
)
