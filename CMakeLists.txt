##
# @file CMakeLists.txt
# @brief Cylinder WS2812 LED strip animation app
##

set(APP_PATH ${CMAKE_CURRENT_LIST_DIR})
get_filename_component(APP_NAME ${APP_PATH} NAME)

aux_source_directory(${APP_PATH}/src APP_SRCS)

add_library(${EXAMPLE_LIB})

target_sources(${EXAMPLE_LIB}
    PRIVATE
        ${APP_SRCS}
)

target_include_directories(${EXAMPLE_LIB}
    PRIVATE
        ${APP_PATH}/src
        ${CMAKE_CURRENT_LIST_DIR}/../../../platform/T5AI/t5_os/ap/components/bk_bluetooth/include/private
)
