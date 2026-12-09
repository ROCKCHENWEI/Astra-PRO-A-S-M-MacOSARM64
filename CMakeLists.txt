# [INPUT]: C++17 SDK 源码、ARM64 libusb 和 macOS 框架。
# [OUTPUT]: libastra_capture.dylib 与 astra-capture。
# [POS]: Astra macOS 的独立构建入口。
# [PROTOCOL]: Update this header on change, then check AGENTS.md
cmake_minimum_required(VERSION 3.20)
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "Target architecture")
project(AstraCapture LANGUAGES CXX OBJCXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 17)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)

find_path(LIBUSB_INCLUDE_DIR libusb.h PATH_SUFFIXES libusb-1.0 REQUIRED)
find_library(LIBUSB_LIBRARY NAMES usb-1.0 REQUIRED)
foreach(framework IOKit CoreFoundation Security Foundation AVFoundation CoreMedia CoreVideo CoreGraphics ImageIO)
    find_library(${framework}_FRAMEWORK ${framework} REQUIRED)
endforeach()

add_library(astra_capture SHARED astra.cpp color.mm)
target_include_directories(astra_capture PRIVATE "${LIBUSB_INCLUDE_DIR}")
target_compile_options(astra_capture PRIVATE -Wall -Wextra "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
target_link_libraries(astra_capture PRIVATE "${LIBUSB_LIBRARY}" "${IOKit_FRAMEWORK}"
    "${CoreFoundation_FRAMEWORK}" "${Security_FRAMEWORK}" "${Foundation_FRAMEWORK}"
    "${AVFoundation_FRAMEWORK}" "${CoreMedia_FRAMEWORK}" "${CoreVideo_FRAMEWORK}")

add_executable(astra-capture capture.mm)
target_compile_options(astra-capture PRIVATE -fobjc-arc -Wall -Wextra)
target_link_libraries(astra-capture PRIVATE astra_capture "${Foundation_FRAMEWORK}"
    "${AVFoundation_FRAMEWORK}" "${CoreMedia_FRAMEWORK}" "${CoreVideo_FRAMEWORK}"
    "${CoreGraphics_FRAMEWORK}" "${ImageIO_FRAMEWORK}")

set_target_properties(astra-capture PROPERTIES INSTALL_RPATH "@loader_path")
install(TARGETS astra_capture astra-capture LIBRARY DESTINATION bin RUNTIME DESTINATION bin)
