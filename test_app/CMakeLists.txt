# Checks NextIoT for ESP-IDF on a board: the protocol rules and the flash
# settings, without a network ("IDF TESTS: <n> passed, <m> failed"). CI only
# builds it; flash it to run it.
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "../nextiot")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(nextiot_test_app)
