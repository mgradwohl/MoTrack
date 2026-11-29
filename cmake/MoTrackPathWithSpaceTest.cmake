# The configure_path_with_space test (#413): configures MoTrack, without building it, into a build directory whose
# name has a space and a non-ASCII character, and fails if that configuration fails or changes the source tree.
#   cmake -DMOTRACK_SOURCE_DIR=<checkout> -DMOTRACK_BINARY_DIR=<build tree> -DCMAKE_GENERATOR=<generator>
#         [-D<variable>=<value> ...] -P MoTrackPathWithSpaceTest.cmake
# The variables in motrack_forwarded below, when given, select the toolchain and SDKs of the build tree that runs
# the test. FETCHCONTENT_SOURCE_DIR_GOOGLETEST reuses that tree's GoogleTest sources, so nothing is downloaded.
cmake_minimum_required(VERSION 3.25)

foreach(required IN ITEMS MOTRACK_SOURCE_DIR MOTRACK_BINARY_DIR CMAKE_GENERATOR)
    if("${${required}}" STREQUAL "")
        message(FATAL_ERROR "Pass -D${required}=<value>.")
    endif()
endforeach()

set(motrack_forwarded CMAKE_BUILD_TYPE CMAKE_CXX_COMPILER CMAKE_MAKE_PROGRAM Qt6_DIR MOTRACK_FFMPEG_ROOT MOTRACK_GCC_INSTALL_DIR
    FETCHCONTENT_SOURCE_DIR_GOOGLETEST)
# ccache would write into the checkout's .ccache directory on CI, and the compiler checks gain nothing from it.
set(motrack_arguments -DMOTRACK_CCACHE=OFF)
foreach(variable IN LISTS motrack_forwarded)
    if(NOT "${${variable}}" STREQUAL "")
        list(APPEND motrack_arguments "-D${variable}=${${variable}}")
    endif()
endforeach()

# The changed and untracked files Git reports, or "" where the source is not a Git checkout.
function(motrack_source_status out_var)
    set(status "")
    find_program(MOTRACK_GIT git)
    if(MOTRACK_GIT)
        execute_process(COMMAND "${MOTRACK_GIT}" --no-optional-locks -c core.quotePath=false -C "${MOTRACK_SOURCE_DIR}" status --porcelain
            OUTPUT_VARIABLE status ERROR_QUIET RESULT_VARIABLE result)
        if(result)
            set(status "")
        endif()
    endif()
    set(${out_var} "${status}" PARENT_SCOPE)
endfunction()

set(motrack_build "${MOTRACK_BINARY_DIR}/space José")
file(REMOVE_RECURSE "${motrack_build}")
motrack_source_status(motrack_before)
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${MOTRACK_SOURCE_DIR}" -B "${motrack_build}" -G "${CMAKE_GENERATOR}" ${motrack_arguments}
    RESULT_VARIABLE motrack_result)
motrack_source_status(motrack_after)
if(motrack_result)
    message(FATAL_ERROR "MoTrack does not configure into \"${motrack_build}\" (${motrack_result}).")
endif()
if(NOT motrack_before STREQUAL motrack_after)
    message(FATAL_ERROR "Configuring changed the source tree.\nGit status before:\n${motrack_before}\nGit status after:\n${motrack_after}")
endif()
file(REMOVE_RECURSE "${motrack_build}")
