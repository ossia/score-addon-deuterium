cmake_minimum_required(VERSION 3.24 FATAL_ERROR)

# Standalone configuration (CI addon builds against a score source or SDK
# tree): score's cmake dir is on CMAKE_MODULE_PATH and provides the setup
# functions used below.
if(NOT TARGET score_lib_base)
  include(ScoreExternalAddon)
endif()

if(NOT TARGET score_plugin_engine)
  return()
endif()

project(score_addon_deuterium LANGUAGES CXX)

score_common_setup()

# libgig-modified sources (compiled directly into the plugin)
set(LIBGIG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/libgig-modified")

if(NOT EXISTS "${LIBGIG_DIR}/configure.ac")
  message(STATUS "score-addon-deuterium: libgig submodule not initialized, skipping")
  return()
endif()

file(STRINGS "${LIBGIG_DIR}/configure.ac" LIBGIG_VERSION_STRINGS REGEX "^m4_define\\(libgig_release.*\\)$")
string(REGEX MATCH "libgig_release_major, ([^)]*)\\)" _TEMP ${LIBGIG_VERSION_STRINGS})
set(LIBGIG_VERSION_MAJOR ${CMAKE_MATCH_1})
string(REGEX MATCH "libgig_release_minor, ([^)]*)\\)" _TEMP ${LIBGIG_VERSION_STRINGS})
set(LIBGIG_VERSION_MINOR ${CMAKE_MATCH_1})
string(REGEX MATCH "libgig_release_build, ([^)]*)\\)" _TEMP ${LIBGIG_VERSION_STRINGS})
set(LIBGIG_VERSION_BUILD ${CMAKE_MATCH_1})

set(LIBGIG_SRCS
  "${LIBGIG_DIR}/src/DLS.cpp"
  "${LIBGIG_DIR}/src/gig.cpp"
  "${LIBGIG_DIR}/src/helper.cpp"
  "${LIBGIG_DIR}/src/Korg.cpp"
  "${LIBGIG_DIR}/src/RIFF.cpp"
  "${LIBGIG_DIR}/src/Serialization.cpp"
  "${LIBGIG_DIR}/src/SF.cpp"
  "${LIBGIG_DIR}/src/typeinfo.cpp"
)

# Files & main target
set(HDRS
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/BankNames.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/Controls.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/Executor/Component.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/GigLoader.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/KeyboardItem.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/Layer.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/SamplerEngine.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/ProcessFactory.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/ProcessMetadata.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/ProcessModel.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/Library.hpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/SfzLoader.hpp"

  "${CMAKE_CURRENT_SOURCE_DIR}/score_addon_deuterium.hpp"
)
set(SRCS
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/BankNames.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/Controls.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/GigLoader.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/ProcessFactory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/ProcessModel.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/ProcessModelSerialization.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/Executor/Component.cpp"

  "${CMAKE_CURRENT_SOURCE_DIR}/score_addon_deuterium.cpp"

  ${LIBGIG_SRCS}
)

add_library(${PROJECT_NAME} ${SRCS} ${HDRS})

# The plug-in is always the library being built. In-tree builds get this
# from the DEFINE_SYMBOL of score's setup; SDK builds do not, and the score
# SDK now ships its own score_addon_deuterium_export.h, which then takes the
# "using this library" branch: the E_SIGNAL bodies of ProcessModel would be
# defined nowhere (undefined symbols at the Windows link).
target_compile_definitions(${PROJECT_NAME} PRIVATE SCORE_ADDON_DEUTERIUM_EXPORTS=1)

# SFZ: the parser of sfizioso (an MPE fork of sfizz), compiled into the
# plugin like libgig. It needs Abseil (in-tree builds have libossia's),
# SIMDe headers and a ghc::filesystem-style <ghc/fs_std.hpp>, which a
# std::filesystem stand-in provides.
set(SFIZIOSO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/sfizioso")
set(DEUTERIUM_HAS_SFZ 0)
if(EXISTS "${SFIZIOSO_DIR}/src/sfizz/parser/Parser.cpp")
  if(NOT TARGET absl::strings)
    find_package(absl CONFIG QUIET)
  endif()
  if(NOT TARGET absl::strings)
    # External addon builds: an Abseil checkout next to the sources, built
    # static into the plugin (a function scope keeps its settings local)
    function(_deuterium_add_abseil _absl_dir)
      set(BUILD_SHARED_LIBS 0)
      set(BUILD_TESTING 0)
      set(CMAKE_UNITY_BUILD OFF)
      set(CMAKE_POSITION_INDEPENDENT_CODE ON)
      set(CMAKE_INCLUDE_CURRENT_DIR OFF)
      set(ABSL_BUILD_TESTING OFF CACHE INTERNAL "")
      set(ABSL_PROPAGATE_CXX_STD ON CACHE INTERNAL "")
      set(ABSL_USE_SYSTEM_INCLUDES ON CACHE INTERNAL "")
      add_subdirectory("${_absl_dir}" "${CMAKE_CURRENT_BINARY_DIR}/abseil-cpp" EXCLUDE_FROM_ALL)
    endfunction()
    foreach(_absl_dir
        "${SFIZIOSO_DIR}/external/abseil-cpp"
        "${SCORE_SOURCE_DIR}/3rdparty/libossia/3rdparty/abseil-cpp")
      if(EXISTS "${_absl_dir}/CMakeLists.txt")
        _deuterium_add_abseil("${_absl_dir}")
        break()
      endif()
    endforeach()
  endif()

  find_path(DEUTERIUM_SIMDE_INCLUDE_DIR simde/x86/sse.h
    HINTS
      "${3RDPARTY_FOLDER}/simde"
      "${SCORE_SOURCE_DIR}/3rdparty/simde"
      "${CMAKE_SOURCE_DIR}/3rdparty/simde"
      "${SFIZIOSO_DIR}/external/simde"
      "${OSSIA_SDK}/include"
    NO_CACHE)

  if(TARGET absl::strings AND TARGET absl::flat_hash_map AND DEUTERIUM_SIMDE_INCLUDE_DIR)
    set(DEUTERIUM_HAS_SFZ 1)
  elseif(NOT TARGET absl::strings)
    message(STATUS "score-addon-deuterium: no Abseil, SFZ support disabled")
  else()
    message(STATUS "score-addon-deuterium: no SIMDe headers, SFZ support disabled")
  endif()
else()
  message(STATUS "score-addon-deuterium: sfizioso submodule not initialized, SFZ support disabled")
endif()

# sfizz expands $variables until none is left: "#define $a $a" never ends,
# "#define $a $a$a" doubles forever. Banks come from anywhere, and a
# library scan must not hang on one: a copy of the parser with the
# expansion bounded is what gets compiled.
set(_sfz_parser_src "${SFIZIOSO_DIR}/src/sfizz/parser/Parser.cpp")
set(_sfz_parser_patched "${CMAKE_CURRENT_BINARY_DIR}/sfizioso-patched/Parser.cpp")
if(EXISTS "${_sfz_parser_src}")
  file(READ "${_sfz_parser_src}" _sfz_parser)
  string(REPLACE
    "bool keepExpanding = true;"
    "bool keepExpanding = true;\n    int deuteriumPasses = 0; // score-addon-deuterium: bounded expansion"
    _sfz_patched "${_sfz_parser}")
  string(REPLACE
    "keepExpanding = numExpansions > 0;"
    "keepExpanding = numExpansions > 0 && ++deuteriumPasses < 16 && dst.size() < 65536;"
    _sfz_patched "${_sfz_patched}")
  string(FIND "${_sfz_patched}" "deuteriumPasses < 16" _sfz_found)
  string(FIND "${_sfz_patched}" "int deuteriumPasses" _sfz_found_decl)
  if(_sfz_found EQUAL -1 OR _sfz_found_decl EQUAL -1)
    message(WARNING "score-addon-deuterium: sfizioso's Parser.cpp changed, "
                    "$variable expansion is not bounded")
    set(_sfz_parser_patched "${_sfz_parser_src}")
  else()
    set(_sfz_previous "")
    if(EXISTS "${_sfz_parser_patched}")
      file(READ "${_sfz_parser_patched}" _sfz_previous)
    endif()
    if(NOT _sfz_previous STREQUAL _sfz_patched)
      file(WRITE "${_sfz_parser_patched}" "${_sfz_patched}")
    endif()
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_sfz_parser_src}")
endif()

set(SFIZIOSO_PARSER_SRCS
  "${SFIZIOSO_DIR}/src/sfizz/Opcode.cpp"
  "${SFIZIOSO_DIR}/src/sfizz/Defaults.cpp"
  "${SFIZIOSO_DIR}/src/sfizz/OpcodeCleanup.cpp"
  "${_sfz_parser_patched}"
  "${SFIZIOSO_DIR}/src/sfizz/parser/ParserPrivate.cpp"
)
set(DEUTERIUM_SFZ_LOADER "${CMAKE_CURRENT_SOURCE_DIR}/Deuterium/GigSampler/SfzLoader.cpp")
set(SFIZIOSO_COMPAT_DIR "${CMAKE_CURRENT_BINARY_DIR}/sfizioso-compat")
if(DEUTERIUM_HAS_SFZ)
  file(CONFIGURE
    OUTPUT "${SFIZIOSO_COMPAT_DIR}/ghc/fs_std.hpp"
    CONTENT [=[
#pragma once
/* Generated by score-addon-deuterium's CMakeLists: the sfizz parser reads
   its files through ghc::filesystem's fs_std.hpp, which maps namespace fs to
   std::filesystem whenever the standard library has it. */
#include <filesystem>
#include <fstream>
namespace fs {
using namespace std::filesystem;
using ifstream = std::ifstream;
using ofstream = std::ofstream;
using fstream = std::fstream;
}
]=])
endif()

# The SFZ loader and the sfizioso parser are an object library of their
# own: only they see sfizz's headers (it has a Range.h, a Config.h, a
# Layer.h... that must not shadow anyone else's), whatever the generator
# does with per-source properties. The plugin and the tests link it; without
# SFZ support they compile the loader's stub instead.
set(DEUTERIUM_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
function(deuterium_add_sfz _target)
  target_compile_definitions(${_target} PRIVATE DEUTERIUM_HAS_SFZ=${DEUTERIUM_HAS_SFZ})
  if(NOT DEUTERIUM_HAS_SFZ)
    target_sources(${_target} PRIVATE "${DEUTERIUM_SFZ_LOADER}")
    return()
  endif()

  if(NOT TARGET deuterium_sfz)
    add_library(deuterium_sfz OBJECT ${SFIZIOSO_PARSER_SRCS} "${DEUTERIUM_SFZ_LOADER}")
    set_target_properties(deuterium_sfz PROPERTIES
      UNITY_BUILD OFF
      POSITION_INDEPENDENT_CODE ON
      DISABLE_PRECOMPILE_HEADERS ON)
    target_include_directories(deuterium_sfz PRIVATE
      "${SFIZIOSO_DIR}/src/sfizz/parser"
      "${SFIZIOSO_DIR}/src/sfizz"
      "${SFIZIOSO_DIR}/src"
      "${SFIZIOSO_COMPAT_DIR}"
      "${DEUTERIUM_SIMDE_INCLUDE_DIR}"
      "${DEUTERIUM_ROOT_DIR}")
    target_compile_definitions(deuterium_sfz PRIVATE DEUTERIUM_HAS_SFZ=1)
    target_link_libraries(deuterium_sfz PRIVATE
      absl::strings absl::flat_hash_map
      score_lib_base score_plugin_engine score_plugin_media)
    if(NOT MSVC)
      # Third-party code: its warnings are not ours to fix
      set_source_files_properties(${SFIZIOSO_PARSER_SRCS} PROPERTIES COMPILE_OPTIONS "-w")
    endif()
  endif()
  target_link_libraries(${_target} PRIVATE deuterium_sfz absl::strings absl::flat_hash_map)
endfunction()

deuterium_add_sfz(${PROJECT_NAME})

if(DEUTERIUM_HAS_SFZ)
  if(COMMAND score_register_license)
    score_register_license(sfizioso URL "https://github.com/rullopat/sfizioso" FILES "${SFIZIOSO_DIR}/LICENSE")
  endif()
endif()

# TODO make this automatic in some way, and extend to other components
# (missing from the SDK external-addon mode; this addon defines no commands)
if(COMMAND score_generate_command_list_file)
  score_generate_command_list_file(${PROJECT_NAME} "${HDRS}")
endif()

# libgig compile definitions and include path
target_include_directories(${PROJECT_NAME} PRIVATE "${LIBGIG_DIR}/src")
target_compile_definitions(${PROJECT_NAME} PRIVATE
  PACKAGE="libgig"
  VERSION="${LIBGIG_VERSION_MAJOR}.${LIBGIG_VERSION_MINOR}.${LIBGIG_VERSION_BUILD}"
)
if(WIN32)
  target_compile_definitions(${PROJECT_NAME} PRIVATE NOMINMAX WIN32)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_definitions(${PROJECT_NAME} PRIVATE WINDOWS_CLANG_SCXT)
  else()
    target_compile_definitions(${PROJECT_NAME} PRIVATE WINDOWS_MSVC_SCXT)
  endif()
endif()

if(WIN32 AND NOT MSVC)
  # On Windows with a non-MSVC compiler (no _MSC_VER), libgig's helper.h does
  #   #include "../win32/libgig_private.h"
  # but that Dev-C++-generated file does not exist in the submodule. Generate
  # a stand-in and provide it through the include path: quoted includes fall
  # back to the -I directories with the relative path applied, so a search
  # directory <X>/src resolves the include to <X>/win32/libgig_private.h.
  set(LIBGIG_COMPAT_DIR "${CMAKE_CURRENT_BINARY_DIR}/libgig-config")
  file(MAKE_DIRECTORY "${LIBGIG_COMPAT_DIR}/src")
  file(CONFIGURE
    OUTPUT "${LIBGIG_COMPAT_DIR}/win32/libgig_private.h"
    CONTENT [=[
#pragma once
/* Generated by score-addon-deuterium's CMakeLists as a stand-in for the
   Dev-C++-generated header expected by libgig's helper.h on non-MSVC
   Windows builds; helper.h only needs VER_STRING from it. */

/* helper.h defines PACKAGE and VERSION right after this include; drop the
   definitions passed on the command line to avoid redefinition warnings. */
#undef PACKAGE
#undef VERSION

#define VER_STRING "@LIBGIG_VERSION_MAJOR@.@LIBGIG_VERSION_MINOR@.@LIBGIG_VERSION_BUILD@"

/* helper.h only declares vasprintf() when HAVE_CONFIG_H or _MSC_VER is set,
   but helper.cpp defines it for every WIN32 build and helper.h's strPrint()
   calls it; mingw-flavored toolchains declare it in <stdio.h> only under
   _GNU_SOURCE. Mirror the declaration from helper.h's MSVC path. */
#include <stdarg.h>
int vasprintf(char** ret, const char* format, va_list arg);
]=]
    @ONLY)
  target_include_directories(${PROJECT_NAME} PRIVATE "${LIBGIG_COMPAT_DIR}/src")
endif()

# Disable unity build for libgig sources (they don't support it)
foreach(_src ${LIBGIG_SRCS})
  set_source_files_properties(${_src} PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
endforeach()

target_link_libraries(
  ${PROJECT_NAME}
  PUBLIC
    score_lib_base score_plugin_engine score_plugin_media

  PRIVATE
)

if(COMMAND score_register_license)
  score_register_license(libgig URL "https://www.linuxsampler.org/libgig" NOTICES "${LIBGIG_DIR}/src/gig.h" FILES "${LIBGIG_DIR}/COPYING")
endif()

setup_score_plugin(${PROJECT_NAME})

# In-tree builds only: external addon builds have neither the test
# helpers nor the score test fixtures.
if(COMMAND setup_score_tests)
  setup_score_tests(Tests)
endif()
