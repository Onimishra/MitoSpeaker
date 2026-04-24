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
# Three kinds of embedded blobs:
#   1. Captive-portal landing page (webui/index.html) + its CSS/JS — shown
#      in the OS's captive modal right after the user joins the AP.
#      Inline, tiny, self-contained per the 7b notes.
#   2. Built Phase-9 management SPA (webui-src/dist/manage.html) — the
#      full React app served at /manage, produced by `npm run build` in
#      Device/webui-src/. See Device/webui-src/README.md.
#
# The SPA is an optional build product — on a fresh checkout it doesn't
# exist until someone runs the build. We fall back to a tiny stub file
# so the firmware still compiles; serving /manage from the stub shows
# a helpful "run npm build" message instead of a link error.

set(WEBUI_DIR     "${CMAKE_CURRENT_SOURCE_DIR}/../webui")
set(WEBUI_SPA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../webui-src/dist")
set(_webui_embed_script "$ENV{IDF_PATH}/tools/cmake/scripts/data_file_embed_asm.cmake")

# Make CMake aware of the embedded source files so a change to any of
# them triggers a reconfigure (which re-runs the execute_process calls
# below and regenerates the .S blobs). Without this, the generated
# `.S` files are only produced on the first configure; subsequent
# `pio run` invocations silently reuse them even if the source files
# have changed. Bit me once (Apr 2026) when the management SPA was
# rebuilt but the firmware still embedded the previous bundle.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${WEBUI_DIR}/index.html"
    "${WEBUI_DIR}/style.css"
    "${WEBUI_DIR}/app.js"
    "${WEBUI_SPA_DIR}/manage.html"
    "${CMAKE_CURRENT_SOURCE_DIR}/../webui-src/manage-stub.html"
)

# Captive-portal static assets.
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
    target_sources(${COMPONENT_LIB} PRIVATE "${_asm_file}")
endforeach()

# Management SPA — pick the real build if it exists, else a small stub
# that tells the user to run `npm run build`. The stub file lives in
# webui-src/ itself so we don't depend on build output existing.
set(_manage_source "${WEBUI_SPA_DIR}/manage.html")
if(NOT EXISTS "${_manage_source}")
    set(_manage_source "${CMAKE_CURRENT_SOURCE_DIR}/../webui-src/manage-stub.html")
    message(STATUS "webui-src/dist/manage.html not found — embedding stub. "
                   "Run `npm install && npm run build` in Device/webui-src/ "
                   "to build the real management SPA.")
endif()
set(_manage_asm "${CMAKE_BINARY_DIR}/manage.html.S")
execute_process(
    COMMAND ${CMAKE_COMMAND}
            -D "DATA_FILE=${_manage_source}"
            -D "SOURCE_FILE=${_manage_asm}"
            -D "FILE_TYPE=BINARY"
            -P "${_webui_embed_script}"
    RESULT_VARIABLE _manage_embed_rc
)
if(NOT _manage_embed_rc EQUAL 0)
    message(FATAL_ERROR "Failed to embed manage.html (rc=${_manage_embed_rc})")
endif()
target_sources(${COMPONENT_LIB} PRIVATE "${_manage_asm}")
