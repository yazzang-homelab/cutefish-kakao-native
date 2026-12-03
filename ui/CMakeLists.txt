cmake_minimum_required(VERSION 3.22)
project(cutefish-kakao LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(CutefishToolkit REQUIRED)

set(KAKAO_CORE_INCLUDE "${CMAKE_SOURCE_DIR}/../core/include")
set(KAKAO_CORE_LIB "${CMAKE_SOURCE_DIR}/../core/target/release/libkakao_core.so")
set(KAKAO_CORE_LIBDIR "${CMAKE_SOURCE_DIR}/../core/target/release")

add_executable(cutefish-kakao
    src/main.cpp
    src/core_bridge.cpp
    src/media_cache.cpp
    src/image_viewer.cpp
    src/login_window.cpp
    src/main_window.cpp
    src/chat_window.cpp
    src/app_controller.cpp
)

target_include_directories(cutefish-kakao PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${KAKAO_CORE_INCLUDE}"
)

target_compile_options(cutefish-kakao PRIVATE -Wall -Wextra -Wpedantic)

target_link_libraries(cutefish-kakao PRIVATE
    Cutefish::Toolkit
    Cutefish::ToolkitBase
    "${KAKAO_CORE_LIB}"
    pthread
)

set_target_properties(cutefish-kakao PROPERTIES
    BUILD_RPATH "${KAKAO_CORE_LIBDIR}"
    INSTALL_RPATH "$ORIGIN"
)

add_executable(json_test
    src/json_test.cpp
)

target_include_directories(json_test PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_options(json_test PRIVATE -Wall -Wextra -Wpedantic)
