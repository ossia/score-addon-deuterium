project(score_addon_deuterium_tests LANGUAGES CXX)
enable_testing()

if(SCORE_STATIC_PLUGINS)
  # In static-plugin builds, MinimalApplication's score_init_static_plugins()
  # references every plugin and addon class; these test executables link only
  # the libraries they use (and compile the addon sources directly), so they
  # cannot resolve those symbols there.
  return()
endif()

# The tests compile the loader directly and need score's compiled libraries
# (e.g. Media::AudioDecoder); external-addon builds only have header-only
# INTERFACE stand-ins, whose undefined symbols an executable cannot carry.
get_target_property(_deut_media_type score_plugin_media TYPE)
if(_deut_media_type STREQUAL "INTERFACE_LIBRARY")
  message(STATUS "score-addon-deuterium: no score binaries (external build), skipping tests")
  return()
endif()

# The tests are Catch2-based; Catch2 is vendored in score's libossia tree
# and set up by score's test infrastructure. Skip when unavailable.
if(NOT COMMAND score_setup_catch2)
  include(ScoreTests OPTIONAL)
endif()
if(COMMAND score_setup_catch2)
  score_setup_catch2()
endif()
find_package(${QT_VERSION} COMPONENTS Core)
if(NOT TARGET Catch2::Catch2WithMain)
  message(STATUS "score-addon-deuterium: Catch2 not available, skipping tests")
  return()
endif()

set(DEUTERIUM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

# The tested sources are compiled directly into each executable instead of
# linking the plugin.
function(add_deuterium_tool TESTNAME TESTSRCS)
  add_executable(${TESTNAME} ${TESTSRCS} ${ARGN}
    "${DEUTERIUM_ROOT}/Deuterium/GigSampler/BankNames.cpp"
    "${DEUTERIUM_ROOT}/Deuterium/GigSampler/GigLoader.cpp"
    "${DEUTERIUM_ROOT}/Deuterium/GigSampler/SfzLoader.cpp"
    ${LIBGIG_SRCS}
  )
  deuterium_add_sfz(${TESTNAME})
  setup_score_common_test_features(${TESTNAME})
  # The score PCH is compiled for the shared libraries (-fPIC); it cannot be
  # reused by a PIE test executable.
  set_target_properties(${TESTNAME} PROPERTIES DISABLE_PRECOMPILE_HEADERS TRUE)
  # Test sources call the serialization visitors directly; merging them with
  # the addon's serialization TU breaks explicit specialization ordering.
  set_target_properties(${TESTNAME} PROPERTIES UNITY_BUILD FALSE)
  # The addon's export header; the tested sources are part of the executable,
  # so they are built as the exporting side.
  target_include_directories(${TESTNAME} PRIVATE
    "${DEUTERIUM_ROOT}"
    "${LIBGIG_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/.."
  )
  target_compile_definitions(${TESTNAME} PRIVATE SCORE_ADDON_DEUTERIUM_EXPORTS)
  if(LIBGIG_COMPAT_DIR)
    target_include_directories(${TESTNAME} PRIVATE "${LIBGIG_COMPAT_DIR}/src")
  endif()
  # External-addon (standalone CI) builds generate stub export headers and
  # ossia-config.hpp into the root binary dir; only setup_score_plugin()
  # normally adds it, and the tests do not go through it
  if(SCORE_ROOT_BINARY_DIR)
    target_include_directories(${TESTNAME} PRIVATE "${SCORE_ROOT_BINARY_DIR}")
  endif()
  target_compile_definitions(${TESTNAME} PRIVATE
    PACKAGE="libgig"
    VERSION="${LIBGIG_VERSION_MAJOR}.${LIBGIG_VERSION_MINOR}.${LIBGIG_VERSION_BUILD}"
  )
  target_link_libraries(${TESTNAME} PRIVATE
    score_lib_base score_plugin_engine score_plugin_media score_plugin_dataflow
  )
  foreach(_src ${LIBGIG_SRCS})
    set_source_files_properties(${_src} PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
  endforeach()
endfunction()

function(add_deuterium_test TESTNAME TESTSRCS)
  add_deuterium_tool(${TESTNAME} ${TESTSRCS} ${ARGN})
  # Catch2 provides main() for the tests; PackTester keeps its own.
  target_link_libraries(${TESTNAME} PRIVATE Catch2::Catch2WithMain)
  add_test(NAME ${TESTNAME}_target COMMAND ${TESTNAME})
endfunction()

add_deuterium_test(Deuterium_GigLoaderTest
  "${CMAKE_CURRENT_SOURCE_DIR}/GigLoaderTest.cpp"
)

# The library scan's reader of instrument names against libgig; set
# DEUTERIUM_BANK_ROOTS to compare them over a whole sample collection.
add_deuterium_test(Deuterium_BankNamesTest
  "${CMAKE_CURRENT_SOURCE_DIR}/BankNamesTest.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModel.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModelSerialization.cpp"
)

add_deuterium_test(Deuterium_SamplerEngineTest
  "${CMAKE_CURRENT_SOURCE_DIR}/SamplerEngineTest.cpp"
)

add_deuterium_test(Deuterium_ProcessModelTest
  "${CMAKE_CURRENT_SOURCE_DIR}/ProcessModelTest.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModel.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModelSerialization.cpp"
)

# The executor's node, driven without a document
add_deuterium_test(Deuterium_SfzTest
  "${CMAKE_CURRENT_SOURCE_DIR}/SfzTest.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/Controls.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModel.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModelSerialization.cpp"
)

add_deuterium_test(Deuterium_SamplerNodeTest
  "${CMAKE_CURRENT_SOURCE_DIR}/SamplerNodeTest.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/Controls.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModel.cpp"
  "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModelSerialization.cpp"
)

# The sampler in a document, with the plug-in loaded by the application: the
# executor component between the process's controls and the node.
if(COMMAND score_add_test)
  score_add_test(Deuterium_SamplerDocumentTest
    SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/SamplerDocumentTest.cpp"
    APP
    PLUGINS score_plugin_engine score_plugin_scenario score_lib_process)
  add_dependencies(Deuterium_SamplerDocumentTest score_addon_deuterium)
  target_include_directories(Deuterium_SamplerDocumentTest PRIVATE
    "${DEUTERIUM_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/.."
    # score_test_fixtures carries this include dir, but it is declared after
    # the addons, so its INTERFACE properties are not there to inherit yet.
    "${SCORE_ROOT_SOURCE_DIR}/tests/fixtures")
endif()

# The sampler's bank through consolidating, archiving and cleaning up a project:
# a drumkit travels with its samples and is found again through <PROJECT>:.
if(COMMAND score_add_test)
  score_add_test(Deuterium_SamplerConsolidationTest
    SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/SamplerConsolidationTest.cpp"
    APP
    PLUGINS score_plugin_scenario score_lib_process)
  add_dependencies(Deuterium_SamplerConsolidationTest score_addon_deuterium)
  target_include_directories(Deuterium_SamplerConsolidationTest PRIVATE
    "${DEUTERIUM_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/.."
    "${SCORE_ROOT_SOURCE_DIR}/tests/fixtures")
endif()

# Manual tool, not a ctest test: scans user-installed sample packs (which are
# machine-specific and huge) and loads each file in an isolated subprocess
# through the same loader path score uses, to find crashing files.
add_deuterium_tool(Deuterium_PackTester
  "${CMAKE_CURRENT_SOURCE_DIR}/PackTester.cpp"
)

# Mutation fuzzer for the SFZ loader and playback (not run by ctest: it
# needs seed .sfz folders). -DDEUTERIUM_SANITIZE_TOOLS=ON builds it, and the
# pack tester, with UBSan and the standard library's assertions.
# AddressSanitizer is not an option: Abseil changes the layout of its hash
# tables under ASan, and the tools would disagree with libossia's Abseil;
# run them under valgrind for memory errors instead.
option(DEUTERIUM_SANITIZE_TOOLS "Build the deuterium test tools with sanitizers" OFF)
if(DEUTERIUM_HAS_SFZ)
  add_deuterium_tool(Deuterium_SfzFuzz
    "${CMAKE_CURRENT_SOURCE_DIR}/SfzFuzz.cpp"
    "${DEUTERIUM_ROOT}/Deuterium/GigSampler/Controls.cpp"
    "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModel.cpp"
    "${DEUTERIUM_ROOT}/Deuterium/GigSampler/ProcessModelSerialization.cpp"
  )
endif()
if(DEUTERIUM_SANITIZE_TOOLS AND NOT MSVC)
  foreach(_tool Deuterium_SfzFuzz Deuterium_PackTester)
    if(TARGET ${_tool})
      target_compile_options(${_tool} PRIVATE -fsanitize=undefined -fno-omit-frame-pointer)
      target_compile_definitions(${_tool} PRIVATE _GLIBCXX_ASSERTIONS)
      target_link_options(${_tool} PRIVATE -fsanitize=undefined)
    endif()
  endforeach()
endif()
