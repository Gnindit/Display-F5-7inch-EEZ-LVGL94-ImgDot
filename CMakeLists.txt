cmake_minimum_required(VERSION 3.16.0)

# The copied Waveshare IO-expander library uses legacy I2C and is unused on GUITION.
set(EXCLUDE_COMPONENTS ESP32_IO_Expander)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(guition_jc1060f570c)
