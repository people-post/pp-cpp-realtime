# A minimal project with calls that adds pp-cpp-realtime the documented way (docs/BUILD.md), as a project outside pp
# would (pp-specs cpp-source-layout CS019). The ios job builds it for a phone.
#
#   cmake -S cmake/consumers/calls -B build-consumer-calls [-DPP_CPP_REALTIME_DIR=<checkout>]

cmake_minimum_required(VERSION 3.24)
# C and C++ alone, on Apple too, where this project has an Objective-C++ file of its own (apple.mm): CMake builds it as
# C++ (Clang goes by the .mm) as long as nothing below enables OBJCXX. A subdirectory that did would leave this folder
# without the rule for it.
project(pp_realtime_calls_consumer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PP_CAPABILITIES calls CACHE STRING "")
get_filename_component(_default_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(PP_CPP_REALTIME_DIR "${_default_dir}" CACHE PATH "The pp-cpp-realtime checkout to add")
add_subdirectory("${PP_CPP_REALTIME_DIR}" pp-cpp-realtime)

foreach(_target pp_live_hub pp_calls_hub pp_media)
  if(NOT TARGET ${_target})
    message(FATAL_ERROR "pp-cpp-realtime with calls built no ${_target}")
  endif()
endforeach()
foreach(_test_target pp_capability_calls_tests pp_calls_testing pp_live_testing pp-realtime-lab-node)
  if(TARGET ${_test_target})
    message(FATAL_ERROR "pp-cpp-realtime added ${_test_target} inside another project's build")
  endif()
endforeach()

add_executable(pp_realtime_calls_consumer main.cpp)
if(APPLE)
  target_sources(pp_realtime_calls_consumer PRIVATE apple.mm)
  target_link_libraries(pp_realtime_calls_consumer PRIVATE "-framework Foundation")
endif()
target_link_libraries(pp_realtime_calls_consumer PRIVATE pp_calls_hub)
