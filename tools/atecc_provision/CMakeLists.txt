cmake_minimum_required(VERSION 3.16)

# Standalone provisioning firmware for the ATECC608B. It shares the same
# esp-cryptoauthlib submodule as the main firmware.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../firmware/components/esp-cryptoauthlib")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(atecc_provision)
