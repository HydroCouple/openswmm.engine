# Puts runtime DLLs beside a test program:
#
#   cmake -P StageRuntimeDlls.cmake -- <directory> [<dll>...]
#
# Tests that share an output directory stage the same DLLs into it, and Ninja links them
# in parallel. After each link vcpkg's `z-applocal` also runs on that directory: it opens
# the DLLs it finds there to follow their imports, and copies its own. A DLL that another
# test's step was writing in place stopped it, and with it the build (Unit Testing on
# Windows, 2026-12-22 and 2026-12-23):
#
#   open_for_read("...\openswmm.engine.dll"): permission denied
#   The process cannot access the file because it is being used by another process.
#
# So no DLL is written in place here. Each is copied to a name of its own in the
# directory and then renamed, which puts a whole file there in one step, and a DLL that
# is in place is told by its size and time alone, without opening it. A rename that is
# refused because another process has the file open is tried again; a file that stays
# refused for 30 s is a real error.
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
string(RANDOM LENGTH 12 _unique)
foreach(_dll IN LISTS _args)
    get_filename_component(_name "${_dll}" NAME)
    set(_placed "${_directory}/${_name}")
    set(_aside "${_directory}/${_name}.${_unique}.staging")
    file(SIZE "${_dll}" _size)
    set(_result "")
    foreach(_attempt RANGE 1 120)
        # In place: the same size and not older than the source (equal times count).
        if(EXISTS "${_placed}" AND "${_placed}" IS_NEWER_THAN "${_dll}")
            file(SIZE "${_placed}" _placed_size)
            if(_placed_size EQUAL _size)
                set(_result "0")
                break()
            endif()
        endif()
        file(COPY_FILE "${_dll}" "${_aside}" RESULT _result)
        if("${_result}" STREQUAL "0")
            file(RENAME "${_aside}" "${_placed}" RESULT _result)
        endif()
        if("${_result}" STREQUAL "0")
            break()
        endif()
        file(REMOVE "${_aside}")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 0.25)
    endforeach()
    if(NOT "${_result}" STREQUAL "0")
        message(FATAL_ERROR "could not put ${_dll} in ${_directory}: ${_result}")
    endif()
endforeach()
