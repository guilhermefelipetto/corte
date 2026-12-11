# Linux build (Ubuntu 24.04): SDL2 + OpenGL 3.3 + FFmpeg. Windows uses build.bat (Direct3D 11 + Media Foundation).
#   sudo apt install build-essential cmake pkg-config libsdl2-dev libavformat-dev libavcodec-dev libavutil-dev \
#                    libswresample-dev libswscale-dev libfreetype-dev
#   cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
cmake_minimum_required(VERSION 3.16)
project(corte LANGUAGES CXX)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswresample libswscale)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)

file(GLOB CORTE_SOURCES CONFIGURE_DEPENDS src/*.cpp src/sdl/*.cpp src/posix/*.cpp)
add_executable(corte ${CORTE_SOURCES})
target_compile_definitions(corte PRIVATE CORTE_GL)
target_compile_options(corte PRIVATE -Wall -Wno-unused-function -Wno-unused-variable -Wno-sign-compare -Wno-missing-braces)
target_link_libraries(corte PRIVATE PkgConfig::FFMPEG PkgConfig::SDL2 PkgConfig::FREETYPE Threads::Threads ${CMAKE_DL_LIBS})

install(TARGETS corte RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY effects DESTINATION ${CMAKE_INSTALL_DATADIR}/corte)   # found as <exe>/../share/corte/effects
install(FILES packaging/corte.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES packaging/corte.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps)
