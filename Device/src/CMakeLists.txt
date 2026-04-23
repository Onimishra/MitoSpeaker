# Main component registration. Source files are globbed recursively from src/
# (actors live in src/<name>/), and the project's public headers live in
# include/ at the repo root of Device/.
#
# Static web-UI blobs (Device/webui/*) are embedded with
# target_add_binary_data() (ESP-IDF's underlying primitive for this; same
# path used by esp-tls's x509_crt_bundle which we know works under the
# PlatformIO+IDF build). We tried both CMake's EMBED_FILES directive and
# PlatformIO's board_build.embed_files first — the former produces a
# doubled build path, the latter generates .S files but never links them
# under the espidf framework. target_add_binary_data sidesteps both.

file(GLOB_RECURSE app_sources ${CMAKE_SOURCE_DIR}/src/*.c)

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "../include"
    REQUIRES driver led_strip freertos log fatfs sdmmc vfs json button knob rc522 esp_event esp_driver_i2s nvs_flash
             esp_wifi esp_http_server esp_netif
)

# Embed the three web-UI assets into the firmware.
#
# We can't use IDF's `target_add_binary_data()` or the `EMBED_FILES`
# directive directly: both register an `add_custom_command` that runs at
# CMake *build* time, but PlatformIO never drives CMake's build phase —
# it reads CMake's `project_description.json` and then runs its own
# SCons build, so build-time CMake commands are skipped and the
# generated .S files are never produced. x509_crt_bundle works only
# because it's generated at CMake *configure* time.
#
# We imitate that pattern: invoke IDF's `data_file_embed_asm.cmake` via
# `execute_process` during configure so the .S files exist on disk
# before SCons reads the source list. The IDF script emits
# `_binary_<name>_start` / `_binary_<name>_end` symbols — exactly what
# webui.c's externs expect. `BINARY` keeps the blob byte-exact (no NUL
# terminator added); we rely on `_end - _start` in webui.c, not on the
# blob being a C string.
set(WEBUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../webui")
set(_webui_embed_script "$ENV{IDF_PATH}/tools/cmake/scripts/data_file_embed_asm.cmake")
foreach(_blob index.html style.css app.js)
    set(_data_file "${WEBUI_DIR}/${_blob}")
    set(_asm_file  "${CMAKE_BINARY_DIR}/${_blob}.S")
    execute_process(
        COMMAND ${CMAKE_COMMAND}
                -D "DATA_FILE=${_data_file}"
                -D "SOURCE_FILE=${_asm_file}"
                -D "FILE_TYPE=BINARY"
                -P "${_webui_embed_script}"
        RESULT_VARIABLE _webui_embed_rc
    )
    if(NOT _webui_embed_rc EQUAL 0)
        message(FATAL_ERROR "Failed to embed ${_blob} (rc=${_webui_embed_rc})")
    endif()
    # Attach the generated .S to this component so SCons/ld pick it up.
    target_sources(${COMPONENT_LIB} PRIVATE "${_asm_file}")
endforeach()
