# Merges the raw profiles of a REXGLUE_PGO=GENERATE build into the profile a
# REXGLUE_PGO=USE build reads (target pgo-merge).
# cmake -DPROFDATA=<llvm-profdata> -DRAW_DIR=<dir> -DOUTPUT=<file> -P rexglue_pgo_merge.cmake

file(GLOB _raw_profiles "${RAW_DIR}/*.profraw")
if(NOT _raw_profiles)
    message(FATAL_ERROR "pgo-merge: no .profraw files in ${RAW_DIR}. Run the instrumented build "
                        "and exit the game normally (a killed process writes none)")
endif()
list(LENGTH _raw_profiles _raw_count)
get_filename_component(_output_dir "${OUTPUT}" DIRECTORY)
file(MAKE_DIRECTORY "${_output_dir}")
execute_process(
    COMMAND "${PROFDATA}" merge "-output=${OUTPUT}" ${_raw_profiles}
    RESULT_VARIABLE _result)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "pgo-merge: llvm-profdata failed (${_result})")
endif()
message(STATUS "pgo-merge: ${_raw_count} raw profiles -> ${OUTPUT}")
