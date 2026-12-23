cmake_minimum_required(VERSION 3.16)

set(MINIMAL_BUILD ON)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Let every phone run SMP at once (NimBLE default is 1).
idf_build_set_property(COMPILE_DEFINITIONS "MYNEWT_VAL_BLE_SM_MAX_PROCS=5" APPEND)
set(PROJECT_VER "0.7.5")
project(ios_ancs_capture_c6)
