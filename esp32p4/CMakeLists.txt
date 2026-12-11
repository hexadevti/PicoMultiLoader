# PicoMultiLoader - ESP32-P4 build
cmake_minimum_required(VERSION 3.16)

# The firmware image's version (esp_app_desc), from VERSION at the top of the repository
file(STRINGS ${CMAKE_CURRENT_LIST_DIR}/../VERSION PROJECT_VER LIMIT_COUNT 1)
string(STRIP "${PROJECT_VER}" PROJECT_VER)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(picomultiloader)
