# ESP-IDF project file: this is what `idf.py` reads (it is not part of the root/host CMake build).
cmake_minimum_required(VERSION 3.22)

# Pull in the repo's shared/ directory as an extra component (headers shared with the host, e.g. protocol.hpp)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../shared")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bitstream_firmware)
