cmake_minimum_required(VERSION 3.16)
project(drmeyes C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm)

set(CMAKE_C_FLAGS_RELEASE "-O2")

add_executable(drmeyes drmeyes.c)
target_link_libraries(drmeyes PRIVATE m PkgConfig::LIBDRM)

target_compile_options(drmeyes PRIVATE -Wall -Wextra)

install(TARGETS drmeyes RUNTIME DESTINATION bin)

