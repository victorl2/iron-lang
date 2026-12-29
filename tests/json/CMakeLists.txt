# JSON module conformance: nst/JSONTestSuite through the json module.
if(NOT WIN32)
    add_test(
        NAME test_json_suite
        COMMAND ${CMAKE_SOURCE_DIR}/tests/json/run_json_suite.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_json_suite PROPERTIES LABELS "stdlib")
    add_library(json_rounding_env STATIC rounding_env.c)
    set_target_properties(json_rounding_env PROPERTIES POSITION_INDEPENDENT_CODE ON)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/rounding)
    add_test(NAME test_json_rounding
        COMMAND $<TARGET_FILE:ironc> run --release
                -L$<TARGET_FILE_DIR:json_rounding_env> -ljson_rounding_env
                ${CMAKE_CURRENT_SOURCE_DIR}/rounding.iron
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/rounding)
    set_tests_properties(test_json_rounding PROPERTIES LABELS "stdlib")
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/reader)
    add_test(NAME test_json_reader
        COMMAND $<TARGET_FILE:ironc> run --release ${CMAKE_CURRENT_SOURCE_DIR}/reader.iron
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/reader)
    set_tests_properties(test_json_reader PROPERTIES LABELS "stdlib")
    # JsonStream (#3332): against JsonReader, step by step; and the ends of
    # its life that only the program itself can see.
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/stream)
    add_test(NAME test_json_stream
        COMMAND $<TARGET_FILE:ironc> run --release ${CMAKE_CURRENT_SOURCE_DIR}/stream.iron
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/stream)
    set_tests_properties(test_json_stream PROPERTIES LABELS "stdlib")
    add_test(NAME test_json_stream_unfinished
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/unfinished.sh $<TARGET_FILE:ironc>)
    set_tests_properties(test_json_stream_unfinished PROPERTIES LABELS "stdlib")
    # Json.decode (#3565): what it reads and says, and against the tree reader.
    foreach(program decode decode_fuzz)
        file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/${program})
        add_test(NAME test_json_${program}
            COMMAND $<TARGET_FILE:ironc> run --release ${CMAKE_CURRENT_SOURCE_DIR}/${program}.iron
            WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/${program})
        set_tests_properties(test_json_${program} PROPERTIES LABELS "stdlib")
    endforeach()
    # The same with the steps of the readers that the library does not use:
    # they are written in Iron and in C (#3456).
    foreach(program reader stream decode decode_fuzz)
        file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/${program}_c)
        add_test(NAME test_json_${program}_other_steps
            COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/other_steps.sh
                    $<TARGET_FILE:ironc> run --release ${CMAKE_CURRENT_SOURCE_DIR}/${program}.iron
            WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/${program}_c)
        set_tests_properties(test_json_${program}_other_steps PROPERTIES LABELS "stdlib")
    endforeach()
    add_test(NAME test_json_unfinished_other_steps
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/other_steps.sh
                ${CMAKE_CURRENT_SOURCE_DIR}/unfinished.sh $<TARGET_FILE:ironc>)
    set_tests_properties(test_json_unfinished_other_steps PROPERTIES LABELS "stdlib")
    # The UTF-8 check of the steps against the validator's, for both.
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/stream_utf8_all)
    add_test(NAME test_json_stream_utf8_all
        COMMAND $<TARGET_FILE:ironc> run --release ${CMAKE_CURRENT_SOURCE_DIR}/stream_utf8.iron
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/stream_utf8_all)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/stream_utf8_other)
    add_test(NAME test_json_stream_utf8_other_steps
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/other_steps.sh
                $<TARGET_FILE:ironc> run --release ${CMAKE_CURRENT_SOURCE_DIR}/stream_utf8.iron
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/stream_utf8_other)
    set_tests_properties(test_json_stream_utf8_all test_json_stream_utf8_other_steps PROPERTIES
        LABELS "stdlib" TIMEOUT 600
        PASS_REGULAR_EXPRESSION "utf-8: 13271040 texts agree, 286720 of them valid")
    # ironc links the fixture and generated program outside CMake. Use the
    # same sanitizer runtime for both. The pinned clang has no profile runtime.
    if(IRON_ENABLE_COVERAGE)
        target_compile_options(json_rounding_env PRIVATE -fno-profile-instr-generate -fno-coverage-mapping)
    endif()
    if(IRON_ENABLE_SANITIZERS)
        get_directory_property(rounding_link_options LINK_OPTIONS)
        list(FILTER rounding_link_options INCLUDE REGEX "^-fsanitize=")
        string(JOIN " " rounding_link_flags ${rounding_link_options})
        set_tests_properties(test_json_rounding PROPERTIES ENVIRONMENT_MODIFICATION
            "IRON_CFLAGS=string_append: ${rounding_link_flags}")
    endif()
    add_test(
        NAME test_json_scan_bounds
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/json/test_scan_bounds.py
                $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_json_scan_bounds PROPERTIES LABELS "stdlib")
endif()

# The float formatter (Ryu) against a brute-force shortest search.
add_executable(json_float_check json_float_check.c)
target_include_directories(json_float_check PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/vendor)
target_link_libraries(json_float_check iron_runtime)
if(NOT WIN32)
    target_link_libraries(json_float_check m)
endif()
add_test(NAME test_json_float_format COMMAND json_float_check 400000)
set_tests_properties(test_json_float_format PROPERTIES LABELS "stdlib")

# The vector UTF-8 check of JsonStream against the runtime's.
add_executable(json_stream_check stream_check.c)
target_include_directories(json_stream_check PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/vendor)
target_link_libraries(json_stream_check iron_runtime)
if(NOT WIN32)
    target_link_libraries(json_stream_check m)
endif()
add_test(NAME test_json_stream_utf8 COMMAND json_stream_check)
set_tests_properties(test_json_stream_utf8 PROPERTIES LABELS "stdlib")

# The benchmark's documented markdown formatter must be directly runnable.
if(NOT WIN32)
    add_test(
        NAME test_json_bench_table
        COMMAND ${CMAKE_SOURCE_DIR}/bench/json/table.py
                ${CMAKE_SOURCE_DIR}/tests/json/bench_table_fixture.txt
    )
    set_tests_properties(test_json_bench_table PROPERTIES
        LABELS "stdlib"
        PASS_REGULAR_EXPRESSION "Parse to a tree.*Iron \\(-O2\\).*1\\.000")
    add_test(
        NAME test_json_bench_capture
        COMMAND ${CMAKE_SOURCE_DIR}/tests/json/test_bench_capture.sh
    )
    set_tests_properties(test_json_bench_capture PROPERTIES LABELS "stdlib")
    add_test(
        NAME test_json_bench_input
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/json/test_bench_input.sh
                $<TARGET_FILE:ironc>
    )
    set_tests_properties(test_json_bench_input PROPERTIES LABELS "stdlib")
    add_test(
        NAME test_json_diff_protocol
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/json/test_diff_protocol.sh
    )
    set_tests_properties(test_json_diff_protocol PROPERTIES LABELS "stdlib")
endif()

# Spec conformance beyond JSONTestSuite: JSON_checker, number round trips,
# escapes and UTF-8, structure and limits (tests/json/conformance).
if(NOT WIN32)
    add_test(
        NAME test_json_conformance
        COMMAND ${CMAKE_SOURCE_DIR}/tests/json/conformance/run_conformance.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_json_conformance PROPERTIES LABELS "stdlib")
    add_test(
        NAME test_json_conformance_other_steps
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/other_steps.sh
                ${CMAKE_SOURCE_DIR}/tests/json/conformance/run_conformance.sh
                ${CMAKE_BINARY_DIR}/ironc
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_json_conformance_other_steps PROPERTIES LABELS "stdlib")
endif()

# The same documents through the json module built with scalar code, with SIMD
# and, where emcc is on PATH, for WebAssembly: the same values, errors and
# positions (#3343). A fixed corpus and a short window of random documents;
# the fuzz station moves the window, web.yml runs the WebAssembly builds.
# (Started through prog_fuzz.py, whose seed and count the station knows.)
if(NOT WIN32)
    add_test(
        NAME prog_fuzz_json_targets
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/fuzz/prog_fuzz.py
                jsontargets $<TARGET_FILE:ironc> ${CMAKE_BINARY_DIR}/prog_fuzz_json_targets 1 3000)
    set_tests_properties(prog_fuzz_json_targets PROPERTIES LABELS "stdlib" TIMEOUT 3600)
endif()

# Differential fuzzing against Python's json and yyjson: a short fixed-seed
# pass (tests/json/fuzz/run_difffuzz.sh runs longer ones).
add_executable(ref_yyjson ${CMAKE_SOURCE_DIR}/tests/json/fuzz/ref_yyjson.c
                          ${CMAKE_SOURCE_DIR}/src/vendor/yyjson/yyjson.c)
target_include_directories(ref_yyjson PRIVATE ${CMAKE_SOURCE_DIR}/src/vendor/yyjson)
if(NOT WIN32)
    add_test(
        NAME test_json_difffuzz
        COMMAND ${CMAKE_SOURCE_DIR}/tests/json/fuzz/run_difffuzz.sh
                ${CMAKE_BINARY_DIR}/ironc $<TARGET_FILE:ref_yyjson> 3000 20261011
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(test_json_difffuzz PROPERTIES LABELS "stdlib")
endif()
