cmake_minimum_required(VERSION 3.20)
project(bronze_c_eval_example C)

find_package(bronze CONFIG REQUIRED)

add_executable(c_eval main.c)
set_target_properties(c_eval PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(c_eval PRIVATE bronze::runtime_shared)
