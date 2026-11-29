cmake_minimum_required(VERSION 3.20)
project(bronze_c_host_functions_example C)

find_package(bronze CONFIG REQUIRED)

add_executable(c_host_functions main.c)
set_target_properties(c_host_functions PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(c_host_functions PRIVATE bronze::runtime_shared)
