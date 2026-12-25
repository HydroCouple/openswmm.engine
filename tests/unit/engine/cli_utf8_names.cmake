# The command-line tool with file names outside the Windows ANSI code page (issue #7).
# CTest runs it from data/ with -DCLI=<openswmm> -DMODEL=<model.inp> -DOUT=<folder>; the files
# stay in OUT for review.
cmake_minimum_required(VERSION 3.21)

file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}")
set(stem "${OUT}/模拟情景")

# A run reads the model and writes the report.
file(COPY_FILE "${MODEL}" "${stem}.inp")
execute_process(COMMAND "${CLI}" "${stem}.inp" "${stem}.rpt"
    RESULT_VARIABLE code OUTPUT_VARIABLE text ERROR_VARIABLE text)
if(NOT code EQUAL 0 OR NOT EXISTS "${stem}.rpt")
    message(FATAL_ERROR "the model did not run (${code}):\n${text}")
endif()

# A patch verb reads the file it is given: the refusal is about its content, not its name.
file(WRITE "${stem}.swmmpatch" "hello\n")
execute_process(COMMAND "${CLI}" patch show "${stem}.swmmpatch"
    RESULT_VARIABLE code OUTPUT_VARIABLE text ERROR_VARIABLE text)
if(NOT code EQUAL 1 OR NOT text MATCHES "not a patch: ")
    message(FATAL_ERROR "the patch file was not read (${code}):\n${text}")
endif()
