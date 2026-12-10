cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/espaudiocore"
    "${CMAKE_CURRENT_LIST_DIR}/components"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(fake_pod_nano_remix)

string(TIMESTAMP BUILD_START_TIMESTAMP "%s" UTC)

idf_build_get_property(elf EXECUTABLE)

add_custom_command(
    TARGET ${elf} POST_BUILD
    COMMAND ${PYTHON} -c "import time; elapsed = time.time() - ${BUILD_START_TIMESTAMP}; print(f'\\n================ Build finished in {elapsed:.2f} seconds ================\\n')"
    COMMENT "Reporting total build time"
    VERBATIM
)
