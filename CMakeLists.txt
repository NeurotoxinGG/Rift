cmake_minimum_required(VERSION 3.28)
project(Rift CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(MSVC)
  add_compile_options(/W4 /permissive- /Zc:__cplusplus /utf-8 /GR- /EHsc /wd4324)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  string(APPEND CMAKE_CXX_FLAGS_RELEASE " /O2 /Oi /GL /Gy /Zi")
  string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE " /LTCG /OPT:REF /OPT:ICF /DEBUG")
else()
  add_compile_options(-Wall -Wextra -fno-rtti)
endif()

file(GLOB_RECURSE RIFT_SOURCES CONFIGURE_DEPENDS Source/Rift/*.cpp)
list(FILTER RIFT_SOURCES EXCLUDE REGEX "Source/Rift/Driver/.*")

add_library(RiftCore STATIC ${RIFT_SOURCES})
target_include_directories(RiftCore PUBLIC Source)

file(GLOB RIFT_DRIVER_SOURCES CONFIGURE_DEPENDS Source/Rift/Driver/*.cpp)
add_executable(rift ${RIFT_DRIVER_SOURCES})
target_link_libraries(rift PRIVATE RiftCore)
if(WIN32)
  target_link_libraries(RiftCore PUBLIC dbghelp)
endif()
