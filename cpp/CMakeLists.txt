cmake_minimum_required(VERSION 3.22.1)
project(recorder LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(
    recorder
    SHARED
    RecorderEngine.cpp
)

target_compile_options(
    recorder
    PRIVATE
    -O3
    -ffast-math
    -fvisibility=hidden
    -ffunction-sections
    -fdata-sections
    -Wall
    -Wextra
)

target_link_options(
    recorder
    PRIVATE
    -Wl,--gc-sections
    -Wl,-z,max-page-size=16384
)

find_library(android-lib android REQUIRED)
find_library(mediandk-lib mediandk REQUIRED)
find_library(egl-lib EGL REQUIRED)
find_library(glesv3-lib GLESv3 REQUIRED)
find_library(log-lib log REQUIRED)

target_link_libraries(
    recorder
    PRIVATE
    ${android-lib}
    ${mediandk-lib}
    ${egl-lib}
    ${glesv3-lib}
    ${log-lib}
)
