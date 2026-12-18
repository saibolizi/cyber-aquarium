idf_component_register(SRCS "app_game_runtime.c" "aquarium.c" "butterfly.c" "icefish.c" "tap_probe.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES examples_common
    PRIV_REQUIRES app_game raylib-lite-engine esp_driver_gpio esp_timer nvs_flash)
target_compile_definitions(${COMPONENT_LIB} PRIVATE RAYLIB_LITE_GAME_NATIVE=1)
