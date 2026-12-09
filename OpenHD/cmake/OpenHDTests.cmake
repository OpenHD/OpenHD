# Unit-test registration shared by the top-level project and the
# standalone module builds (cmake -S ohd_common, ohd_interface, ...).
#
#   openhd_add_test(<target> [NAME <name>] [TIMEOUT <seconds>]
#                   [ARGS <arg>...] [COMMAND <command>...]
#                   [ENVIRONMENT <VAR=value>...])
#
# COMMAND replaces "<target> ARGS..." when the test needs a wrapper.
#
# registers an existing executable with CTest (label "unit"). Only
# self-contained tests belong there: no hardware, root, network or
# arguments a person has to supply. Test executables stay out of the
# default build; `make test` builds openhd_tests and runs `ctest -L unit`.

include_guard(GLOBAL)

enable_testing()

if(NOT TARGET openhd_tests)
    add_custom_target(openhd_tests)
endif()

function(openhd_add_test target)
    cmake_parse_arguments(PARSE_ARGV 1 T "" "NAME;TIMEOUT" "ARGS;COMMAND;ENVIRONMENT")
    if(NOT T_NAME)
        set(T_NAME ${target})
    endif()
    if(NOT T_TIMEOUT)
        set(T_TIMEOUT 60)
    endif()
    # Most tests use assert(); keep it active in Release builds.
    target_compile_options(${target} PRIVATE -UNDEBUG)
    if(NOT T_COMMAND)
        set(T_COMMAND ${target} ${T_ARGS})
    endif()
    add_test(NAME ${T_NAME} COMMAND ${T_COMMAND})
    # Exit code 77 marks a test that cannot run here (Automake convention).
    set_tests_properties(${T_NAME} PROPERTIES
        LABELS unit TIMEOUT ${T_TIMEOUT} SKIP_RETURN_CODE 77)
    if(T_ENVIRONMENT)
        set_tests_properties(${T_NAME} PROPERTIES ENVIRONMENT "${T_ENVIRONMENT}")
    endif()
    add_dependencies(openhd_tests ${target})
endfunction()

# Makes openhd_tests build every test_* executable below <dir>, including
# the manual and hardware tests that CTest does not run, so none of them can
# stop compiling unnoticed. Third-party code below lib/ is skipped.
function(openhd_collect_test_executables dir)
    get_property(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        if(type STREQUAL "EXECUTABLE" AND target MATCHES "^test_")
            add_dependencies(openhd_tests ${target})
        endif()
    endforeach()
    get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(subdir IN LISTS subdirs)
        # Compare inside the source tree only, so a checkout below some
        # .../lib/... directory is not mistaken for third-party code.
        file(RELATIVE_PATH relative "${CMAKE_SOURCE_DIR}" "${subdir}")
        if(NOT relative MATCHES "(^|/)lib(/|$)")
            openhd_collect_test_executables("${subdir}")
        endif()
    endforeach()
endfunction()
