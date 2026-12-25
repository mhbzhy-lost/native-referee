cmake_minimum_required(VERSION 3.20)

# __PKG_NAME__: zero-config C++20 / ObjC++ / ASan+UBSan build driven purely by file layout.
#   core/src/*.cpp                         -> compiled and linked into every test target
#   tests/core/*_test.cpp                  -> + every core/src/*.cpp
#   tests/adapters/ios_*_test.mm           -> + adapters/ios/*      (ObjC++ ARC, Foundation)
#   tests/adapters/android_*_test.cpp      -> + adapters/android/*  (+ tests/shims/sysroot)
#   tests/adapters/harmony_*_test.cpp      -> + adapters/harmony/*  (+ tests/shims/sysroot)
#   tests/adapters/<other>*_test.{cpp,mm}  -> + all three adapter sets (nothing is ever skipped)
# Targets receive spec/vectors/chassis_smoke_vectors.json as argv[1] when it exists unless the test
# declares its own golden file with MDE_SET_VECTOR_FILE. `ctest --show-only=json-v1` is authoritative.

if(NOT DEFINED CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX})
  set(CMAKE_CXX_COMPILER clang++)
endif()
if(NOT DEFINED CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
  set(CMAKE_C_COMPILER clang)
endif()

project(__PKG_NAME__ LANGUAGES C CXX)

set(MDE_HOST_PROFILE "macos-full" CACHE STRING "Host verification profile (macos-full or linux-ci)")
set(MDE_ENABLE_OBJCXX OFF)
if(APPLE AND NOT MDE_HOST_PROFILE STREQUAL "linux-ci")
  set(MDE_ENABLE_OBJCXX ON)
endif()

if(MDE_ENABLE_OBJCXX)
  if(NOT DEFINED CMAKE_OBJCXX_COMPILER AND NOT DEFINED ENV{OBJCXX})
    set(CMAKE_OBJCXX_COMPILER clang++)
  endif()
  enable_language(OBJCXX)
endif()

enable_testing()

set(MDE_REPO_ROOT "${CMAKE_SOURCE_DIR}")
set(MDE_VECTORS_FILE "${MDE_REPO_ROOT}/spec/vectors/chassis_smoke_vectors.json")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MDE_ENABLE_OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 20)
  set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
  set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

add_compile_options(-g -O1 -fsanitize=address -fno-omit-frame-pointer)
add_compile_options("$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-Wall;-Wextra;-Werror>")
add_compile_options(
  "$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fsanitize=undefined;-fno-sanitize-recover=undefined;-fno-sanitize=enum>"
)
# -fno-sanitize=enum: C99 ABI boundary functions must accept arbitrary integer enum values and reject
# them with an error code instead of aborting under UBSan.
add_link_options(-fsanitize=address)
add_link_options(-fsanitize=undefined)

find_program(MDE_CCACHE_PROGRAM ccache)
if(MDE_CCACHE_PROGRAM)
  if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${MDE_CCACHE_PROGRAM}")
  endif()
  if(NOT DEFINED CMAKE_C_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER "${MDE_CCACHE_PROGRAM}")
  endif()
  if(MDE_ENABLE_OBJCXX AND NOT DEFINED CMAKE_OBJCXX_COMPILER_LAUNCHER)
    set(CMAKE_OBJCXX_COMPILER_LAUNCHER "${MDE_CCACHE_PROGRAM}")
  endif()
endif()

# Separate CONFIGURE_DEPENDS globs: adding or deleting any file re-globs on the next `cmake --build`.
file(GLOB_RECURSE MDE_CORE_SOURCES CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/core/src/*.cpp")
if(MDE_ENABLE_OBJCXX)
  file(GLOB_RECURSE MDE_IOS_SOURCES CONFIGURE_DEPENDS
    "${MDE_REPO_ROOT}/adapters/ios/*.cpp" "${MDE_REPO_ROOT}/adapters/ios/*.mm")
  file(GLOB MDE_ADAPTER_TESTS_MM CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/tests/adapters/*_test.mm")
else()
  set(MDE_IOS_SOURCES "")
  set(MDE_ADAPTER_TESTS_MM "")
endif()
file(GLOB_RECURSE MDE_ANDROID_SOURCES CONFIGURE_DEPENDS
  "${MDE_REPO_ROOT}/adapters/android/*.cpp" "${MDE_REPO_ROOT}/adapters/android/*.mm")
file(GLOB_RECURSE MDE_HARMONY_SOURCES CONFIGURE_DEPENDS
  "${MDE_REPO_ROOT}/adapters/harmony/*.cpp" "${MDE_REPO_ROOT}/adapters/harmony/*.mm")
file(GLOB MDE_CORE_TESTS CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/tests/core/*_test.cpp")
file(GLOB MDE_ADAPTER_TESTS_CPP CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/tests/adapters/*_test.cpp")

# Compile core/src/*.cpp once into a shared OBJECT library (wire constant: mde_core).
add_library(mde_core OBJECT ${MDE_CORE_SOURCES})
target_include_directories(mde_core PRIVATE
  "${MDE_REPO_ROOT}/include"
  "${MDE_REPO_ROOT}/tests/include")
target_compile_definitions(mde_core PRIVATE MDE_TEST_ALLOC_COUNTERS=1)

function(mde_add_test name)
  set(options SYSROOT FOUNDATION)
  set(multiValueArgs SOURCES)
  cmake_parse_arguments(ARG "${options}" "" "${multiValueArgs}" ${ARGN})
  add_executable(${name} $<TARGET_OBJECTS:mde_core> ${ARG_SOURCES})
  target_include_directories(${name} PRIVATE
    "${MDE_REPO_ROOT}/include"
    "${MDE_REPO_ROOT}/tests/include")
  if(ARG_SYSROOT)
    target_include_directories(${name} PRIVATE "${MDE_REPO_ROOT}/tests/shims/sysroot")
  endif()
  target_compile_definitions(${name} PRIVATE MDE_TEST_ALLOC_COUNTERS=1)
  target_compile_options(${name} PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc;-std=c++20>")
  if(ARG_FOUNDATION AND MDE_ENABLE_OBJCXX)
    target_link_libraries(${name} PRIVATE "-framework Foundation")
  endif()
  if(APPLE)
    add_custom_command(TARGET ${name} POST_BUILD
      COMMAND codesign --force --sign - $<TARGET_FILE:${name}>
      VERBATIM)
  endif()
  if(EXISTS "${MDE_VECTORS_FILE}")
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}> "${MDE_VECTORS_FILE}")
  else()
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}>)
  endif()
endfunction()

set(MDE_TAKEN_NAMES)
foreach(test_src IN LISTS MDE_CORE_TESTS)
  get_filename_component(stem "${test_src}" NAME_WE)
  mde_add_test("${stem}" SOURCES "${test_src}")
  list(APPEND MDE_TAKEN_NAMES "${stem}")
endforeach()

set(MDE_ALL_ADAPTER_SOURCES ${MDE_IOS_SOURCES} ${MDE_ANDROID_SOURCES} ${MDE_HARMONY_SOURCES})
foreach(test_src IN LISTS MDE_ADAPTER_TESTS_CPP MDE_ADAPTER_TESTS_MM)
  get_filename_component(stem "${test_src}" NAME_WE)
  get_filename_component(filename "${test_src}" NAME)
  set(platform "")
  foreach(candidate IN ITEMS ios android harmony)
    if(filename MATCHES "^${candidate}_")
      set(platform "${candidate}")
    endif()
  endforeach()
  if(platform STREQUAL "ios")
    set(adapter_sources ${MDE_IOS_SOURCES})
    set(extra_args FOUNDATION)
  elseif(platform STREQUAL "android")
    set(adapter_sources ${MDE_ANDROID_SOURCES})
    set(extra_args SYSROOT)
  elseif(platform STREQUAL "harmony")
    set(adapter_sources ${MDE_HARMONY_SOURCES})
    set(extra_args SYSROOT)
  else()
    set(adapter_sources ${MDE_ALL_ADAPTER_SOURCES})
    set(extra_args SYSROOT FOUNDATION)
  endif()
  if(stem IN_LIST MDE_TAKEN_NAMES)
    set(name "adapters_${stem}")
  else()
    set(name "${stem}")
  endif()
  list(APPEND MDE_TAKEN_NAMES "${name}")
  mde_add_test("${name}" SOURCES ${adapter_sources} "${test_src}" ${extra_args})
endforeach()
