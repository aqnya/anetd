cmake_minimum_required(VERSION 3.16)
project(anetd CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

option(ANETD_STATIC "Link libc++ statically (binary only needs Android system libs)" ON)

add_executable(anetd
    src/main.cpp
    src/session.cpp
    src/rules.cpp
    src/dns.cpp
    src/log.cpp
)

target_include_directories(anetd PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)

target_compile_options(anetd PRIVATE -ffunction-sections -fdata-sections)
if(ANETD_STATIC)
    target_link_options(anetd PRIVATE -static-libstdc++ -Wl,--gc-sections -Wl,-s)
endif()

enable_testing()
add_executable(test_core
    tests/test_core.cpp
    src/rules.cpp
    src/dns.cpp
    src/log.cpp
)

target_include_directories(test_core PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)
target_compile_options(test_core PRIVATE -UNDEBUG)
add_test(NAME test_core COMMAND test_core)

# Stage a Magisk/KernelSU/NekoSU module zip: build/anetd-module.zip
add_custom_target(module
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${CMAKE_BINARY_DIR}/module-stage
    COMMAND ${CMAKE_COMMAND} -E rm -f ${CMAKE_BINARY_DIR}/anetd-module.zip
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/module-stage/system/bin
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/module/module.prop ${CMAKE_BINARY_DIR}/module-stage/module.prop
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/module/customize.sh ${CMAKE_BINARY_DIR}/module-stage/customize.sh
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/module/post-fs-data.sh ${CMAKE_BINARY_DIR}/module-stage/post-fs-data.sh
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/module/uninstall.sh ${CMAKE_BINARY_DIR}/module-stage/uninstall.sh
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/module/rules ${CMAKE_BINARY_DIR}/module-stage/rules
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:anetd> ${CMAKE_BINARY_DIR}/module-stage/system/bin/anetd
    COMMAND chmod 0755
            ${CMAKE_BINARY_DIR}/module-stage/system/bin/anetd
            ${CMAKE_BINARY_DIR}/module-stage/customize.sh
            ${CMAKE_BINARY_DIR}/module-stage/post-fs-data.sh
            ${CMAKE_BINARY_DIR}/module-stage/uninstall.sh
    COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_BINARY_DIR}/module-stage
            zip -qr ${CMAKE_BINARY_DIR}/anetd-module.zip .
    DEPENDS anetd
    COMMENT "Packaging build/anetd-module.zip"
)
