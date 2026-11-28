cmake_minimum_required(VERSION 3.16...3.24)
project(neural_nr)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

# M_PI & friends on MSVC, regardless of header inclusion order
target_compile_definitions(neural_nr PRIVATE _USE_MATH_DEFINES)

# Local headers are included with quotes from next to main.cpp, so no extra
# include directories are needed (keeps the Android build robust).
