# PinnedToolchain.cmake: build Iron itself with the toolchain it pins.
#
# ironc compiles Iron programs with one pinned C toolchain
# (src/cli/toolchain_pins.h). The compiler, the language server and the
# runtime are built with that same clang, so a binary of Iron does not
# depend on which compiler the machine happens to have. Included before
# project(): it sets CMAKE_C_COMPILER.
#
# The bundle is looked for at $IRON_TOOLCHAIN, then in
# ~/.iron/toolchain/<llvm>-<bundle>/, where scripts/toolchain/install.sh
# and `iron toolchain install` put it.
#
# -DIRON_SYSTEM_COMPILER=ON builds with the compiler CMake finds instead.
# That is for builds the bundle cannot do: it has no profile or libFuzzer
# runtime, so coverage and fuzzing builds use the system's clang.

option(IRON_SYSTEM_COMPILER
    "Build Iron with the system's C compiler instead of the pinned toolchain" OFF)

if(IRON_SYSTEM_COMPILER)
    message(STATUS "Iron: building with the system compiler (IRON_SYSTEM_COMPILER=ON)")
    return()
endif()

# A Visual Studio generator picks its own compiler and ignores CMAKE_C_COMPILER.
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    message(FATAL_ERROR
        "Iron: the ${CMAKE_GENERATOR} generator builds with MSVC, not with Iron's "
        "pinned toolchain. Use -G Ninja from a Developer PowerShell (INSTALL.md), "
        "or pass -DIRON_SYSTEM_COMPILER=ON to build with MSVC.")
endif()

file(READ "${CMAKE_CURRENT_LIST_DIR}/../src/cli/toolchain_pins.h" _iron_pins)
string(REGEX MATCH "#define IRON_TOOLCHAIN_LLVM +\"([^\"]+)\"" _ "${_iron_pins}")
set(IRON_PINNED_LLVM "${CMAKE_MATCH_1}")
string(REGEX MATCH "#define IRON_TOOLCHAIN_BUNDLE +\"([^\"]+)\"" _ "${_iron_pins}")
set(IRON_PINNED_BUNDLE "${CMAKE_MATCH_1}")
if(NOT IRON_PINNED_LLVM OR NOT IRON_PINNED_BUNDLE)
    message(FATAL_ERROR "Iron: cannot read the pinned toolchain from src/cli/toolchain_pins.h")
endif()

if(DEFINED ENV{IRON_TOOLCHAIN} AND NOT "$ENV{IRON_TOOLCHAIN}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{IRON_TOOLCHAIN}" _iron_bundle)
else()
    if(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
        file(TO_CMAKE_PATH "$ENV{HOME}" _iron_home)
    else()
        file(TO_CMAKE_PATH "$ENV{USERPROFILE}" _iron_home)
    endif()
    set(_iron_bundle "${_iron_home}/.iron/toolchain/${IRON_PINNED_LLVM}-${IRON_PINNED_BUNDLE}")
endif()

set(_iron_exe "")
if(CMAKE_HOST_WIN32)
    set(_iron_exe ".exe")
endif()
set(_iron_clang "${_iron_bundle}/bin/clang${_iron_exe}")

if(NOT EXISTS "${_iron_bundle}/toolchain.txt" OR NOT EXISTS "${_iron_clang}")
    message(FATAL_ERROR
        "Iron: the pinned toolchain (llvm ${IRON_PINNED_LLVM} bundle ${IRON_PINNED_BUNDLE}) "
        "is not at ${_iron_bundle}.\n"
        "Iron is built with the toolchain it compiles programs with. Install it with\n"
        "    scripts/toolchain/install.sh\n"
        "and configure again, or pass -DIRON_SYSTEM_COMPILER=ON to build with the "
        "system's compiler.")
endif()
file(STRINGS "${_iron_bundle}/toolchain.txt" _iron_manifest)
if(NOT "llvm ${IRON_PINNED_LLVM}" IN_LIST _iron_manifest
   OR NOT "bundle ${IRON_PINNED_BUNDLE}" IN_LIST _iron_manifest)
    message(FATAL_ERROR
        "Iron: ${_iron_bundle} is not llvm ${IRON_PINNED_LLVM} bundle "
        "${IRON_PINNED_BUNDLE} (see its toolchain.txt). Run scripts/toolchain/install.sh, "
        "or pass -DIRON_SYSTEM_COMPILER=ON to build with the system's compiler.")
endif()

# `-DCMAKE_C_COMPILER=clang` (or cc) asks for clang without saying which:
# it gets the pinned one. A request for any other compiler is refused
# rather than ignored.
if(DEFINED CMAKE_C_COMPILER)
    get_filename_component(_iron_asked "${CMAKE_C_COMPILER}" NAME_WE)
    get_filename_component(_iron_asked_dir "${CMAKE_C_COMPILER}" DIRECTORY)
    file(TO_CMAKE_PATH "${CMAKE_C_COMPILER}" _iron_asked_path)
    if(_iron_asked_dir STREQUAL "" AND (_iron_asked STREQUAL "clang" OR _iron_asked STREQUAL "cc"))
        # a bare name: replaced below
    elseif(NOT _iron_asked_path STREQUAL _iron_clang)
        message(FATAL_ERROR
            "Iron: CMAKE_C_COMPILER is ${CMAKE_C_COMPILER}, but Iron is built with its "
            "pinned toolchain (${_iron_clang}). Leave CMAKE_C_COMPILER unset, or pass "
            "-DIRON_SYSTEM_COMPILER=ON to build with another compiler.")
    endif()
endif()

set(CMAKE_C_COMPILER "${_iron_clang}" CACHE FILEPATH "C compiler (the pinned Iron toolchain)" FORCE)
if(NOT CMAKE_HOST_WIN32)
    set(CMAKE_AR "${_iron_bundle}/bin/llvm-ar" CACHE FILEPATH "Archiver (the pinned Iron toolchain)" FORCE)
    set(CMAKE_RANLIB "${_iron_bundle}/bin/llvm-ranlib" CACHE FILEPATH "Ranlib (the pinned Iron toolchain)" FORCE)
endif()
message(STATUS "Iron: building with the pinned toolchain, llvm ${IRON_PINNED_LLVM} bundle ${IRON_PINNED_BUNDLE} (${_iron_bundle})")
