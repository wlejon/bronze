cmake_minimum_required(VERSION 3.20)
project(bronze_cpp_embed_example CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(bronze CONFIG REQUIRED)

add_executable(cpp_embed main.cpp)
target_link_libraries(cpp_embed PRIVATE bronze::runtime_shared)
