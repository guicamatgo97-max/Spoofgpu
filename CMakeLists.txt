cmake_minimum_required(VERSION 3.18)
project(gpuspoof CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(gpuspoof SHARED src/main.cpp)
target_include_directories(gpuspoof PRIVATE src)
target_compile_options(gpuspoof PRIVATE -O2 -fvisibility=hidden -fno-exceptions -fno-rtti)
target_link_libraries(gpuspoof log dl)
