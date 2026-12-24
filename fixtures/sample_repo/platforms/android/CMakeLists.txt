cmake_minimum_required(VERSION 3.20)
project(mde_android LANGUAGES C CXX)

# Android library module of the cross-platform engine: core + the stateless JNI adapters as one shared
# library. The host injects its own JavaScript runtime, so the vendored runtime is never compiled in
# (MDE_WITH_BUILTIN_QUICKJS=0) and the link hides every static dependency (-Wl,--exclude-libs,ALL).
set(MDE_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")

file(GLOB MDE_CORE_SOURCES CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/core/src/*.cpp")
file(GLOB MDE_JNI_SOURCES CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/adapters/android/*.cpp")
add_library(mdenative SHARED ${MDE_CORE_SOURCES} ${MDE_JNI_SOURCES})
target_compile_features(mdenative PRIVATE cxx_std_20)
target_compile_options(mdenative PRIVATE -Wall -Wextra -Werror)
target_compile_definitions(mdenative PRIVATE MDE_WITH_BUILTIN_QUICKJS=0)
target_include_directories(mdenative PRIVATE
  "${MDE_REPO_ROOT}/include" "${MDE_REPO_ROOT}/vendor/third_party")
target_link_options(mdenative PRIVATE -Wl,--exclude-libs,ALL -Wl,--gc-sections -Wl,-z,max-page-size=16384)
target_link_options(mdenative PRIVATE -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/mde_exports.map)
