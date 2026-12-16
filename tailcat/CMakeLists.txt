cmake_minimum_required(VERSION 3.16)
project(tailcat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(tailcat STATIC
    src/tailcat.cpp
    src/derp_proxy.cpp
)
target_include_directories(tailcat
    PUBLIC include
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

if(WIN32)
    target_compile_definitions(tailcat PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
    target_link_libraries(tailcat PUBLIC winhttp secur32 crypt32 ws2_32 shell32 ole32)
endif()
