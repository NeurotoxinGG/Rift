cmake_minimum_required(VERSION 3.28)
project(Rift CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/W4> $<$<COMPILE_LANGUAGE:CXX>:/permissive->
                      $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus> $<$<COMPILE_LANGUAGE:CXX>:/utf-8>
                      $<$<COMPILE_LANGUAGE:CXX>:/GR-> $<$<COMPILE_LANGUAGE:CXX>:/EHsc> $<$<COMPILE_LANGUAGE:CXX>:/wd4324>)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  string(APPEND CMAKE_CXX_FLAGS_RELEASE " /O2 /Oi /GL /Gy /Zi")
  string(APPEND CMAKE_EXE_LINKER_FLAGS_RELEASE " /LTCG /OPT:REF /OPT:ICF /DEBUG")
  # Measured builds must inline like shipped ones: the default /Ob1 leaves every small helper a call.
  string(REPLACE "/Ob1" "/Ob2" CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
  string(APPEND CMAKE_CXX_FLAGS_RELWITHDEBINFO " /Oi /Gy")
  string(APPEND CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO " /INCREMENTAL:NO /OPT:REF /OPT:ICF")
else()
  add_compile_options(-Wall -Wextra -fno-rtti)
endif()

file(GLOB_RECURSE RIFT_SOURCES CONFIGURE_DEPENDS Source/Rift/*.cpp)
list(FILTER RIFT_SOURCES EXCLUDE REGEX "Source/Rift/Driver/.*")
if(MSVC)
  enable_language(ASM_MASM)
  list(APPEND RIFT_SOURCES Source/Rift/Runtime/CaptureRegisters.asm)
endif()

add_library(RiftCore STATIC ${RIFT_SOURCES})
target_include_directories(RiftCore PUBLIC Source)
set(RIFT_JDK "C:/Program Files/Java/27" CACHE PATH "JDK whose jni.h the runtime implements")
target_include_directories(RiftCore PRIVATE "${RIFT_JDK}/include" "${RIFT_JDK}/include/win32")

file(GLOB RIFT_DRIVER_SOURCES CONFIGURE_DEPENDS Source/Rift/Driver/*.cpp)
list(FILTER RIFT_DRIVER_SOURCES EXCLUDE REGEX "Source/Rift/Driver/RuntimeMain.cpp")
add_executable(rift ${RIFT_DRIVER_SOURCES})
target_link_libraries(rift PRIVATE RiftCore)

# The base of built executables: the runtime alone, its own copies of the files that would reach the compilers.
add_executable(riftrt Source/Rift/Driver/RuntimeMain.cpp Source/Rift/Driver/Bundle.cpp
               Source/Rift/Driver/ClassPathOptions.cpp Source/Rift/Runtime/Interpreter.cpp Source/Rift/Runtime/Jit.cpp)
target_compile_definitions(riftrt PRIVATE RIFT_RUNTIME_ONLY)
target_include_directories(riftrt PRIVATE "${RIFT_JDK}/include" "${RIFT_JDK}/include/win32")
target_link_libraries(riftrt PRIVATE RiftCore)
add_dependencies(rift riftrt)
if(WIN32)
  target_link_libraries(RiftCore PUBLIC dbghelp ws2_32 synchronization bcrypt iphlpapi psapi winmm winhttp crypt32 ncrypt
                        winscard delayimp)
  # Libraries only some programs use load on first call, so a program that never touches them does not pay for them.
  foreach(dll dbghelp.dll ws2_32.dll bcrypt.dll iphlpapi.dll winmm.dll winhttp.dll crypt32.dll ncrypt.dll winscard.dll)
    target_link_options(riftrt PRIVATE /DELAYLOAD:${dll})
  endforeach()
endif()
