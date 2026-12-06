idf_component_register(
    SRCS "sound.c"
    INCLUDE_DIRS "include"
    REQUIRES board_api
    PRIV_REQUIRES board esp_timer
)
