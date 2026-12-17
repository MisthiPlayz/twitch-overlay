cmake_minimum_required(VERSION 3.16)
project(twitch-chat-overlay LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET openssl freetype2 fontconfig libpng harfbuzz libwebp libwebpdemux)
find_package(Threads REQUIRED)
find_package(libobs CONFIG QUIET)

add_library(${PROJECT_NAME} MODULE
  src/source.cpp
  src/irc.cpp
  src/tls.cpp
  src/emotes.cpp
  src/font.cpp
  src/render.cpp
  src/backdrop.cpp
)

target_compile_options(${PROJECT_NAME} PRIVATE -O2 -Wall -fvisibility=hidden)
target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::DEPS Threads::Threads)

if(TARGET OBS::libobs)
  target_link_libraries(${PROJECT_NAME} PRIVATE OBS::libobs)
else()
  find_path(OBS_INCLUDE_DIR obs-module.h PATH_SUFFIXES obs libobs)
  find_library(OBS_LIBRARY NAMES obs libobs)
  if(NOT OBS_INCLUDE_DIR OR NOT OBS_LIBRARY)
    message(FATAL_ERROR "libobs development files not found")
  endif()
  target_include_directories(${PROJECT_NAME} PRIVATE ${OBS_INCLUDE_DIR})
  target_link_libraries(${PROJECT_NAME} PRIVATE ${OBS_LIBRARY})
endif()

set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "")

install(TARGETS ${PROJECT_NAME} LIBRARY DESTINATION ${PROJECT_NAME}/bin/64bit)
