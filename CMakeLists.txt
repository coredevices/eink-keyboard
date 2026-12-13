cmake_minimum_required(VERSION 3.22)

set(IDF_TARGET "esp32s3" CACHE STRING "Target chip: esp32s3 (Waveshare 1.54) or esp32 (Watchy v1.0)")
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/components/esp32-ws154/components")
if(IDF_TARGET STREQUAL "esp32")
    set(COMPONENTS main)
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(inkboy)
