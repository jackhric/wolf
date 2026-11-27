# wolf-local-client: host-side renderer/input for the host-display diode.
# Runs bare-metal on the host, not shipped in the runner image. Build it
# natively on the host (it needs the host's SDL2/EGL/GLES).
#
# Buildable two ways:
#  - as part of the Wolf tree with -DBUILD_LOCAL_CLIENT=ON (added from the root)
#  - standalone:  cmake -S src/wolf-local-client -B build-client && ninja -C build-client
# The standalone path avoids configuring the container-only Wolf deps (Boost/gst).
cmake_minimum_required(VERSION 3.13)
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(wolf-local-client LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(PROTOCOL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../moonlight-server/host-display/protocol)
else ()
    set(PROTOCOL_DIR ${CMAKE_SOURCE_DIR}/src/moonlight-server/host-display/protocol)
endif ()

add_executable(wolf-local-client
        main.cpp
        diode_client.cpp
        renderer.cpp)

target_compile_features(wolf-local-client PRIVATE cxx_std_20)

# Shared, dependency-free wire protocol with the Wolf daemon.
target_include_directories(wolf-local-client PRIVATE ${PROTOCOL_DIR})

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
pkg_check_modules(GLES REQUIRED IMPORTED_TARGET glesv2)

target_link_libraries(wolf-local-client PRIVATE
        PkgConfig::SDL2
        PkgConfig::EGL
        PkgConfig::GLES)
