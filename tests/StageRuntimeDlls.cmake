# Copies runtime DLLs beside a test program, each only if it differs from what is there:
#
#   cmake -P StageRuntimeDlls.cmake -- <directory> [<dll>...]
#
# Tests that share an output directory stage the same DLLs into it, and Ninja links them
# in parallel. Windows refuses to open a file that another process is writing, so one
# test's copy failed the whole build while another test was writing the same DLL
# ("open_for_read(...openswmm.engine.dll): permission denied", Unit Testing on Windows,
# 2026-12-22). The other copy writes the same content, so a refused file is tried again
# until it is in place; a file that stays refused for 30 s is a real error.
set(_args "")
set(_after_separator FALSE)
math(EXPR _last "${CMAKE_ARGC} - 1")
foreach(_i RANGE 0 ${_last})
    if(_after_separator)
        list(APPEND _args "${CMAKE_ARGV${_i}}")
    elseif("${CMAKE_ARGV${_i}}" STREQUAL "--")
        set(_after_separator TRUE)
    endif()
endforeach()
if(NOT _args)
    message(FATAL_ERROR "usage: cmake -P StageRuntimeDlls.cmake -- <directory> [<dll>...]")
endif()
list(POP_FRONT _args _directory)
file(MAKE_DIRECTORY "${_directory}")
if(_args)
    list(REMOVE_DUPLICATES _args)
endif()
foreach(_dll IN LISTS _args)
    get_filename_component(_name "${_dll}" NAME)
    foreach(_attempt RANGE 1 120)
        file(COPY_FILE "${_dll}" "${_directory}/${_name}" RESULT _result ONLY_IF_DIFFERENT)
        if("${_result}" STREQUAL "0")
            break()
        endif()
        execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 0.25)
    endforeach()
    if(NOT "${_result}" STREQUAL "0")
        message(FATAL_ERROR "could not copy ${_dll} to ${_directory}: ${_result}")
    endif()
endforeach()
