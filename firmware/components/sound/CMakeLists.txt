file(GLOB CLIP_FILES "${CMAKE_CURRENT_LIST_DIR}/clips/*.wav")

idf_component_register(
    SRCS "sound.c" "clip.c"
    INCLUDE_DIRS "include"
    REQUIRES board_api
    PRIV_REQUIRES board esp_timer
    EMBED_FILES ${CLIP_FILES}
)
