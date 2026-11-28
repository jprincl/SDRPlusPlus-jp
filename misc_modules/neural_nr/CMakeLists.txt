cmake_minimum_required(VERSION 3.16...3.24)
project(neural_nr)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

# M_PI & friends on MSVC, regardless of header inclusion order
target_compile_definitions(neural_nr PRIVATE _USE_MATH_DEFINES)

# Local headers (including the vendored ONNX Runtime C API headers) are
# included with quotes from next to main.cpp, so no extra include directories
# are needed (keeps the Android build robust).

# ONNX Runtime is not linked: it is dlopen()ed at runtime (see ort_runtime.h),
# so load failures are reported in the module UI. Only libdl is needed.
target_link_libraries(neural_nr PRIVATE ${CMAKE_DL_LIBS})
