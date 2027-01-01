# The ml backend bridge: a shared library compiled against one LibTorch
# distribution with upstream's CMake package (find_package(Torch)).
# Built by ../build_backend.sh (run by `iron ml install --from-source` and
# by the release workflow), which passes:
#   CMAKE_PREFIX_PATH    the unpacked LibTorch distribution
#   IRON_ML_STDLIB_DIR   the directory holding iron_ml_abi.h
#   IRON_ML_BRIDGE_SOURCES  the digest of the bridge's sources (#4019)
#   IRON_ML_HOST         Iron's name for the host (linux-x86_64, macos-arm64)
#   IRON_ML_TRIPLE       the target triple
#   IRON_ML_FLAVOR       cpu, or the CUDA flavor of the archive (cu132)
#   CMAKE_INSTALL_PREFIX the backend package directory
# and installs lib/libiron_ml_bridge.{so,dylib} plus manifest.txt there.
cmake_minimum_required(VERSION 3.18)
project(iron_ml_bridge LANGUAGES CXX)

find_package(Torch REQUIRED)

if(NOT IRON_ML_STDLIB_DIR)
  get_filename_component(IRON_ML_STDLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../stdlib" ABSOLUTE)
endif()
if(NOT EXISTS "${IRON_ML_STDLIB_DIR}/iron_ml_abi.h")
  message(FATAL_ERROR "iron_ml_abi.h not found in ${IRON_ML_STDLIB_DIR}")
endif()

# The ABI version and LibTorch's own version go into the manifest.
file(STRINGS "${IRON_ML_STDLIB_DIR}/iron_ml_abi.h" _abi_line REGEX "^#define IRON_ML_ABI_VERSION ")
string(REGEX REPLACE "^#define IRON_ML_ABI_VERSION ([0-9]+).*" "\\1" IRON_ML_ABI "${_abi_line}")
# The digest of the generated operator table, which ironc compares with
# its own before using a package.
file(STRINGS "${IRON_ML_STDLIB_DIR}/iron_ml_ops_abi.h" _ops_line REGEX "^#define IRON_ML_OPS_DIGEST ")
string(REGEX REPLACE "^#define IRON_ML_OPS_DIGEST \"([0-9a-f]+)\".*" "\\1" IRON_ML_OPS_DIGEST "${_ops_line}")
list(GET TORCH_INCLUDE_DIRS 0 _torch_inc)
get_filename_component(_torch_root "${_torch_inc}" DIRECTORY)
set(IRON_ML_LIBTORCH_VERSION "${Torch_VERSION}")
if(EXISTS "${_torch_root}/build-version")
  file(STRINGS "${_torch_root}/build-version" IRON_ML_LIBTORCH_VERSION LIMIT_COUNT 1)
endif()
set(IRON_ML_LIBTORCH_HASH "")
if(EXISTS "${_torch_root}/build-hash")
  file(STRINGS "${_torch_root}/build-hash" IRON_ML_LIBTORCH_HASH LIMIT_COUNT 1)
endif()

# The hand-written half and the generated operator entries
# (iron_ml_ops_<n>.cpp, written by src/ml/gen/ml_ops.py in parts so that
# they compile in parallel).
file(GLOB _ops_sources "${CMAKE_CURRENT_SOURCE_DIR}/iron_ml_ops_*.cpp")
add_library(iron_ml_bridge SHARED iron_ml_bridge.cpp iron_ml_frontend.cpp iron_ml_module.cpp iron_ml_layers.cpp iron_ml_optim.cpp iron_ml_data.cpp iron_ml_function.cpp iron_ml_jit.cpp ${_ops_sources})
target_include_directories(iron_ml_bridge PRIVATE "${IRON_ML_STDLIB_DIR}")
target_link_libraries(iron_ml_bridge PRIVATE ${TORCH_LIBRARIES})
# cpu, or cuNNN for a CUDA distribution (build_backend.sh passes the pin's
# flavor).
if(NOT IRON_ML_FLAVOR)
  set(IRON_ML_FLAVOR "cpu")
endif()
if(IRON_ML_FLAVOR STREQUAL "cpu")
  set(IRON_ML_KIND "cpu")
  set(IRON_ML_CUDA "none")
else()
  set(IRON_ML_KIND "cuda")
  # The CUDA runtime LibTorch ships with (cu132 is CUDA 13.2); the toolkit
  # find_package(Torch) needed to configure is recorded apart.
  string(REGEX REPLACE "^cu([0-9]+)([0-9])$" "\\1.\\2" IRON_ML_CUDA "${IRON_ML_FLAVOR}")
endif()
set(IRON_ML_CUDA_TOOLKIT "none")
if(CUDAToolkit_VERSION)
  set(IRON_ML_CUDA_TOOLKIT "${CUDAToolkit_VERSION}")
endif()
target_compile_definitions(iron_ml_bridge PRIVATE
  IRON_ML_BACKEND_VERSION="${IRON_ML_LIBTORCH_VERSION}"
  IRON_ML_BACKEND_KIND="${IRON_ML_KIND}")
if(IRON_ML_KIND STREQUAL "cuda")
  target_compile_definitions(iron_ml_bridge PRIVATE IRON_ML_CUDA_BUILD=1)
endif()
if(NOT WIN32 AND NOT APPLE)
  target_link_libraries(iron_ml_bridge PRIVATE ${CMAKE_DL_LIBS})
endif()
set_target_properties(iron_ml_bridge PROPERTIES
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

# The package keeps LibTorch in <prefix>/libtorch next to <prefix>/lib, so
# the installed bridge finds it relative to itself wherever the package is.
if(APPLE)
  set_target_properties(iron_ml_bridge PROPERTIES
    INSTALL_NAME_DIR "@rpath"
    INSTALL_RPATH "@loader_path/../libtorch/lib")
else()
  set_target_properties(iron_ml_bridge PROPERTIES
    INSTALL_RPATH "\$ORIGIN/../libtorch/lib")
endif()

install(TARGETS iron_ml_bridge LIBRARY DESTINATION lib RUNTIME DESTINATION lib)

# The C++ runtime ABI the bridge shares with LibTorch.
set(IRON_ML_CXX_ABI "unknown")
if(APPLE)
  set(IRON_ML_CXX_ABI "libc++")
elseif(TORCH_CXX_FLAGS MATCHES "_GLIBCXX_USE_CXX11_ABI=1")
  set(IRON_ML_CXX_ABI "libstdc++-cxx11")
elseif(TORCH_CXX_FLAGS MATCHES "_GLIBCXX_USE_CXX11_ABI=0")
  set(IRON_ML_CXX_ABI "libstdc++-pre-cxx11")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # LibTorch 2.7 and later builds with the cxx11 ABI only and no longer
  # states the flag.
  set(IRON_ML_CXX_ABI "libstdc++-cxx11")
endif()

if(NOT IRON_ML_BRIDGE_SOURCES)
  set(IRON_ML_BRIDGE_SOURCES "unknown")
endif()
set(_lib "lib/${CMAKE_SHARED_LIBRARY_PREFIX}iron_ml_bridge${CMAKE_SHARED_LIBRARY_SUFFIX}")
string(CONCAT _manifest
  "iron-ml-backend 1\n"
  "bridge-abi ${IRON_ML_ABI}\n"
  "ops-digest ${IRON_ML_OPS_DIGEST}\n"
  "bridge-sources ${IRON_ML_BRIDGE_SOURCES}\n"
  "libtorch ${IRON_ML_LIBTORCH_VERSION}\n"
  "libtorch-hash ${IRON_ML_LIBTORCH_HASH}\n"
  "backend ${IRON_ML_KIND}\n"
  "flavor ${IRON_ML_FLAVOR}\n"
  "cuda ${IRON_ML_CUDA}\n"
  "cuda-toolkit ${IRON_ML_CUDA_TOOLKIT}\n"
  "host ${IRON_ML_HOST}\n"
  "triple ${IRON_ML_TRIPLE}\n"
  "cxx-abi ${IRON_ML_CXX_ABI}\n"
  "cxx-compiler ${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}\n"
  "build-type ${CMAKE_BUILD_TYPE}\n"
  "bridge ${_lib}\n"
  "libtorch-lib libtorch/lib\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/manifest.txt" "${_manifest}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/manifest.txt" DESTINATION .)
