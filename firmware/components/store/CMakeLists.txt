idf_component_register(
    SRCS "store.c" "store_core.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_partition esp_timer mbedtls nvs_flash
)
