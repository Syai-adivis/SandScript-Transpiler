cmake_minimum_required(VERSION 3.16)
project(SandScript VERSION 3.1.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(qsandt
    Sandt.cpp
    prepross.cpp
)

if(MSVC)
    target_compile_options(qsandt PRIVATE /W4 /O2)
else()
    target_compile_options(qsandt PRIVATE -Wall -Wextra -O2)
endif()