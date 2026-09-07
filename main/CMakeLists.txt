idf_component_register(
    SRCS
        "app_main.cpp"
        "s8_uart.c"
        "web_ui.cpp"
    INCLUDE_DIRS
        "."
)

set_property(TARGET ${COMPONENT_LIB} PROPERTY CXX_STANDARD 17)
target_compile_options(${COMPONENT_LIB} PRIVATE "-DCHIP_HAVE_CONFIG_H")

# The web UI is served straight out of flash, pre-compressed: the ESP32-C3 has no
# room to gzip on the fly, and this way the page costs a quarter of its source size.
#
# CMake's COMMAND does not run a shell, so there is no `>` to redirect gzip's
# stdout -- copy the file into the build directory and compress it in place
# instead. `-n` drops the timestamp so the output is reproducible.
set(WWW_SRC "${CMAKE_CURRENT_SOURCE_DIR}/www/index.html")
set(WWW_GZ "${CMAKE_CURRENT_BINARY_DIR}/index.html.gz")

add_custom_command(
    OUTPUT "${WWW_GZ}"
    COMMAND ${CMAKE_COMMAND} -E copy "${WWW_SRC}" "${CMAKE_CURRENT_BINARY_DIR}/index.html"
    COMMAND gzip -9 -n -f "${CMAKE_CURRENT_BINARY_DIR}/index.html"
    DEPENDS "${WWW_SRC}"
    COMMENT "Compressing the web UI"
    VERBATIM
)
add_custom_target(www_gz DEPENDS "${WWW_GZ}")
add_dependencies(${COMPONENT_LIB} www_gz)

# Exposed to web_ui.cpp as _binary_index_html_gz_start / _end.
target_add_binary_data(${COMPONENT_LIB} "${WWW_GZ}" BINARY)
