# Main component registration. Source files are globbed recursively from src/
# (actors live in src/<name>/), and the project's public headers live in
# include/ at the repo root of Device/.

file(GLOB_RECURSE app_sources ${CMAKE_SOURCE_DIR}/src/*.c)

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "../include"
    REQUIRES driver led_strip freertos log fatfs sdmmc vfs json button knob rc522 esp_event esp_driver_i2s nvs_flash
)
