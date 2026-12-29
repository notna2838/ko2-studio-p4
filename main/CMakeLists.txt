idf_component_register(
    SRCS
        "main.c"
        "lcd7b_lvgl.c"
        "app_manager.c"
        "apps/app_vj_clips.c"
        "apps/app_fuzzy_techno.c"
        "apps/app_photo_frame.c"
        "apps/app_wave_sim.c"
        "apps/app_jellyfin.c"
        "apps/app_board_setup.c"
    INCLUDE_DIRS "." "apps"
    REQUIRES lcd7b lvgl__lvgl esp_lvgl_adapter spi_flash esp_psram esp_hw_support heap
)

idf_component_get_property(LVGL_LIB lvgl__lvgl COMPONENT_LIB)
target_compile_options(
    ${LVGL_LIB}
    PRIVATE
        -DLV_LVGL_H_INCLUDE_SIMPLE
)
