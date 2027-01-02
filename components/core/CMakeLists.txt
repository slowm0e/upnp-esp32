# The settings page is compiled in as a string.
set(page_c "${CMAKE_CURRENT_BINARY_DIR}/settings_page.c")

idf_component_register(
    SRCS util.c config.c stream_url.c http_client.c flac.c fetch.c decode.c loudness.c player.c desc.c soap.c gena.c discovery.c app.c improv.c ${page_c}
    INCLUDE_DIRS include
    PRIV_INCLUDE_DIRS ../minimp3
    REQUIRES lwip pthread)

idf_build_get_property(python PYTHON)
add_custom_command(OUTPUT ${page_c}
    COMMAND ${python} ${CMAKE_CURRENT_SOURCE_DIR}/embed.py ${CMAKE_CURRENT_SOURCE_DIR}/settings.html ${page_c}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/embed.py ${CMAKE_CURRENT_SOURCE_DIR}/settings.html
    VERBATIM)

# The decoder has to keep up with the music whatever the rest is built with.
set_source_files_properties(player.c decode.c flac.c loudness.c PROPERTIES COMPILE_OPTIONS "-O2;-Wno-error;-Wno-unused-function")
target_compile_definitions(${COMPONENT_LIB} PRIVATE _GNU_SOURCE)
