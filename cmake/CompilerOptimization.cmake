# A plain Ninja build is the compiler used for local development. Keep
# assertions, and leave build types and instrumentation in full control
# of their flags. Never pass this setting to a program built by ironc.
function(iron_default_compiler_options out)
    set(options "")
    if(CMAKE_C_COMPILER_ID MATCHES "^(Apple)?Clang$" AND NOT MSVC
       AND NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE
       AND NOT CMAKE_C_FLAGS MATCHES "(^|[ \t])-O"
       AND NOT IRON_ENABLE_SANITIZERS AND NOT IRON_ENABLE_COVERAGE
       AND NOT IRON_ENABLE_FUZZING)
        set(options -O1)
    endif()
    set(${out} "${options}" PARENT_SCOPE)
endfunction()
