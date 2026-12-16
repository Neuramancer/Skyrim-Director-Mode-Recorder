cmake_minimum_required(VERSION 3.21)
project(DirectorMode_Recorder VERSION 0.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(CommonLibSSE CONFIG REQUIRED)
find_package(ZLIB REQUIRED)

add_commonlibsse_plugin(${PROJECT_NAME} NAME "DirectorMode_Recorder" MINIMUM_SKSE_VERSION 0.0.0 SOURCES plugin.cpp)

target_link_libraries(${PROJECT_NAME} PRIVATE ZLIB::ZLIB)
target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_23)
target_precompile_headers(${PROJECT_NAME} PRIVATE PCH.h)
target_compile_definitions(${PROJECT_NAME} PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(${PROJECT_NAME} PRIVATE /permissive- /EHsc /MP)
