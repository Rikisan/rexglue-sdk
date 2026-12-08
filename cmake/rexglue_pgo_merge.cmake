# Merges the raw profiles of an instrumented build (target pgo-merge): the SDK's
# (REXGLUE_PGO=GENERATE, RAW_DIR into OUTPUT) and, when given, the generated
# code's (REXGLUE_RECOMP_PGO=generate, RECOMP_RAW_DIR into RECOMP_OUTPUT). The
# two are instrumented differently (IR and front end), so they stay apart.
# cmake -DPROFDATA=<llvm-profdata> -DRAW_DIR=<dir> -DOUTPUT=<file>
#       [-DRECOMP_RAW_DIR=<dir> -DRECOMP_OUTPUT=<file>] -P rexglue_pgo_merge.cmake

function(rexglue_pgo_merge what raw_dir output)
    file(GLOB _raw_profiles "${raw_dir}/*.profraw")
    if(NOT _raw_profiles)
        message(FATAL_ERROR "pgo-merge: no .profraw files of the ${what} in ${raw_dir}. Run the "
                            "instrumented build and exit the game normally (a killed process writes none)")
    endif()
    list(LENGTH _raw_profiles _raw_count)
    get_filename_component(_output_dir "${output}" DIRECTORY)
    file(MAKE_DIRECTORY "${_output_dir}")
    execute_process(
        COMMAND "${PROFDATA}" merge "-output=${output}" ${_raw_profiles}
        RESULT_VARIABLE _result)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "pgo-merge: llvm-profdata failed on the ${what} (${_result})")
    endif()
    message(STATUS "pgo-merge: ${_raw_count} raw profiles of the ${what} -> ${output}")
endfunction()

rexglue_pgo_merge("SDK" "${RAW_DIR}" "${OUTPUT}")
if(RECOMP_RAW_DIR)
    rexglue_pgo_merge("generated code" "${RECOMP_RAW_DIR}" "${RECOMP_OUTPUT}")
endif()
