include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
    GIT_SHALLOW    TRUE
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_executable(nav_tests
    test_main.cpp
    test_mock_execution_context.cpp
    test_config.cpp
    test_toolchain.cpp
    test_create.cpp
    test_update.cpp
    test_execution_context.cpp
    test_ui.cpp
    test_board.cpp
    test_registry.cpp
    test_serial.cpp
    test_semver.cpp
    test_index.cpp
    test_lockfile.cpp
    test_platform.cpp
    test_cache.cpp
    test_deps.cpp
    test_libdeps.cpp
    test_depgraph.cpp
    test_navhal_pin.cpp
    test_navconfig.cpp
    test_build_log.cpp
    test_kconfig_python.cpp
    test_board_config.cpp
    test_runner.cpp
    test_probe.cpp
    test_variant.cpp
    test_appbuild.cpp
    test_appkconfig.cpp
    test_template_source.cpp
    test_cache_lock.cpp
    test_cache_lock_xproc.cpp
)

find_package(Threads REQUIRED)

target_include_directories(nav_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(nav_tests PRIVATE
    nav_core
    GTest::gtest
    GTest::gmock
    Threads::Threads
)

# One nav process for the cross-process cache lock tests.
add_executable(cache_lock_helper cache_lock_helper.cpp)
target_link_libraries(cache_lock_helper PRIVATE nav_core Threads::Threads)
add_dependencies(nav_tests cache_lock_helper)
target_compile_definitions(nav_tests PRIVATE
    NAV_CACHE_LOCK_HELPER="$<TARGET_FILE:cache_lock_helper>")

include(GoogleTest)
gtest_discover_tests(nav_tests)

# End-to-end: the template's dependency-target loops against an ALIAS target.
if(UNIX)
    add_test(NAME TemplateAliasTargets
        COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/check-template-alias.sh
                   ${CMAKE_SOURCE_DIR}/templates/cmakelists.txt.in)
    # The linker-script block: exported script, AVR without one, ARM without one.
    add_test(NAME TemplateLinkerScript
        COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/check-template-linker.sh
                   ${CMAKE_SOURCE_DIR}/templates/cmakelists.txt.in)
endif()
