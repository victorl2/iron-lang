# The lookup harness takes the addresses of the handlers but must never
# route a request. Check its stubs even in builds without libFuzzer.
file(READ "${CMAKE_CURRENT_LIST_DIR}/../../../../src/lsp/server/dispatch.c" dispatch)
file(READ "${CMAKE_CURRENT_LIST_DIR}/handler_stubs.c" stubs)

string(REGEX MATCHALL "\"[^\"]+\"[ \t\r\n]*,[ \t\r\n]*ilsp_handle_[a-zA-Z0-9_]+" rows "${dispatch}")
if(NOT rows)
    message(FATAL_ERROR "No handlers found in the dispatch table")
endif()
string(REGEX MATCHALL "ilsp_handle_[a-zA-Z0-9_]+" handlers "${rows}")
list(REMOVE_DUPLICATES handlers)
foreach(handler IN LISTS handlers)
    if(NOT stubs MATCHES "(^|\n)ILSP_FUZZ_HANDLER_STUB\\(${handler}\\)")
        message(SEND_ERROR "Missing dispatch stub for ${handler}")
    endif()
endforeach()
