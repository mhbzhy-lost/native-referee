cmake_minimum_required(VERSION 3.20)
project(mde_harmony LANGUAGES C CXX)

# HarmonyOS native library of the cross-platform engine: core + the stateless NAPI adapters as one shared
# library registered through the 'mdenative' napi_module descriptor. The host injects its own JavaScript
# runtime, so the vendored runtime is never compiled in (MDE_WITH_BUILTIN_QUICKJS=0) and the link hides every
# static dependency (-Wl,--exclude-libs,ALL).
set(MDE_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../..")

file(GLOB MDE_CORE_SOURCES CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/core/src/*.cpp")
file(GLOB MDE_NAPI_SOURCES CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/adapters/harmony/*.cpp")
add_library(mdenative SHARED ${MDE_CORE_SOURCES} ${MDE_NAPI_SOURCES})
target_compile_features(mdenative PRIVATE cxx_std_20)
target_compile_options(mdenative PRIVATE -Wall -Wextra -Werror -Wno-unused-command-line-argument -fvisibility-inlines-hidden)
target_compile_definitions(mdenative PRIVATE MDE_WITH_BUILTIN_QUICKJS=0)
target_include_directories(mdenative PRIVATE
  "${MDE_REPO_ROOT}/include" "${MDE_REPO_ROOT}/vendor/third_party")
target_link_options(mdenative PRIVATE -Wl,--exclude-libs,ALL -Wl,--gc-sections -Wl,-z,max-page-size=16384)
target_link_options(mdenative PRIVATE -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/mde_exports.map)
target_link_libraries(mdenative PRIVATE ace_napi.z)
